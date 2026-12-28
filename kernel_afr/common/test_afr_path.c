#include "afr_path.h"

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_tid(void) {
    assert(afr_is_game_tid("CUSA18824") == 1);
    assert(afr_is_game_tid("CUSA00000") == 1);
    assert(afr_is_game_tid("PPSA19015") == 1);
    assert(afr_is_game_tid("PPSA99999") == 1);

    assert(afr_is_game_tid("NPXS40093") == 0);
    assert(afr_is_game_tid("CUSA1882") == 0);
    assert(afr_is_game_tid("CUSA188240") == 0);
    assert(afr_is_game_tid("CUSA1882A") == 0);
    assert(afr_is_game_tid("cusa18824") == 0);
    assert(afr_is_game_tid("ppsa19015") == 0);
    assert(afr_is_game_tid("") == 0);
    assert(afr_is_game_tid(NULL) == 0);
    printf("[PASS] test_tid\n");
}

static void test_normalize(void) {
    char out[64];

    assert(afr_normalize_app0_path("/app0/Media/a.bin", out, sizeof(out)) == 1);
    assert(strcmp(out, "Media/a.bin") == 0);

    assert(afr_normalize_app0_path("app0/Media/a.bin", out, sizeof(out)) == 1);
    assert(strcmp(out, "Media/a.bin") == 0);

    assert(afr_normalize_app0_path("./app0/Media/a.bin", out, sizeof(out)) == 1);
    assert(strcmp(out, "Media/a.bin") == 0);

    assert(afr_normalize_app0_path("././app0\\Media\\\\sub///a.bin", out, sizeof(out)) == 1);
    assert(strcmp(out, "Media/sub/a.bin") == 0);

    assert(afr_normalize_app0_path("/app0///Media/./file..v2.bin", out, sizeof(out)) == 1);
    assert(strcmp(out, "Media/file..v2.bin") == 0);

    assert(afr_normalize_app0_path("/app0/Media/dir/", out, sizeof(out)) == 1);
    assert(strcmp(out, "Media/dir") == 0);

    /* Path traversal & invalid inputs */
    assert(afr_normalize_app0_path("/app0/../etc/passwd", out, sizeof(out)) == 0);
    assert(out[0] == '\0');

    assert(afr_normalize_app0_path("/app0/..", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/app0/Media/../secret.bin", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/app0/Media\\..\\secret.bin", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("app0/Media/..", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/app0/", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/app0/.", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/app0_other/a.bin", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/data/Media/a.bin", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("Media/a.bin", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("", out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path(NULL, out, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/app0/a.bin", NULL, sizeof(out)) == 0);
    assert(afr_normalize_app0_path("/app0/a.bin", out, 0) == 0);
    assert(afr_normalize_app0_path("/app0/a.bin", out, 1) == 0);

    /* Exact out_cap boundary checks */
    char exact[12]; /* strlen("Media/a.bin") == 11 -> needs 12 bytes */
    assert(afr_normalize_app0_path("/app0/Media/a.bin", exact, 12) == 1);
    assert(strcmp(exact, "Media/a.bin") == 0);

    char too_small[11];
    assert(afr_normalize_app0_path("/app0/Media/a.bin", too_small, 11) == 0);
    assert(too_small[0] == '\0');

    printf("[PASS] test_normalize\n");
}

static void test_slots_single_thread(void) {
    assert(AFR_SLOTS_PAGE_SIZE == 16384);

    volatile uint32_t bitmap = 0;
    int seen[AFR_SLOT_COUNT];
    memset(seen, 0, sizeof(seen));

    for (int i = 0; i < AFR_SLOT_COUNT; i++) {
        int s = afr_slot_acquire(&bitmap);
        assert(s >= 0 && s < AFR_SLOT_COUNT);
        assert(seen[s] == 0);
        seen[s] = 1;
    }
    assert(bitmap == 0xFFFFFFFFU);
    assert(afr_slot_acquire(&bitmap) == -1);
    assert(afr_slot_acquire(NULL) == -1);

    afr_slot_release(&bitmap, 7);
    afr_slot_release(&bitmap, 31);
    afr_slot_release(&bitmap, -1);
    afr_slot_release(&bitmap, 32);
    afr_slot_release(NULL, 0);

    int r1 = afr_slot_acquire(&bitmap);
    int r2 = afr_slot_acquire(&bitmap);
    assert((r1 == 7 && r2 == 31) || (r1 == 31 && r2 == 7));
    assert(afr_slot_acquire(&bitmap) == -1);

    for (int i = 0; i < AFR_SLOT_COUNT; i++) {
        afr_slot_release(&bitmap, i);
    }
    assert(bitmap == 0U);
    printf("[PASS] test_slots_single_thread\n");
}

typedef struct {
    volatile uint32_t *bitmap;
    volatile uint32_t *slot_busy;
    uint8_t *page_buf;
    int tid_num;
    int iters;
} WorkerCtx;

static void *slot_worker(void *arg) {
    WorkerCtx *ctx = (WorkerCtx *)arg;
    for (int i = 0; i < ctx->iters; i++) {
        int s = afr_slot_acquire(ctx->bitmap);
        assert(s >= 0 && s < AFR_SLOT_COUNT);
        uint32_t prev = __atomic_exchange_n(&ctx->slot_busy[s], 1U, __ATOMIC_ACQ_REL);
        assert(prev == 0U); /* guarantees exclusive ownership */

        uint8_t *slot_mem = ctx->page_buf + (size_t)s * AFR_SLOT_SIZE;
        uint8_t tag = (uint8_t)((ctx->tid_num * 31 + i) & 0xFF);
        slot_mem[0] = tag;
        slot_mem[AFR_SLOT_SIZE - 1] = tag;
        assert(slot_mem[0] == tag && slot_mem[AFR_SLOT_SIZE - 1] == tag);

        __atomic_store_n(&ctx->slot_busy[s], 0U, __ATOMIC_RELEASE);
        afr_slot_release(ctx->bitmap, s);
    }
    return NULL;
}

static void test_slots_multithread(void) {
    volatile uint32_t bitmap = 0;
    volatile uint32_t slot_busy[AFR_SLOT_COUNT];
    memset((void *)slot_busy, 0, sizeof(slot_busy));
    uint8_t page_buf[AFR_SLOTS_PAGE_SIZE];
    memset(page_buf, 0, sizeof(page_buf));

    enum { N_THREADS = 8, ITERS = 25000 };
    pthread_t threads[N_THREADS];
    WorkerCtx ctxs[N_THREADS];

    for (int t = 0; t < N_THREADS; t++) {
        ctxs[t].bitmap = &bitmap;
        ctxs[t].slot_busy = slot_busy;
        ctxs[t].page_buf = page_buf;
        ctxs[t].tid_num = t + 1;
        ctxs[t].iters = ITERS;
        assert(pthread_create(&threads[t], NULL, slot_worker, &ctxs[t]) == 0);
    }
    for (int t = 0; t < N_THREADS; t++) {
        assert(pthread_join(threads[t], NULL) == 0);
    }
    assert(bitmap == 0U);
    for (int s = 0; s < AFR_SLOT_COUNT; s++) {
        assert(slot_busy[s] == 0U);
    }
    printf("[PASS] test_slots_multithread (%d threads x %d iters)\n", N_THREADS, ITERS);
}

int main(void) {
    test_tid();
    test_normalize();
    test_slots_single_thread();
    test_slots_multithread();
    printf("ALL afr_path UNIT TESTS PASSED\n");
    return 0;
}
