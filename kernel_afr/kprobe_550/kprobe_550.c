/*
 * kprobe_550.c — Strictly Read-Only Kernel Discovery Probe for PS5 FW 5.50
 *
 * SAFETY GUARANTEES:
 *  1. ZERO kernel writes (no kernel_copyin, no kernel_set*).
 *  2. ZERO kernel .text reads (XOM-safe: safe_kread rejects any range
 *     overlapping [KERNEL_ADDRESS_TEXT_BASE, KERNEL_ADDRESS_DATA_BASE)
 *     or below canonical kernel space 0xffff800000000000ULL).
 *  3. Outputs full report to stdout and /user/data/kprobe_550.txt.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>

#include <ps5/kernel.h>

#define REPORT_PATH                 "/user/data/kprobe_550.txt"
#define CANONICAL_KERN_MIN          0xffff800000000000ULL
#define MAX_PROCS                   512
#define MAX_UNIQUE_SV               16
#define MAX_DIFF_PTRS               16
#define MAX_COMM_HITS               64
#define MAX_SYSENT_OFF_HITS         16
#define PROC_DUMP_SIZE              0x1000
#define UCRED_DUMP_SIZE             0x200
#define PRISON_DUMP_SIZE            0x200
#define FD_DUMP_SIZE                0x40
#define KSTATIC_DATA_SPAN           0x8000000ULL
#define OFF_PROC_TITLE_ID           0x470
#define MAX_PHYS_ADDR_SANITY        (64ULL * 1024ULL * 1024ULL * 1024ULL)

/* Verified from buzzer-re/PS5_kldload/include/kprim.h for fw = 0x550 */
#define KPMAP_STORE_OFF_550         0x3394a88ULL

/* Standard ps5-payload-sdk struct offsets */
#define OFF_PROC_P_UCRED            0x40
#define OFF_PROC_P_FD               0x48
#define OFF_PROC_P_PID              0xBC
#define OFF_PROC_P_VMSPACE          0x200

#define OFF_UCRED_CR_UID            0x04
#define OFF_UCRED_CR_PRISON         0x30
#define OFF_UCRED_CR_SCEAUTHID      0x58

#define OFF_FD_RDIR                 0x10
#define OFF_FD_JDIR                 0x18

#define KPTE_PRESENT                (1ULL << 0)
#define KPTE_RW                     (1ULL << 1)
#define KPTE_US                     (1ULL << 2)
#define KPTE_PS                     (1ULL << 7)
#define KPTE_XO                     (1ULL << 58)
#define KPTE_NX                     (1ULL << 63)
#define KPTE_ADDR_MASK              0x000FFFFFFFFFF000ULL
#define KPTE_PAGE_MASK              0xFFFULL

typedef struct {
    uint64_t mtx_name_ptr;
    uint64_t mtx_flags;
    uint64_t mtx_data;
    uint64_t mtx_lock;
    uint64_t pm_pml4;
    uint64_t pm_cr3;
} FlatPmap;

typedef struct {
    uint64_t sv_addr;
    int32_t  sv_size;
    uint64_t sv_table;
    uint32_t sv_mask;
    char     sv_name[64];
    int      seen_count;
    int      first_pid;
    uint64_t p_sysent_off;
    char     first_comm[32];
} DiscoveredSv;

typedef struct {
    size_t offset;
    int    count;
    char   sample[32];
} OffStat;

typedef struct {
    int      valid;
    int32_t  pid;
    char     comm[32];
    char     tid[16];
    size_t   read_len;
    uint8_t  buf[PROC_DUMP_SIZE];
} ProcSnap;

static FILE *g_report_fp = NULL;
static uint64_t g_ktext_base = 0;
static uint64_t g_kdata_base = 0;
static int32_t g_last_kread_rc = 0;
static int g_last_kread_errno = 0;

static void rlog(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    vprintf(fmt, ap);
    if (g_report_fp) {
        vfprintf(g_report_fp, fmt, ap2);
    }
    va_end(ap2);
    va_end(ap);
}

static int is_canonical_kernel(uint64_t addr) {
    return (addr >= CANONICAL_KERN_MIN);
}

static int overlaps_ktext(uint64_t addr, size_t len) {
    if (g_ktext_base == 0 || g_kdata_base == 0 || g_kdata_base <= g_ktext_base) {
        return 1; /* fail closed */
    }
    uint64_t end = addr + (uint64_t)len;
    if (end < addr) return 1;
    return (addr < g_kdata_base && end > g_ktext_base);
}

/* Strictly read-only, XOM-safe kernel memory read wrapper.
 * Allows canonical kernel addresses (>= 0xffff800000000000ULL), including
 * heap/DMAP (e.g. 0xffffe633...), while strictly blocking [TEXT_BASE, DATA_BASE). */
static int safe_kread(uint64_t addr, void *buf, size_t len) {
    g_last_kread_rc = -1;
    g_last_kread_errno = 0;
    if (!buf || len == 0) {
        g_last_kread_errno = EINVAL;
        return -1;
    }
    if (!is_canonical_kernel(addr)) {
        g_last_kread_errno = EFAULT;
        return -1;
    }
    if (addr + (uint64_t)len < addr) {
        g_last_kread_errno = EOVERFLOW;
        return -1;
    }
    if (overlaps_ktext(addr, len)) {
        g_last_kread_errno = EACCES;
        return -1;
    }
    errno = 0;
    int32_t rc = kernel_copyout((intptr_t)addr, buf, len);
    g_last_kread_rc = rc;
    g_last_kread_errno = errno;
    return (rc == 0) ? 0 : -1;
}

static size_t safe_kread_chunked(uint64_t addr, uint8_t *buf, size_t total_len,
                                 size_t chunk_sz, int *err_out) {
    size_t done = 0;
    if (err_out) *err_out = 0;
    memset(buf, 0, total_len);
    while (done < total_len) {
        size_t step = total_len - done;
        if (step > chunk_sz) step = chunk_sz;
        if (safe_kread(addr + (uint64_t)done, buf + done, step) != 0) {
            if (err_out) *err_out = 1;
            break;
        }
        done += step;
    }
    return done;
}

/* Accepts any canonical non-.text kernel RW pointer (static .data, heap, DMAP) */
static int is_kdata_ptr(uint64_t addr) {
    return is_canonical_kernel(addr) && !overlaps_ktext(addr, 8);
}

static int is_kstatic_data_ptr(uint64_t addr) {
    if (g_kdata_base == 0 || !is_canonical_kernel(addr)) return 0;
    return (addr >= g_kdata_base && addr < g_kdata_base + KSTATIC_DATA_SPAN);
}

/* Normalizes non-canonical tagged kernel data pointers (e.g. 0xdeb7ffff...) */
static uint64_t canonicalize_kptr(uint64_t raw) {
    if ((raw >> 48) != 0xFFFFULL) {
        uint64_t cand = raw | 0xFFFF000000000000ULL;
        if (is_kstatic_data_ptr(cand)) return cand;
    }
    return raw;
}

static const char *kregion_label(uint64_t addr) {
    if (g_kdata_base != 0 && addr >= g_kdata_base) return ".data";
    if (is_kdata_ptr(addr)) return "heap/dmap";
    return "invalid";
}

static int is_ktext_ptr_val(uint64_t addr) {
    return (g_ktext_base != 0 && g_kdata_base > g_ktext_base &&
            addr >= g_ktext_base && addr < g_kdata_base);
}

static int safe_read_cstr(uint64_t addr, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';
    if (!is_kdata_ptr(addr)) return -1;
    char tmp[64];
    size_t want = (out_sz < sizeof(tmp)) ? out_sz : sizeof(tmp);
    if (safe_kread(addr, tmp, want) != 0) return -1;
    size_t i;
    for (i = 0; i < want - 1; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == '\0') break;
        if (c < 0x20 || c > 0x7E) return -1;
        out[i] = (char)c;
    }
    out[i] = '\0';
    return (i > 0) ? 0 : -1;
}

static void record_off_stat(OffStat *stats, int *n_stats, int max_stats, size_t off, const char *sample) {
    for (int i = 0; i < *n_stats; i++) {
        if (stats[i].offset == off) {
            stats[i].count++;
            return;
        }
    }
    if (*n_stats < max_stats) {
        stats[*n_stats].offset = off;
        stats[*n_stats].count = 1;
        snprintf(stats[*n_stats].sample, sizeof(stats[*n_stats].sample), "%s", sample ? sample : "");
        (*n_stats)++;
    }
}

static void extract_printable_token(const uint8_t *buf, size_t buf_sz, size_t off, char *out, size_t out_sz) {
    size_t n = 0;
    for (size_t i = off; i < buf_sz && n + 1 < out_sz; i++) {
        unsigned char c = buf[i];
        if (c < 0x20 || c > 0x7E) break;
        out[n++] = (char)c;
    }
    out[n] = '\0';
}

static int is_tid_match(const uint8_t *buf, size_t sz, size_t pos) {
    if (pos + 9 > sz) return 0;
    if (memcmp(buf + pos, "CUSA", 4) != 0 &&
        memcmp(buf + pos, "PPSA", 4) != 0 &&
        memcmp(buf + pos, "NPXS", 4) != 0) {
        return 0;
    }
    for (int i = 4; i < 9; i++) {
        if (!isdigit((unsigned char)buf[pos + i])) return 0;
    }
    return 1;
}

static void scan_tid_hits(const uint8_t *buf, size_t sz, const char *region_name,
                          int pid, const char *comm, int *printed_count) {
    for (size_t i = 0; i + 9 <= sz; i++) {
        if (is_tid_match(buf, sz, i)) {
            if (*printed_count < 8) {
                char tok[48];
                extract_printable_token(buf, sz, i, tok, sizeof(tok));
                rlog("  [TID_HIT] pid=%-4d comm=%-18s region=%-8s off=0x%03zx val=\"%s\"\n",
                     pid, comm[0] ? comm : "?", region_name, i, tok);
                (*printed_count)++;
            }
            i += 8;
        }
    }
}

static int check_sysent_stride(uint64_t sv_table, int32_t sv_size, size_t stride, int *score_out) {
    static const struct {
        int num;
        int narg;
    } fixed_calls[] = {
        { 1, 1 }, /* exit */
        { 3, 3 }, /* read */
        { 4, 3 }, /* write */
        { 5, 3 }, /* open */
        { 6, 1 }, /* close */
    };
    int score = 0;
    for (size_t i = 0; i < sizeof(fixed_calls) / sizeof(fixed_calls[0]); i++) {
        int num = fixed_calls[i].num;
        if (num >= sv_size) continue;
        uint64_t ent_addr = sv_table + (uint64_t)num * (uint64_t)stride;
        uint8_t ent[0x10];
        if (safe_kread(ent_addr, ent, sizeof(ent)) != 0) return -1;
        int32_t sy_narg = 0;
        uint64_t sy_call = 0;
        memcpy(&sy_narg, ent + 0x00, 4);
        memcpy(&sy_call, ent + 0x08, 8);
        if (sy_narg == fixed_calls[i].narg && is_ktext_ptr_val(sy_call)) {
            score++;
        }
    }
    if (score_out) *score_out = score;
    return 0;
}

static int is_valid_sysentvec(uint64_t cand, int32_t *sv_size_out, uint64_t *sv_table_out,
                              uint32_t *sv_mask_out, char *sv_name_out, size_t sv_name_sz) {
    if (!is_kdata_ptr(cand) || (cand & 0x7ULL) != 0) return 0;
    uint8_t sv_hdr[0x70];
    if (safe_kread(cand, sv_hdr, sizeof(sv_hdr)) != 0) return 0;
    int32_t sv_size = 0;
    uint64_t sv_table = 0;
    uint32_t sv_mask = 0;
    uint64_t sv_name_ptr = 0;
    memcpy(&sv_size, sv_hdr + 0x00, 4);
    memcpy(&sv_table, sv_hdr + 0x08, 8);
    memcpy(&sv_mask, sv_hdr + 0x10, 4);
    memcpy(&sv_name_ptr, sv_hdr + 0x60, 8);

    if (sv_size < 400 || sv_size > 1000) return 0;
    if (!is_kdata_ptr(sv_table) || (sv_table & 0x7ULL) != 0) return 0;

    int score = 0;
    if (check_sysent_stride(sv_table, sv_size, 0x30, &score) != 0 || score < 4) {
        return 0;
    }

    if (sv_size_out) *sv_size_out = sv_size;
    if (sv_table_out) *sv_table_out = sv_table;
    if (sv_mask_out) *sv_mask_out = sv_mask;
    if (sv_name_out && sv_name_sz > 0) {
        sv_name_out[0] = '\0';
        (void)safe_read_cstr(sv_name_ptr, sv_name_out, sv_name_sz);
    }
    return 1;
}

static void inspect_sv_table_pte(uint64_t sv_table, uint32_t fw_ver) {
    if ((fw_ver >> 16) != 0x550U) {
        rlog("  [PTE] skipped (fw=0x%x, major_minor=0x%x != 0x550); sv_table region=%s\n",
             fw_ver, fw_ver >> 16, kregion_label(sv_table));
        return;
    }
    uint64_t pmap_addr = g_kdata_base + KPMAP_STORE_OFF_550;
    FlatPmap pmap;
    memset(&pmap, 0, sizeof(pmap));
    if (safe_kread(pmap_addr, &pmap, sizeof(pmap)) != 0) {
        rlog("  [PTE] safe_kread(kernel_pmap_store=0x%llx) failed; sv_table confirmed in .data\n",
             (unsigned long long)pmap_addr);
        return;
    }
    if (pmap.pm_pml4 == 0 || pmap.pm_cr3 == 0 || pmap.pm_pml4 <= pmap.pm_cr3) {
        rlog("  [PTE] invalid pmap (pml4=0x%llx cr3=0x%llx); sv_table confirmed in .data\n",
             (unsigned long long)pmap.pm_pml4, (unsigned long long)pmap.pm_cr3);
        return;
    }
    uint64_t dmap_base = pmap.pm_pml4 - pmap.pm_cr3;
    if (!is_canonical_kernel(dmap_base) || overlaps_ktext(dmap_base, 8) ||
        (dmap_base & KPTE_PAGE_MASK) != 0 ||
        (pmap.pm_cr3 & KPTE_PAGE_MASK) != 0 || pmap.pm_cr3 >= MAX_PHYS_ADDR_SANITY) {
        rlog("  [PTE] pmap sanity rejected (dmap=0x%llx cr3=0x%llx); sv_table confirmed in .data\n",
             (unsigned long long)dmap_base, (unsigned long long)pmap.pm_cr3);
        return;
    }

    rlog("  [PTE] kernel_pmap_store=0x%llx pml4=0x%llx cr3=0x%llx dmap=0x%llx\n",
         (unsigned long long)pmap_addr,
         (unsigned long long)pmap.pm_pml4,
         (unsigned long long)pmap.pm_cr3,
         (unsigned long long)dmap_base);

    uint64_t table_phys = pmap.pm_cr3;
    for (int level = 0; level < 4; level++) {
        int shift = 39 - (level * 9);
        uint64_t idx = (sv_table >> shift) & 0x1FFULL;
        if (table_phys >= MAX_PHYS_ADDR_SANITY) {
            rlog("  [PTE] level %d table_phys out of sanity range (0x%llx)\n",
                 level, (unsigned long long)table_phys);
            return;
        }
        uint64_t pte_addr = dmap_base + (table_phys & KPTE_ADDR_MASK) + idx * 8ULL;
        uint64_t entry = 0;
        if ((pte_addr & 0x7ULL) != 0 || safe_kread(pte_addr, &entry, sizeof(entry)) != 0) {
            rlog("  [PTE] level %d safe_kread(0x%llx) failed\n", level, (unsigned long long)pte_addr);
            return;
        }
        int is_leaf = ((level == 1 || level == 2) && (entry & KPTE_PS)) || (level == 3);
        rlog("  [PTE] L%d idx=%3llu addr=0x%llx entry=0x%016llx P=%d RW=%d US=%d PS=%d XO=%d NX=%d%s\n",
             level,
             (unsigned long long)idx,
             (unsigned long long)pte_addr,
             (unsigned long long)entry,
             (int)((entry & KPTE_PRESENT) ? 1 : 0),
             (int)((entry & KPTE_RW) ? 1 : 0),
             (int)((entry & KPTE_US) ? 1 : 0),
             (int)((entry & KPTE_PS) ? 1 : 0),
             (int)((entry & KPTE_XO) ? 1 : 0),
             (int)((entry & KPTE_NX) ? 1 : 0),
             is_leaf ? " [LEAF]" : "");
        if (!(entry & KPTE_PRESENT)) {
            rlog("  [PTE] entry not present at level %d\n", level);
            return;
        }
        if (is_leaf) {
            uint64_t page_sz = (level == 1) ? (1ULL << 30) : ((level == 2) ? (1ULL << 21) : (1ULL << 12));
            uint64_t pa = (entry & KPTE_ADDR_MASK) | (sv_table & (page_sz - 1ULL));
            rlog("  [PTE] RESULT: phys=0x%llx page_sz=0x%llx P=%d RW=%d NX=%d XO=%d\n",
                 (unsigned long long)pa,
                 (unsigned long long)page_sz,
                 (int)((entry & KPTE_PRESENT) ? 1 : 0),
                 (int)((entry & KPTE_RW) ? 1 : 0),
                 (int)((entry & KPTE_NX) ? 1 : 0),
                 (int)((entry & KPTE_XO) ? 1 : 0));
            return;
        }
        table_phys = entry & KPTE_ADDR_MASK;
    }
}

static void dump_sysent_candidate_table(uint64_t sv_table, int32_t sv_size, uint32_t fw_ver) {
    static const size_t cand_strides[] = { 0x30, 0x38, 0x28, 0x40 };
    size_t best_stride = 0x30;
    int best_score = -1;
    for (size_t k = 0; k < sizeof(cand_strides) / sizeof(cand_strides[0]); k++) {
        int sc = 0;
        if (check_sysent_stride(sv_table, sv_size, cand_strides[k], &sc) == 0) {
            rlog("  stride_check stride=0x%zx score=%d/5\n", cand_strides[k], sc);
            if (sc > best_score) {
                best_score = sc;
                best_stride = cand_strides[k];
            }
        }
    }
    rlog("  selected_stride=0x%zx (score=%d/5)\n", best_stride, best_score);
    if (best_score < 2) return;

    static const struct {
        int num;
        const char *name;
    } key_calls[] = {
        { 1,   "SYS_exit"    },
        { 3,   "SYS_read"    },
        { 4,   "SYS_write"   },
        { 5,   "SYS_open"    },
        { 6,   "SYS_close"   },
        { 188, "SYS_stat"    },
        { 493, "SYS_fstatat" },
        { 499, "SYS_openat"  },
    };
    for (size_t k = 0; k < sizeof(key_calls) / sizeof(key_calls[0]); k++) {
        int num = key_calls[k].num;
        if (num >= sv_size) continue;
        uint64_t ent_addr = sv_table + (uint64_t)num * (uint64_t)best_stride;
        uint8_t ent[0x30];
        memset(ent, 0, sizeof(ent));
        if (safe_kread(ent_addr, ent, sizeof(ent)) == 0) {
            int32_t sy_narg = 0;
            uint64_t sy_call = 0;
            uint32_t sy_flags = 0;
            uint32_t sy_thrcnt = 0;
            memcpy(&sy_narg, ent + 0x00, 4);
            memcpy(&sy_call, ent + 0x08, 8);
            memcpy(&sy_flags, ent + 0x28, 4);
            memcpy(&sy_thrcnt, ent + 0x2C, 4);
            int64_t text_off = is_ktext_ptr_val(sy_call) ? (int64_t)(sy_call - g_ktext_base) : -1;
            rlog("  [%3d] %-12s narg=%d sy_call=0x%llx (TEXT_BASE + 0x%llx) flags=0x%x thrcnt=%u\n",
                 num, key_calls[k].name, sy_narg,
                 (unsigned long long)sy_call,
                 (unsigned long long)(text_off >= 0 ? (uint64_t)text_off : 0ULL),
                 sy_flags, sy_thrcnt);
        } else {
            rlog("  [%3d] %-12s safe_kread(0x%llx) FAILED\n",
                 num, key_calls[k].name, (unsigned long long)ent_addr);
        }
    }

    inspect_sv_table_pte(sv_table, fw_ver);
}

static void add_unique_ptr(uint64_t *arr, int *cnt, int max_cnt, uint64_t ptr) {
    if (!ptr) return;
    for (int i = 0; i < *cnt; i++) {
        if (arr[i] == ptr) return;
    }
    if (*cnt < max_cnt) {
        arr[(*cnt)++] = ptr;
    }
}

static void run_differential_sysent_finder(
    const ProcSnap *shellcore,
    const ProcSnap *syscore,
    const ProcSnap *cusa,
    const ProcSnap *ppsa,
    uint32_t fw_ver
) {
    rlog("\n--- DIFFERENTIAL p_sysent FINDER ---\n");
    rlog("  snap SceShellCore : valid=%d pid=%d read=0x%zx comm=\"%s\" tid=\"%s\"\n",
         shellcore->valid, shellcore->pid, shellcore->read_len, shellcore->comm, shellcore->tid);
    rlog("  snap SceSysCore   : valid=%d pid=%d read=0x%zx comm=\"%s\" tid=\"%s\"\n",
         syscore->valid, syscore->pid, syscore->read_len, syscore->comm, syscore->tid);
    rlog("  snap CUSA* game   : valid=%d pid=%d read=0x%zx comm=\"%s\" tid=\"%s\"\n",
         cusa->valid, cusa->pid, cusa->read_len, cusa->comm, cusa->tid);
    rlog("  snap PPSA* game   : valid=%d pid=%d read=0x%zx comm=\"%s\" tid=\"%s\"\n",
         ppsa->valid, ppsa->pid, ppsa->read_len, ppsa->comm, ppsa->tid);

    if (!shellcore->valid || !syscore->valid) {
        rlog("  [WARN] missing SceShellCore or SceSysCore snapshot; cannot run full diff.\n");
        return;
    }

    const ProcSnap *game = cusa->valid ? cusa : (ppsa->valid ? ppsa : NULL);
    size_t min_len = shellcore->read_len;
    if (syscore->read_len < min_len) min_len = syscore->read_len;
    if (game && game->read_len < min_len) min_len = game->read_len;

    uint64_t uniq_ptrs[MAX_DIFF_PTRS];
    int n_uniq = 0;

    for (size_t off = 0; off + 8 <= min_len; off += 8) {
        uint64_t p_sc = 0, p_sy = 0, p_gm = 0, p_pp = 0;
        memcpy(&p_sc, shellcore->buf + off, 8);
        memcpy(&p_sy, syscore->buf + off, 8);
        if (game) memcpy(&p_gm, game->buf + off, 8);
        if (ppsa->valid && off + 8 <= ppsa->read_len) memcpy(&p_pp, ppsa->buf + off, 8);

        int sc_s = is_kstatic_data_ptr(p_sc);
        int sy_s = is_kstatic_data_ptr(p_sy);
        int gm_s = game ? is_kstatic_data_ptr(p_gm) : 0;
        int pp_s = (ppsa->valid && off + 8 <= ppsa->read_len) ? is_kstatic_data_ptr(p_pp) : 0;
        if (!sc_s && !sy_s && !gm_s && !pp_s) continue;

        int diff_match = (sc_s && sy_s && p_sc == p_sy && game && gm_s && p_sc != p_gm);
        if (diff_match) {
            rlog("  [DIFF_MATCH] off=0x%03zx SC=0x%llx(+0x%llx) SY=0x%llx(+0x%llx) %s=0x%llx(+0x%llx)\n",
                 off,
                 (unsigned long long)p_sc, (unsigned long long)(p_sc - g_kdata_base),
                 (unsigned long long)p_sy, (unsigned long long)(p_sy - g_kdata_base),
                 cusa->valid ? "CUSA" : "PPSA",
                 (unsigned long long)p_gm, (unsigned long long)(p_gm - g_kdata_base));
            add_unique_ptr(uniq_ptrs, &n_uniq, MAX_DIFF_PTRS, p_sc);
            add_unique_ptr(uniq_ptrs, &n_uniq, MAX_DIFF_PTRS, p_gm);
            if (pp_s && game != ppsa) add_unique_ptr(uniq_ptrs, &n_uniq, MAX_DIFF_PTRS, p_pp);
        } else if (sc_s && sy_s && p_sc == p_sy && (!game || !gm_s)) {
            rlog("  [SYS_EQUAL ] off=0x%03zx SC=SY=0x%llx(+0x%llx) GAME=0x%llx\n",
                 off,
                 (unsigned long long)p_sc, (unsigned long long)(p_sc - g_kdata_base),
                 (unsigned long long)p_gm);
        } else if (sc_s || sy_s || gm_s) {
            rlog("  [DATA_PTR  ] off=0x%03zx SC=0x%llx SY=0x%llx GAME=0x%llx\n",
                 off,
                 (unsigned long long)p_sc,
                 (unsigned long long)p_sy,
                 (unsigned long long)p_gm);
            if (sc_s && sy_s && p_sc != p_sy) {
                add_unique_ptr(uniq_ptrs, &n_uniq, MAX_DIFF_PTRS, p_sc);
                add_unique_ptr(uniq_ptrs, &n_uniq, MAX_DIFF_PTRS, p_sy);
            }
            if (gm_s && p_gm != p_sc) {
                add_unique_ptr(uniq_ptrs, &n_uniq, MAX_DIFF_PTRS, p_gm);
            }
        }
    }

    rlog("\n--- UNIQUE DIFF CANDIDATE STRUCTS: %d (max %d) ---\n", n_uniq, MAX_DIFF_PTRS);
    for (int i = 0; i < n_uniq; i++) {
        uint64_t ptr = uniq_ptrs[i];
        uint8_t dump[0x80];
        memset(dump, 0, sizeof(dump));
        rlog("\n[CAND #%d] addr=0x%llx (%s, DATA_BASE + 0x%llx)\n",
             i,
             (unsigned long long)ptr,
             kregion_label(ptr),
             (unsigned long long)(ptr >= g_kdata_base ? ptr - g_kdata_base : 0ULL));
        if (safe_kread(ptr, dump, sizeof(dump)) != 0) {
            rlog("  safe_kread FAILED (krc=%d errno=%d)\n", g_last_kread_rc, g_last_kread_errno);
            continue;
        }
        int matched_tbl = 0;
        for (int q = 0; q < 16; q++) {
            uint64_t val = 0;
            memcpy(&val, dump + (size_t)q * 8, 8);
            char cstr[48];
            cstr[0] = '\0';
            int has_str = 0;
            if (is_kstatic_data_ptr(val) && safe_read_cstr(val, cstr, sizeof(cstr)) == 0) {
                has_str = 1;
            }
            if (has_str) {
                rlog("  +0x%02x: 0x%016llx  -> \"%s\"\n", q * 8, (unsigned long long)val, cstr);
            } else {
                rlog("  +0x%02x: 0x%016llx\n", q * 8, (unsigned long long)val);
            }
        }

        /* Probe for (sv_size in [200,2000], sv_table >= DATA_BASE) at +0x00/+0x08 first, then nearby */
        for (size_t sz_off = 0; sz_off + 16 <= sizeof(dump) && !matched_tbl; sz_off += 8) {
            int32_t sv_size = 0;
            uint64_t sv_table = 0;
            memcpy(&sv_size, dump + sz_off, 4);
            memcpy(&sv_table, dump + sz_off + 8, 8);
            if (sv_size >= 200 && sv_size <= 2000 &&
                sv_table >= g_kdata_base && is_kdata_ptr(sv_table) && (sv_table & 0x7ULL) == 0) {
                int sc30 = 0, sc38 = 0;
                (void)check_sysent_stride(sv_table, sv_size, 0x30, &sc30);
                (void)check_sysent_stride(sv_table, sv_size, 0x38, &sc38);
                if (sc30 >= 2 || sc38 >= 2) {
                    rlog("  ==> POSSIBLE sysentvec at +0x%02zx: sv_size=%d sv_table=0x%llx (DATA_BASE + 0x%llx)\n",
                         sz_off, sv_size, (unsigned long long)sv_table,
                         (unsigned long long)(sv_table - g_kdata_base));
                    dump_sysent_candidate_table(sv_table, sv_size, fw_ver);
                    matched_tbl = 1;
                }
            }
        }
    }
}

static void inspect_known_550_sysentvecs(uint32_t fw_ver) {
    static const struct {
        const char *label;
        uint64_t sv_off;
        uint64_t expected_tbl_off;
    } known_svs[] = {
        { "Native SELF (PS5)", 0xe00be8ULL, 0x1b2210ULL },
        { "PS4 SELF (PS4)",    0xe00d60ULL, 0x1a9c60ULL },
    };

    rlog("\n--- KNOWN FW 5.50 SYSENTVEC & CANONICAL sv_table CHECK ---\n");
    if ((fw_ver >> 16) != 0x550U) {
        rlog("  skipped (fw=0x%x != 0x550xxxx)\n", fw_ver);
        return;
    }

    for (size_t i = 0; i < sizeof(known_svs) / sizeof(known_svs[0]); i++) {
        uint64_t sv_addr = g_kdata_base + known_svs[i].sv_off;
        uint8_t hdr[0x70];
        memset(hdr, 0, sizeof(hdr));
        rlog("\n[550_SV #%zu] %s @ 0x%llx (DATA_BASE + 0x%llx)\n",
             i, known_svs[i].label,
             (unsigned long long)sv_addr,
             (unsigned long long)known_svs[i].sv_off);
        if (safe_kread(sv_addr, hdr, sizeof(hdr)) != 0) {
            rlog("  safe_kread(sv_addr) FAILED (krc=%d errno=%d)\n",
                 g_last_kread_rc, g_last_kread_errno);
            continue;
        }
        int32_t sv_size = 0;
        uint64_t raw_tbl = 0;
        uint64_t sv_name_ptr = 0;
        memcpy(&sv_size, hdr + 0x00, 4);
        memcpy(&raw_tbl, hdr + 0x08, 8);
        memcpy(&sv_name_ptr, hdr + 0x60, 8);
        uint64_t canon_tbl = canonicalize_kptr(raw_tbl);
        uint16_t tag = (uint16_t)(raw_tbl >> 48);
        char sv_name[64];
        sv_name[0] = '\0';
        (void)safe_read_cstr(canonicalize_kptr(sv_name_ptr), sv_name, sizeof(sv_name));
        rlog("  sv_size=0x%x (%d) sv_name=\"%s\"\n", sv_size, sv_size, sv_name);
        rlog("  raw_sv_table=0x%016llx (tag=0x%04x) -> canonical=0x%016llx (DATA_BASE + 0x%llx, expected +0x%llx)\n",
             (unsigned long long)raw_tbl,
             (unsigned)tag,
             (unsigned long long)canon_tbl,
             (unsigned long long)(canon_tbl >= g_kdata_base ? canon_tbl - g_kdata_base : 0ULL),
             (unsigned long long)known_svs[i].expected_tbl_off);

        if (sv_size >= 200 && sv_size <= 2000 && is_kstatic_data_ptr(canon_tbl) && (canon_tbl & 0x7ULL) == 0) {
            dump_sysent_candidate_table(canon_tbl, sv_size, fw_ver);
        } else {
            rlog("  [WARN] canonical sv_table failed sanity check\n");
        }
    }

    uint64_t ref_data_addr = g_kdata_base + 0xe00be8ULL;
    rlog("\n[PTE_REF] Writable .data reference page @ 0x%llx (DATA_BASE + 0xe00be8)\n",
         (unsigned long long)ref_data_addr);
    inspect_sv_table_pte(ref_data_addr, fw_ver);
}

int main(void) {
    g_report_fp = fopen(REPORT_PATH, "w");

    uint32_t fw_ver = kernel_get_fw_version();
    g_kdata_base = (uint64_t)KERNEL_ADDRESS_DATA_BASE;
    g_ktext_base = (uint64_t)KERNEL_ADDRESS_TEXT_BASE;

    rlog("=== kprobe_550 (READ-ONLY, ZERO WRITES, XOM-SAFE) ===\n");
    rlog("fw_ver             : 0x%x\n", fw_ver);
    rlog("DATA_BASE          : 0x%llx\n", (unsigned long long)g_kdata_base);
    rlog("TEXT_BASE          : 0x%llx (DATA_BASE - 0x%llx)\n",
         (unsigned long long)g_ktext_base,
         (unsigned long long)(g_kdata_base >= g_ktext_base ? g_kdata_base - g_ktext_base : 0));
    rlog("ALLPROC            : 0x%llx (DATA_BASE + 0x%llx)\n",
         (unsigned long long)KERNEL_ADDRESS_ALLPROC,
         (unsigned long long)((uint64_t)KERNEL_ADDRESS_ALLPROC - g_kdata_base));
    rlog("ROOTVNODE          : 0x%llx (DATA_BASE + 0x%llx)\n",
         (unsigned long long)KERNEL_ADDRESS_ROOTVNODE,
         (unsigned long long)((uint64_t)KERNEL_ADDRESS_ROOTVNODE - g_kdata_base));
    rlog("SECURITY_FLAGS     : 0x%llx (DATA_BASE + 0x%llx)\n",
         (unsigned long long)KERNEL_ADDRESS_SECURITY_FLAGS,
         (unsigned long long)((uint64_t)KERNEL_ADDRESS_SECURITY_FLAGS - g_kdata_base));
    rlog("BUS_DATA_DEVICES   : 0x%llx (DATA_BASE + 0x%llx)\n",
         (unsigned long long)KERNEL_ADDRESS_BUS_DATA_DEVICES,
         (unsigned long long)((uint64_t)KERNEL_ADDRESS_BUS_DATA_DEVICES - g_kdata_base));
    rlog("OFF_VMSPACE_PMAP   : 0x%llx\n", (unsigned long long)KERNEL_OFFSET_VMSPACE_VM_PMAP);
    rlog("OFF_PROC (ucred/fd/pid/vmspace): 0x%x / 0x%x / 0x%x / 0x%x\n",
         OFF_PROC_P_UCRED, OFF_PROC_P_FD, OFF_PROC_P_PID, OFF_PROC_P_VMSPACE);
    rlog("OFF_FILEDESC (rdir/jdir)       : 0x%x / 0x%x\n", OFF_FD_RDIR, OFF_FD_JDIR);
    rlog("===================================================\n");

    if (!is_canonical_kernel(g_kdata_base) || g_kdata_base <= g_ktext_base) {
        rlog("FATAL: invalid kernel bases; aborting safely.\n");
        if (g_report_fp) fclose(g_report_fp);
        return 1;
    }

    uint64_t rootvnode_val = 0;
    if (safe_kread((uint64_t)KERNEL_ADDRESS_ROOTVNODE, &rootvnode_val, 8) == 0) {
        rlog("*(ROOTVNODE)       : 0x%llx\n", (unsigned long long)rootvnode_val);
    }

    uint64_t cur = 0;
    int allproc_rc = safe_kread((uint64_t)KERNEL_ADDRESS_ALLPROC, &cur, sizeof(cur));
    if (allproc_rc != 0 || !is_kdata_ptr(cur)) {
        rlog("FATAL: failed reading ALLPROC head (cur=0x%llx rc=%d krc=%d errno=%d)\n",
             (unsigned long long)cur, allproc_rc, g_last_kread_rc, g_last_kread_errno);
        if (g_report_fp) fclose(g_report_fp);
        return 1;
    }
    rlog("*(ALLPROC)         : 0x%llx (%s)\n", (unsigned long long)cur, kregion_label(cur));

    static const char *known_comms[] = {
        "SceShellCore",
        "SceShellUI",
        "SceSysCore",
        "arabi_hub",
        "kprobe_550",
        "eboot.bin",
        "elfldr",
    };

    uint64_t seen[MAX_PROCS];
    int n_procs = 0;
    DiscoveredSv svs[MAX_UNIQUE_SV];
    int n_svs = 0;
    OffStat comm_stats[MAX_COMM_HITS];
    int n_comm_stats = 0;
    OffStat sysent_off_stats[MAX_SYSENT_OFF_HITS];
    int n_sysent_off_stats = 0;
    int tid_hits_printed = 0;

    uint8_t pbuf[PROC_DUMP_SIZE];
    uint8_t ubuf[UCRED_DUMP_SIZE];
    uint8_t fbuf[FD_DUMP_SIZE];
    uint8_t prbuf[PRISON_DUMP_SIZE];

    static ProcSnap snap_shellcore, snap_syscore, snap_cusa, snap_ppsa;
    memset(&snap_shellcore, 0, sizeof(snap_shellcore));
    memset(&snap_syscore, 0, sizeof(snap_syscore));
    memset(&snap_cusa, 0, sizeof(snap_cusa));
    memset(&snap_ppsa, 0, sizeof(snap_ppsa));

    rlog("\n--- PROCESS WALK (max %d, cycle-guarded) ---\n", MAX_PROCS);
    while (cur != 0 && n_procs < MAX_PROCS) {
        if (!is_kdata_ptr(cur)) {
            rlog("[STOP] non-data proc ptr 0x%llx at idx=%d\n", (unsigned long long)cur, n_procs);
            break;
        }
        int cycle = 0;
        for (int s = 0; s < n_procs; s++) {
            if (seen[s] == cur) {
                cycle = 1;
                break;
            }
        }
        if (cycle) {
            rlog("[STOP] cycle detected at proc=0x%llx (idx=%d)\n", (unsigned long long)cur, n_procs);
            break;
        }
        seen[n_procs++] = cur;

        int chunk_err = 0;
        size_t pread = safe_kread_chunked(cur, pbuf, sizeof(pbuf), 0x100, &chunk_err);
        if (chunk_err) {
            rlog("[WARN] partial proc read proc=0x%llx idx=%d read=0x%zx/0x%zx (krc=%d errno=%d)\n",
                 (unsigned long long)cur, n_procs - 1, pread, sizeof(pbuf),
                 g_last_kread_rc, g_last_kread_errno);
        }
        if (pread < 0x100) {
            rlog("[STOP] cannot read first 0x100 bytes of proc=0x%llx at idx=%d\n",
                 (unsigned long long)cur, n_procs - 1);
            break;
        }

        uint64_t next = 0, p_ucred = 0, p_fd = 0;
        int32_t p_pid = -1;
        memcpy(&next, pbuf + 0x00, 8);
        if (pread >= OFF_PROC_P_UCRED + 8) memcpy(&p_ucred, pbuf + OFF_PROC_P_UCRED, 8);
        if (pread >= OFF_PROC_P_FD + 8) memcpy(&p_fd, pbuf + OFF_PROC_P_FD, 8);
        if (pread >= OFF_PROC_P_PID + 4) memcpy(&p_pid, pbuf + OFF_PROC_P_PID, 4);

        char found_comm[32] = "";
        for (size_t ci = 0; ci < sizeof(known_comms) / sizeof(known_comms[0]); ci++) {
            const char *needle = known_comms[ci];
            size_t nlen = strlen(needle);
            for (size_t off = 0; off + nlen + 1 <= pread; off++) {
                if (memcmp(pbuf + off, needle, nlen) == 0 &&
                    (pbuf[off + nlen] == '\0' || pbuf[off + nlen] == '.')) {
                    record_off_stat(comm_stats, &n_comm_stats, MAX_COMM_HITS, off, needle);
                    if (!found_comm[0]) {
                        extract_printable_token(pbuf, pread, off, found_comm, sizeof(found_comm));
                    }
                    break;
                }
            }
        }

        uint64_t cr_sceAuthId = 0, cr_prison = 0;
        uint32_t cr_uid = 0;
        int have_ucred = 0;
        size_t uread = 0;
        if (is_kdata_ptr(p_ucred)) {
            int uerr = 0;
            uread = safe_kread_chunked(p_ucred, ubuf, sizeof(ubuf), 0x100, &uerr);
            if (uread >= 0x60) {
                have_ucred = 1;
                memcpy(&cr_uid, ubuf + OFF_UCRED_CR_UID, 4);
                memcpy(&cr_prison, ubuf + OFF_UCRED_CR_PRISON, 8);
                memcpy(&cr_sceAuthId, ubuf + OFF_UCRED_CR_SCEAUTHID, 8);
            }
        }

        uint64_t fd_rdir = 0, fd_jdir = 0;
        if (is_kdata_ptr(p_fd) && safe_kread(p_fd, fbuf, sizeof(fbuf)) == 0) {
            memcpy(&fd_rdir, fbuf + OFF_FD_RDIR, 8);
            memcpy(&fd_jdir, fbuf + OFF_FD_JDIR, 8);
        }

        /* Scan for p_sysent candidates inside struct proc */
        for (size_t off = 0; off + 8 <= pread; off += 8) {
            uint64_t cand = 0;
            memcpy(&cand, pbuf + off, 8);
            if (!is_kdata_ptr(cand) || (cand & 0x7ULL) != 0) continue;
            int32_t sv_size = 0;
            uint64_t sv_table = 0;
            uint32_t sv_mask = 0;
            char sv_name[64];
            if (!is_valid_sysentvec(cand, &sv_size, &sv_table, &sv_mask, sv_name, sizeof(sv_name))) {
                continue;
            }
            record_off_stat(sysent_off_stats, &n_sysent_off_stats, MAX_SYSENT_OFF_HITS, off, sv_name);
            int found_sv = 0;
            for (int si = 0; si < n_svs; si++) {
                if (svs[si].sv_addr == cand) {
                    svs[si].seen_count++;
                    found_sv = 1;
                    break;
                }
            }
            if (!found_sv && n_svs < MAX_UNIQUE_SV) {
                svs[n_svs].sv_addr = cand;
                svs[n_svs].sv_size = sv_size;
                svs[n_svs].sv_table = sv_table;
                svs[n_svs].sv_mask = sv_mask;
                snprintf(svs[n_svs].sv_name, sizeof(svs[n_svs].sv_name), "%s", sv_name);
                svs[n_svs].seen_count = 1;
                svs[n_svs].first_pid = p_pid;
                svs[n_svs].p_sysent_off = (uint64_t)off;
                snprintf(svs[n_svs].first_comm, sizeof(svs[n_svs].first_comm), "%s", found_comm);
                n_svs++;
            }
        }

        /* Scan for CUSA / PPSA / NPXS inside proc, ucred, cr_prison */
        int proc_has_tid = 0;
        for (size_t i = 0; i + 9 <= pread; i++) {
            if (is_tid_match(pbuf, pread, i)) { proc_has_tid = 1; break; }
        }
        int ucred_has_tid = 0;
        if (have_ucred) {
            for (size_t i = 0; i + 9 <= uread; i++) {
                if (is_tid_match(ubuf, uread, i)) { ucred_has_tid = 1; break; }
            }
        }
        int have_prison = 0, prison_has_tid = 0;
        size_t prread = 0;
        if (have_ucred && is_kdata_ptr(cr_prison)) {
            int prerr = 0;
            prread = safe_kread_chunked(cr_prison, prbuf, sizeof(prbuf), 0x100, &prerr);
            if (prread > 0) {
                have_prison = 1;
                for (size_t i = 0; i + 9 <= prread; i++) {
                    if (is_tid_match(prbuf, prread, i)) { prison_has_tid = 1; break; }
                }
            }
        }

        int interesting = (found_comm[0] != '\0') || proc_has_tid || ucred_has_tid || prison_has_tid;
        if (interesting) {
            rlog("pid=%-4d comm=%-18s ucred=0x%llx uid=%u auth=0x%016llx fd=0x%llx rdir=0x%llx jdir=0x%llx\n",
                 p_pid,
                 found_comm[0] ? found_comm : "(tid_match)",
                 (unsigned long long)p_ucred,
                 cr_uid,
                 (unsigned long long)cr_sceAuthId,
                 (unsigned long long)p_fd,
                 (unsigned long long)fd_rdir,
                 (unsigned long long)fd_jdir);
        }
        if (proc_has_tid) scan_tid_hits(pbuf, pread, "proc", p_pid, found_comm, &tid_hits_printed);
        if (ucred_has_tid) scan_tid_hits(ubuf, uread, "ucred", p_pid, found_comm, &tid_hits_printed);
        if (have_prison && prison_has_tid) scan_tid_hits(prbuf, prread, "prison", p_pid, found_comm, &tid_hits_printed);

        /* Extract Title ID from confirmed offset proc+0x470 */
        char tid470[16] = "";
        if (pread >= OFF_PROC_TITLE_ID + 9 && is_tid_match(pbuf, pread, OFF_PROC_TITLE_ID)) {
            memcpy(tid470, pbuf + OFF_PROC_TITLE_ID, 9);
            tid470[9] = '\0';
        }
        /* Capture snapshots for differential p_sysent finder */
        if (!snap_shellcore.valid && strcmp(found_comm, "SceShellCore") == 0) {
            snap_shellcore.valid = 1;
            snap_shellcore.pid = p_pid;
            snap_shellcore.read_len = pread;
            snprintf(snap_shellcore.comm, sizeof(snap_shellcore.comm), "%s", found_comm);
            snprintf(snap_shellcore.tid, sizeof(snap_shellcore.tid), "%s", tid470);
            memcpy(snap_shellcore.buf, pbuf, pread);
        }
        if (!snap_syscore.valid &&
            (strcmp(found_comm, "SceSysCore.elf") == 0 || strcmp(found_comm, "SceSysCore") == 0)) {
            snap_syscore.valid = 1;
            snap_syscore.pid = p_pid;
            snap_syscore.read_len = pread;
            snprintf(snap_syscore.comm, sizeof(snap_syscore.comm), "%s", found_comm);
            snprintf(snap_syscore.tid, sizeof(snap_syscore.tid), "%s", tid470);
            memcpy(snap_syscore.buf, pbuf, pread);
        }
        if (!snap_cusa.valid && strncmp(tid470, "CUSA", 4) == 0) {
            snap_cusa.valid = 1;
            snap_cusa.pid = p_pid;
            snap_cusa.read_len = pread;
            snprintf(snap_cusa.comm, sizeof(snap_cusa.comm), "%s", found_comm);
            snprintf(snap_cusa.tid, sizeof(snap_cusa.tid), "%s", tid470);
            memcpy(snap_cusa.buf, pbuf, pread);
        }
        if (!snap_ppsa.valid && strncmp(tid470, "PPSA", 4) == 0) {
            snap_ppsa.valid = 1;
            snap_ppsa.pid = p_pid;
            snap_ppsa.read_len = pread;
            snprintf(snap_ppsa.comm, sizeof(snap_ppsa.comm), "%s", found_comm);
            snprintf(snap_ppsa.tid, sizeof(snap_ppsa.tid), "%s", tid470);
            memcpy(snap_ppsa.buf, pbuf, pread);
        }

        cur = next;
    }

    rlog("\nTotal processes walked: %d\n", n_procs);

    rlog("\n--- AUTO-DISCOVERED p_comm OFFSETS ---\n");
    if (n_comm_stats == 0) {
        rlog("  (none matched known names)\n");
    } else {
        for (int i = 0; i < n_comm_stats; i++) {
            rlog("  off=0x%03zx count=%-3d sample=\"%s\"\n",
                 comm_stats[i].offset, comm_stats[i].count, comm_stats[i].sample);
        }
    }

    rlog("\n--- AUTO-DISCOVERED p_sysent OFFSETS ---\n");
    if (n_sysent_off_stats == 0) {
        rlog("  (none discovered)\n");
    } else {
        for (int i = 0; i < n_sysent_off_stats; i++) {
            rlog("  off=0x%03zx count=%-3d sample_sv_name=\"%s\"\n",
                 sysent_off_stats[i].offset, sysent_off_stats[i].count, sysent_off_stats[i].sample);
        }
    }

    rlog("\n--- UNIQUE SYSENTVECS DISCOVERED: %d ---\n", n_svs);
    for (int i = 0; i < n_svs; i++) {
        DiscoveredSv *s = &svs[i];
        rlog("\n[SV #%d] addr=0x%llx (%s, DATA_BASE + 0x%llx) seen=%d first_pid=%d comm=\"%s\" p_sysent_off=0x%llx\n",
             i,
             (unsigned long long)s->sv_addr,
             kregion_label(s->sv_addr),
             (unsigned long long)(s->sv_addr - g_kdata_base),
             s->seen_count,
             s->first_pid,
             s->first_comm,
             (unsigned long long)s->p_sysent_off);
        rlog("  sv_size=%d sv_mask=0x%x sv_name=\"%s\"\n",
             s->sv_size, s->sv_mask, s->sv_name);
        rlog("  sv_table=0x%llx (%s, DATA_BASE + 0x%llx)\n",
             (unsigned long long)s->sv_table,
             kregion_label(s->sv_table),
             (unsigned long long)(s->sv_table - g_kdata_base));

        /* Verify struct sysent stride across standard candidates */
        static const size_t cand_strides[] = { 0x30, 0x28, 0x38, 0x40 };
        size_t best_stride = 0x30;
        int best_score = -1;
        for (size_t k = 0; k < sizeof(cand_strides) / sizeof(cand_strides[0]); k++) {
            int sc = 0;
            if (check_sysent_stride(s->sv_table, s->sv_size, cand_strides[k], &sc) == 0) {
                rlog("  stride_check stride=0x%zx score=%d/5\n", cand_strides[k], sc);
                if (sc > best_score) {
                    best_score = sc;
                    best_stride = cand_strides[k];
                }
            }
        }
        rlog("  selected_stride=0x%zx (score=%d/5)\n", best_stride, best_score);

        /* Print sy_narg & sy_call (NEVER dereference sy_call!) for key syscalls */
        static const struct {
            int num;
            const char *name;
        } key_calls[] = {
            { 1,   "SYS_exit"    },
            { 3,   "SYS_read"    },
            { 4,   "SYS_write"   },
            { 5,   "SYS_open"    },
            { 6,   "SYS_close"   },
            { 188, "SYS_stat"    },
            { 493, "SYS_fstatat" },
            { 499, "SYS_openat"  },
        };
        for (size_t k = 0; k < sizeof(key_calls) / sizeof(key_calls[0]); k++) {
            int num = key_calls[k].num;
            if (num >= s->sv_size) continue;
            uint64_t ent_addr = s->sv_table + (uint64_t)num * (uint64_t)best_stride;
            uint8_t ent[0x30];
            memset(ent, 0, sizeof(ent));
            if (safe_kread(ent_addr, ent, sizeof(ent)) == 0) {
                int32_t sy_narg = 0;
                uint64_t sy_call = 0;
                uint32_t sy_flags = 0;
                uint32_t sy_thrcnt = 0;
                memcpy(&sy_narg, ent + 0x00, 4);
                memcpy(&sy_call, ent + 0x08, 8);
                memcpy(&sy_flags, ent + 0x28, 4);
                memcpy(&sy_thrcnt, ent + 0x2C, 4);
                int64_t text_off = is_ktext_ptr_val(sy_call) ? (int64_t)(sy_call - g_ktext_base) : -1;
                rlog("  [%3d] %-12s narg=%d sy_call=0x%llx (TEXT_BASE + 0x%llx) flags=0x%x thrcnt=%u\n",
                     num, key_calls[k].name, sy_narg,
                     (unsigned long long)sy_call,
                     (unsigned long long)(text_off >= 0 ? (uint64_t)text_off : 0ULL),
                     sy_flags, sy_thrcnt);
            } else {
                rlog("  [%3d] %-12s safe_kread(0x%llx) FAILED\n",
                     num, key_calls[k].name, (unsigned long long)ent_addr);
            }
        }

        inspect_sv_table_pte(s->sv_table, fw_ver);
    }

    run_differential_sysent_finder(&snap_shellcore, &snap_syscore, &snap_cusa, &snap_ppsa, fw_ver);
    inspect_known_550_sysentvecs(fw_ver);

    rlog("\n=== kprobe_550 DONE (report saved to %s) ===\n", REPORT_PATH);
    if (g_report_fp) {
        fflush(g_report_fp);
        fclose(g_report_fp);
        g_report_fp = NULL;
    }
    return 0;
}
