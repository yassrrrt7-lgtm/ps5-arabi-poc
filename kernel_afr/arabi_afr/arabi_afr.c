/* arabi_afr.c - PS5 FW 5.50 AFR Kernel Loader
 *
 * Fixes applied (v2):
 *   #1  Page size reduced to 0x4000 (16KB, matches stage2_hook_test.c)
 *   #2  Verbose log (printf + fflush + /user/data/arabi_afr.log) before
 *       and after every step after hook_page allocation
 *   #3  Raw syscall(SYS_open, ..., MAGIC) probe with fd1 kept open while
 *       fd2 opens; probe_stage=1 rewritten before each call
 *   #4  Bounded wait for probe_stage==2 (20 * 50ms = 1s max), no infinite
 *       loop, safe rollback on timeout
 *   #5  Safety check against OFFSETS_550.md expected sy_call values
 *       before ANY write; bail if the hook is already installed or FW
 *       mismatch
 *   #6  Clean exit: print INSTALLED OK, kprim_cleanup only (no page free),
 *       return 0 immediately (no while(1))
 *
 * Fixes applied (v3):
 *   #7  STEP 4 chunked copy: kprim's kernel_copyin hangs when dst (or src)
 *       crosses a 4KB page boundary. Blob (8240 bytes) is copied in
 *       page-safe chunks so each kernel_copyin call stays within one page
 *       on both sides. (Confirmed: 4096-byte calls succeeded in STEP 3,
 *       8240-byte call hung in STEP 4.)
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/syscall.h>

#include <ps5/kernel.h>
#include "kprim.h"
#include "page.h"
#include "afr_hook_shared.h"
#include "afr_hook_blob.h"

#define AFR_HOOK_SIZE afr_hook_blob_size

/* ====== FW 5.50 offsets (from OFFSETS_550.md) ====== */
#define TEXT_BASE_DELTA         0xc40000ULL
#define ROOTVNODE_OFF           0x6853510ULL
#define NATIVE_SV_TABLE_OFF     0x1b2210ULL
#define PS4_SV_TABLE_OFF        0x1a9c60ULL
#define SV_STRIDE               0x30ULL
#define SY_CALL_OFF             0x08ULL

#define OFF_PROC_P_FD           0x48ULL
#define OFF_PROC_P_PID          0xbcULL

/* ====== Expected sy_call offsets (relative to TEXT_BASE) ====== */
#define EXP_OPEN_OFF            0x2a1850ULL
#define EXP_CLOSE_OFF           0x2a2028ULL
#define EXP_STAT_OFF            0x2a1bd8ULL
#define EXP_FSTATAT_OFF         0x2a23e0ULL
#define EXP_OPENAT_OFF          0x2a2708ULL

/* ====== BSD syscall numbers ====== */
#define NUM_OPEN                5
#define NUM_CLOSE               6
#define NUM_STAT                188
#define NUM_FSTAT               189
#define NUM_CLOCK_GETTIME       232
#define NUM_MMAP                477
#define NUM_FSTATAT             493
#define NUM_OPENAT              499

/* ====== Layout (matches hook.ld) ====== */
#define HOOK_PAGE_SIZE          0x4000ULL   /* 16 KB (fix #1) */
#define STATE_OFF               0x100ULL
#define ENTRY_OPEN_OFF          0x00ULL
#define ENTRY_OPENAT_OFF        0x10ULL
#define ENTRY_STAT_OFF          0x20ULL
#define ENTRY_FSTATAT_OFF       0x30ULL

/* ====== kstuff tag ====== */
#define KSTUFF_TAG_UPPER        0xdeb7ULL
#define KSTUFF_CANON_MASK       0xffff000000000000ULL
#define KSTUFF_TAG_VALUE_MASK   0xdeb7000000000000ULL
#define KSTUFF_LOW48_MASK       0x0000ffffffffffffULL

/* ====== Probe magic (must match afr_hook.c) ====== */
#define PROBE_MODE_MAGIC        0x550A1F01ULL

/* ====== Probe timeout ====== */
#define PROBE_RETRIES           20
#define PROBE_INTERVAL_NS       50000000UL  /* 50 ms */

static kprim_ctx g_kp;
static int g_log_fd = -1;

static void log_str(const char *s)
{
    printf("%s", s);
    fflush(stdout);
    if (g_log_fd >= 0) {
        ssize_t n = write(g_log_fd, s, strlen(s));
        (void)n;
    }
}

static void log_msg(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_str(buf);
}

static void step(const char *tag)
{
    log_msg("[arabi_afr] STEP %s\n", tag);
}

static void step_ok(const char *tag)
{
    log_msg("[arabi_afr] STEP %s OK\n", tag);
}

static void step_fail(const char *tag)
{
    log_msg("[arabi_afr] STEP %s FAIL\n", tag);
}

static inline int is_kstuff(uint64_t raw)
{
    return (raw >> 48) == KSTUFF_TAG_UPPER;
}

static inline uint64_t canon_addr(uint64_t raw)
{
    return is_kstuff(raw) ? (raw | KSTUFF_CANON_MASK) : raw;
}

static inline uint64_t apply_kstuff_tag(uint64_t canonical, int kstuff_active)
{
    if (!kstuff_active) return canonical;
    return (canonical & KSTUFF_LOW48_MASK) | KSTUFF_TAG_VALUE_MASK;
}

/* ====== sv_table R/W ====== */
static int read_sy_call(uint64_t data_base, uint64_t dmap_base, uint64_t kernel_cr3,
                        uint64_t sv_off, uint32_t num, uint64_t *out_raw)
{
    uint64_t sv_va = data_base + sv_off;
    uint64_t entry_va = sv_va + (uint64_t)num * SV_STRIDE + SY_CALL_OFF;
    uint64_t entry_phys = page_vtophys(dmap_base, kernel_cr3, entry_va);
    if (!entry_phys) return -1;
    uint64_t entry_dmap = dmap_base + entry_phys;
    if (kernel_copyout(entry_dmap, out_raw, 8) < 0) return -2;
    return 0;
}

static int write_sy_call(uint64_t data_base, uint64_t dmap_base, uint64_t kernel_cr3,
                         uint64_t sv_off, uint32_t num, uint64_t value)
{
    uint64_t sv_va = data_base + sv_off;
    uint64_t entry_va = sv_va + (uint64_t)num * SV_STRIDE + SY_CALL_OFF;
    uint64_t entry_phys = page_vtophys(dmap_base, kernel_cr3, entry_va);
    if (!entry_phys) return -1;
    uint64_t entry_dmap = dmap_base + entry_phys;
    if (kernel_copyin(&value, entry_dmap, 8) < 0) return -2;
    return 0;
}

/* ====== Validation helpers (fix #5) ====== */
static int validate_expected(uint64_t raw, uint64_t text_base, uint64_t expected_off)
{
    return canon_addr(raw) == (text_base + expected_off);
}

static int validate_kernel_addr(uint64_t raw, uint64_t text_base)
{
    uint64_t c = canon_addr(raw);
    if ((c >> 48) != 0xffffULL) return 0;
    if (c < text_base || c > text_base + 0x10000000ULL) return 0;
    return 1;
}

/* ====== Probe state helpers ====== */
static int set_probe_stage(uint64_t hook_page, uint32_t stage)
{
    if (kernel_copyin(&stage,
                      hook_page + STATE_OFF + offsetof(afr_hook_state_t, probe_stage),
                      4) < 0) {
        return -1;
    }
    __sync_synchronize();
    uint32_t verify = 0;
    if (kernel_copyout(hook_page + STATE_OFF + offsetof(afr_hook_state_t, probe_stage),
                       &verify, 4) < 0) {
        return -1;
    }
    return (verify == stage) ? 0 : -1;
}

static int get_probe_stage(uint64_t hook_page, uint32_t *out)
{
    return kernel_copyout(hook_page + STATE_OFF + offsetof(afr_hook_state_t, probe_stage),
                          out, 4);
}

static int wait_probe_stage_2(uint64_t hook_page, uint32_t *final_stage)
{
    for (int i = 0; i < PROBE_RETRIES; i++) {
        uint32_t ps = 0;
        if (get_probe_stage(hook_page, &ps) < 0) {
            if (final_stage) *final_stage = 0xffffffffU;
            return 0;
        }
        if (ps == 2) {
            if (final_stage) *final_stage = ps;
            return 1;
        }
        if (i < PROBE_RETRIES - 1) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = PROBE_INTERVAL_NS };
            nanosleep(&ts, NULL);
        }
    }
    uint32_t ps = 0;
    get_probe_stage(hook_page, &ps);
    if (final_stage) *final_stage = ps;
    return 0;
}

/* ====== Main ====== */
int main(void)
{
    g_log_fd = open("/user/data/arabi_afr.log",
                    O_WRONLY | O_CREAT | O_TRUNC, 0644);

    log_str("=============================================\n");
    log_str("[arabi_afr] PS5 5.50 AFR Kernel Loader (v3)\n");
    log_str("=============================================\n");
    log_msg("[arabi_afr] embedded hook size: %zu bytes\n", AFR_HOOK_SIZE);

    if (AFR_HOOK_SIZE == 0 || AFR_HOOK_SIZE > HOOK_PAGE_SIZE) {
        log_msg("[arabi_afr] FAIL: blob size %zu invalid for page 0x%llx\n",
                AFR_HOOK_SIZE, (unsigned long long)HOOK_PAGE_SIZE);
        return 1;
    }

    /* STEP 0: kprim init */
    step("0: kprim_init");
    if (kprim_init(&g_kp, 0x550) != 0) {
        step_fail("0: kprim_init");
        return 1;
    }
    step_ok("0: kprim_init");

    uint64_t data_base   = g_kp.kdata_base;
    uint64_t dmap_base   = g_kp.dmap_base;
    uint64_t kernel_cr3  = g_kp.kernel_cr3;

    if (!data_base || !dmap_base) {
        log_str("[arabi_afr] FAIL: base is 0\n");
        return 1;
    }

    uint64_t text_base      = data_base - TEXT_BASE_DELTA;
    uint64_t rootvnode_ptr  = data_base + ROOTVNODE_OFF;

    log_msg("[arabi_afr] DATA=0x%llx TEXT=0x%llx DMAP=0x%llx CR3=0x%llx\n",
            (unsigned long long)data_base,
            (unsigned long long)text_base,
            (unsigned long long)dmap_base,
            (unsigned long long)kernel_cr3);

    /* STEP 1: allocate hook page (16KB) */
    step("1: kmem_alloc");
    uint64_t hook_page = kprim_kmem_alloc(&g_kp, HOOK_PAGE_SIZE);
    if (!hook_page) {
        step_fail("1: kmem_alloc");
        return 1;
    }
    log_msg("[arabi_afr] hook_page=0x%llx size=0x%llx\n",
            (unsigned long long)hook_page,
            (unsigned long long)HOOK_PAGE_SIZE);
    step_ok("1: kmem_alloc");

    /* STEP 2: mark executable */
    step("2: page_mark_exec");
    if (page_mark_exec(dmap_base, kernel_cr3, hook_page, HOOK_PAGE_SIZE) != 0) {
        step_fail("2: page_mark_exec");
        return 1;
    }
    step_ok("2: page_mark_exec");

    /* STEP 3: zero page (4096-byte chunks, page-aligned dst) */
    step("3: zero_page");
    {
        static const uint8_t zeros[4096] = {0};
        for (uint64_t off = 0; off < HOOK_PAGE_SIZE; off += 4096) {
            if (kernel_copyin(zeros, hook_page + off, 4096) < 0) {
                step_fail("3: zero_page");
                return 1;
            }
        }
    }
    step_ok("3: zero_page");

    /* STEP 4: copy blob (chunked — kprim kernel_copyin hangs if src or dst
     * crosses a 4KB page boundary; blob is 8240 bytes so must be chunked) */
    step("4: copy_blob");
    {
        size_t off = 0;
        int chunks = 0;
        while (off < AFR_HOOK_SIZE) {
            uintptr_t src_va = (uintptr_t)(afr_hook_blob + off);
            uintptr_t dst_va = (uintptr_t)(hook_page + off);
            size_t src_rem = 4096 - (src_va & 4095);
            size_t dst_rem = 4096 - (dst_va & 4095);
            size_t chunk = AFR_HOOK_SIZE - off;
            if (chunk > src_rem) chunk = src_rem;
            if (chunk > dst_rem) chunk = dst_rem;
            if (chunk == 0) {
                log_msg("[arabi_afr] bad chunk at off=%zu (src=0x%llx dst=0x%llx)\n",
                        off, (unsigned long long)src_va,
                        (unsigned long long)dst_va);
                step_fail("4: copy_blob (chunk=0)");
                return 1;
            }
            if (kernel_copyin(afr_hook_blob + off, hook_page + off, chunk) < 0) {
                log_msg("[arabi_afr] copyin fail off=%zu chunk=%zu\n", off, chunk);
                step_fail("4: copy_blob");
                return 1;
            }
            off += chunk;
            chunks++;
        }
        log_msg("[arabi_afr] blob copied in %d chunks (total %zu bytes)\n",
                chunks, AFR_HOOK_SIZE);
    }
    __sync_synchronize();
    step_ok("4: copy_blob");

    /* STEP 5: verify magic */
    step("5: verify_magic");
    uint64_t magic_read = 0;
    kernel_copyout(hook_page + STATE_OFF, &magic_read, 8);
    if (magic_read != AFR_HOOK_MAGIC) {
        log_msg("[arabi_afr] FAIL: magic 0x%llx != 0x%llx\n",
                (unsigned long long)magic_read,
                (unsigned long long)AFR_HOOK_MAGIC);
        step_fail("5: verify_magic");
        return 1;
    }
    step_ok("5: verify_magic");

    /* STEP 6: read native sy_call entries */
    step("6: read_native_sy_calls");
    uint64_t r_open_n=0, r_close_n=0, r_stat_n=0, r_fstat_n=0;
    uint64_t r_mmap_n=0, r_cgt_n=0, r_fstatat_n=0, r_openat_n=0;

    int rerr = 0;
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN,          &r_open_n);
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_CLOSE,         &r_close_n);
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_STAT,          &r_stat_n);
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_FSTAT,         &r_fstat_n);
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_MMAP,          &r_mmap_n);
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_CLOCK_GETTIME, &r_cgt_n);
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_FSTATAT,       &r_fstatat_n);
    rerr |= read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPENAT,        &r_openat_n);

    if (rerr) {
        step_fail("6: read_native_sy_calls");
        return 1;
    }

    log_msg("[arabi_afr] native: open=0x%llx close=0x%llx stat=0x%llx\n",
            (unsigned long long)r_open_n,
            (unsigned long long)r_close_n,
            (unsigned long long)r_stat_n);
    log_msg("[arabi_afr] native: openat=0x%llx fstatat=0x%llx fstat=0x%llx\n",
            (unsigned long long)r_openat_n,
            (unsigned long long)r_fstatat_n,
            (unsigned long long)r_fstat_n);
    log_msg("[arabi_afr] native: mmap=0x%llx clock=0x%llx\n",
            (unsigned long long)r_mmap_n,
            (unsigned long long)r_cgt_n);
    step_ok("6: read_native_sy_calls");

    /* STEP 7: kstuff detection */
    step("7: kstuff_detect");
    int kstuff = is_kstuff(r_open_n);
    log_msg("[arabi_afr] kstuff_active=%d\n", kstuff);
    step_ok("7: kstuff_detect");

    /* STEP 8: safety check (fix #5) */
    step("8: safety_check");
    if (!validate_expected(r_open_n, text_base, EXP_OPEN_OFF)) {
        log_msg("[arabi_afr] FAIL: open canon=0x%llx expect=0x%llx\n",
                (unsigned long long)canon_addr(r_open_n),
                (unsigned long long)(text_base + EXP_OPEN_OFF));
        log_str("[arabi_afr] -> hook already installed or FW mismatch\n");
        log_str("[arabi_afr] -> reboot PS5 and try again\n");
        step_fail("8: safety_check");
        return 1;
    }
    if (!validate_expected(r_close_n, text_base, EXP_CLOSE_OFF)) {
        log_msg("[arabi_afr] FAIL: close canon=0x%llx expect=0x%llx\n",
                (unsigned long long)canon_addr(r_close_n),
                (unsigned long long)(text_base + EXP_CLOSE_OFF));
        log_str("[arabi_afr] -> reboot PS5 and try again\n");
        step_fail("8: safety_check");
        return 1;
    }
    if (!validate_expected(r_stat_n, text_base, EXP_STAT_OFF)) {
        log_msg("[arabi_afr] FAIL: stat canon=0x%llx expect=0x%llx\n",
                (unsigned long long)canon_addr(r_stat_n),
                (unsigned long long)(text_base + EXP_STAT_OFF));
        log_str("[arabi_afr] -> reboot PS5 and try again\n");
        step_fail("8: safety_check");
        return 1;
    }
    if (!validate_expected(r_fstatat_n, text_base, EXP_FSTATAT_OFF)) {
        log_msg("[arabi_afr] FAIL: fstatat canon=0x%llx expect=0x%llx\n",
                (unsigned long long)canon_addr(r_fstatat_n),
                (unsigned long long)(text_base + EXP_FSTATAT_OFF));
        log_str("[arabi_afr] -> reboot PS5 and try again\n");
        step_fail("8: safety_check");
        return 1;
    }
    if (!validate_expected(r_openat_n, text_base, EXP_OPENAT_OFF)) {
        log_msg("[arabi_afr] FAIL: openat canon=0x%llx expect=0x%llx\n",
                (unsigned long long)canon_addr(r_openat_n),
                (unsigned long long)(text_base + EXP_OPENAT_OFF));
        log_str("[arabi_afr] -> reboot PS5 and try again\n");
        step_fail("8: safety_check");
        return 1;
    }
    if (!validate_kernel_addr(r_fstat_n, text_base)) {
        log_msg("[arabi_afr] FAIL: fstat=0x%llx not a kernel text addr\n",
                (unsigned long long)r_fstat_n);
        step_fail("8: safety_check");
        return 1;
    }
    if (!validate_kernel_addr(r_mmap_n, text_base)) {
        log_msg("[arabi_afr] FAIL: mmap=0x%llx not a kernel text addr\n",
                (unsigned long long)r_mmap_n);
        step_fail("8: safety_check");
        return 1;
    }
    if (!validate_kernel_addr(r_cgt_n, text_base)) {
        log_msg("[arabi_afr] FAIL: clock_gettime=0x%llx not a kernel text addr\n",
                (unsigned long long)r_cgt_n);
        step_fail("8: safety_check");
        return 1;
    }
    step_ok("8: safety_check");

    /* STEP 9: read PS4 table (verification only) */
    step("9: read_ps4_sy_calls");
    uint64_t r_open_p=0, r_openat_p=0, r_stat_p=0;
    read_sy_call(data_base, dmap_base, kernel_cr3, PS4_SV_TABLE_OFF, NUM_OPEN,   &r_open_p);
    read_sy_call(data_base, dmap_base, kernel_cr3, PS4_SV_TABLE_OFF, NUM_OPENAT, &r_openat_p);
    read_sy_call(data_base, dmap_base, kernel_cr3, PS4_SV_TABLE_OFF, NUM_STAT,   &r_stat_p);
    log_msg("[arabi_afr] ps4: open=0x%llx openat=0x%llx stat=0x%llx\n",
            (unsigned long long)r_open_p,
            (unsigned long long)r_openat_p,
            (unsigned long long)r_stat_p);
    step_ok("9: read_ps4_sy_calls");

    /* STEP 10: write initial state (enabled=0, probe_stage=1) */
    step("10: write_state");
    afr_hook_state_t state;
    memset(&state, 0, sizeof(state));
    state.magic            = AFR_HOOK_MAGIC;
    state.enabled          = 0;
    state.dmap_base        = dmap_base;
    state.rootvnode_ptr    = rootvnode_ptr;
    state.orig_open        = canon_addr(r_open_n);
    state.orig_close       = canon_addr(r_close_n);
    state.orig_stat        = canon_addr(r_stat_n);
    state.orig_fstat       = canon_addr(r_fstat_n);
    state.orig_mmap        = canon_addr(r_mmap_n);
    state.orig_clock_gettime = canon_addr(r_cgt_n);
    state.orig_fstatat     = canon_addr(r_fstatat_n);
    state.orig_openat      = canon_addr(r_openat_n);
    state.probe_stage      = 1;

    if (kernel_copyin(&state, hook_page + STATE_OFF, sizeof(state)) < 0) {
        step_fail("10: write_state");
        return 1;
    }
    __sync_synchronize();
    step_ok("10: write_state");

    /* STEP 11: install temp open hook (native only) */
    step("11: temp_open_hook");
    uint64_t entry_open_va    = hook_page + ENTRY_OPEN_OFF;
    uint64_t entry_openat_va  = hook_page + ENTRY_OPENAT_OFF;
    uint64_t entry_stat_va    = hook_page + ENTRY_STAT_OFF;
    uint64_t entry_fstatat_va = hook_page + ENTRY_FSTATAT_OFF;
    uint64_t entry_open_tagged = apply_kstuff_tag(entry_open_va, kstuff);

    if (write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF,
                      NUM_OPEN, entry_open_tagged) < 0) {
        step_fail("11: temp_open_hook");
        return 1;
    }
    __sync_synchronize();
    log_msg("[arabi_afr] temp open hook -> 0x%llx\n",
            (unsigned long long)entry_open_tagged);
    step_ok("11: temp_open_hook");

    /* STEP 12: probe call 1 (magic mode, fd1 kept open) */
    step("12: probe_call_1");
    if (set_probe_stage(hook_page, 1) < 0) {
        step_fail("12: probe_call_1 (set probe_stage)");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        return 1;
    }

    long fd1 = syscall(NUM_OPEN, "/user/data/arabi_afr.log",
                       O_RDONLY, (long)PROBE_MODE_MAGIC);
    log_msg("[arabi_afr] probe call 1 -> fd1=%ld\n", fd1);
    if (fd1 < 0) {
        log_msg("[arabi_afr] FAIL: probe call 1 failed (errno=%d)\n", errno);
        step_fail("12: probe_call_1");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        return 1;
    }

    uint32_t ps_final = 0;
    if (!wait_probe_stage_2(hook_page, &ps_final)) {
        log_msg("[arabi_afr] FAIL: probe_stage never reached 2 (final=%u)\n", ps_final);
        step_fail("12: probe_call_1 (timeout)");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        return 1;
    }
    step_ok("12: probe_call_1");

    /* STEP 13: read dump1 + probe_td_va */
    step("13: read_dump1");
    uint64_t dump1[AFR_PROBE_WORDS];
    if (kernel_copyout(hook_page + STATE_OFF + offsetof(afr_hook_state_t, probe_dump),
                       dump1, sizeof(dump1)) < 0) {
        step_fail("13: read_dump1");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        close((int)fd1);
        return 1;
    }
    uint64_t probe_td_va = 0;
    kernel_copyout(hook_page + STATE_OFF + offsetof(afr_hook_state_t, probe_td_va),
                   &probe_td_va, 8);
    log_msg("[arabi_afr] probe_td_va=0x%llx\n", (unsigned long long)probe_td_va);
    step_ok("13: read_dump1");

    /* STEP 14: probe call 2 (fd1 still open -> fd2 != fd1) */
    step("14: probe_call_2");
    if (set_probe_stage(hook_page, 1) < 0) {
        step_fail("14: probe_call_2 (set probe_stage)");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        close((int)fd1);
        return 1;
    }

    long fd2 = syscall(NUM_OPEN, "/user/data/arabi_afr.log",
                       O_RDONLY, (long)PROBE_MODE_MAGIC);
    log_msg("[arabi_afr] probe call 2 -> fd2=%ld (fd1=%ld)\n", fd2, fd1);
    if (fd2 < 0 || fd2 == fd1) {
        log_msg("[arabi_afr] FAIL: probe call 2 invalid (fd2=%ld)\n", fd2);
        step_fail("14: probe_call_2");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        close((int)fd1);
        return 1;
    }

    ps_final = 0;
    if (!wait_probe_stage_2(hook_page, &ps_final)) {
        log_msg("[arabi_afr] FAIL: probe_stage2 never reached 2 (final=%u)\n", ps_final);
        step_fail("14: probe_call_2 (timeout)");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        close((int)fd1);
        return 1;
    }
    step_ok("14: probe_call_2");

    /* STEP 15: read dump2 + close probe fds */
    step("15: read_dump2");
    uint64_t dump2[AFR_PROBE_WORDS];
    if (kernel_copyout(hook_page + STATE_OFF + offsetof(afr_hook_state_t, probe_dump),
                       dump2, sizeof(dump2)) < 0) {
        step_fail("15: read_dump2");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        close((int)fd1);
        close((int)fd2);
        return 1;
    }
    close((int)fd1);
    close((int)fd2);
    step_ok("15: read_dump2");

    /* STEP 16: extract off_td_retval */
    step("16: extract_retval_off");
    int32_t off_td_retval = -1;
    for (int i = 0; i < AFR_PROBE_WORDS; i++) {
        if (dump1[i] == (uint64_t)fd1 && dump2[i] == (uint64_t)fd2) {
            off_td_retval = i * 8;
            log_msg("[arabi_afr] off_td_retval=0x%x (word %d)\n",
                    off_td_retval, i);
            break;
        }
    }
    if (off_td_retval < 0) {
        log_str("[arabi_afr] FAIL: off_td_retval not found\n");
        step_fail("16: extract_retval_off");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        return 1;
    }
    step_ok("16: extract_retval_off");

    /* STEP 17: extract off_td_proc */
    step("17: extract_proc_off");
    int32_t current_pid = (int32_t)getpid();
    log_msg("[arabi_afr] pid=%d\n", current_pid);

    int32_t off_td_proc = -1;
    for (int i = 0; i < AFR_PROBE_WORDS; i++) {
        uint64_t cand = dump1[i];
        if (cand < 0x10000ULL) continue;

        uint64_t cand_c = canon_addr(cand);
        if ((cand_c >> 48) != 0xffffULL) continue;

        int32_t cand_pid = 0;
        if (kernel_copyout(cand_c + OFF_PROC_P_PID, &cand_pid, 4) < 0) continue;
        if (cand_pid != current_pid) continue;

        uint64_t cand_fd = 0;
        if (kernel_copyout(cand_c + OFF_PROC_P_FD, &cand_fd, 8) < 0) continue;
        if (cand_fd < 0x10000ULL) continue;

        off_td_proc = i * 8;
        log_msg("[arabi_afr] off_td_proc=0x%x (word %d, proc=0x%llx)\n",
                off_td_proc, i, (unsigned long long)cand_c);
        break;
    }
    if (off_td_proc < 0) {
        log_str("[arabi_afr] FAIL: off_td_proc not found\n");
        step_fail("17: extract_proc_off");
        write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, r_open_n);
        __sync_synchronize();
        return 1;
    }
    step_ok("17: extract_proc_off");

    /* STEP 18: enable + write detected offsets */
    step("18: enable_hooks");
    uint32_t proc_off_val   = (uint32_t)off_td_proc;
    uint32_t retval_off_val = (uint32_t)off_td_retval;
    uint64_t enabled_val    = 1;

    kernel_copyin(&proc_off_val,
                  hook_page + STATE_OFF + offsetof(afr_hook_state_t, off_td_proc), 4);
    kernel_copyin(&retval_off_val,
                  hook_page + STATE_OFF + offsetof(afr_hook_state_t, off_td_retval), 4);
    kernel_copyin(&enabled_val,
                  hook_page + STATE_OFF + offsetof(afr_hook_state_t, enabled), 8);
    __sync_synchronize();
    step_ok("18: enable_hooks");

    /* STEP 19: install native hooks (4 entries) */
    step("19: install_native_hooks");
    uint64_t open_tagged    = apply_kstuff_tag(entry_open_va, kstuff);
    uint64_t openat_tagged  = apply_kstuff_tag(entry_openat_va, kstuff);
    uint64_t stat_tagged    = apply_kstuff_tag(entry_stat_va, kstuff);
    uint64_t fstatat_tagged = apply_kstuff_tag(entry_fstatat_va, kstuff);

    write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN,    open_tagged);
    write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPENAT,  openat_tagged);
    write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_STAT,    stat_tagged);
    write_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_FSTATAT, fstatat_tagged);
    __sync_synchronize();
    log_str("[arabi_afr] native hooks: open, openat, stat, fstatat\n");
    step_ok("19: install_native_hooks");

    /* STEP 20: install PS4 hooks (3 entries; fstatat skipped) */
    step("20: install_ps4_hooks");
    write_sy_call(data_base, dmap_base, kernel_cr3, PS4_SV_TABLE_OFF, NUM_OPEN,   open_tagged);
    write_sy_call(data_base, dmap_base, kernel_cr3, PS4_SV_TABLE_OFF, NUM_OPENAT, openat_tagged);
    write_sy_call(data_base, dmap_base, kernel_cr3, PS4_SV_TABLE_OFF, NUM_STAT,   stat_tagged);
    __sync_synchronize();
    log_str("[arabi_afr] PS4 hooks: open, openat, stat (fstatat skipped)\n");
    step_ok("20: install_ps4_hooks");

    /* STEP 21: verify read-back */
    step("21: verify_hooks");
    uint64_t verify_native_open = 0;
    uint64_t verify_ps4_open = 0;
    read_sy_call(data_base, dmap_base, kernel_cr3, NATIVE_SV_TABLE_OFF, NUM_OPEN, &verify_native_open);
    read_sy_call(data_base, dmap_base, kernel_cr3, PS4_SV_TABLE_OFF,    NUM_OPEN, &verify_ps4_open);
    log_msg("[arabi_afr] verify native open=0x%llx (want 0x%llx)\n",
            (unsigned long long)verify_native_open,
            (unsigned long long)open_tagged);
    log_msg("[arabi_afr] verify ps4    open=0x%llx (want 0x%llx)\n",
            (unsigned long long)verify_ps4_open,
            (unsigned long long)open_tagged);
    if (verify_native_open != open_tagged || verify_ps4_open != open_tagged) {
        log_str("[arabi_afr] FAIL: verify mismatch\n");
        step_fail("21: verify_hooks");
        return 1;
    }
    step_ok("21: verify_hooks");

    /* STEP 22: done (fix #6: clean immediate exit) */
    log_str("=============================================\n");
    log_str("[arabi_afr] INSTALLED OK\n");
    log_msg("[arabi_afr] FW 5.50 (0x5500008)\n");
    log_msg("[arabi_afr] hook_page=0x%llx size=0x%llx\n",
            (unsigned long long)hook_page,
            (unsigned long long)HOOK_PAGE_SIZE);
    log_msg("[arabi_afr] off_td_proc=0x%x off_td_retval=0x%x\n",
            off_td_proc, off_td_retval);
    log_msg("[arabi_afr] kstuff_active=%d\n", kstuff);
    log_msg("[arabi_afr] native sysentvec: 4 hooks\n");
    log_msg("[arabi_afr] ps4 sysentvec:    3 hooks (fstatat skipped)\n");
    log_msg("[arabi_afr] redirect base: /user/data/arabi_afr/<TID>/\n");
    log_str("[arabi_afr] hook page persists in kernel after loader exit\n");
    log_str("=============================================\n");

    kprim_cleanup(&g_kp);
    if (g_log_fd >= 0) close(g_log_fd);
    return 0;
}
