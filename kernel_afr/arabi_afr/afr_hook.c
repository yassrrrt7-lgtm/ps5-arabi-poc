/* afr_hook.c - Freestanding PIC kernel syscall hooks for PS5 5.50 AFR
 * Links directly with ../common/afr_path.c (zero libc dependencies).
 */

#include <stddef.h>
#include <stdint.h>
#include "../common/afr_path.h"
#include "afr_hook_shared.h"

/* FreeBSD / PS5 syscall constants */
#define FBSD_AT_FDCWD       (-100)
#define FBSD_O_RDONLY       0x0000
#define FBSD_O_ACCMODE      0x0003
#define FBSD_O_DIRECTORY    0x20000
#define FBSD_PROT_READ      0x1
#define FBSD_PROT_WRITE     0x2
#define FBSD_MAP_PRIVATE    0x0002
#define FBSD_MAP_ANON       0x1000
#define FBSD_EBADF          9

#define AFR_PROBE_MODE_MAGIC 0x550A1F01U

#define PTE_PRESENT         (1ULL << 0)
#define PTE_PS              (1ULL << 7)
#define PTE_ADDR_MASK       0x000ffffffffff000ULL

typedef int (*syscall_fn_t)(void *td, void *uap);

typedef struct { uint64_t path; uint64_t flags; uint64_t mode; } open_args_t;
typedef struct { uint64_t fd; uint64_t path; uint64_t flags; uint64_t mode; } openat_args_t;
typedef struct { uint64_t fd; } close_args_t;
typedef struct { uint64_t path; uint64_t ub; } stat_args_t;
typedef struct { uint64_t fd; uint64_t sb; } fstat_args_t;
typedef struct { uint64_t fd; uint64_t path; uint64_t buf; uint64_t flag; } fstatat_args_t;
typedef struct { uint64_t clock_id; uint64_t tp; } clock_gettime_args_t;
typedef struct {
    uint64_t addr;
    uint64_t len;
    uint64_t prot;
    uint64_t flags;
    uint64_t fd;
    uint64_t pos;
} mmap_args_t;

/* State placed at exact offset 0x100 via hook.ld */
__attribute__((section(".afr_state"), used))
afr_hook_state_t g_afr_state = {
    .magic = AFR_HOOK_MAGIC,
    .enabled = 0
};

int hook_sys_open(void *td, open_args_t *uap);
int hook_sys_openat(void *td, openat_args_t *uap);
int hook_sys_stat(void *td, stat_args_t *uap);
int hook_sys_fstatat(void *td, fstatat_args_t *uap);

/* Provide freestanding memset/memcpy so compiler never emits undefined refs */
void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
    return dst;
}

/* Fixed 16-byte-aligned entry jump table at offset 0x00 */
__attribute__((section(".text.entries"), naked, used))
void _afr_entries(void)
{
    __asm__ volatile(
        "jmp hook_sys_open\n"
        ".balign 16\n"
        "jmp hook_sys_openat\n"
        ".balign 16\n"
        "jmp hook_sys_stat\n"
        ".balign 16\n"
        "jmp hook_sys_fstatat\n"
        ".balign 16\n"
    );
}

static inline uint64_t read_cr3(void)
{
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

static uint64_t cur_vtophys(uint64_t va)
{
    uint64_t dmap = g_afr_state.dmap_base;
    uint64_t table_phys = read_cr3() & PTE_ADDR_MASK;

    for (int level = 0; level < 4; level++) {
        int shift = 39 - (level * 9);
        uint64_t idx = (va >> shift) & 0x1FFULL;
        uint64_t entry = *(volatile uint64_t *)(dmap + table_phys + idx * 8ULL);

        if (!(entry & PTE_PRESENT))
            return 0;

        if ((level == 1 || level == 2) && (entry & PTE_PS)) {
            uint64_t pg = (level == 1) ? (1ULL << 30) : (1ULL << 21);
            return (entry & PTE_ADDR_MASK) | (va & (pg - 1ULL));
        }

        if (level == 3)
            return (entry & PTE_ADDR_MASK) | (va & 0xFFFULL);

        table_phys = entry & PTE_ADDR_MASK;
    }
    return 0;
}

/* SMAP-safe user string read via active CR3 + DMAP */
static int user_copyinstr(uint64_t uva, char *dst, size_t cap)
{
    if (!uva || !dst || cap < 2)
        return 0;

    uint64_t dmap = g_afr_state.dmap_base;
    size_t i = 0;

    while (i + 1 < cap) {
        uint64_t phys = cur_vtophys(uva + i);
        if (!phys) {
            dst[0] = '\0';
            return 0;
        }
        uint64_t chunk = 0x1000ULL - ((uva + i) & 0xFFFULL);
        const volatile char *src = (const volatile char *)(dmap + phys);
        for (uint64_t j = 0; j < chunk && i + 1 < cap; j++) {
            char c = src[j];
            dst[i++] = c;
            if (c == '\0')
                return 1;
        }
    }

    dst[0] = '\0';
    return 0;
}

/* SMAP-safe write to game user-space slot page via active CR3 + DMAP */
static int user_copyout_bytes(uint64_t uva, const char *src, size_t len)
{
    uint64_t dmap = g_afr_state.dmap_base;
    size_t i = 0;

    while (i < len) {
        uint64_t phys = cur_vtophys(uva + i);
        if (!phys)
            return 0;
        uint64_t chunk = 0x1000ULL - ((uva + i) & 0xFFFULL);
        volatile char *dst = (volatile char *)(dmap + phys);
        for (uint64_t j = 0; j < chunk && i < len; j++) {
            dst[j] = src[i++];
        }
    }
    return 1;
}

static inline uint64_t get_td_proc(void *td)
{
    return *(uint64_t *)((uint8_t *)td + g_afr_state.off_td_proc);
}

static inline uint64_t *get_td_retval(void *td)
{
    return (uint64_t *)((uint8_t *)td + g_afr_state.off_td_retval);
}

static size_t kstrlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static afr_proc_slot_t *find_or_alloc_proc(int32_t pid)
{
    for (int i = 0; i < AFR_MAX_PROCS; i++) {
        if (g_afr_state.procs[i].pid == pid)
            return &g_afr_state.procs[i];
    }
    for (int i = 0; i < AFR_MAX_PROCS; i++) {
        if (__sync_bool_compare_and_swap(&g_afr_state.procs[i].pid, 0, pid)) {
            g_afr_state.procs[i].dirfd = -1;
            g_afr_state.procs[i].slots_va = 0;
            g_afr_state.procs[i].bitmap = 0;
            g_afr_state.procs[i].lock = 0;
            return &g_afr_state.procs[i];
        }
    }
    afr_proc_slot_t *p = &g_afr_state.procs[0];
    p->pid = pid;
    p->dirfd = -1;
    p->slots_va = 0;
    p->bitmap = 0;
    return p;
}

static int ensure_proc_ready(void *td, uint64_t proc, const char *tid,
                             afr_proc_slot_t *ps, int force_reopen)
{
    if (!force_reopen && ps->dirfd != -1)
        return (ps->dirfd >= 0 && ps->slots_va != 0);

    while (__sync_lock_test_and_set(&ps->lock, 1)) {
        __asm__ volatile("pause");
    }

    if (!force_reopen && ps->dirfd != -1) {
        __sync_lock_release(&ps->lock);
        return (ps->dirfd >= 0 && ps->slots_va != 0);
    }

    uint64_t *rv = get_td_retval(td);
    uint64_t saved_rv0 = rv[0];
    uint64_t saved_rv1 = rv[1];

    /* 1) Allocate 16KB user-space slot page inside game once */
    if (!ps->slots_va) {
        mmap_args_t ma = {
            .addr  = 0,
            .len   = AFR_SLOTS_PAGE_SIZE,
            .prot  = FBSD_PROT_READ | FBSD_PROT_WRITE,
            .flags = FBSD_MAP_PRIVATE | FBSD_MAP_ANON,
            .fd    = (uint64_t)-1,
            .pos   = 0
        };
        syscall_fn_t fn_mmap = (syscall_fn_t)g_afr_state.orig_mmap;
        if (fn_mmap(td, &ma) == 0 && rv[0] != 0 && rv[0] != (uint64_t)-1) {
            uint64_t va = rv[0];
            /* Fault-in all 4KB pages safely via kernel copyout in clock_gettime */
            if (g_afr_state.orig_clock_gettime) {
                syscall_fn_t fn_cg = (syscall_fn_t)g_afr_state.orig_clock_gettime;
                for (uint64_t off = 0; off < AFR_SLOTS_PAGE_SIZE; off += 0x1000ULL) {
                    clock_gettime_args_t cga = { .clock_id = 0, .tp = va + off };
                    (void)fn_cg(td, &cga);
                }
            }
            ps->slots_va = va;
        }
    }

    if (!ps->slots_va) {
        ps->dirfd = -2;
        rv[0] = saved_rv0;
        rv[1] = saved_rv1;
        __sync_lock_release(&ps->lock);
        return 0;
    }

    /* 2) Build "/user/data/arabi_afr/<TID>" into slot 0 */
    char base_dir[64];
    const char *prefix = "/user/data/arabi_afr/";
    size_t idx = 0;
    while (prefix[idx]) {
        base_dir[idx] = prefix[idx];
        idx++;
    }
    for (int i = 0; i < 9; i++) {
        base_dir[idx++] = tid[i];
    }
    base_dir[idx++] = '\0';

    int fd_res = -2;
    if (user_copyout_bytes(ps->slots_va, base_dir, idx)) {
        /* 3) Temporarily escape sandbox to ROOTVNODE to open dirfd */
        uint64_t p_fd = *(uint64_t *)(proc + OFF_PROC_P_FD);
        uint64_t rootvn = *(uint64_t *)g_afr_state.rootvnode_ptr;

        if (p_fd && rootvn) {
            uint64_t *rdir = (uint64_t *)(p_fd + OFF_FD_RDIR);
            uint64_t *jdir = (uint64_t *)(p_fd + OFF_FD_JDIR);
            uint64_t old_rdir = *rdir;
            uint64_t old_jdir = *jdir;

            *rdir = rootvn;
            *jdir = rootvn;

            openat_args_t oa = {
                .fd    = (uint64_t)(int64_t)FBSD_AT_FDCWD,
                .path  = ps->slots_va,
                .flags = FBSD_O_RDONLY | FBSD_O_DIRECTORY,
                .mode  = 0
            };
            syscall_fn_t fn_openat = (syscall_fn_t)g_afr_state.orig_openat;
            if (fn_openat(td, &oa) == 0) {
                fd_res = (int32_t)rv[0];
            }

            *rdir = old_rdir;
            *jdir = old_jdir;
        }
    }

    ps->dirfd = fd_res;
    rv[0] = saved_rv0;
    rv[1] = saved_rv1;
    __sync_lock_release(&ps->lock);
    return (ps->dirfd >= 0);
}

static int try_open_redirect(void *td, uint64_t path_uva, uint64_t flags,
                             uint64_t mode, int *out_err)
{
    if (!g_afr_state.enabled)
        return 0;

    if ((flags & FBSD_O_ACCMODE) != FBSD_O_RDONLY)
        return 0;

    uint64_t proc = get_td_proc(td);
    if (!proc)
        return 0;

    const char *tid = (const char *)(proc + OFF_PROC_P_TITLE_ID);
    if (!afr_is_game_tid(tid))
        return 0;

    char in_buf[AFR_SLOT_SIZE];
    char rel_buf[AFR_SLOT_SIZE];
    if (!user_copyinstr(path_uva, in_buf, sizeof(in_buf)))
        return 0;
    if (!afr_normalize_app0_path(in_buf, rel_buf, sizeof(rel_buf)))
        return 0;

    __sync_fetch_and_add(&g_afr_state.stat_calls, 1);

    int32_t pid = *(int32_t *)(proc + OFF_PROC_P_PID);
    afr_proc_slot_t *ps = find_or_alloc_proc(pid);
    if (!ensure_proc_ready(td, proc, tid, ps, 0))
        return 0;

    int slot = afr_slot_acquire(&ps->bitmap);
    if (slot < 0)
        return 0;

    uint64_t slot_uva = ps->slots_va + ((uint64_t)slot * AFR_SLOT_SIZE);
    size_t rel_len = kstrlen(rel_buf) + 1;
    if (!user_copyout_bytes(slot_uva, rel_buf, rel_len)) {
        afr_slot_release(&ps->bitmap, slot);
        return 0;
    }

    syscall_fn_t fn_openat = (syscall_fn_t)g_afr_state.orig_openat;
    openat_args_t oa = {
        .fd    = (uint64_t)(int64_t)ps->dirfd,
        .path  = slot_uva,
        .flags = flags,
        .mode  = mode
    };
    int err = fn_openat(td, &oa);

    if (err == FBSD_EBADF) {
        if (ensure_proc_ready(td, proc, tid, ps, 1)) {
            oa.fd = (uint64_t)(int64_t)ps->dirfd;
            err = fn_openat(td, &oa);
        }
    }

    afr_slot_release(&ps->bitmap, slot);

    if (err == 0) {
        __sync_fetch_and_add(&g_afr_state.stat_redirects, 1);
        *out_err = 0;
        return 1;
    }
    return 0;
}

int hook_sys_open(void *td, open_args_t *uap)
{
    /* One-shot safe thread-offset probe triggered only by loader magic mode */
    if (g_afr_state.probe_stage == 1 &&
        ((uint32_t)uap->mode) == AFR_PROBE_MODE_MAGIC) {
        int err = ((syscall_fn_t)g_afr_state.orig_open)(td, uap);
        const volatile uint64_t *td_words = (const volatile uint64_t *)td;
        for (size_t i = 0; i < AFR_PROBE_WORDS; i++) {
            g_afr_state.probe_dump[i] = td_words[i];
        }
        g_afr_state.probe_td_va = (uint64_t)td;
        __sync_synchronize();
        g_afr_state.probe_stage = 2;
        return err;
    }

    int err = 0;
    if (try_open_redirect(td, uap->path, uap->flags, uap->mode, &err))
        return err;
    return ((syscall_fn_t)g_afr_state.orig_open)(td, uap);
}

int hook_sys_openat(void *td, openat_args_t *uap)
{
    int err = 0;
    if (try_open_redirect(td, uap->path, uap->flags, uap->mode, &err))
        return err;
    return ((syscall_fn_t)g_afr_state.orig_openat)(td, uap);
}

int hook_sys_stat(void *td, stat_args_t *uap)
{
    if (g_afr_state.enabled) {
        uint64_t proc = get_td_proc(td);
        if (proc) {
            const char *tid = (const char *)(proc + OFF_PROC_P_TITLE_ID);
            if (afr_is_game_tid(tid)) {
                char in_buf[AFR_SLOT_SIZE];
                char rel_buf[AFR_SLOT_SIZE];
                if (user_copyinstr(uap->path, in_buf, sizeof(in_buf)) &&
                    afr_normalize_app0_path(in_buf, rel_buf, sizeof(rel_buf))) {
                    int32_t pid = *(int32_t *)(proc + OFF_PROC_P_PID);
                    afr_proc_slot_t *ps = find_or_alloc_proc(pid);
                    if (ensure_proc_ready(td, proc, tid, ps, 0)) {
                        int slot = afr_slot_acquire(&ps->bitmap);
                        if (slot >= 0) {
                            uint64_t slot_uva = ps->slots_va + ((uint64_t)slot * AFR_SLOT_SIZE);
                            if (user_copyout_bytes(slot_uva, rel_buf, kstrlen(rel_buf) + 1)) {
                                uint64_t *rv = get_td_retval(td);
                                uint64_t saved_rv0 = rv[0];
                                openat_args_t oa = {
                                    .fd    = (uint64_t)(int64_t)ps->dirfd,
                                    .path  = slot_uva,
                                    .flags = FBSD_O_RDONLY,
                                    .mode  = 0
                                };
                                syscall_fn_t fn_openat = (syscall_fn_t)g_afr_state.orig_openat;
                                int oerr = fn_openat(td, &oa);
                                if (oerr == FBSD_EBADF && ensure_proc_ready(td, proc, tid, ps, 1)) {
                                    oa.fd = (uint64_t)(int64_t)ps->dirfd;
                                    oerr = fn_openat(td, &oa);
                                }
                                if (oerr == 0) {
                                    uint64_t tmp_fd = rv[0];
                                    fstat_args_t fa = { .fd = tmp_fd, .sb = uap->ub };
                                    int ferr = ((syscall_fn_t)g_afr_state.orig_fstat)(td, &fa);
                                    close_args_t ca = { .fd = tmp_fd };
                                    ((syscall_fn_t)g_afr_state.orig_close)(td, &ca);
                                    rv[0] = (ferr == 0) ? 0 : saved_rv0;
                                    afr_slot_release(&ps->bitmap, slot);
                                    if (ferr == 0) {
                                        __sync_fetch_and_add(&g_afr_state.stat_redirects, 1);
                                        return 0;
                                    }
                                    return ((syscall_fn_t)g_afr_state.orig_stat)(td, uap);
                                }
                                rv[0] = saved_rv0;
                            }
                            afr_slot_release(&ps->bitmap, slot);
                        }
                    }
                }
            }
        }
    }
    return ((syscall_fn_t)g_afr_state.orig_stat)(td, uap);
}

int hook_sys_fstatat(void *td, fstatat_args_t *uap)
{
    if (g_afr_state.enabled && g_afr_state.orig_fstatat) {
        uint64_t proc = get_td_proc(td);
        if (proc) {
            const char *tid = (const char *)(proc + OFF_PROC_P_TITLE_ID);
            if (afr_is_game_tid(tid)) {
                char in_buf[AFR_SLOT_SIZE];
                char rel_buf[AFR_SLOT_SIZE];
                if (user_copyinstr(uap->path, in_buf, sizeof(in_buf)) &&
                    afr_normalize_app0_path(in_buf, rel_buf, sizeof(rel_buf))) {
                    int32_t pid = *(int32_t *)(proc + OFF_PROC_P_PID);
                    afr_proc_slot_t *ps = find_or_alloc_proc(pid);
                    if (ensure_proc_ready(td, proc, tid, ps, 0)) {
                        int slot = afr_slot_acquire(&ps->bitmap);
                        if (slot >= 0) {
                            uint64_t slot_uva = ps->slots_va + ((uint64_t)slot * AFR_SLOT_SIZE);
                            if (user_copyout_bytes(slot_uva, rel_buf, kstrlen(rel_buf) + 1)) {
                                fstatat_args_t fa = {
                                    .fd   = (uint64_t)(int64_t)ps->dirfd,
                                    .path = slot_uva,
                                    .buf  = uap->buf,
                                    .flag = uap->flag
                                };
                                int err = ((syscall_fn_t)g_afr_state.orig_fstatat)(td, &fa);
                                if (err == FBSD_EBADF && ensure_proc_ready(td, proc, tid, ps, 1)) {
                                    fa.fd = (uint64_t)(int64_t)ps->dirfd;
                                    err = ((syscall_fn_t)g_afr_state.orig_fstatat)(td, &fa);
                                }
                                afr_slot_release(&ps->bitmap, slot);
                                if (err == 0) {
                                    __sync_fetch_and_add(&g_afr_state.stat_redirects, 1);
                                    return 0;
                                }
                                return ((syscall_fn_t)g_afr_state.orig_fstatat)(td, uap);
                            }
                            afr_slot_release(&ps->bitmap, slot);
                        }
                    }
                }
            }
        }
    }
    return ((syscall_fn_t)g_afr_state.orig_fstatat)(td, uap);
}
