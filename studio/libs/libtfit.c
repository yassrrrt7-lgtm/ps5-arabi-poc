/* Generic TFIT v1 (17-round white-box T-box) CBC decryption library.
 * Zero hardcoded keys or game-specific constants. All key material passed by caller.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

static inline void read_u32_le(const uint8_t *p, uint32_t *out) {
    *out = ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void round_a(uint8_t d[16], const uint32_t rk[4], const uint32_t tbl[16][256]) {
    uint32_t w0 = tbl[0][d[0]]  ^ tbl[1][d[1]]  ^ tbl[2][d[2]]  ^ tbl[3][d[3]]  ^ rk[0];
    uint32_t w1 = tbl[4][d[4]]  ^ tbl[5][d[5]]  ^ tbl[6][d[6]]  ^ tbl[7][d[7]]  ^ rk[1];
    uint32_t w2 = tbl[8][d[8]]  ^ tbl[9][d[9]]  ^ tbl[10][d[10]]^ tbl[11][d[11]]^ rk[2];
    uint32_t w3 = tbl[12][d[12]]^ tbl[13][d[13]]^ tbl[14][d[14]]^ tbl[15][d[15]]^ rk[3];
    write_u32_le(d + 0, w0);
    write_u32_le(d + 4, w1);
    write_u32_le(d + 8, w2);
    write_u32_le(d + 12, w3);
}

static inline void round_b(uint8_t d[16], const uint32_t rk[4], const uint32_t tbl[16][256]) {
    uint32_t w0 = tbl[0][d[0]]  ^ tbl[1][d[7]]  ^ tbl[2][d[10]] ^ tbl[3][d[13]] ^ rk[0];
    uint32_t w1 = tbl[4][d[1]]  ^ tbl[5][d[4]]  ^ tbl[6][d[11]] ^ tbl[7][d[14]] ^ rk[1];
    uint32_t w2 = tbl[8][d[2]]  ^ tbl[9][d[5]]  ^ tbl[10][d[8]] ^ tbl[11][d[15]]^ rk[2];
    uint32_t w3 = tbl[12][d[3]] ^ tbl[13][d[6]] ^ tbl[14][d[9]] ^ tbl[15][d[12]]^ rk[3];
    write_u32_le(d + 0, w0);
    write_u32_le(d + 4, w1);
    write_u32_le(d + 8, w2);
    write_u32_le(d + 12, w3);
}

void tfit_decrypt_block(const uint8_t in[16], uint8_t out[16],
                        const uint32_t round_keys[17][4],
                        const uint32_t tables[17][16][256]) {
    uint8_t d[16];
    memcpy(d, in, 16);
    round_a(d, round_keys[0], tables[0]);
    round_a(d, round_keys[1], tables[1]);
    for (int r = 2; r < 16; ++r) {
        round_b(d, round_keys[r], tables[r]);
    }
    round_a(d, round_keys[16], tables[16]);
    memcpy(out, d, 16);
}

void tfit_cbc_decrypt(const uint8_t *src, uint8_t *dst, size_t len,
                      const uint32_t round_keys[17][4],
                      const uint32_t tables[17][16][256],
                      const uint8_t iv[16]) {
    size_t n_blocks = len / 16;
    uint8_t prev[16];
    memcpy(prev, iv, 16);

    for (size_t i = 0; i < n_blocks; ++i) {
        const uint8_t *blk = src + i * 16;
        uint8_t tmp[16];
        uint8_t cur_ct[16];
        memcpy(cur_ct, blk, 16);
        tfit_decrypt_block(cur_ct, tmp, round_keys, tables);
        uint8_t *out = dst + i * 16;
        for (int j = 0; j < 16; ++j) {
            out[j] = (uint8_t)(tmp[j] ^ prev[j]);
        }
        memcpy(prev, cur_ct, 16);
    }

    size_t rem = len - n_blocks * 16;
    if (rem > 0 && src != dst) {
        memcpy(dst + n_blocks * 16, src + n_blocks * 16, rem);
    }
}
