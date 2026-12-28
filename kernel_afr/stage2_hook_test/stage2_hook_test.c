/* stage2_hook_test.c - PS5 FW 5.50 (0x550) kstuff-compatible hook verification
 * Hooks Native SELF sv_table[5] (SYS_open), triggers syscall(5) for 5s, restores.
 * No game files are modified.
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/syscall.h>

#include <ps5/kernel.h>
#include "kprim.h"
#include "page.h"

/* Confirmed FW 5.50 offsets */
#define TEXT_BASE_DELTA         0xc40000ULL
#define NATIVE_SV_TABLE_OFF     0x1b2210ULL
#define SV_STRIDE               0x30ULL
#define SY_CALL_OFF             0x08ULL
#define SYS_OPEN_IDX            5ULL
#define EXPECTED_SY_CALL_OFF    0x2a1850ULL

#define HOOK_PAGE_SIZE          0x4000ULL
#define HOOK_CODE_OFF           0x00ULL
#define HOOK_STATE_OFF          0x100ULL
#define HOOK_ORIG_OFF           (HOOK_STATE_OFF + 0x00ULL) /* 0x100 */
#define HOOK_HITS_OFF           (HOOK_STATE_OFF + 0x08ULL) /* 0x108 */

/*
 * 14-byte position-independent hook (no external calls, no PLT/GOT):
 *   0x00: f0 48 ff 05 00 01 00 00   lock incq [rip+0x100] ; hit_count++ @ 0x108
 *   0x08: ff 25 f2 00 00 00         jmp qword [rip+0xf2]  ; jmp orig_fn @ 0x100
 */
static const uint8_t hook_code[14] = {
    0xf0, 0x48, 0xff, 0x05, 0x00, 0x01, 0x00, 0x00,
    0xff, 0x25, 0xf2, 0x00, 0x00, 0x00
};

static kprim_ctx g_kp;

static void sleep_1s(void)
{
    struct timespec ts = { .tv_sec = 1, .tv_nsec = 0 };
    nanosleep(&ts, NULL);
}

static void log_both(const char *msg)
{
    printf("%s", msg);
    fflush(stdout);
    int fd = open("/user/data/stage2_test.txt", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        ssize_t n = write(fd, msg, strlen(msg));
        (void)n;
        close(fd);
    }
}

int main(void)
{
    char buf[256];

    int lfd = open("/user/data/stage2_test.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lfd >= 0) close(lfd);

    log_both("[stage2] start (FW 0x550, NATIVE SYS_open #5)\n");

    /* 1) Init kprim for FW 5.50 */
    if (kprim_init(&g_kp, 0x550) != 0) {
        log_both("[stage2] FAIL: kprim_init\n");
        return 1;
    }

    uint64_t data_base = g_kp.kdata_base;
    if (!data_base) {
        log_both("[stage2] FAIL: kdata_base is 0\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    uint64_t text_base  = data_base - TEXT_BASE_DELTA;
    uint64_t dmap_base  = g_kp.dmap_base;
    uint64_t kernel_cr3 = g_kp.kernel_cr3;

    snprintf(buf, sizeof(buf),
             "[stage2] DATA=0x%llx TEXT=0x%llx DMAP=0x%llx CR3=0x%llx\n",
             (unsigned long long)data_base,
             (unsigned long long)text_base,
             (unsigned long long)dmap_base,
             (unsigned long long)kernel_cr3);
    log_both(buf);

    /* 2) Allocate 0x4000 kernel page and clear NX only (RW=1) */
    uint64_t hook_page = kprim_kmem_alloc(&g_kp, HOOK_PAGE_SIZE);
    if (!hook_page) {
        log_both("[stage2] FAIL: kprim_kmem_alloc\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    if (page_mark_exec(dmap_base, kernel_cr3, hook_page, HOOK_PAGE_SIZE) != 0) {
        log_both("[stage2] FAIL: page_mark_exec\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    /* 3) Copy hook code and zero state via kernel_copyin */
    uint8_t zero_region[0x110];
    memset(zero_region, 0, sizeof(zero_region));
    if (kernel_copyin(zero_region, hook_page, sizeof(zero_region)) < 0) {
        log_both("[stage2] FAIL: kernel_copyin(zero)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    if (kernel_copyin(hook_code, hook_page + HOOK_CODE_OFF,
                      sizeof(hook_code)) < 0) {
        log_both("[stage2] FAIL: kernel_copyin(hook_code)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    uint64_t hook_va = hook_page + HOOK_CODE_OFF;
    uint64_t hook_phys = page_vtophys(dmap_base, kernel_cr3, hook_va);
    if (!hook_phys) {
        log_both("[stage2] FAIL: page_vtophys(hook)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    snprintf(buf, sizeof(buf), "[stage2] hook_va=0x%llx hook_phys=0x%llx\n",
             (unsigned long long)hook_va, (unsigned long long)hook_phys);
    log_both(buf);

    /* 4) Resolve native sv_table[5].sy_call physical address */
    uint64_t sy_call_va = data_base + NATIVE_SV_TABLE_OFF
                        + (SYS_OPEN_IDX * SV_STRIDE) + SY_CALL_OFF;
    uint64_t sy_call_phys = page_vtophys(dmap_base, kernel_cr3, sy_call_va);
    if (!sy_call_phys) {
        log_both("[stage2] FAIL: page_vtophys(sy_call)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    uint64_t sy_call_dmap = dmap_base + sy_call_phys;
    uint64_t current = 0;
    if (kernel_copyout(sy_call_dmap, &current, sizeof(current)) < 0) {
        log_both("[stage2] FAIL: kernel_copyout(sy_call)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    uint64_t expected = text_base + EXPECTED_SY_CALL_OFF;
    snprintf(buf, sizeof(buf),
             "[stage2] sy_call va=0x%llx phys=0x%llx cur=0x%llx exp=0x%llx\n",
             (unsigned long long)sy_call_va,
             (unsigned long long)sy_call_phys,
             (unsigned long long)current,
             (unsigned long long)expected);
    log_both(buf);

    if (current != expected) {
        log_both("[stage2] ABORT: sy_call mismatch (kstuff/diff FW)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    /* 5) Save orig_fn and install hook via DMAP */
    if (kernel_copyin(&current, hook_page + HOOK_ORIG_OFF,
                      sizeof(current)) < 0) {
        log_both("[stage2] FAIL: kernel_copyin(orig_fn)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }
    __sync_synchronize();

    if (kernel_copyin(&hook_va, sy_call_dmap, sizeof(hook_va)) < 0) {
        log_both("[stage2] FAIL: kernel_copyin(hook_va)\n");
        kprim_cleanup(&g_kp);
        return 1;
    }
    __sync_synchronize();

    uint64_t verify = 0;
    kernel_copyout(sy_call_dmap, &verify, sizeof(verify));
    if (verify != hook_va) {
        log_both("[stage2] FAIL: hook write verify\n");
        kernel_copyin(&current, sy_call_dmap, sizeof(current));
        kprim_cleanup(&g_kp);
        return 1;
    }
    log_both("[stage2] hook installed, counting 5s...\n");

    /* 6) Trigger syscall(5) every second and log hit_count */
    for (int i = 1; i <= 5; i++) {
        sleep_1s();
        int tfd = (int)syscall(SYS_open, "/user/data/stage2_test.txt", O_RDONLY);
        if (tfd >= 0) close(tfd);
        uint64_t hits = 0;
        kernel_copyout(hook_page + HOOK_HITS_OFF, &hits, sizeof(hits));
        snprintf(buf, sizeof(buf), "[stage2] t=%ds hit_count=%llu\n",
                 i, (unsigned long long)hits);
        log_both(buf);
    }

    /* 7) Restore orig_fn and verify before cleanup */
    kernel_copyin(&current, sy_call_dmap, sizeof(current));
    __sync_synchronize();

    uint64_t after = 0;
    kernel_copyout(sy_call_dmap, &after, sizeof(after));
    snprintf(buf, sizeof(buf), "[stage2] restored=0x%llx\n",
             (unsigned long long)after);
    log_both(buf);

    if (after != expected) {
        log_both("[stage2] FAIL: restore verify\n");
        kprim_cleanup(&g_kp);
        return 1;
    }

    log_both("[stage2] DONE OK\n");
    kprim_cleanup(&g_kp);
    return 0;
}
