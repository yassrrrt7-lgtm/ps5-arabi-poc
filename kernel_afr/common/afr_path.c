#include "afr_path.h"

static int afr_is_sep(char c) {
    return (c == '/' || c == '\\');
}

static int afr_is_digit(char c) {
    return (c >= '0' && c <= '9');
}

int afr_is_game_tid(const char *tid) {
    if (!tid) return 0;

    int is_cusa = (tid[0] == 'C' && tid[1] == 'U' && tid[2] == 'S' && tid[3] == 'A');
    int is_ppsa = (tid[0] == 'P' && tid[1] == 'P' && tid[2] == 'S' && tid[3] == 'A');
    if (!is_cusa && !is_ppsa) return 0;

    for (int i = 4; i < 9; i++) {
        if (!afr_is_digit(tid[i])) return 0;
    }

    return (tid[9] == '\0') ? 1 : 0;
}

int afr_normalize_app0_path(const char *in_path, char *out_rel, size_t out_cap) {
    if (out_rel && out_cap > 0) {
        out_rel[0] = '\0';
    }
    if (!in_path || !out_rel || out_cap < 2) {
        return 0;
    }

    const char *p = in_path;

    /* Skip leading "./" (or ".\\") segments */
    while (p[0] == '.' && afr_is_sep(p[1])) {
        p += 2;
        while (afr_is_sep(*p)) p++;
    }

    /* Allow optional leading separator(s) for "/app0/" */
    while (afr_is_sep(*p)) {
        p++;
    }

    /* Require exact "app0/" (or "app0\\") prefix */
    if (!(p[0] == 'a' && p[1] == 'p' && p[2] == 'p' && p[3] == '0' && afr_is_sep(p[4]))) {
        return 0;
    }
    p += 5;

    size_t out_len = 0;

    while (*p != '\0') {
        /* Skip duplicate separators */
        while (afr_is_sep(*p)) {
            p++;
        }
        if (*p == '\0') {
            break;
        }

        /* Measure current path component */
        const char *seg_start = p;
        while (*p != '\0' && !afr_is_sep(*p)) {
            p++;
        }
        size_t seg_len = (size_t)(p - seg_start);

        /* Reject any ".." path component */
        if (seg_len == 2 && seg_start[0] == '.' && seg_start[1] == '.') {
            out_rel[0] = '\0';
            return 0;
        }

        /* Skip standalone "." path component */
        if (seg_len == 1 && seg_start[0] == '.') {
            continue;
        }

        /* Insert separator between components */
        if (out_len > 0) {
            if (out_len + 1 >= out_cap) {
                out_rel[0] = '\0';
                return 0;
            }
            out_rel[out_len++] = '/';
        }

        /* Bounds check before copying component */
        if (out_len + seg_len >= out_cap) {
            out_rel[0] = '\0';
            return 0;
        }
        for (size_t i = 0; i < seg_len; i++) {
            out_rel[out_len++] = seg_start[i];
        }
    }

    if (out_len == 0) {
        out_rel[0] = '\0';
        return 0;
    }

    out_rel[out_len] = '\0';
    return 1;
}

int afr_slot_acquire(volatile uint32_t *bitmap) {
    if (!bitmap) return -1;

    uint32_t cur = __atomic_load_n(bitmap, __ATOMIC_RELAXED);
    for (;;) {
        if (cur == 0xFFFFFFFFU) {
            return -1;
        }
        uint32_t free_mask = ~cur;
        int slot = __builtin_ctz(free_mask);
        uint32_t desired = cur | (1U << (unsigned)slot);
        if (__atomic_compare_exchange_n(bitmap, &cur, desired, 1,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return slot;
        }
    }
}

void afr_slot_release(volatile uint32_t *bitmap, int slot) {
    if (!bitmap || slot < 0 || slot >= AFR_SLOT_COUNT) {
        return;
    }
    uint32_t mask = ~(1U << (unsigned)slot);
    __atomic_fetch_and(bitmap, mask, __ATOMIC_RELEASE);
}
