/* Generic Oodle LZB16 (0x8c 0x02) clean-room block decompressor.
 * Zero hardcoded game identifiers. Matches exact Oodle LZB16 token layout:
 *   - tok = (match_nibble << 4) | lit_nibble
 *   - lit == 0x0F -> extend literal run with 0xFF chain
 *   - mlen < 0x0F -> 16-bit LE distance, match length = mlen + 4
 *   - mlen == 0x0F -> read byte m:
 *       * m >= 0x80: short offset (m & 7, or 8 if 0), len = ((m >> 3) & 0x0F) + 4
 *                    (if (m & 0x78) == 0x78, extend len with 0xFF chain)
 *       * m == 0x7F: 16-bit LE distance, extended 0xFF chain after offset (+ 19 + 0x7F)
 *       * m <  0x7F: 16-bit LE distance, match length = 19 + m
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

static void read_ext_chain(const uint8_t *src, size_t src_len, size_t *pos_io, size_t *val_io) {
    size_t pos = *pos_io;
    size_t val = *val_io;
    while (pos < src_len) {
        uint8_t b = src[pos++];
        val += b;
        if (b != 0xFFu) {
            break;
        }
    }
    *pos_io = pos;
    *val_io = val;
}

int lzb16_decompress_block(const uint8_t *src, size_t src_len,
                           uint8_t *dst, size_t dst_len) {
    size_t ip = 0;
    size_t op = 0;

    while (ip < src_len && op < dst_len) {
        uint8_t tok = src[ip++];
        size_t lit = (size_t)(tok & 0x0Fu);
        size_t mlen = (size_t)(tok >> 4);

        if (lit == 0x0Fu) {
            read_ext_chain(src, src_len, &ip, &lit);
        }
        if (lit > 0) {
            size_t take = lit;
            if (ip + take > src_len) take = src_len - ip;
            if (op + take > dst_len) take = dst_len - op;
            if (take > 0) {
                memcpy(dst + op, src + ip, take);
                ip += take;
                op += take;
            }
        }
        if (op >= dst_len || ip >= src_len) {
            break;
        }

        size_t dist = 0;
        if (mlen == 0x0Fu) {
            uint8_t m = src[ip++];
            if (m >= 0x80u) {
                size_t low = (size_t)(m & 0x07u);
                dist = low ? low : 8u;
                mlen = (size_t)((m >> 3) & 0x0Fu) + 4u;
                if ((m & 0x78u) == 0x78u) {
                    read_ext_chain(src, src_len, &ip, &mlen);
                }
            } else if (m == 0x7Fu) {
                if (ip + 2 > src_len) break;
                dist = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
                ip += 2;
                mlen = 19u + 0x7Fu;
                read_ext_chain(src, src_len, &ip, &mlen);
            } else {
                if (ip + 2 > src_len) break;
                dist = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
                ip += 2;
                mlen = 19u + (size_t)m;
            }
        } else {
            if (ip + 2 > src_len) break;
            dist = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
            ip += 2;
            mlen += 4u;
        }

        if (dist == 0 || dist > op) {
            return -2;
        }
        if (op + mlen > dst_len) {
            mlen = dst_len - op;
        }
        for (size_t k = 0; k < mlen; ++k) {
            dst[op] = dst[op - dist];
            op++;
        }
    }

    return (int)op;
}
