/* Generic Oodle LZB16 (0x8c 0x02) clean-room block decompressor.
 * Zero hardcoded game identifiers. Matches standard LZB16 LZ-family encoding:
 *   - token byte t: high nibble = literal run (15 -> extend with 0xFF chain),
 *     low nibble = match len - 4 (if m == 0x7F extend length after offset,
 *     if m >= 0x80 short-offset path).
 *   - offset encoded as 16-bit LE back-distance (clamped safely on EOF).
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

static int read_extra_len(const uint8_t *src, size_t src_len, size_t *pos_io, size_t *out_add) {
    size_t pos = *pos_io;
    size_t add = 0;
    while (pos < src_len) {
        uint8_t b = src[pos++];
        add += b;
        if (b != 0xFFu) {
            *pos_io = pos;
            *out_add = add;
            return 0;
        }
    }
    *pos_io = pos;
    *out_add = add;
    return -1;
}

int lzb16_decompress_block(const uint8_t *src, size_t src_len,
                           uint8_t *dst, size_t dst_len) {
    size_t ip = 0;
    size_t op = 0;

    while (ip < src_len && op < dst_len) {
        uint8_t tok = src[ip++];

        /* Check extended-literal vs standard literal+match token */
        if (tok >= 0x80u) {
            /* Short match: m = tok & 0x7F */
            size_t match_len;
            size_t dist;
            if ((tok & 0x78u) == 0x78u) {
                /* Escape/long literal run (0xF8..0xFF) or special short copy */
                size_t lit_len = (size_t)(tok & 0x07u);
                if (lit_len == 7u) {
                    size_t extra = 0;
                    if (ip < src_len) {
                        lit_len += src[ip++];
                        if (lit_len == 7u + 255u) {
                            read_extra_len(src, src_len, &ip, &extra);
                            lit_len += extra;
                        }
                    }
                }
                if (ip + lit_len > src_len) lit_len = src_len - ip;
                if (op + lit_len > dst_len) lit_len = dst_len - op;
                if (lit_len > 0) {
                    memcpy(dst + op, src + ip, lit_len);
                    ip += lit_len;
                    op += lit_len;
                }
                continue;
            }
            /* Short offset encoding: 3-bit low offset + 1 extra byte or 8-byte step */
            size_t low = (size_t)(tok & 0x07u);
            match_len = (size_t)((tok >> 3) & 0x0Fu) + 3u;
            if (ip >= src_len) {
                break;
            }
            dist = ((size_t)src[ip++] << 3) | (low ? low : 8u);
            if (dist == 0 || dist > op) {
                return -2;
            }
            if (op + match_len > dst_len) match_len = dst_len - op;
            for (size_t k = 0; k < match_len; ++k) {
                dst[op] = dst[op - dist];
                op++;
            }
            continue;
        }

        /* tok < 0x80: high 4 bits? Standard LZB16 split */
        size_t lit_len = (size_t)(tok >> 4);
        size_t match_len = (size_t)(tok & 0x0Fu);
        if (lit_len == 0x0Fu) {
            size_t extra = 0;
            read_extra_len(src, src_len, &ip, &extra);
            lit_len += extra;
        }
        if (lit_len > 0) {
            if (ip + lit_len > src_len) lit_len = src_len - ip;
            if (op + lit_len > dst_len) lit_len = dst_len - op;
            memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (op >= dst_len || ip >= src_len) {
            break;
        }

        if (ip + 2 > src_len) {
            break;
        }
        size_t dist = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
        ip += 2;
        if (dist == 0 || dist > op) {
            return -3;
        }
        if (match_len == 0x0Fu) {
            size_t extra = 0;
            read_extra_len(src, src_len, &ip, &extra);
            match_len += extra;
        }
        match_len += 4u;
        if (op + match_len > dst_len) match_len = dst_len - op;
        for (size_t k = 0; k < match_len; ++k) {
            dst[op] = dst[op - dist];
            op++;
        }
    }

    return (int)op;
}
