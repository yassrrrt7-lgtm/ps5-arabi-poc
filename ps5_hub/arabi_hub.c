/*
 * PS5 Arabi Hub v8.0 — Clean Remote Range Bridge for PS5 5.50 + ShadowMountPlus 1.7
 * ZERO unionfs loop (prevents Kernel Panic on game exit).
 * Connects outbound over raw TCP (bore.pub:PORT) to PS5 Arabi Studio on GitHub Codespaces.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>
#include <time.h>
#include <unistd.h>

#include "dashboard_html.h"

#define HTTP_PORT 8080
#define MAX_PATH_LEN 1024
#define CHUNK_BUF_SIZE (512 * 1024)
#define STREAM_CHUNK_SIZE (256 * 1024)
#define IO_TIMEOUT_MS 5000

static char g_tunnel_host[128] = "141.147.135.41";
static int g_tunnel_port = 47855;
static volatile int g_bridge_running = 1;
static volatile int g_bridge_connected = 0;
static pthread_mutex_t g_sock_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_active_sock = -1;
static char g_active_title[64] = "";
static char g_active_app0[MAX_PATH_LEN] = "";
static char g_status_msg[256] = "جاهز — جاري الاتصال التلقائي بـ 141.147.135.41:47855...";

static void wake_active_socket(void) {
    pthread_mutex_lock(&g_sock_lock);
    if (g_active_sock >= 0) {
        shutdown(g_active_sock, SHUT_RDWR);
    }
    pthread_mutex_unlock(&g_sock_lock);
}

static void mkdir_p(const char *path) {
    char tmp[MAX_PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

static int is_safe_name(const char *s) {
    if (!s || !s[0]) return 0;
    if (strstr(s, "..") != NULL) return 0;
    if (strchr(s, '/') != NULL || strchr(s, '\\') != NULL) return 0;
    return 1;
}

static int is_safe_rel_path(const char *s) {
    if (!s || !s[0]) return 0;
    if (strstr(s, "..") != NULL) return 0;
    if (strchr(s, '\\') != NULL) return 0;
    return 1;
}

static int resolve_target_root(const char *target, char *root_out, size_t root_sz) {
    if (!target || !target[0] || strcmp(target, "backport") == 0) {
        snprintf(root_out, root_sz, "/data/homebrew/backports");
        return 1;
    }
    if (strcmp(target, "kraken") == 0) {
        snprintf(root_out, root_sz, "/data/krakenmount/caches");
        return 1;
    }
    if (strcmp(target, "overlay") == 0) {
        snprintf(root_out, root_sz, "/data/arabi_overlay");
        return 1;
    }
    if (strcmp(target, "afr") == 0) {
        snprintf(root_out, root_sz, "/data/arabi_afr");
        return 1;
    }
    return 0;
}

/* ==================== Arabi-AFR v0.2 (Data-Only GOT/PLT Hook, No ptrace) ==================== */
#define AFR_MAX_PAIRS 16
#define AFR_MAX_HOOKS 64
#define AFR_STUB_SIZE 4096

static volatile int g_afr_running = 1;
static pthread_mutex_t g_afr_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_afr_hooked_pid = -1;
static char g_afr_hooked_tid[16] = "";
static int g_afr_hooks_installed = 0;
static uint64_t g_afr_stub_page = 0;
static char g_afr_last_error[128] = "";

typedef struct {
    char orig[256];
    char alt[256];
} AfrPair;

typedef struct {
    uint64_t got_addr;
    uint64_t stub_addr;
    int prot;
} AfrGotTarget;

typedef struct {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char     title_id[10];
    char     unknown2[0x3c];
} afr_app_info_t;

int sceKernelGetAppInfo(pid_t pid, afr_app_info_t *info);

typedef struct {
    char unused[45];
    char message[3075];
} afr_notify_req_t;

int sceKernelSendNotificationRequest(int device, afr_notify_req_t *req, size_t size, int blocking);

static void afr_toast(const char *msg) {
    afr_notify_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message) - 1, "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static int afr_collect_pairs(const char *base_dir, const char *rel_prefix, AfrPair *pairs, int *count, int max_pairs) {
    if (*count >= max_pairs) return 0;
    DIR *d = opendir(base_dir);
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *count < max_pairs) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full), "%s/%s", base_dir, ent->d_name);
        char rel[MAX_PATH_LEN];
        if (rel_prefix[0]) {
            snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, ent->d_name);
        } else {
            snprintf(rel, sizeof(rel), "%s", ent->d_name);
        }
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISREG(st.st_mode)) {
            int idx = *count;
            snprintf(pairs[idx].orig, sizeof(pairs[idx].orig), "/app0/%s", rel);
            snprintf(pairs[idx].alt, sizeof(pairs[idx].alt), "%s", full);
            (*count)++;
        } else if (S_ISDIR(st.st_mode)) {
            afr_collect_pairs(full, rel, pairs, count, max_pairs);
        }
    }
    closedir(d);
    return *count;
}

static pid_t afr_find_game_pid(const char *req_tid, char *tid_out, size_t tid_sz) {
    pid_t game_pid = -1;
    pid_t eboot_pid = -1;
    int mib_p[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t pbuf_sz = 0;
    if (sysctl(mib_p, 4, NULL, &pbuf_sz, NULL, 0) == 0 && pbuf_sz > 0) {
        void *pbuf = malloc(pbuf_sz);
        if (pbuf) {
            if (sysctl(mib_p, 4, pbuf, &pbuf_sz, NULL, 0) == 0) {
                for (char *ptr = (char *)pbuf; ptr < (char *)pbuf + pbuf_sz;) {
                    struct kinfo_proc *ki = (struct kinfo_proc *)ptr;
                    if (ki->ki_structsize <= 0) break;
                    ptr += ki->ki_structsize;
                    if (ki->ki_pid <= 1 || ki->ki_pid == getpid()) continue;
                    afr_app_info_t ainfo;
                    memset(&ainfo, 0, sizeof(ainfo));
                    if (sceKernelGetAppInfo(ki->ki_pid, &ainfo) == 0) {
                        int is_game = (strncmp(ainfo.title_id, "PPSA", 4) == 0 ||
                                       strncmp(ainfo.title_id, "CUSA", 4) == 0);
                        if (is_game && (!req_tid || !req_tid[0] || strncmp(ainfo.title_id, req_tid, 9) == 0)) {
                            game_pid = ki->ki_pid;
                            if (tid_out) snprintf(tid_out, tid_sz, "%.9s", ainfo.title_id);
                            break;
                        }
                    }
                    if (eboot_pid <= 0 && strcmp(ki->ki_comm, "eboot.bin") == 0) {
                        eboot_pid = ki->ki_pid;
                    }
                }
            }
            free(pbuf);
        }
    }
    if (game_pid <= 0 && eboot_pid > 0) {
        game_pid = eboot_pid;
        if (tid_out) snprintf(tid_out, tid_sz, "%s", (req_tid && req_tid[0]) ? req_tid : (g_active_title[0] ? g_active_title : "eboot.bin"));
    }
    return game_pid;
}

static int afr_make_rwx(pid_t pid, uint64_t addr, size_t len, char *err_out, size_t err_sz) {
    uint64_t page_base = addr & ~0x3FFFULL;
    uint64_t page_end = (addr + len + 0x3FFFULL) & ~0x3FFFULL;
    size_t page_sz = (size_t)(page_end - page_base);
    int r1 = kernel_mprotect(pid, (intptr_t)page_base, page_sz, 7);
    if (r1 == 0) return 0;
    int r2 = kernel_set_vmem_protection(pid, (intptr_t)page_base, page_sz, 7);
    if (r2 == 0) return 0;
    snprintf(err_out, err_sz, "mprotect(7) failed: km=%d kv=%d at 0x%llx", r1, r2, (unsigned long long)page_base);
    return -1;
}

static uint64_t afr_find_zero_cave_and_rwx(pid_t pid, uint8_t *scan_buf, char *err_out, size_t err_sz) {
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) {
        snprintf(err_out, err_sz, "KERN_PROC_VMMAP size failed");
        return 0;
    }
    void *vmbuf = malloc(vmsz);
    if (!vmbuf) {
        snprintf(err_out, err_sz, "oom vmbuf");
        return 0;
    }
    uint64_t found_addr = 0;
    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
        for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz && !found_addr;) {
            struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
            if (kve->kve_structsize <= 0) break;
            vp += kve->kve_structsize;
            int prot = kve->kve_protection;
            /* Scan tail (last 16 KB) of PROT_READ non-exec segments (RELRO / RODATA) */
            if (!((prot & KVME_PROT_READ) && !(prot & KVME_PROT_EXEC))) continue;
            uint64_t seg_sz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
            if (seg_sz < AFR_STUB_SIZE || seg_sz > 16ULL * 1024 * 1024) continue;

            size_t tail_sz = (seg_sz > 16384) ? 16384 : (size_t)seg_sz;
            uint64_t tail_va = kve->kve_end - tail_sz;
            if (mdbg_copyout(pid, (intptr_t)tail_va, scan_buf, tail_sz) != 0) continue;

            /* Search backwards for AFR_STUB_SIZE (4096) contiguous 0x00 bytes, 16-byte aligned */
            size_t zeros = 0;
            for (size_t i = tail_sz; i > 0; i--) {
                if (scan_buf[i - 1] == 0x00) {
                    zeros++;
                    if (zeros >= AFR_STUB_SIZE && (((tail_va + i - 1) & 0xFULL) == 0)) {
                        uint64_t cand = tail_va + i - 1;
                        if (afr_make_rwx(pid, cand, AFR_STUB_SIZE, err_out, err_sz) == 0) {
                            found_addr = cand;
                            break;
                        }
                    }
                } else {
                    zeros = 0;
                }
            }
        }
    }
    free(vmbuf);
    if (!found_addr && !err_out[0]) {
        snprintf(err_out, err_sz, "no 4096-byte zero cave found in RO/RW segments");
    }
    return found_addr;
}

static void afr_build_stub_page(
    uint8_t *page, uint64_t remote_base,
    uint64_t orig_open, uint64_t orig_sce_open, uint64_t orig_fopen,
    const AfrPair *pairs, int num_pairs
) {
    memset(page, 0xCC, AFR_STUB_SIZE);
    /* Layout inside 4096-byte zero cave:
     * 0x0000: stub_open (call afr_lookup; jmp [rip+SLOT_OPEN])
     * 0x0020: stub_sce_open
     * 0x0040: stub_fopen
     * 0x0060: afr_lookup
     * 0x0200: SLOT_OPEN, 0x0208: SLOT_SCE, 0x0210: SLOT_FOPEN, 0x0218: NUM_PAIRS
     * 0x0240: PAIRS[16] (16 bytes each: orig_ptr, alt_ptr) -> 256 bytes (0x240..0x33F)
     * 0x0340..0x0FFF: strings pool (3264 bytes)
     */
    const size_t OFF_STUB_OPEN = 0x0000;
    const size_t OFF_STUB_SCE  = 0x0020;
    const size_t OFF_STUB_FOPN = 0x0040;
    const size_t OFF_LOOKUP    = 0x0060;
    const size_t OFF_SLOT_OPEN = 0x0200;
    const size_t OFF_SLOT_SCE  = 0x0208;
    const size_t OFF_SLOT_FOPN = 0x0210;
    const size_t OFF_NUM_PAIRS = 0x0218;
    const size_t OFF_PAIRS     = 0x0240;
    const size_t OFF_STRINGS   = 0x0340;

    memcpy(page + OFF_SLOT_OPEN, &orig_open, 8);
    memcpy(page + OFF_SLOT_SCE,  &orig_sce_open, 8);
    memcpy(page + OFF_SLOT_FOPN, &orig_fopen, 8);
    uint64_t np64 = (uint64_t)num_pairs;
    memcpy(page + OFF_NUM_PAIRS, &np64, 8);

    size_t str_cur = OFF_STRINGS;
    for (int i = 0; i < num_pairs; i++) {
        size_t olen = strlen(pairs[i].orig) + 1;
        size_t alen = strlen(pairs[i].alt) + 1;
        if (str_cur + olen + alen > AFR_STUB_SIZE) {
            np64 = (uint64_t)i;
            memcpy(page + OFF_NUM_PAIRS, &np64, 8);
            break;
        }
        uint64_t r_orig = remote_base + str_cur;
        memcpy(page + str_cur, pairs[i].orig, olen);
        str_cur += olen;
        uint64_t r_alt = remote_base + str_cur;
        memcpy(page + str_cur, pairs[i].alt, alen);
        str_cur += alen;
        memcpy(page + OFF_PAIRS + i * 16, &r_orig, 8);
        memcpy(page + OFF_PAIRS + i * 16 + 8, &r_alt, 8);
    }

    /* Emit 3 entry stubs: call afr_lookup; jmp qword ptr [rip + slot] */
    const size_t stub_offs[3] = {OFF_STUB_OPEN, OFF_STUB_SCE, OFF_STUB_FOPN};
    const size_t slot_offs[3] = {OFF_SLOT_OPEN, OFF_SLOT_SCE, OFF_SLOT_FOPN};
    for (int i = 0; i < 3; i++) {
        size_t p = stub_offs[i];
        int32_t call_disp = (int32_t)((int64_t)OFF_LOOKUP - (int64_t)(p + 5));
        page[p + 0] = 0xE8;
        memcpy(page + p + 1, &call_disp, 4);
        int32_t jmp_disp = (int32_t)((int64_t)slot_offs[i] - (int64_t)(p + 11));
        page[p + 5] = 0xFF;
        page[p + 6] = 0x25;
        memcpy(page + p + 7, &jmp_disp, 4);
    }

    /* Emit afr_lookup at OFF_LOOKUP */
    size_t c = OFF_LOOKUP;
    /* test rdi, rdi; jz ret_early */
    page[c++] = 0x48; page[c++] = 0x85; page[c++] = 0xFF;
    size_t jz_ret_pos = c;
    page[c++] = 0x74; page[c++] = 0x00;
    /* push rax, rcx, rdx, r10, r11 */
    page[c++] = 0x50; page[c++] = 0x51; page[c++] = 0x52;
    page[c++] = 0x41; page[c++] = 0x52;
    page[c++] = 0x41; page[c++] = 0x53;

    /* Byte-by-byte prefix check for "/app0/" */
    size_t jne_done_pos[6];
    /* [rdi+0] == '/' */
    page[c++] = 0x80; page[c++] = 0x3F; page[c++] = '/';
    jne_done_pos[0] = c; page[c++] = 0x75; page[c++] = 0x00;
    const char pfx[5] = {'a', 'p', 'p', '0', '/'};
    for (int k = 0; k < 5; k++) {
        page[c++] = 0x80; page[c++] = 0x7F; page[c++] = (uint8_t)(k + 1); page[c++] = (uint8_t)pfx[k];
        jne_done_pos[k + 1] = c; page[c++] = 0x75; page[c++] = 0x00;
    }

    /* lea r10, [rip + OFF_PAIRS] */
    int32_t pairs_disp = (int32_t)((int64_t)OFF_PAIRS - (int64_t)(c + 7));
    page[c++] = 0x4C; page[c++] = 0x8D; page[c++] = 0x15;
    memcpy(page + c, &pairs_disp, 4); c += 4;
    /* mov rcx, [rip + OFF_NUM_PAIRS] */
    int32_t num_disp = (int32_t)((int64_t)OFF_NUM_PAIRS - (int64_t)(c + 7));
    page[c++] = 0x48; page[c++] = 0x8B; page[c++] = 0x0D;
    memcpy(page + c, &num_disp, 4); c += 4;

    /* pair_loop: */
    size_t pair_loop_off = c;
    /* test rcx, rcx; jz done */
    page[c++] = 0x48; page[c++] = 0x85; page[c++] = 0xC9;
    size_t jz_done_pos = c;
    page[c++] = 0x74; page[c++] = 0x00;
    /* mov r11, [r10]; xor edx, edx */
    page[c++] = 0x4D; page[c++] = 0x8B; page[c++] = 0x1A;
    page[c++] = 0x31; page[c++] = 0xD2;

    /* cmp_loop: */
    size_t cmp_loop_off = c;
    /* mov al, [rdi + rdx] */
    page[c++] = 0x8A; page[c++] = 0x04; page[c++] = 0x17;
    /* cmp al, [r11 + rdx] */
    page[c++] = 0x41; page[c++] = 0x3A; page[c++] = 0x04; page[c++] = 0x13;
    /* jne next_pair */
    size_t jne_next_pos = c;
    page[c++] = 0x75; page[c++] = 0x00;
    /* test al, al; jz matched */
    page[c++] = 0x84; page[c++] = 0xC0;
    size_t jz_match_pos = c;
    page[c++] = 0x74; page[c++] = 0x00;
    /* inc rdx; jmp cmp_loop */
    page[c++] = 0x48; page[c++] = 0xFF; page[c++] = 0xC2;
    page[c] = 0xEB; c++;
    page[c] = (uint8_t)((int8_t)((int64_t)cmp_loop_off - (int64_t)(c + 1))); c++;

    /* matched: mov rdi, [r10 + 8]; jmp done */
    size_t matched_off = c;
    page[c++] = 0x49; page[c++] = 0x8B; page[c++] = 0x7A; page[c++] = 0x08;
    size_t jmp_done_pos = c;
    page[c++] = 0xEB; page[c++] = 0x00;

    /* next_pair: add r10, 16; dec rcx; jmp pair_loop */
    size_t next_pair_off = c;
    page[c++] = 0x49; page[c++] = 0x83; page[c++] = 0xC2; page[c++] = 0x10;
    page[c++] = 0x48; page[c++] = 0xFF; page[c++] = 0xC9;
    page[c] = 0xEB; c++;
    page[c] = (uint8_t)((int8_t)((int64_t)pair_loop_off - (int64_t)(c + 1))); c++;

    /* done: pop r11, r10, rdx, rcx, rax */
    size_t done_off = c;
    page[c++] = 0x41; page[c++] = 0x5B;
    page[c++] = 0x41; page[c++] = 0x5A;
    page[c++] = 0x5A; page[c++] = 0x59; page[c++] = 0x58;
    /* ret_early: ret */
    size_t ret_early_off = c;
    page[c++] = 0xC3;

    /* Patch rel8 branches */
    page[jz_ret_pos + 1]   = (uint8_t)((int8_t)((int64_t)ret_early_off - (int64_t)(jz_ret_pos + 2)));
    for (int k = 0; k < 6; k++) {
        page[jne_done_pos[k] + 1] = (uint8_t)((int8_t)((int64_t)done_off - (int64_t)(jne_done_pos[k] + 2)));
    }
    page[jz_done_pos + 1]  = (uint8_t)((int8_t)((int64_t)done_off - (int64_t)(jz_done_pos + 2)));
    page[jne_next_pos + 1] = (uint8_t)((int8_t)((int64_t)next_pair_off - (int64_t)(jne_next_pos + 2)));
    page[jz_match_pos + 1] = (uint8_t)((int8_t)((int64_t)matched_off - (int64_t)(jz_match_pos + 2)));
    page[jmp_done_pos + 1] = (uint8_t)((int8_t)((int64_t)done_off - (int64_t)(jmp_done_pos + 2)));
}

static int afr_install_hooks(pid_t pid, const char *tid, char *err_out, size_t err_sz) {
    char afr_dir[MAX_PATH_LEN];
    snprintf(afr_dir, sizeof(afr_dir), "/data/arabi_afr/%s", tid);
    AfrPair pairs[AFR_MAX_PAIRS];
    int num_pairs = 0;
    afr_collect_pairs(afr_dir, "", pairs, &num_pairs, AFR_MAX_PAIRS);
    if (num_pairs <= 0) {
        snprintf(err_out, err_sz, "no files in %s", afr_dir);
        return -1;
    }

    uint32_t hk = 0;
    const char *lk_cands[3] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
    for (int li = 0; li < 3; li++) {
        if (kernel_dynlib_handle(pid, lk_cands[li], &hk) == 0 && hk != 0) break;
    }
    if (!hk) {
        snprintf(err_out, err_sz, "libkernel handle not found");
        return -1;
    }
    uint64_t orig_open = 0, orig_sce_open = 0, orig_fopen = 0;
    intptr_t p;
    if ((p = kernel_dynlib_dlsym(pid, hk, "open")) > 0) orig_open = (uint64_t)p;
    if ((p = kernel_dynlib_dlsym(pid, hk, "sceKernelOpen")) > 0) orig_sce_open = (uint64_t)p;

    uint32_t hc = 0;
    const char *libc_cands[3] = {"libc.prx", "libSceLibcInternal.sprx", "libc.sprx"};
    for (int ci = 0; ci < 3; ci++) {
        if (kernel_dynlib_handle(pid, libc_cands[ci], &hc) == 0 && hc != 0) {
            if ((p = kernel_dynlib_dlsym(pid, hc, "fopen")) > 0) {
                orig_fopen = (uint64_t)p;
                break;
            }
        }
    }

    uint8_t *local_page = (uint8_t *)malloc(AFR_STUB_SIZE);
    uint8_t *scan_buf = (uint8_t *)malloc(CHUNK_BUF_SIZE);
    if (!local_page || !scan_buf) {
        free(local_page);
        free(scan_buf);
        snprintf(err_out, err_sz, "oom");
        return -1;
    }

    uint64_t stub_page = afr_find_zero_cave_and_rwx(pid, scan_buf, err_out, err_sz);
    if (!stub_page) {
        free(local_page);
        free(scan_buf);
        return -1;
    }

    afr_build_stub_page(local_page, stub_page, orig_open, orig_sce_open, orig_fopen, pairs, num_pairs);
    if (mdbg_copyin(pid, local_page, (intptr_t)stub_page, AFR_STUB_SIZE) != 0) {
        free(local_page);
        free(scan_buf);
        snprintf(err_out, err_sz, "mdbg_copyin stub_page failed");
        return -1;
    }
    free(local_page);

    AfrGotTarget targets[AFR_MAX_HOOKS];
    int n_targets = 0;
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
        void *vmbuf = malloc(vmsz);
        if (vmbuf) {
            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz && n_targets < AFR_MAX_HOOKS;) {
                    struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                    if (kve->kve_structsize <= 0) break;
                    vp += kve->kve_structsize;
                    int prot = kve->kve_protection;
                    if (!((prot & KVME_PROT_READ) && !(prot & KVME_PROT_EXEC))) continue;
                    uint64_t seg_sz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                    if (seg_sz == 0 || seg_sz > 16ULL * 1024 * 1024) continue;
                    if (kve->kve_start == stub_page) continue;

                    for (uint64_t off = 0; off < seg_sz && n_targets < AFR_MAX_HOOKS; off += CHUNK_BUF_SIZE) {
                        size_t to_rd = CHUNK_BUF_SIZE;
                        if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                        if (mdbg_copyout(pid, (intptr_t)(kve->kve_start + off), scan_buf, to_rd) != 0) break;
                        for (size_t b = 0; b + 8 <= to_rd && n_targets < AFR_MAX_HOOKS; b += 8) {
                            uint64_t val = 0;
                            memcpy(&val, scan_buf + b, 8);
                            uint64_t new_stub = 0;
                            if (orig_open && val == orig_open) new_stub = stub_page + 0x0000;
                            else if (orig_sce_open && val == orig_sce_open) new_stub = stub_page + 0x0020;
                            else if (orig_fopen && val == orig_fopen) new_stub = stub_page + 0x0040;
                            if (new_stub) {
                                targets[n_targets].got_addr = kve->kve_start + off + b;
                                targets[n_targets].stub_addr = new_stub;
                                targets[n_targets].prot = prot;
                                n_targets++;
                            }
                        }
                    }
                }
            }
            free(vmbuf);
        }
    }
    free(scan_buf);

    int patched = 0;
    uint64_t stub_page_base = stub_page & ~0x3FFFULL;
    for (int i = 0; i < n_targets; i++) {
        uint64_t page_base = targets[i].got_addr & ~0x3FFFULL;
        int need_prot = !(targets[i].prot & KVME_PROT_WRITE);
        if (need_prot && page_base != stub_page_base) {
            if (kernel_mprotect(pid, (intptr_t)page_base, 0x4000, targets[i].prot | KVME_PROT_WRITE) != 0 &&
                kernel_set_vmem_protection(pid, (intptr_t)page_base, 0x4000, targets[i].prot | KVME_PROT_WRITE) != 0)
                continue;
        }
        if (mdbg_copyin(pid, &targets[i].stub_addr, (intptr_t)targets[i].got_addr, 8) == 0) {
            patched++;
        }
        if (need_prot && page_base != stub_page_base) {
            if (kernel_mprotect(pid, (intptr_t)page_base, 0x4000, targets[i].prot) != 0) {
                kernel_set_vmem_protection(pid, (intptr_t)page_base, 0x4000, targets[i].prot);
            }
        }
    }

    pthread_mutex_lock(&g_afr_lock);
    g_afr_hooked_pid = pid;
    snprintf(g_afr_hooked_tid, sizeof(g_afr_hooked_tid), "%s", tid);
    g_afr_hooks_installed = patched;
    g_afr_stub_page = stub_page;
    g_afr_last_error[0] = '\0';
    pthread_mutex_unlock(&g_afr_lock);

    char tmsg[256];
    snprintf(tmsg, sizeof(tmsg), "Arabi AFR: %s (%d hooks)", tid, patched);
    afr_toast(tmsg);
    return patched;
}

static int detect_running_game(char *title_out, size_t tsz, char *app0_out, size_t asz);

static void *afr_watcher_thread(void *arg) {
    (void)arg;
    pid_t last_hooked_pid = -1;
    while (g_afr_running) {
        char cur_tid[64] = "", cur_app0[MAX_PATH_LEN] = "";
        if (!detect_running_game(cur_tid, sizeof(cur_tid), cur_app0, sizeof(cur_app0))) {
            if (last_hooked_pid > 0) {
                pthread_mutex_lock(&g_afr_lock);
                g_afr_hooked_pid = -1;
                g_afr_hooked_tid[0] = '\0';
                g_afr_hooks_installed = 0;
                g_afr_stub_page = 0;
                pthread_mutex_unlock(&g_afr_lock);
                last_hooked_pid = -1;
            }
        } else {
            char afr_dir[MAX_PATH_LEN];
            snprintf(afr_dir, sizeof(afr_dir), "/data/arabi_afr/%s", cur_tid);
            AfrPair tmp_pairs[1];
            int has_files = 0;
            afr_collect_pairs(afr_dir, "", tmp_pairs, &has_files, 1);
            if (has_files > 0) {
                char found_tid[16] = "";
                pid_t pid = afr_find_game_pid(cur_tid, found_tid, sizeof(found_tid));
                if (pid > 0 && pid != last_hooked_pid) {
                    /* Wait 1000ms for dynamic linker & Il2CppUserAssemblies.prx to load */
                    for (int w = 0; w < 10 && g_afr_running; w++) usleep(100000);
                    if (!g_afr_running) break;
                    char err[128] = "";
                    int n = afr_install_hooks(pid, cur_tid, err, sizeof(err));
                    if (n >= 0) {
                        last_hooked_pid = pid;
                    } else {
                        pthread_mutex_lock(&g_afr_lock);
                        snprintf(g_afr_last_error, sizeof(g_afr_last_error), "%s", err);
                        pthread_mutex_unlock(&g_afr_lock);
                        last_hooked_pid = pid; /* avoid tight retry loop on error */
                    }
                }
            }
        }
        usleep(100000);
    }
    return NULL;
}

static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static int wait_fd(int fd, short events, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = events;
    pfd.revents = 0;
    while (1) {
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) return 0;
        if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
        if ((events & POLLOUT) && (pfd.revents & POLLHUP)) return -1;
        return 1;
    }
}

static int detect_running_game(char *title_out, size_t tsz, char *app0_out, size_t asz) {
    DIR *d = opendir("/mnt/sandbox/pfsmnt");
    if (!d) return 0;
    struct dirent *ent;
    int found = 0;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        size_t len = strlen(ent->d_name);
        if (len > 5 && strcmp(ent->d_name + len - 5, "-app0") == 0) {
            if (strncmp(ent->d_name, "PPSA", 4) == 0 || strncmp(ent->d_name, "CUSA", 4) == 0) {
                size_t tid_len = len - 5;
                if (tid_len >= tsz) tid_len = tsz - 1;
                memcpy(title_out, ent->d_name, tid_len);
                title_out[tid_len] = '\0';
                snprintf(app0_out, asz, "/mnt/sandbox/pfsmnt/%s", ent->d_name);
                found = 1;
                if (strncmp(ent->d_name, "PPSA", 4) == 0) break; /* Prefer PS5 title */
            }
        }
    }
    closedir(d);
    return found;
}

static int send_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (wait_fd(fd, POLLOUT, IO_TIMEOUT_MS) <= 0) return -1;
        } else {
            return -1;
        }
    }
    return 0;
}

static int recv_exact(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    while (len > 0) {
        if (wait_fd(fd, POLLIN, IO_TIMEOUT_MS) <= 0) return -1;
        ssize_t n = recv(fd, p, len, 0);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static int recv_line(int fd, char *out, size_t max_len) {
    size_t pos = 0;
    while (pos + 1 < max_len) {
        if (wait_fd(fd, POLLIN, IO_TIMEOUT_MS) <= 0) return -1;
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n > 0) {
            if (c == '\n') break;
            if (c != '\r') out[pos++] = c;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            return -1;
        }
    }
    out[pos] = '\0';
    return (int)pos;
}

/* Minimal JSON string extractor */
static int json_get_str(const char *json, const char *key, char *out, size_t out_sz) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && *(p + 1)) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return 1;
}

static long long json_get_ll(const char *json, const char *key, long long def_val) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return def_val;
    p = strchr(p + strlen(pat), ':');
    if (!p) return def_val;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    return strtoll(p, NULL, 10);
}

/* Dynamic buffer for JSON tree serialization */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_append(StrBuf *sb, const char *s) {
    size_t sl = strlen(s);
    if (sb->len + sl + 1 > sb->cap) {
        size_t ncap = sb->cap ? sb->cap * 2 : 65536;
        while (ncap < sb->len + sl + 1) ncap *= 2;
        char *nd = realloc(sb->data, ncap);
        if (!nd) return;
        sb->data = nd;
        sb->cap = ncap;
    }
    memcpy(sb->data + sb->len, s, sl);
    sb->len += sl;
    sb->data[sb->len] = '\0';
}

static void sb_append_json_escaped(StrBuf *sb, const char *s) {
    char tmp[8];
    sb_append(sb, "\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') {
            tmp[0] = '\\'; tmp[1] = *s; tmp[2] = '\0';
            sb_append(sb, tmp);
        } else if ((unsigned char)*s >= 0x20) {
            tmp[0] = *s; tmp[1] = '\0';
            sb_append(sb, tmp);
        }
    }
    sb_append(sb, "\"");
}

static void walk_dir_json(const char *base, const char *rel, StrBuf *sb, int *first) {
    char full[MAX_PATH_LEN];
    if (rel[0]) snprintf(full, sizeof(full), "%s/%s", base, rel);
    else snprintf(full, sizeof(full), "%s", base);

    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char nrel[MAX_PATH_LEN];
        if (rel[0]) snprintf(nrel, sizeof(nrel), "%s/%s", rel, ent->d_name);
        else snprintf(nrel, sizeof(nrel), "%s", ent->d_name);

        char nfull[MAX_PATH_LEN];
        snprintf(nfull, sizeof(nfull), "%s/%s", base, nrel);
        struct stat st;
        if (stat(nfull, &st) != 0) continue;

        if (!(*first)) sb_append(sb, ",");
        *first = 0;

        char num[64];
        sb_append(sb, "{\"p\":");
        sb_append_json_escaped(sb, nrel);
        if (S_ISDIR(st.st_mode)) {
            sb_append(sb, ",\"d\":true,\"s\":0}");
            walk_dir_json(base, nrel, sb, first);
        } else {
            snprintf(num, sizeof(num), ",\"d\":false,\"s\":%lld}", (long long)st.st_size);
            sb_append(sb, num);
        }
    }
    closedir(d);
}

static int rm_rf_contents(const char *dir_path, int remove_self) {
    DIR *d = opendir(dir_path);
    if (!d) return (errno == ENOENT) ? 0 : -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) { rc = -1; continue; }
        if (S_ISDIR(st.st_mode)) {
            if (rm_rf_contents(full, 1) != 0) rc = -1;
        } else {
            if (unlink(full) != 0) rc = -1;
        }
    }
    closedir(d);
    if (remove_self) {
        if (rmdir(dir_path) != 0) rc = -1;
    }
    return rc;
}

static int connect_with_timeout(int sock, const struct sockaddr *sa, socklen_t salen, int timeout_ms) {
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) return -1;
    if (fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) return -1;

    int rc = connect(sock, sa, salen);
    if (rc == 0) {
        fcntl(sock, F_SETFL, flags);
        return 0;
    }
    if (errno != EINPROGRESS) {
        fcntl(sock, F_SETFL, flags);
        return -1;
    }

    struct pollfd pfd;
    pfd.fd = sock;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    rc = poll(&pfd, 1, timeout_ms);
    if (rc <= 0) {
        fcntl(sock, F_SETFL, flags);
        return -1;
    }

    int so_err = 0;
    socklen_t err_len = sizeof(so_err);
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &err_len) != 0 || so_err != 0) {
        fcntl(sock, F_SETFL, flags);
        return -1;
    }

    fcntl(sock, F_SETFL, flags);
    return 0;
}

static void *bridge_thread_fn(void *arg) {
    (void)arg;
    unsigned char *io_buf = malloc(CHUNK_BUF_SIZE);
    if (!io_buf) { g_bridge_running = 0; return NULL; }

    while (g_bridge_running) {
        if (!detect_running_game(g_active_title, sizeof(g_active_title), g_active_app0, sizeof(g_active_app0))) {
            snprintf(g_active_title, sizeof(g_active_title), "IDLE");
            g_active_app0[0] = '\0';
        }

        if (!g_tunnel_host[0] || g_tunnel_port <= 0) {
            sleep(3);
            continue;
        }

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)g_tunnel_port);

        /* Use inet_aton first so direct IP works without DNS (e.g. PS5 DNS 127.0.0.2) */
        if (!inet_aton(g_tunnel_host, &sa.sin_addr)) {
            struct hostent *he = gethostbyname(g_tunnel_host);
            if (!he) {
                snprintf(g_status_msg, sizeof(g_status_msg), "تعذّر حل عنوان النفق: %s", g_tunnel_host);
                sleep(3);
                continue;
            }
            memcpy(&sa.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
        }

        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            sleep(3);
            continue;
        }

        int keepalive = 1;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
        struct timeval rcv_tv = { .tv_sec = 25, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
        struct timeval snd_tv = { .tv_sec = 10, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

        if (connect_with_timeout(sock, (struct sockaddr *)&sa, sizeof(sa), 8000) != 0) {
            close(sock);
            snprintf(g_status_msg, sizeof(g_status_msg), "بانتظار الاستوديو على %s:%d...", g_tunnel_host, g_tunnel_port);
            sleep(3);
            continue;
        }
        set_nonblock(sock);

        pthread_mutex_lock(&g_sock_lock);
        g_active_sock = sock;
        pthread_mutex_unlock(&g_sock_lock);

        g_bridge_connected = 1;
        if (strcmp(g_active_title, "IDLE") == 0) {
            snprintf(g_status_msg, sizeof(g_status_msg), "متصل بالاستوديو! (في القائمة الرئيسية — افتح لعبة)");
        } else {
            snprintf(g_status_msg, sizeof(g_status_msg), "متصل بالاستوديو! اللعبة: %s", g_active_title);
        }

        char hello[256];
        snprintf(hello, sizeof(hello), "{\"title_id\":\"%s\",\"ip\":\"ps5\"}\n", g_active_title);
        if (send_all(sock, hello, strlen(hello)) != 0) {
            pthread_mutex_lock(&g_sock_lock);
            g_active_sock = -1;
            pthread_mutex_unlock(&g_sock_lock);
            close(sock);
            g_bridge_connected = 0;
            sleep(3);
            continue;
        }

        time_t last_rx = time(NULL);
        char line[4096];
        while (g_bridge_running) {
            struct pollfd pfd;
            pfd.fd = sock;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int prc = poll(&pfd, 1, 2000);
            if (prc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (prc == 0) {
                /* Periodic check while idle: detect game launch/exit/switch within 2s */
                char cur_title[64] = "", cur_app0[MAX_PATH_LEN] = "";
                if (!detect_running_game(cur_title, sizeof(cur_title), cur_app0, sizeof(cur_app0))) {
                    snprintf(cur_title, sizeof(cur_title), "IDLE");
                }
                if (strcmp(cur_title, g_active_title) != 0) {
                    break;
                }
                if ((long)(time(NULL) - last_rx) >= 25) {
                    /* No heartbeat/data within SO_RCVTIMEO window (25s) -> reconnect */
                    break;
                }
                continue;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                break;
            }
            if (recv_line(sock, line, sizeof(line)) <= 0) {
                break;
            }
            last_rx = time(NULL);

            char cmd[32] = "";
            json_get_str(line, "cmd", cmd, sizeof(cmd));

            if (strcmp(cmd, "PING") == 0) {
                char cur_title[64] = "", cur_app0[MAX_PATH_LEN] = "";
                if (!detect_running_game(cur_title, sizeof(cur_title), cur_app0, sizeof(cur_app0))) {
                    snprintf(cur_title, sizeof(cur_title), "IDLE");
                }
                if (strcmp(cur_title, g_active_title) != 0) {
                    /* Game opened, exited, or switched: reconnect immediately with updated title_id */
                    break;
                }
                const char *pong = "{\"ok\":true}\n";
                if (send_all(sock, pong, strlen(pong)) != 0) break;
            } else if (strcmp(cmd, "TREE") == 0) {
                StrBuf sb = {0};
                sb_append(&sb, "[");
                int first = 1;
                if (g_active_app0[0]) {
                    walk_dir_json(g_active_app0, "", &sb, &first);
                }
                sb_append(&sb, "]");
                char hdr[128];
                snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                send_all(sock, hdr, strlen(hdr));
                if (sb.len > 0) send_all(sock, sb.data, sb.len);
                free(sb.data);
            } else if (strcmp(cmd, "RANGE") == 0) {
                char rel[MAX_PATH_LEN] = "";
                json_get_str(line, "path", rel, sizeof(rel));
                long long off = json_get_ll(line, "offset", 0);
                long long req_len = json_get_ll(line, "length", 0);
                if (req_len > CHUNK_BUF_SIZE) req_len = CHUNK_BUF_SIZE;

                ssize_t got = 0;
                if (g_active_app0[0]) {
                    char full[MAX_PATH_LEN];
                    snprintf(full, sizeof(full), "%s/%s", g_active_app0, rel);
                    int fd = open(full, O_RDONLY);
                    if (fd >= 0 && req_len > 0) {
                        got = pread(fd, io_buf, (size_t)req_len, (off_t)off);
                        if (got < 0) got = 0;
                        close(fd);
                    }
                }
                char hdr[128];
                snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zd}\n", got);
                send_all(sock, hdr, strlen(hdr));
                if (got > 0) send_all(sock, io_buf, (size_t)got);
            } else if (strcmp(cmd, "STREAM_PULL") == 0) {
                char rel[MAX_PATH_LEN] = "";
                json_get_str(line, "path", rel, sizeof(rel));
                long long off = json_get_ll(line, "offset", 0);
                const char *p_rel = rel;
                while (*p_rel == '/') p_rel++;

                int fd = -1;
                struct stat st;
                int open_ok = 0;
                if (g_active_app0[0] && p_rel[0] && strstr(p_rel, "..") == NULL && off >= 0) {
                    char full[MAX_PATH_LEN];
                    snprintf(full, sizeof(full), "%s/%s", g_active_app0, p_rel);
                    fd = open(full, O_RDONLY);
                    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
                        if (off == 0 || lseek(fd, (off_t)off, SEEK_SET) == (off_t)off) {
                            open_ok = 1;
                        }
                    }
                }
                if (!open_ok) {
                    if (fd >= 0) close(fd);
                    const char *err = "{\"ok\":false,\"error\":\"cannot open file\"}\n";
                    if (send_all(sock, err, strlen(err)) != 0) break;
                    continue;
                }

                long long fsize = (long long)st.st_size;
                long long remaining = (off < fsize) ? (fsize - off) : 0;
                char hdr[128];
                snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"size\":%lld}\n", remaining);
                if (send_all(sock, hdr, strlen(hdr)) != 0) {
                    close(fd);
                    break;
                }

                long long sent_total = 0;
                int stream_err = 0;
                while (sent_total < remaining) {
                    size_t to_read = STREAM_CHUNK_SIZE;
                    if ((long long)to_read > remaining - sent_total) {
                        to_read = (size_t)(remaining - sent_total);
                    }
                    ssize_t n = read(fd, io_buf, to_read);
                    if (n <= 0) {
                        stream_err = 1;
                        break;
                    }
                    if (send_all(sock, io_buf, (size_t)n) != 0) {
                        stream_err = 1;
                        break;
                    }
                    sent_total += n;
                }
                close(fd);
                if (stream_err) break;
                last_rx = time(NULL);
            } else if (strcmp(cmd, "PUSH") == 0) {
                char tid[64] = "", rel[MAX_PATH_LEN] = "", target_kind[32] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                json_get_str(line, "path", rel, sizeof(rel));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                long long off = json_get_ll(line, "offset", 0);
                long long blen = json_get_ll(line, "bin_len", 0);
                long long is_final = json_get_ll(line, "final", 0);
                if (blen < 0) blen = 0;
                if (blen > CHUNK_BUF_SIZE) blen = CHUNK_BUF_SIZE;

                const char *p_rel = rel;
                while (*p_rel == '/') p_rel++;
                char root_dir[128] = "";
                char final_path[MAX_PATH_LEN] = "", tmp_path[MAX_PATH_LEN] = "", parent_dir[MAX_PATH_LEN] = "";
                int valid = is_safe_name(tid) && is_safe_rel_path(p_rel) && off >= 0 &&
                            resolve_target_root(target_kind, root_dir, sizeof(root_dir));
                if (valid) {
                    snprintf(final_path, sizeof(final_path), "%s/%s/%s", root_dir, tid, p_rel);
                    size_t rlen = strlen(root_dir);
                    if (strncmp(final_path, root_dir, rlen) != 0 || final_path[rlen] != '/') {
                        valid = 0;
                    } else {
                        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
                        snprintf(parent_dir, sizeof(parent_dir), "%s", final_path);
                        char *slash = strrchr(parent_dir, '/');
                        if (slash) { *slash = '\0'; mkdir_p(parent_dir); }
                    }
                }

                if (blen > 0 && recv_exact(sock, io_buf, (size_t)blen) != 0) {
                    if (tmp_path[0]) unlink(tmp_path);
                    break;
                }

                int ok = 0;
                long long written_size = 0;
                if (valid) {
                    int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
                    int fd = open(tmp_path, flags, 0666);
                    if (fd >= 0) {
                        if (blen == 0 || pwrite(fd, io_buf, (size_t)blen, (off_t)off) == blen) {
                            ok = 1;
                            written_size = off + blen;
                        }
                        close(fd);
                    }
                    if (!ok) {
                        unlink(tmp_path);
                    } else if (is_final) {
                        if (rename(tmp_path, final_path) != 0) {
                            ok = 0;
                            unlink(tmp_path);
                        } else {
                            struct stat st;
                            if (stat(final_path, &st) == 0) {
                                written_size = (long long)st.st_size;
                            } else {
                                ok = 0;
                            }
                        }
                    }
                }
                char resp[256];
                if (ok) {
                    snprintf(resp, sizeof(resp), "{\"ok\":true,\"written_size\":%lld}\n", written_size);
                } else {
                    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"write failed\"}\n");
                }
                send_all(sock, resp, strlen(resp));
            } else if (strcmp(cmd, "LIST_BACKPORT") == 0) {
                char tid[64] = "", target_kind[32] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);
                char root_dir[128] = "";
                if (!is_safe_name(tid)) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid title_id\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!resolve_target_root(target_kind, root_dir, sizeof(root_dir))) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid target\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char base[MAX_PATH_LEN];
                    snprintf(base, sizeof(base), "%s/%s", root_dir, tid);
                    StrBuf sb = {0};
                    sb_append(&sb, "[");
                    int first = 1;
                    walk_dir_json(base, "", &sb, &first);
                    sb_append(&sb, "]");
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                    send_all(sock, hdr, strlen(hdr));
                    if (sb.len > 0) send_all(sock, sb.data, sb.len);
                    free(sb.data);
                }
            } else if (strcmp(cmd, "DELETE_BACKPORT") == 0) {
                char tid[64] = "", rel[MAX_PATH_LEN] = "", target_kind[32] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);
                json_get_str(line, "rel_path", rel, sizeof(rel));
                if (!rel[0]) json_get_str(line, "path", rel, sizeof(rel));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                const char *p_rel = rel;
                while (*p_rel == '/') p_rel++;
                char root_dir[128] = "";

                if (!is_safe_name(tid)) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid title_id\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!resolve_target_root(target_kind, root_dir, sizeof(root_dir))) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid target\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!p_rel[0] || strcmp(p_rel, "*") == 0) {
                    char base[MAX_PATH_LEN];
                    snprintf(base, sizeof(base), "%s/%s", root_dir, tid);
                    size_t rlen = strlen(root_dir);
                    int ok = (strncmp(base, root_dir, rlen) == 0 && base[rlen] == '/') ? (rm_rf_contents(base, 0) == 0) : 0;
                    const char *resp = ok ? "{\"ok\":true}\n" : "{\"ok\":false,\"error\":\"delete failed\"}\n";
                    send_all(sock, resp, strlen(resp));
                } else if (!is_safe_rel_path(p_rel)) {
                    const char *err = "{\"ok\":false,\"error\":\"unsafe path\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char target[MAX_PATH_LEN];
                    snprintf(target, sizeof(target), "%s/%s/%s", root_dir, tid, p_rel);
                    size_t rlen = strlen(root_dir);
                    int ok = 0;
                    if (strncmp(target, root_dir, rlen) == 0 && target[rlen] == '/') {
                        struct stat st;
                        if (lstat(target, &st) == 0) {
                            if (S_ISDIR(st.st_mode)) ok = (rm_rf_contents(target, 1) == 0);
                            else ok = (unlink(target) == 0);
                        } else if (errno == ENOENT) {
                            ok = 1;
                        }
                    }
                    const char *resp = ok ? "{\"ok\":true}\n" : "{\"ok\":false,\"error\":\"delete failed\"}\n";
                    send_all(sock, resp, strlen(resp));
                }
            } else if (strcmp(cmd, "PKG_STAT") == 0) {
                char tid[64] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);

                if (!is_safe_name(tid)) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid title_id\",\"app_exists\":false,\"app_size\":0,\"patch_exists\":false,\"patch_size\":0}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char app_path[MAX_PATH_LEN], patch_path[MAX_PATH_LEN];
                    struct stat st;
                    int app_ok = 0, patch_ok = 0;
                    long long app_sz = 0, patch_sz = 0;

                    snprintf(app_path, sizeof(app_path), "/user/app/%s/app.pkg", tid);
                    if (stat(app_path, &st) == 0 && S_ISREG(st.st_mode)) {
                        app_ok = 1;
                        app_sz = (long long)st.st_size;
                    }
                    snprintf(patch_path, sizeof(patch_path), "/user/patch/%s/patch.pkg", tid);
                    if (stat(patch_path, &st) == 0 && S_ISREG(st.st_mode)) {
                        patch_ok = 1;
                        patch_sz = (long long)st.st_size;
                    }
                    char resp[512];
                    snprintf(resp, sizeof(resp),
                             "{\"ok\":true,\"title_id\":\"%s\",\"app_exists\":%s,\"app_size\":%lld,\"patch_exists\":%s,\"patch_size\":%lld}\n",
                             tid,
                             app_ok ? "true" : "false", app_sz,
                             patch_ok ? "true" : "false", patch_sz);
                    send_all(sock, resp, strlen(resp));
                }
            } else if (strcmp(cmd, "PKG_RANGE") == 0) {
                char tid[64] = "", target[32] = "app";
                json_get_str(line, "title_id", tid, sizeof(tid));
                if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);
                json_get_str(line, "target", target, sizeof(target));
                long long off = json_get_ll(line, "offset", 0);
                long long req_len = json_get_ll(line, "length", 0);
                if (req_len > CHUNK_BUF_SIZE) req_len = CHUNK_BUF_SIZE;

                ssize_t got = 0;
                int open_ok = 0;
                if (is_safe_name(tid) && off >= 0) {
                    char full[MAX_PATH_LEN];
                    if (strcmp(target, "patch") == 0) {
                        snprintf(full, sizeof(full), "/user/patch/%s/patch.pkg", tid);
                    } else {
                        snprintf(full, sizeof(full), "/user/app/%s/app.pkg", tid);
                    }
                    int fd = open(full, O_RDONLY);
                    if (fd >= 0) {
                        open_ok = 1;
                        if (req_len > 0) {
                            got = pread(fd, io_buf, (size_t)req_len, (off_t)off);
                            if (got < 0) got = 0;
                        }
                        close(fd);
                    }
                }
                char hdr[128];
                snprintf(hdr, sizeof(hdr), "{\"ok\":%s,\"bin_len\":%zd}\n", open_ok ? "true" : "false", got);
                send_all(sock, hdr, strlen(hdr));
                if (got > 0) send_all(sock, io_buf, (size_t)got);
            } else if (strcmp(cmd, "PUSH_PKG") == 0) {
                char fname[256] = "";
                json_get_str(line, "filename", fname, sizeof(fname));
                if (!fname[0]) json_get_str(line, "path", fname, sizeof(fname));
                long long off = json_get_ll(line, "offset", 0);
                long long blen = json_get_ll(line, "bin_len", 0);
                long long is_final = json_get_ll(line, "final", 0);
                if (blen < 0) blen = 0;
                if (blen > CHUNK_BUF_SIZE) blen = CHUNK_BUF_SIZE;

                if (blen > 0 && recv_exact(sock, io_buf, (size_t)blen) != 0) break;

                int ok = 0;
                char final_path[MAX_PATH_LEN] = "";
                if (is_safe_name(fname) && off >= 0) {
                    mkdir_p("/data/pkg");
                    size_t flen = strlen(fname);
                    int has_pkg = (flen >= 4 && (strcmp(fname + flen - 4, ".pkg") == 0 || strcmp(fname + flen - 4, ".PKG") == 0));
                    snprintf(final_path, sizeof(final_path), "/data/pkg/%s%s", fname, has_pkg ? "" : ".pkg");
                    char tmp_path[MAX_PATH_LEN];
                    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);

                    int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
                    int fd = open(tmp_path, flags, 0666);
                    if (fd >= 0) {
                        if (blen == 0 || pwrite(fd, io_buf, (size_t)blen, (off_t)off) == blen) ok = 1;
                        close(fd);
                    }
                    if (ok && is_final) {
                        if (rename(tmp_path, final_path) != 0) ok = 0;
                    }
                }
                char resp[MAX_PATH_LEN + 64];
                if (ok) {
                    snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\"}\n", final_path);
                } else {
                    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"invalid filename or write failed\"}\n");
                }
                send_all(sock, resp, strlen(resp));
            } else if (strcmp(cmd, "SELF_UPDATE") == 0) {
                long long off = json_get_ll(line, "offset", 0);
                long long blen = json_get_ll(line, "bin_len", 0);
                long long is_final = json_get_ll(line, "final", 0);
                if (blen < 0) blen = 0;
                if (blen > CHUNK_BUF_SIZE) blen = CHUNK_BUF_SIZE;

                if (blen > 0 && recv_exact(sock, io_buf, (size_t)blen) != 0) break;

                const char *new_elf = "/data/arabi_hub_new.elf";
                int ok = 0;
                long long written_size = 0;
                if (off >= 0) {
                    int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
                    int fd = open(new_elf, flags, 0777);
                    if (fd >= 0) {
                        if (blen == 0 || pwrite(fd, io_buf, (size_t)blen, (off_t)off) == blen) {
                            ok = 1;
                            written_size = off + blen;
                        }
                        close(fd);
                    }
                }
                if (!ok) {
                    unlink(new_elf);
                    const char *err = "{\"ok\":false,\"error\":\"write failed\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!is_final) {
                    char resp[128];
                    snprintf(resp, sizeof(resp), "{\"ok\":true,\"written_size\":%lld}\n", written_size);
                    send_all(sock, resp, strlen(resp));
                } else {
                    struct stat st;
                    int sent_ok = 0;
                    if (stat(new_elf, &st) == 0 && st.st_size > 0) {
                        written_size = (long long)st.st_size;
                        int ldr = socket(AF_INET, SOCK_STREAM, 0);
                        if (ldr >= 0) {
                            struct sockaddr_in lsa;
                            memset(&lsa, 0, sizeof(lsa));
                            lsa.sin_family = AF_INET;
                            lsa.sin_port = htons(9021);
                            inet_pton(AF_INET, "127.0.0.1", &lsa.sin_addr);
                            if (connect(ldr, (struct sockaddr *)&lsa, sizeof(lsa)) == 0) {
                                int efd = open(new_elf, O_RDONLY);
                                if (efd >= 0) {
                                    sent_ok = 1;
                                    ssize_t nr;
                                    while ((nr = read(efd, io_buf, CHUNK_BUF_SIZE)) > 0) {
                                        if (send_all(ldr, io_buf, (size_t)nr) != 0) {
                                            sent_ok = 0;
                                            break;
                                        }
                                    }
                                    if (nr < 0) sent_ok = 0;
                                    close(efd);
                                }
                            }
                            close(ldr);
                        }
                    }
                    if (!sent_ok) {
                        const char *err = "{\"ok\":false,\"error\":\"elf_loader_9021_failed\"}\n";
                        send_all(sock, err, strlen(err));
                    } else {
                        char resp[160];
                        snprintf(resp, sizeof(resp), "{\"ok\":true,\"written_size\":%lld,\"reloading\":true}\n", written_size);
                        send_all(sock, resp, strlen(resp));
                        pthread_mutex_lock(&g_sock_lock);
                        g_active_sock = -1;
                        pthread_mutex_unlock(&g_sock_lock);
                        close(sock);
                        g_bridge_running = 0;
                        _exit(0);
                    }
                }
            } else if (strcmp(cmd, "READ_OVERLAY_LOG") == 0) {
                const char *log_path = "/data/arabi_overlay/status.log";
                int lfd = open(log_path, O_RDONLY);
                if (lfd < 0) {
                    const char *hdr = "{\"ok\":true,\"bin_len\":0}\n";
                    send_all(sock, hdr, strlen(hdr));
                } else {
                    struct stat lst;
                    long long fsz = (fstat(lfd, &lst) == 0) ? (long long)lst.st_size : 0;
                    long long to_read = (fsz > 4096) ? 4096 : fsz;
                    long long off = (fsz > 4096) ? (fsz - 4096) : 0;
                    ssize_t got = 0;
                    if (to_read > 0) {
                        got = pread(lfd, io_buf, (size_t)to_read, (off_t)off);
                        if (got < 0) got = 0;
                    }
                    close(lfd);
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zd}\n", got);
                    send_all(sock, hdr, strlen(hdr));
                    if (got > 0) send_all(sock, io_buf, (size_t)got);
                }
            } else if (strcmp(cmd, "RANGE_TARGET") == 0) {
                char tid[64] = "", rel[MAX_PATH_LEN] = "", target_kind[32] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                json_get_str(line, "path", rel, sizeof(rel));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                long long off = json_get_ll(line, "offset", 0);
                long long req_len = json_get_ll(line, "length", CHUNK_BUF_SIZE);
                if (req_len < 0) req_len = 0;
                if (req_len > CHUNK_BUF_SIZE) req_len = CHUNK_BUF_SIZE;
                const char *p_rel = rel;
                while (*p_rel == '/') p_rel++;
                char root_dir[128] = "";
                if (!is_safe_name(tid) || !is_safe_rel_path(p_rel) || off < 0 ||
                    !resolve_target_root(target_kind, root_dir, sizeof(root_dir))) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid args\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char full[MAX_PATH_LEN];
                    snprintf(full, sizeof(full), "%s/%s/%s", root_dir, tid, p_rel);
                    int tfd = open(full, O_RDONLY);
                    struct stat tst;
                    if (tfd < 0 || fstat(tfd, &tst) != 0 || !S_ISREG(tst.st_mode)) {
                        if (tfd >= 0) close(tfd);
                        const char *err = "{\"ok\":false,\"error\":\"cannot open file\"}\n";
                        send_all(sock, err, strlen(err));
                    } else {
                        long long fsz = (long long)tst.st_size;
                        ssize_t got = (req_len > 0 && off < fsz) ? pread(tfd, io_buf, (size_t)req_len, (off_t)off) : 0;
                        if (got < 0) got = 0;
                        close(tfd);
                        char hdr[160];
                        snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"size\":%lld,\"bin_len\":%zd}\n", fsz, got);
                        send_all(sock, hdr, strlen(hdr));
                        if (got > 0) send_all(sock, io_buf, (size_t)got);
                    }
                }
            } else if (strcmp(cmd, "AFR_PROBE") == 0) {
                char req_tid[64] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));

                char game_tid[16] = "";
                pid_t game_pid = afr_find_game_pid(req_tid, game_tid, sizeof(game_tid));

                if (game_pid <= 0) {
                    const char *err = "{\"ok\":false,\"error\":\"no running game (PPSA/CUSA) found\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    uint32_t hk = 0;
                    const char *lk_name = "";
                    const char *lk_cands[3] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
                    for (int li = 0; li < 3; li++) {
                        if (kernel_dynlib_handle(game_pid, lk_cands[li], &hk) == 0 && hk != 0) {
                            lk_name = lk_cands[li];
                            break;
                        }
                    }
                    uint64_t orig_open = 0, orig_sce_open = 0, orig_fopen = 0, orig_fios_open = 0;
                    if (hk != 0) {
                        intptr_t p1 = kernel_dynlib_dlsym(game_pid, hk, "open");
                        intptr_t p2 = kernel_dynlib_dlsym(game_pid, hk, "sceKernelOpen");
                        if (p1 > 0) orig_open = (uint64_t)p1;
                        if (p2 > 0) orig_sce_open = (uint64_t)p2;
                    }
                    uint32_t hc = 0;
                    const char *libc_name = "";
                    const char *libc_cands[3] = {"libc.prx", "libSceLibcInternal.sprx", "libc.sprx"};
                    for (int ci = 0; ci < 3; ci++) {
                        if (kernel_dynlib_handle(game_pid, libc_cands[ci], &hc) == 0 && hc != 0) {
                            intptr_t pf = kernel_dynlib_dlsym(game_pid, hc, "fopen");
                            if (pf > 0) {
                                orig_fopen = (uint64_t)pf;
                                libc_name = libc_cands[ci];
                                break;
                            }
                        }
                    }
                    uint32_t hf = 0;
                    if (kernel_dynlib_handle(game_pid, "libSceFios2.sprx", &hf) == 0 && hf != 0) {
                        intptr_t pfios = kernel_dynlib_dlsym(game_pid, hf, "sceFiosFHOpenSync");
                        if (pfios > 0) orig_fios_open = (uint64_t)pfios;
                    }

                    int total_matches = 0;
                    int open_matches = 0;
                    int sce_open_matches = 0;
                    int fopen_matches = 0;
                    int fios_matches = 0;
                    int ro_rw_segs_scanned = 0;
                    typedef struct {
                        uint64_t addr;
                        const char *sym;
                        int prot;
                        char path[128];
                    } afr_hit_t;
                    afr_hit_t hits[20];
                    int n_hits = 0;

                    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, game_pid};
                    size_t vmsz = 0;
                    if ((orig_open || orig_sce_open || orig_fopen || orig_fios_open) &&
                        sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
                        void *vmbuf = malloc(vmsz);
                        if (vmbuf) {
                            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                                for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                                    struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                                    if (kve->kve_structsize <= 0) break;
                                    vp += kve->kve_structsize;
                                    int prot = kve->kve_protection;
                                    if (!((prot & KVME_PROT_READ) && !(prot & KVME_PROT_EXEC)))
                                        continue;
                                    uint64_t seg_sz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                                    if (seg_sz == 0 || seg_sz > 16ULL * 1024 * 1024)
                                        continue;
                                    ro_rw_segs_scanned++;
                                    for (uint64_t off = 0; off < seg_sz; off += CHUNK_BUF_SIZE) {
                                        size_t to_rd = CHUNK_BUF_SIZE;
                                        if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                                        if (mdbg_copyout(game_pid, (intptr_t)(kve->kve_start + off), io_buf, to_rd) != 0)
                                            break;
                                        for (size_t b = 0; b + 8 <= to_rd; b += 8) {
                                            uint64_t val = 0;
                                            memcpy(&val, io_buf + b, 8);
                                            const char *msym = NULL;
                                            if (orig_open && val == orig_open) {
                                                msym = "open";
                                                open_matches++;
                                            } else if (orig_sce_open && val == orig_sce_open) {
                                                msym = "sceKernelOpen";
                                                sce_open_matches++;
                                            } else if (orig_fopen && val == orig_fopen) {
                                                msym = "fopen";
                                                fopen_matches++;
                                            } else if (orig_fios_open && val == orig_fios_open) {
                                                msym = "sceFiosFHOpenSync";
                                                fios_matches++;
                                            }
                                            if (msym) {
                                                total_matches++;
                                                if (n_hits < 20) {
                                                    hits[n_hits].addr = kve->kve_start + off + b;
                                                    hits[n_hits].sym = msym;
                                                    hits[n_hits].prot = prot;
                                                    snprintf(hits[n_hits].path, sizeof(hits[n_hits].path), "%s",
                                                             kve->kve_path[0] ? kve->kve_path : "(anon)");
                                                    n_hits++;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            free(vmbuf);
                        }
                    }

                    StrBuf sb = {0};
                    char tmp[640];
                    snprintf(tmp, sizeof(tmp),
                             "{\"ok\":true,\"pid\":%d,\"title_id\":\"%s\",\"libkernel\":\"%s\",\"libc\":\"%s\","
                             "\"orig_open_addr\":\"0x%llx\",\"orig_sceKernelOpen_addr\":\"0x%llx\","
                             "\"orig_fopen_addr\":\"0x%llx\",\"orig_sceFiosFHOpenSync_addr\":\"0x%llx\","
                             "\"segs_scanned\":%d,\"total_matches\":%d,"
                             "\"open_matches\":%d,\"sceKernelOpen_matches\":%d,\"fopen_matches\":%d,\"sceFiosFHOpenSync_matches\":%d,\"matches\":[",
                             (int)game_pid, game_tid, lk_name, libc_name,
                             (unsigned long long)orig_open, (unsigned long long)orig_sce_open,
                             (unsigned long long)orig_fopen, (unsigned long long)orig_fios_open,
                             ro_rw_segs_scanned, total_matches,
                             open_matches, sce_open_matches, fopen_matches, fios_matches);
                    sb_append(&sb, tmp);
                    for (int hi = 0; hi < n_hits; hi++) {
                        if (hi > 0) sb_append(&sb, ",");
                        snprintf(tmp, sizeof(tmp),
                                 "{\"addr\":\"0x%llx\",\"sym\":\"%s\",\"prot\":%d,\"path\":\"%s\"}",
                                 (unsigned long long)hits[hi].addr, hits[hi].sym, hits[hi].prot, hits[hi].path);
                        sb_append(&sb, tmp);
                    }
                    sb_append(&sb, "],");
                    pthread_mutex_lock(&g_afr_lock);
                    snprintf(tmp, sizeof(tmp),
                             "\"afr_status\":{\"hooked_pid\":%d,\"hooked_tid\":\"%s\","
                             "\"hooks_installed\":%d,\"stub_page\":\"0x%llx\",\"last_error\":\"%s\"}}",
                             (int)g_afr_hooked_pid, g_afr_hooked_tid,
                             g_afr_hooks_installed, (unsigned long long)g_afr_stub_page, g_afr_last_error);
                    pthread_mutex_unlock(&g_afr_lock);
                    sb_append(&sb, tmp);
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                    send_all(sock, hdr, strlen(hdr));
                    if (sb.len > 0) send_all(sock, sb.data, sb.len);
                    free(sb.data);
                }
            } else if (strcmp(cmd, "AFR_HOOK") == 0) {
                char req_tid[64] = "", found_tid[16] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                pid_t gpid = afr_find_game_pid(req_tid, found_tid, sizeof(found_tid));
                if (gpid <= 0) {
                    const char *err = "{\"ok\":false,\"error\":\"no running game (PPSA/CUSA) found\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char err[128] = "";
                    int n = afr_install_hooks(gpid, found_tid, err, sizeof(err));
                    char resp[384];
                    if (n >= 0) {
                        pthread_mutex_lock(&g_afr_lock);
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":true,\"pid\":%d,\"title_id\":\"%s\",\"hooks_installed\":%d,\"stub_page\":\"0x%llx\"}\n",
                                 (int)gpid, found_tid, g_afr_hooks_installed, (unsigned long long)g_afr_stub_page);
                        pthread_mutex_unlock(&g_afr_lock);
                    } else {
                        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n", err[0] ? err : "afr_install_hooks failed");
                    }
                    send_all(sock, resp, strlen(resp));
                }
            }
        }

        pthread_mutex_lock(&g_sock_lock);
        g_active_sock = -1;
        pthread_mutex_unlock(&g_sock_lock);
        close(sock);
        g_bridge_connected = 0;
        if (g_bridge_running) sleep(3);
    }

    free(io_buf);
    return NULL;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode_param(const char *src, char *dst, size_t dst_sz) {
    size_t i = 0;
    while (*src && *src != ' ' && *src != '&' && *src != '\r' && *src != '\n' && i + 1 < dst_sz) {
        if (*src == '%' && src[1] && src[2]) {
            int hi = hex_val(src[1]);
            int lo = hex_val(src[2]);
            if (hi >= 0 && lo >= 0) {
                char ch = (char)((hi << 4) | lo);
                if (ch != '"' && ch != '\\' && (unsigned char)ch >= 0x20) dst[i++] = ch;
                src += 3;
                continue;
            }
        }
        if (*src != '"' && *src != '\\') dst[i++] = *src;
        src++;
    }
    dst[i] = '\0';
}

static void start_bridge_connect(char *addr) {
    char *colon = strchr(addr, ':');
    if (!colon || colon == addr || colon[1] == '\0') return;
    *colon = '\0';
    snprintf(g_tunnel_host, sizeof(g_tunnel_host), "%s", addr);
    g_tunnel_port = atoi(colon + 1);
    snprintf(g_status_msg, sizeof(g_status_msg), "جاري الاتصال بـ %s:%d...", g_tunnel_host, g_tunnel_port);
    if (!g_bridge_running) {
        g_bridge_running = 1;
        pthread_t th;
        if (pthread_create(&th, NULL, bridge_thread_fn, NULL) == 0) {
            pthread_detach(th);
        }
    } else {
        wake_active_socket();
    }
}

static int get_query_param(const char *req, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    const char *line_end = strpbrk(req, "\r\n");
    const char *q = strchr(req, '?');
    if (!q || (line_end && q >= line_end)) return 0;
    size_t klen = strlen(key);
    const char *p = q + 1;
    while (*p && (!line_end || p < line_end) && *p != ' ') {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            url_decode_param(p + klen + 1, out, out_sz);
            return 1;
        }
        const char *amp = strchr(p, '&');
        if (!amp || (line_end && amp >= line_end)) break;
        p = amp + 1;
    }
    return 0;
}

static long long parse_content_length(const char *hdrs) {
    const char *p = hdrs;
    while (*p) {
        if (strncasecmp(p, "Content-Length:", 15) == 0) {
            return strtoll(p + 15, NULL, 10);
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return -1;
}

static void send_json_resp(int cfd, int status, const char *status_text, const char *json_body) {
    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\n"
             "Access-Control-Allow-Origin: *\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n",
             status, status_text, strlen(json_body));
    if (send_all(cfd, hdr, strlen(hdr)) == 0) {
        send_all(cfd, json_body, strlen(json_body));
    }
}

static void handle_http_client(int cfd) {
    set_nonblock(cfd);
    char req[8192];
    size_t req_len = 0;
    char *hdr_end = NULL;
    while (req_len + 1 < sizeof(req)) {
        if (wait_fd(cfd, POLLIN, IO_TIMEOUT_MS) <= 0) { close(cfd); return; }
        ssize_t n = recv(cfd, req + req_len, sizeof(req) - 1 - req_len, 0);
        if (n > 0) {
            req_len += (size_t)n;
            req[req_len] = '\0';
            hdr_end = strstr(req, "\r\n\r\n");
            if (hdr_end) break;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            close(cfd);
            return;
        }
    }
    if (!hdr_end) {
        send_json_resp(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"malformed headers\"}");
        close(cfd);
        return;
    }

    if (strncmp(req, "OPTIONS ", 8) == 0) {
        const char *opt = "HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Origin: *\r\n"
                          "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                          "Access-Control-Allow-Headers: Content-Type\r\nConnection: close\r\n\r\n";
        send_all(cfd, opt, strlen(opt));
    } else if (strncmp(req, "GET /api/status", 15) == 0) {
        if (!detect_running_game(g_active_title, sizeof(g_active_title), g_active_app0, sizeof(g_active_app0))) {
            snprintf(g_active_title, sizeof(g_active_title), "IDLE");
            g_active_app0[0] = '\0';
        }
        char body[512];
        snprintf(body, sizeof(body),
                 "{\"connected\":%s,\"running\":%s,\"title_id\":\"%s\",\"tunnel\":\"%s:%d\",\"msg\":\"%s\"}",
                 g_bridge_connected ? "true" : "false",
                 g_bridge_running ? "true" : "false",
                 g_active_title, g_tunnel_host, g_tunnel_port, g_status_msg);
        send_json_resp(cfd, 200, "OK", body);
    } else if (strncmp(req, "GET /api/connect", 16) == 0) {
        char addr[160] = "";
        if (get_query_param(req, "tunnel", addr, sizeof(addr))) {
            start_bridge_connect(addr);
        }
        send_json_resp(cfd, 200, "OK", "{\"ok\":true}");
    } else if (strncmp(req, "POST /api/connect", 17) == 0) {
        char *body = hdr_end + 4;
        char addr[160] = "";
        if (json_get_str(body, "tunnel", addr, sizeof(addr))) {
            start_bridge_connect(addr);
        }
        send_json_resp(cfd, 200, "OK", "{\"ok\":true}");
    } else if (strncmp(req, "POST /api/disconnect", 20) == 0) {
        g_bridge_running = 0;
        g_bridge_connected = 0;
        wake_active_socket();
        snprintf(g_status_msg, sizeof(g_status_msg), "تم فصل الجسر — يمكنك فصل النت عن السوني الآن");
        send_json_resp(cfd, 200, "OK", "{\"ok\":true}");
    } else if (strncmp(req, "GET /api/download", 17) == 0) {
        char rel[MAX_PATH_LEN] = "";
        get_query_param(req, "path", rel, sizeof(rel));
        const char *p_rel = rel;
        while (*p_rel == '/') p_rel++;

        if (!g_active_app0[0]) {
            detect_running_game(g_active_title, sizeof(g_active_title), g_active_app0, sizeof(g_active_app0));
        }

        int fd = -1;
        struct stat st;
        int open_ok = 0;
        if (g_active_app0[0] && is_safe_rel_path(p_rel)) {
            char full[MAX_PATH_LEN];
            snprintf(full, sizeof(full), "%s/%s", g_active_app0, p_rel);
            fd = open(full, O_RDONLY);
            if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
                open_ok = 1;
            }
        }
        if (!open_ok) {
            if (fd >= 0) close(fd);
            send_json_resp(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"file not found or game not running\"}");
        } else {
            const char *bname = strrchr(p_rel, '/');
            bname = bname ? (bname + 1) : p_rel;
            char hdr[512];
            snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                     "Content-Disposition: attachment; filename=\"%s\"\r\n"
                     "Access-Control-Allow-Origin: *\r\nConnection: close\r\nContent-Length: %lld\r\n\r\n",
                     bname, (long long)st.st_size);
            unsigned char *buf = malloc(CHUNK_BUF_SIZE);
            if (buf && send_all(cfd, hdr, strlen(hdr)) == 0) {
                long long rem = (long long)st.st_size;
                while (rem > 0) {
                    size_t to_read = CHUNK_BUF_SIZE;
                    if ((long long)to_read > rem) to_read = (size_t)rem;
                    ssize_t r = read(fd, buf, to_read);
                    if (r <= 0) break;
                    if (send_all(cfd, buf, (size_t)r) != 0) break;
                    rem -= r;
                }
            }
            free(buf);
            close(fd);
        }
    } else if (strncmp(req, "POST /api/upload_backport", 25) == 0) {
        char tid[64] = "", rel[MAX_PATH_LEN] = "";
        get_query_param(req, "tid", tid, sizeof(tid));
        if (!tid[0]) {
            if (!g_active_title[0] || strcmp(g_active_title, "IDLE") == 0) {
                detect_running_game(g_active_title, sizeof(g_active_title), g_active_app0, sizeof(g_active_app0));
            }
            snprintf(tid, sizeof(tid), "%s", g_active_title);
        }
        get_query_param(req, "path", rel, sizeof(rel));
        const char *p_rel = rel;
        while (*p_rel == '/') p_rel++;

        long long clen = parse_content_length(req);
        if (!is_safe_name(tid) || strcmp(tid, "IDLE") == 0 || !is_safe_rel_path(p_rel) || clen < 0) {
            send_json_resp(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"invalid tid, path, or Content-Length\"}");
        } else {
            char final_path[MAX_PATH_LEN], tmp_path[MAX_PATH_LEN], parent_dir[MAX_PATH_LEN];
            snprintf(final_path, sizeof(final_path), "/data/homebrew/backports/%s/%s", tid, p_rel);
            snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
            snprintf(parent_dir, sizeof(parent_dir), "%s", final_path);
            char *slash = strrchr(parent_dir, '/');
            if (slash) { *slash = '\0'; mkdir_p(parent_dir); }

            int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd < 0) {
                send_json_resp(cfd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"cannot open target file\"}");
            } else {
                long long written = 0;
                int write_ok = 1;
                char *body_start = hdr_end + 4;
                size_t already = req_len - (size_t)(body_start - req);
                if (already > 0) {
                    size_t take = ((long long)already > clen) ? (size_t)clen : already;
                    if (write(fd, body_start, take) != (ssize_t)take) write_ok = 0;
                    else written += (long long)take;
                }
                unsigned char *buf = malloc(CHUNK_BUF_SIZE);
                if (!buf && written < clen) write_ok = 0;
                while (write_ok && written < clen) {
                    if (wait_fd(cfd, POLLIN, IO_TIMEOUT_MS) <= 0) { write_ok = 0; break; }
                    size_t want = CHUNK_BUF_SIZE;
                    if ((long long)want > clen - written) want = (size_t)(clen - written);
                    ssize_t r = recv(cfd, buf, want, 0);
                    if (r > 0) {
                        if (write(fd, buf, (size_t)r) != r) { write_ok = 0; break; }
                        written += r;
                    } else if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                        continue;
                    } else {
                        write_ok = 0;
                        break;
                    }
                }
                free(buf);
                close(fd);
                if (write_ok && written == clen && rename(tmp_path, final_path) == 0) {
                    char resp_json[MAX_PATH_LEN + 128];
                    snprintf(resp_json, sizeof(resp_json), "{\"ok\":true,\"path\":\"%s\",\"bytes\":%lld}", final_path, written);
                    send_json_resp(cfd, 200, "OK", resp_json);
                } else {
                    unlink(tmp_path);
                    send_json_resp(cfd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"upload interrupted or rename failed\"}");
                }
            }
        }
    } else {
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n",
                 DASHBOARD_HTML_LEN);
        if (send_all(cfd, hdr, strlen(hdr)) == 0) {
            send_all(cfd, DASHBOARD_HTML, DASHBOARD_HTML_LEN);
        }
    }
    close(cfd);
}

static void *http_client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    handle_http_client(cfd);
    return NULL;
}

static void handle_shutdown_sig(int sig) {
    (void)sig;
    g_bridge_running = 0;
    g_afr_running = 0;
    _exit(0);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, handle_shutdown_sig);
    signal(SIGINT, handle_shutdown_sig);

    pthread_t ath;
    if (pthread_create(&ath, NULL, afr_watcher_thread, NULL) == 0) {
        pthread_detach(ath);
    }

    if (g_bridge_running) {
        pthread_t th;
        if (pthread_create(&th, NULL, bridge_thread_fn, NULL) == 0) {
            pthread_detach(th);
        }
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = INADDR_ANY;
    sa.sin_port = htons(HTTP_PORT);

    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) != 0) return 1;
    if (listen(srv, 16) != 0) return 1;

    while (1) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd >= 0) {
            pthread_t hth;
            if (pthread_create(&hth, NULL, http_client_thread, (void *)(intptr_t)cfd) == 0) {
                pthread_detach(hth);
            } else {
                handle_http_client(cfd);
            }
        }
    }
    return 0;
}
