#ifndef AFR_HOOK_SHARED_H
#define AFR_HOOK_SHARED_H

#include <stdint.h>

#define AFR_HOOK_MAGIC          0x31524641ULL /* "AFR1" */
#define AFR_STATE_OFFSET        0x100ULL
#define AFR_ENTRY_OPEN_OFF      0x00ULL
#define AFR_ENTRY_OPENAT_OFF    0x10ULL
#define AFR_ENTRY_STAT_OFF      0x20ULL
#define AFR_ENTRY_FSTATAT_OFF   0x30ULL

#define AFR_MAX_PROCS           8
#define AFR_PROBE_WORDS         128           /* 1024 bytes of struct thread */

/* Confirmed FW 5.50 struct offsets */
#define OFF_PROC_P_FD           0x48ULL
#define OFF_PROC_P_PID          0xbcULL
#define OFF_PROC_P_TITLE_ID     0x470ULL
#define OFF_FD_RDIR             0x10ULL
#define OFF_FD_JDIR             0x18ULL

typedef struct {
    int32_t  pid;
    int32_t  dirfd;            /* >=0: open dirfd, -1: uninit, -2: no mod dir */
    uint64_t slots_va;         /* 16KB RW user page inside game process */
    volatile uint32_t bitmap;  /* 32-slot lock-free bitmap */
    volatile uint32_t lock;    /* per-proc init spinlock */
} afr_proc_slot_t;

typedef struct {
    uint64_t magic;
    uint64_t enabled;

    /* Kernel globals filled by loader */
    uint64_t dmap_base;
    uint64_t rootvnode_ptr;    /* DATA_BASE + 0x6853510 */
    uint32_t off_td_proc;      /* auto-detected by loader */
    uint32_t off_td_retval;    /* auto-detected by loader */

    /* Original syscall function pointers */
    uint64_t orig_open;
    uint64_t orig_close;
    uint64_t orig_stat;
    uint64_t orig_fstat;
    uint64_t orig_mmap;
    uint64_t orig_clock_gettime;
    uint64_t orig_fstatat;
    uint64_t orig_openat;

    /* Safe thread-offset probe (used once during loader startup) */
    volatile uint32_t probe_stage;
    uint32_t probe_pad;
    uint64_t probe_td_va;
    uint64_t probe_dump[AFR_PROBE_WORDS];

    /* Counters for diagnostics */
    volatile uint64_t stat_calls;
    volatile uint64_t stat_redirects;

    /* Per-game cached state */
    afr_proc_slot_t procs[AFR_MAX_PROCS];
} afr_hook_state_t;

#endif /* AFR_HOOK_SHARED_H */
