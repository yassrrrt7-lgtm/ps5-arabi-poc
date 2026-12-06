/*
 * ARABI-SYNAPSE v3.5 — Freestanding PIC Live Arabic Shaper (ps5_hub/arabi_shaper.c)
 * Zero libc / zero malloc dependency. Safe to copy directly into Clean-Arena RX.
 */
#include <stdint.h>
#include <stddef.h>

#define ARABI_MAX_CP 1024

typedef struct { uint16_t iso, fin, ini, med; } ArabiForm;

/* Presentation Forms-B for U+0621..U+064A (42 entries) */
static const ArabiForm ARABI_FORMS[42] = {
    {0xFE80,0xFE80,0,0},           /* 0621 HAMZA */
    {0xFE81,0xFE82,0,0},           /* 0622 ALEF MADDA */
    {0xFE83,0xFE84,0,0},           /* 0623 ALEF HAMZA ABOVE */
    {0xFE85,0xFE86,0,0},           /* 0624 WAW HAMZA */
    {0xFE87,0xFE88,0,0},           /* 0625 ALEF HAMZA BELOW */
    {0xFE89,0xFE8A,0xFE8B,0xFE8C}, /* 0626 YEH HAMZA */
    {0xFE8D,0xFE8E,0,0},           /* 0627 ALEF */
    {0xFE8F,0xFE90,0xFE91,0xFE92}, /* 0628 BEH */
    {0xFE93,0xFE94,0,0},           /* 0629 TEH MARBUTA */
    {0xFE95,0xFE96,0xFE97,0xFE98}, /* 062A TEH */
    {0xFE99,0xFE9A,0xFE9B,0xFE9C}, /* 062B THEH */
    {0xFE9D,0xFE9E,0xFE9F,0xFEA0}, /* 062C JEEM */
    {0xFEA1,0xFEA2,0xFEA3,0xFEA4}, /* 062D HAH */
    {0xFEA5,0xFEA6,0xFEA7,0xFEA8}, /* 062E KHAH */
    {0xFEA9,0xFEAA,0,0},           /* 062F DAL */
    {0xFEAB,0xFEAC,0,0},           /* 0630 THAL */
    {0xFEAD,0xFEAE,0,0},           /* 0631 REH */
    {0xFEAF,0xFEB0,0,0},           /* 0632 ZAIN */
    {0xFEB1,0xFEB2,0xFEB3,0xFEB4}, /* 0633 SEEN */
    {0xFEB5,0xFEB6,0xFEB7,0xFEB8}, /* 0634 SHEEN */
    {0xFEB9,0xFEBA,0xFEBB,0xFEBC}, /* 0635 SAD */
    {0xFEBD,0xFEBE,0xFEBF,0xFEC0}, /* 0636 DAD */
    {0xFEC1,0xFEC2,0xFEC3,0xFEC4}, /* 0637 TAH */
    {0xFEC5,0xFEC6,0xFEC7,0xFEC8}, /* 0638 ZAH */
    {0xFEC9,0xFECA,0xFECB,0xFECC}, /* 0639 AIN */
    {0xFECD,0xFECE,0xFECF,0xFED0}, /* 063A GHAIN */
    {0,0,0,0},{0,0,0,0},{0,0,0,0},{0,0,0,0},{0,0,0,0}, /* 063B..063F */
    {0x0640,0x0640,0x0640,0x0640}, /* 0640 TATWEEL */
    {0xFED1,0xFED2,0xFED3,0xFED4}, /* 0641 FEH */
    {0xFED5,0xFED6,0xFED7,0xFED8}, /* 0642 QAF */
    {0xFED9,0xFEDA,0xFEDB,0xFEDC}, /* 0643 KAF */
    {0xFEDD,0xFEDE,0xFEDF,0xFEE0}, /* 0644 LAM */
    {0xFEE1,0xFEE2,0xFEE3,0xFEE4}, /* 0645 MEEM */
    {0xFEE5,0xFEE6,0xFEE7,0xFEE8}, /* 0646 NOON */
    {0xFEE9,0xFEEA,0xFEEB,0xFEEC}, /* 0647 HEH */
    {0xFEED,0xFEEE,0,0},           /* 0648 WAW */
    {0xFEEF,0xFEF0,0,0},           /* 0649 ALEF MAKSURA */
    {0xFEF1,0xFEF2,0xFEF3,0xFEF4}  /* 064A YEH */
};

static int is_bidi_ctrl(uint32_t c) {
    return (c == 0x200E || c == 0x200F || c == 0xFEFF ||
            (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069));
}

static int is_tashkeel(uint32_t c) {
    return ((c >= 0x064B && c <= 0x065F) || c == 0x0670 || (c >= 0x06D6 && c <= 0x06ED));
}

static int is_ar_base(uint32_t c) {
    return (c >= 0x0621 && c <= 0x064A && ARABI_FORMS[c - 0x0621].iso != 0);
}

static int is_ar_char(uint32_t c) {
    return (c >= 0x0600 && c <= 0x06FF) || (c >= 0xFE70 && c <= 0xFEFF);
}

static int can_conn_next(uint32_t c) {
    return is_ar_base(c) && ARABI_FORMS[c - 0x0621].ini != 0;
}

static int can_conn_prev(uint32_t c) {
    return is_ar_base(c) && ARABI_FORMS[c - 0x0621].fin != 0;
}

static uint16_t lam_alef_lig(uint32_t alef, int prev_conn) {
    switch (alef) {
        case 0x0622: return prev_conn ? 0xFEF6 : 0xFEF5;
        case 0x0623: return prev_conn ? 0xFEF8 : 0xFEF7;
        case 0x0625: return prev_conn ? 0xFEFA : 0xFEF9;
        case 0x0627: return prev_conn ? 0xFEFC : 0xFEFB;
        default: return 0;
    }
}

static size_t utf8_dec(const uint8_t *s, size_t len, size_t *pos, uint32_t *cp) {
    size_t i = *pos;
    if (i >= len) return 0;
    uint8_t b0 = s[i];
    if (b0 < 0x80) { *cp = b0; *pos = i + 1; return 1; }
    if ((b0 & 0xE0) == 0xC0 && i + 1 < len) {
        *cp = ((uint32_t)(b0 & 0x1F) << 6) | (s[i + 1] & 0x3F);
        *pos = i + 2; return 2;
    }
    if ((b0 & 0xF0) == 0xE0 && i + 2 < len) {
        *cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
        *pos = i + 3; return 3;
    }
    if ((b0 & 0xF8) == 0xF0 && i + 3 < len) {
        *cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3F) << 12) |
              ((uint32_t)(s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
        *pos = i + 4; return 4;
    }
    *cp = b0; *pos = i + 1; return 1;
}

static size_t utf8_enc(uint32_t cp, uint8_t *out, size_t cap) {
    if (cp < 0x80) { if (cap < 1) return 0; out[0] = (uint8_t)cp; return 1; }
    if (cp < 0x800) {
        if (cap < 2) return 0;
        out[0] = (uint8_t)(0xC0 | (cp >> 6));
        out[1] = (uint8_t)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        if (cap < 3) return 0;
        out[0] = (uint8_t)(0xE0 | (cp >> 12));
        out[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cap < 4) return 0;
    out[0] = (uint8_t)(0xF0 | (cp >> 18));
    out[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}

static size_t tag_span(const uint32_t *cp, size_t n, size_t i) {
    uint32_t c = cp[i];
    if (c == '<') {
        for (size_t j = i + 1; j < n && j < i + 64; j++) {
            if (cp[j] == '>') return j - i + 1;
            if (cp[j] == '\n') break;
        }
    } else if (c == '{') {
        for (size_t j = i + 1; j < n && j < i + 48; j++) {
            if (cp[j] == '}') return j - i + 1;
            if (cp[j] == '\n') break;
        }
    } else if (c == '%' && i + 1 < n) {
        size_t j = i + 1;
        while (j < n && (cp[j] == '-' || cp[j] == '+' || cp[j] == '.' ||
               (cp[j] >= '0' && cp[j] <= '9') || cp[j] == 'l')) j++;
        if (j < n && ((cp[j] >= 'a' && cp[j] <= 'z') || (cp[j] >= 'A' && cp[j] <= 'Z') || cp[j] == '%'))
            return j - i + 1;
    }
    return 0;
}

static void rev_cp(uint32_t *a, uint8_t *t, size_t l, size_t r) {
    while (l < r) {
        r--;
        uint32_t tc = a[l]; a[l] = a[r]; a[r] = tc;
        uint8_t tt = t[l]; t[l] = t[r]; t[r] = tt;
        l++;
    }
}

static int is_ltr_cp(uint32_t c, uint8_t is_tag) {
    if (is_tag) return 1;
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_' || c == '.' || c == ':' || c == '/' || c == '-' || c == '+';
}

static void shape_and_bidi_line(const uint32_t *in, const uint8_t *in_tag, size_t n,
                                uint32_t *out, size_t *out_n) {
    uint32_t sh[ARABI_MAX_CP];
    uint8_t sh_tag[ARABI_MAX_CP];
    size_t m = 0;
    int has_ar = 0;

    for (size_t i = 0; i < n && m < ARABI_MAX_CP; i++) {
        if (in_tag[i]) { sh[m] = in[i]; sh_tag[m] = 1; m++; continue; }
        uint32_t c = in[i];
        if (is_ar_char(c)) has_ar = 1;
        if (!is_ar_base(c)) { sh[m] = c; sh_tag[m] = 0; m++; continue; }

        int prev_idx = -1;
        for (int k = (int)i - 1; k >= 0; k--) {
            if (in_tag[k]) break;
            if (is_tashkeel(in[k])) continue;
            if (is_ar_base(in[k])) prev_idx = k;
            break;
        }
        int prev_conn = (prev_idx >= 0 && can_conn_next(in[prev_idx]));
        /* Avoid double-connecting after Lam-Alef */
        if (prev_idx >= 1 && !in_tag[prev_idx - 1] && in[prev_idx - 1] == 0x0644 &&
            lam_alef_lig(in[prev_idx], 0) != 0) {
            prev_conn = 0;
        }

        int next_idx = -1;
        for (size_t k = i + 1; k < n; k++) {
            if (in_tag[k]) break;
            if (is_tashkeel(in[k])) continue;
            if (is_ar_base(in[k])) next_idx = (int)k;
            break;
        }

        if (c == 0x0644 && next_idx >= 0) {
            uint16_t lig = lam_alef_lig(in[next_idx], prev_conn);
            if (lig != 0) {
                sh[m] = lig; sh_tag[m] = 0; m++;
                i = (size_t)next_idx;
                continue;
            }
        }

        int next_conn = (next_idx >= 0 && can_conn_prev(in[next_idx]));
        const ArabiForm *f = &ARABI_FORMS[c - 0x0621];
        uint16_t glyph = f->iso;
        if (prev_conn && next_conn && f->med) glyph = f->med;
        else if (prev_conn && f->fin) glyph = f->fin;
        else if (next_conn && f->ini) glyph = f->ini;
        sh[m] = glyph; sh_tag[m] = 0; m++;
    }

    if (has_ar && m > 1) {
        rev_cp(sh, sh_tag, 0, m);
        size_t i = 0;
        while (i < m) {
            if (is_ltr_cp(sh[i], sh_tag[i])) {
                size_t j = i + 1;
                while (j < m && (is_ltr_cp(sh[j], sh_tag[j]) ||
                       (sh[j] == ' ' && j + 1 < m && is_ltr_cp(sh[j + 1], sh_tag[j + 1])))) {
                    j++;
                }
                while (j > i && sh[j - 1] == ' ') j--;
                if (j > i + 1) rev_cp(sh, sh_tag, i, j);
                i = j;
            } else {
                i++;
            }
        }
    }
    for (size_t i = 0; i < m; i++) out[i] = sh[i];
    *out_n = m;
}

/*
 * Public freestanding entry point:
 * Shapes UTF-8 `src` into `dst` (up to `dst_cap - 1` bytes, NUL-terminated).
 * If `wrap_width > 0`, wraps lines on spaces before BiDi reversal.
 * Returns output byte length (excluding NUL).
 */
size_t arabi_shape_utf8(const char *src, size_t src_len, char *dst, size_t dst_cap, size_t wrap_width) {
    if (!src || !dst || dst_cap == 0) return 0;
    uint32_t cp[ARABI_MAX_CP];
    uint8_t is_tag[ARABI_MAX_CP];
    size_t n = 0, pos = 0;

    while (pos < src_len && n < ARABI_MAX_CP) {
        uint32_t c = 0;
        if (utf8_dec((const uint8_t *)src, src_len, &pos, &c) == 0) break;
        if (is_bidi_ctrl(c)) continue;
        cp[n] = c; is_tag[n] = 0; n++;
    }
    for (size_t i = 0; i < n; ) {
        size_t ts = tag_span(cp, n, i);
        if (ts > 0) {
            for (size_t k = 0; k < ts; k++) is_tag[i + k] = 1;
            i += ts;
        } else {
            i++;
        }
    }

    size_t out_pos = 0, line_start = 0;
    while (line_start <= n) {
        size_t nl = line_start;
        while (nl < n && cp[nl] != '\n') nl++;

        size_t cur = line_start;
        do {
            size_t seg_end = nl;
            if (wrap_width > 0) {
                size_t vis = 0, last_sp = 0, i = cur;
                while (i < nl) {
                    if (is_tag[i]) {
                        while (i < nl && is_tag[i]) i++;
                        vis += 2;
                    } else {
                        if (cp[i] == ' ') last_sp = i;
                        if (!is_tashkeel(cp[i])) vis++;
                        i++;
                    }
                    if (vis > wrap_width) {
                        seg_end = (last_sp > cur) ? last_sp : (i > cur ? i : cur + 1);
                        while (seg_end < nl && is_tag[seg_end]) seg_end++;
                        break;
                    }
                }
            }
            uint32_t line_out[ARABI_MAX_CP];
            size_t line_n = 0;
            shape_and_bidi_line(cp + cur, is_tag + cur, seg_end - cur, line_out, &line_n);
            for (size_t k = 0; k < line_n && out_pos + 4 < dst_cap; k++) {
                out_pos += utf8_enc(line_out[k], (uint8_t *)dst + out_pos, dst_cap - 1 - out_pos);
            }
            cur = seg_end;
            if (cur < nl && cp[cur] == ' ') cur++;
            if (cur < nl && out_pos + 1 < dst_cap) dst[out_pos++] = '\n';
        } while (cur < nl);

        if (nl < n && cp[nl] == '\n') {
            if (out_pos + 1 < dst_cap) dst[out_pos++] = '\n';
            line_start = nl + 1;
        } else {
            break;
        }
    }
    dst[out_pos] = '\0';
    return out_pos;
}
