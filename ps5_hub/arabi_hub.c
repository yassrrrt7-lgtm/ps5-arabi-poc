/*
 * PS5 Arabi Hub v8.0 — Clean Remote Range Bridge for PS5 5.50 + ShadowMountPlus 1.7
 * ZERO unionfs loop (prevents Kernel Panic on game exit).
 * Connects outbound over raw TCP (bore.pub:PORT) to PS5 Arabi Studio on GitHub Codespaces.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>
#include <time.h>
#include <unistd.h>
#include <bearssl.h>

#include "dashboard_html.h"
#include "rdr2_hook_types.h"
#include "rdr2_menu_pic_blob.h"

#define HTTP_PORT 8080
#define MAX_PATH_LEN 1024
#define CHUNK_BUF_SIZE (1024 * 1024)
#define STREAM_CHUNK_SIZE (512 * 1024)
#define IO_TIMEOUT_MS 15000

#ifndef ARABI_HUB_VERSION
#define ARABI_HUB_VERSION "v8.1-afr"
#endif
#ifndef ARABI_HUB_BUILD
#define ARABI_HUB_BUILD 126
#endif
#define ARABI_STR_HELPER_(x) #x
#define ARABI_STR_(x) ARABI_STR_HELPER_(x)
static const char ARABI_BUILD_TAG[] __attribute__((used)) =
    "ARABI_HUB_BUILD_TAG:" ARABI_STR_(ARABI_HUB_BUILD) ";";

#define ARABI_CHAIN_ELF_PATH   "/data/arabi_hub_latest.elf"
#define ARABI_CHAIN_META_PATH  "/data/arabi_hub_latest.meta"
#define ARABI_CHAIN_TRIES_PATH "/data/arabi_hub_latest.tries"
#define ARABI_CHAIN_MIN_SIZE   (64LL * 1024)
#define ARABI_CHAIN_MAX_SIZE   (16LL * 1024 * 1024)

static char g_tunnel_host[128] = "141.147.135.41";
static int g_tunnel_port = 47855;
static volatile int g_bridge_running = 1;
static volatile int g_bridge_connected = 0;
static pthread_mutex_t g_sock_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_active_sock = -1;
static char g_active_title[64] = "";
static char g_active_app0[MAX_PATH_LEN] = "";
static pthread_mutex_t g_active_app0_lock = PTHREAD_MUTEX_INITIALIZER;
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

static int pwrite_all(int fd, const void *buf, size_t len, off_t off) {
    const char *p = (const char *)buf;
    size_t left = len;
    off_t cur = off;
    while (left > 0) {
        ssize_t w = pwrite(fd, p, left, cur);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) {
            errno = EIO;
            return -1;
        }
        p += (size_t)w;
        cur += (off_t)w;
        left -= (size_t)w;
    }
    return 0;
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

/* ==================== Arabi-AFR v2.0 (W^X Split RX/RW, 2048-Entry Hash Table, Fios2, Watchdog) ==================== */
#define AFR_MAX_PAIRS       2048
#define AFR_HASH_BUCKETS    4096
#define AFR_HASH_MASK       (AFR_HASH_BUCKETS - 1)
#define AFR_MAX_HOOKS       4096
#define AFR_STUB_CODE_SIZE  16384ULL
#define AFR_STUB_DATA_SIZE  (512ULL * 1024ULL)
#define AFR_NUM_FUNCS       21
#define AFR_DATA_HDR_SIZE   64ULL
#define AFR_HASH_TABLE_OFF  64ULL
#define AFR_HASH_SLOT_SIZE  32ULL
#define AFR_STR_POOL_OFF    (AFR_HASH_TABLE_OFF + (uint64_t)AFR_HASH_BUCKETS * AFR_HASH_SLOT_SIZE)
#define AFR_MAX_WD_ENTRIES  32

static volatile int g_afr_running = 1;
static volatile int g_afr_exited = 0;
static volatile int g_afr_auto_disabled = 0;

#define ARABI_HUB_PID_FILE  "/data/arabi_hub.pid"
#define ARABI_HUB_LOCK_FILE "/data/arabi_hub.lock"
static int g_hub_lock_fd = -1;
static int g_http_srv_fd = -1;

static void hub_remove_pid_if_owner(void) {
    int fd = open(ARABI_HUB_PID_FILE, O_RDONLY);
    if (fd < 0) return;
    char buf[32] = "";
    ssize_t rd = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (rd <= 0) return;
    buf[rd] = '\0';
    long stored = strtol(buf, NULL, 10);
    if (stored == (long)getpid()) {
        unlink(ARABI_HUB_PID_FILE);
    }
}

static void hub_write_pid_file(void) {
    const char *tmp_path = "/data/arabi_hub.pid.tmp";
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%ld\n", (long)getpid());
    if (n > 0) (void)write(fd, buf, (size_t)n);
    close(fd);
    (void)rename(tmp_path, ARABI_HUB_PID_FILE);
}

static void hub_release_lock(void) {
    if (g_hub_lock_fd >= 0) {
        (void)flock(g_hub_lock_fd, LOCK_UN);
        close(g_hub_lock_fd);
        g_hub_lock_fd = -1;
    }
}

static int hub_try_acquire_lock(void) {
    if (g_hub_lock_fd >= 0) return 1;
    int fd = open(ARABI_HUB_LOCK_FILE, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return 0;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        g_hub_lock_fd = fd;
        return 1;
    }
    close(fd);
    return 0;
}

static void hub_wait_and_kill_pid(pid_t old_pid) {
    if (old_pid <= 1 || old_pid == getpid()) return;
    if (kill(old_pid, 0) != 0) return;
    (void)kill(old_pid, SIGTERM);
    for (int i = 0; i < 10; i++) {
        usleep(50000);
        if (kill(old_pid, 0) != 0) return;
    }
    (void)kill(old_pid, SIGKILL);
    for (int i = 0; i < 6; i++) {
        usleep(50000);
        if (kill(old_pid, 0) != 0) return;
    }
}

static void hub_terminate_previous_instances(void) {
    /* 1) Terminate PID recorded in /data/arabi_hub.pid */
    int fd = open(ARABI_HUB_PID_FILE, O_RDONLY);
    if (fd >= 0) {
        char buf[32] = "";
        ssize_t rd = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (rd > 0) {
            buf[rd] = '\0';
            pid_t old_pid = (pid_t)strtol(buf, NULL, 10);
            if (old_pid > 1 && old_pid != getpid()) {
                hub_wait_and_kill_pid(old_pid);
            }
        }
    }

    /* 2) Catch legacy instances (no PID file) strictly by exact ki_comm == "arabi_hub" */
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
    size_t sz = 0;
    if (sysctl(mib, 3, NULL, &sz, NULL, 0) == 0 && sz > 0) {
        void *pbuf = malloc(sz + 4096);
        if (pbuf) {
            size_t got = sz + 4096;
            if (sysctl(mib, 3, pbuf, &got, NULL, 0) == 0 && got > 0) {
                char *p = (char *)pbuf;
                char *end = p + got;
                pid_t self = getpid();
                while (p < end) {
                    struct kinfo_proc *ki = (struct kinfo_proc *)p;
                    if (ki->ki_structsize <= 0) break;
                    if (ki->ki_pid > 1 && ki->ki_pid != self &&
                        strcmp(ki->ki_comm, "arabi_hub") == 0) {
                        hub_wait_and_kill_pid(ki->ki_pid);
                    }
                    p += ki->ki_structsize;
                }
            }
            free(pbuf);
        }
    }
}
static pthread_mutex_t g_afr_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_afr_hooked_pid = -1;
static char g_afr_hooked_tid[16] = "";
static int g_afr_hooks_installed = 0;
static uint64_t g_afr_stub_page = 0;      /* stub_code (RX only) */
static size_t g_afr_stub_size = 0;
static uint64_t g_afr_stub_data = 0;      /* stub_data (RW only) */
static size_t g_afr_stub_data_size = 0;
static char g_afr_last_error[128] = "";
static char g_afr_sandbox_status[32] = "unknown"; /* "ok" | "mirrored" | "av_bridge" | "chroot_blocked" | "unknown" */
static char g_afr_sandbox_root[128] = "";         /* verified in-game alt root (e.g. /data/arabi_afr/<TID>, /temp0/arabi_afr/<TID>, /av_contents/arabi_afr/<TID>) */
static char g_afr_sandbox_msg[512] = "";
static char g_afr_sandbox_dirs[512] = "";         /* diagnostic summary of /mnt/sandbox/<TID>_000/ entries */
static char g_afr_sandbox_mounts[1024] = "";      /* live read-only mount summary for /mnt/sandbox/<TID>_000/ (#140) */
static pthread_mutex_t g_afr_bridge_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_afr_bridge_dir[MAX_PATH_LEN] = "";
static int g_afr_bridge_isolated = 0; /* 1 when candidate is OS per-game isolated (e.g. content_tmp/<TID>) */
static char g_afr_wx_win_name[64] = "";           /* cached winning wx candidate symbol name (#136) */
static uint64_t g_afr_wx_win_got = 0;             /* cached winning wx GOT addr (#136) */
static char g_afr_wx_win_tid[16] = "";            /* TID owning the cached wx winner (#136) */
static pid_t g_afr_wx_win_pid = -1;               /* PID owning the cached wx winner (#136) */

/* Standalone privilege self-check state (build #128) */
static volatile sig_atomic_t g_shutdown_req = 0;
static int g_priv_uid = -1;
static int g_priv_euid = -1;
static int g_priv_data_ok = 0;
static int g_priv_pfsmnt_ok = 0;
static int g_priv_afr_dir_ok = 0;
static int g_priv_kern_ok = 0;
static char g_priv_summary[192] = "not_checked";

static int hub_dir_writable_probe(const char *dir_path) {
    struct stat st;
    if (!dir_path || !dir_path[0]) return 0;
    if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    closedir(d);
    char test_path[MAX_PATH_LEN];
    snprintf(test_path, sizeof(test_path), "%s/.arabi_wtest_%d", dir_path, (int)getpid());
    int fd = open(test_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return 0;
    ssize_t wr = write(fd, "1", 1);
    close(fd);
    unlink(test_path);
    return (wr == 1) ? 1 : 0;
}

static void hub_priv_selfcheck(void) {
    struct stat st;
    int uid = (int)getuid();
    int euid = (int)geteuid();
    /* Real write probe instead of access()/AT_EACCESS false negatives on /data (#136) */
    int data_ok = hub_dir_writable_probe("/data");
    int pfsmnt_ok = (stat("/mnt/sandbox/pfsmnt", &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
    mkdir("/data/arabi_afr", 0755);
    chmod("/data/arabi_afr", 0755);
    int afr_ok = hub_dir_writable_probe("/data/arabi_afr");

    int kern_ok = 0;
    uint32_t self_hk = 0;
    if (kernel_dynlib_handle(getpid(), "libkernel_web.sprx", &self_hk) == 0 && self_hk != 0) {
        kern_ok = 1;
    } else if (kernel_dynlib_handle(getpid(), "libkernel.sprx", &self_hk) == 0 && self_hk != 0) {
        kern_ok = 1;
    } else {
        int mib_p[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
        size_t need = 0;
        if (sysctl(mib_p, 4, NULL, &need, NULL, 0) == 0 && need > 0) kern_ok = 1;
    }

    pthread_mutex_lock(&g_afr_lock);
    g_priv_uid = uid;
    g_priv_euid = euid;
    g_priv_data_ok = data_ok;
    g_priv_pfsmnt_ok = pfsmnt_ok;
    g_priv_afr_dir_ok = afr_ok;
    g_priv_kern_ok = kern_ok;
    snprintf(g_priv_summary, sizeof(g_priv_summary),
             "uid=%d euid=%d data=%d pfsmnt=%d afr=%d kern=%d",
             uid, euid, data_ok, pfsmnt_ok, afr_ok, kern_ok);
    pthread_mutex_unlock(&g_afr_lock);

    fprintf(stderr, "[arabi_hub] priv_selfcheck: %s\n", g_priv_summary);
    if (!kern_ok || !data_ok || euid != 0) {
        fprintf(stderr, "[arabi_hub] WARN: incomplete privileges from loader (%s)\n", g_priv_summary);
    }
}

#define AFR_TRACE_LOG    "/data/arabi_afr_trace.log"
#define AFR_TRACE_PREV   "/data/arabi_afr_trace.prev"
#define AFR_ATTEMPT_LOCK "/data/arabi_afr_attempt.lock"

static void afr_trace_reset(void) {
    struct stat tst;
    if (stat(AFR_TRACE_LOG, &tst) == 0 && tst.st_size > 0) {
        (void)rename(AFR_TRACE_LOG, AFR_TRACE_PREV);
    }
    int fd = open(AFR_TRACE_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
}

static void afr_trace(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf) - 1) n = (int)(sizeof(buf) - 2);
    buf[n++] = '\n';
    int fd = open(AFR_TRACE_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        close(fd);
    }
}

static void afr_read_trace_file_tail(const char *path, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    int tfd = open(path, O_RDONLY);
    if (tfd < 0) return;
    struct stat tst;
    off_t max_rd = (off_t)(out_sz - 1);
    if (fstat(tfd, &tst) == 0 && tst.st_size > max_rd) {
        lseek(tfd, tst.st_size - max_rd, SEEK_SET);
    }
    ssize_t trd = read(tfd, out, (size_t)max_rd);
    if (trd > 0) out[trd] = '\0';
    close(tfd);
}

static void afr_read_trace_tail(char *out, size_t out_sz) {
    afr_read_trace_file_tail(AFR_TRACE_LOG, out, out_sz);
}

static void afr_read_prev_trace_tail(char *out, size_t out_sz) {
    afr_read_trace_file_tail(AFR_TRACE_PREV, out, out_sz);
}

static void afr_read_last_trace_line(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    int fd = open(AFR_TRACE_LOG, O_RDONLY);
    if (fd < 0) return;
    char buf[1024];
    ssize_t rd = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (rd <= 0) return;
    buf[rd] = '\0';
    while (rd > 0 && (buf[rd - 1] == '\n' || buf[rd - 1] == '\r')) {
        buf[--rd] = '\0';
    }
    char *last = strrchr(buf, '\n');
    const char *src = last ? (last + 1) : buf;
    snprintf(out, out_sz, "%s", src);
}

typedef struct {
    char orig[256];       /* normalized lowercase relative path */
    char alt[256];        /* /data/arabi_afr/<TID>/<rel> */
} AfrPair;

typedef struct __attribute__((packed)) {
    uint64_t hash;        /* 0 = empty slot */
    uint64_t orig_ptr;    /* remote ptr in stub_data string pool */
    uint64_t alt_ptr;     /* remote ptr in stub_data string pool */
    uint32_t open_hits;   /* +0x18: atomic increment for open/_open/sceKernelOpen/fopen/openat/sceFios*Open* */
    uint32_t stat_hits;   /* +0x1C: atomic increment for stat/sceKernelStat/lstat/access/sceFios*Stat* */
} AfrHashSlot;
_Static_assert(sizeof(AfrHashSlot) == 32, "AfrHashSlot must be 32 bytes");

typedef struct {
    uint64_t got_addr;
    uint64_t stub_addr;
    int prot;
} AfrGotTarget;

typedef struct {
    char title_id[16];
    int crash_count;
    int disabled;
    time_t last_deploy_ts;
    time_t disabled_at;
    char last_diag[256];
} AfrWatchdogEntry;

static pthread_mutex_t g_afr_wd_lock = PTHREAD_MUTEX_INITIALIZER;
static AfrWatchdogEntry g_afr_wd[AFR_MAX_WD_ENTRIES];
static int g_afr_wd_cnt = 0;

/* Forward declarations of SYNAPSE clean-arena helpers (defined later in file) */
static int synapse_is_pid_alive(pid_t pid);
static void synapse_note_seen_pid(pid_t pid, uint64_t *elapsed_ms_out);
static int synapse_is_proc_eboot_ready(pid_t pid, char *reason_out, size_t reason_sz);
static int synapse_query_arena_vmmap(pid_t pid, uint64_t base, uint64_t min_size, int *out_prot);
static int synapse_is_arena_in_vmmap(pid_t pid, uint64_t base, uint64_t min_size);
static int synapse_verify_rw_state_va(pid_t pid, uint64_t *state_va_io, uint64_t *state_slack_io);
static int synapse_find_eboot_layout_ex(
    pid_t game_pid, const char *app0_hint, const char *tid_hint,
    uint64_t *mapbase_out, Elf64_Ehdr *ehdr_out, Elf64_Phdr *phdrs_out,
    uint64_t *first_vaddr_out, int *from_file_out, char *err_out, size_t err_sz);
static int synapse_find_eboot_layout(
    pid_t game_pid, uint64_t *mapbase_out, Elf64_Ehdr *ehdr_out, Elf64_Phdr *phdrs_out,
    uint64_t *first_vaddr_out, int *from_file_out, char *err_out, size_t err_sz);
static void synapse_scan_eboot_slacks(
    pid_t game_pid, uint64_t mapbase, const Elf64_Ehdr *ehdr, const Elf64_Phdr *phdrs,
    uint64_t first_vaddr, int from_file,
    uint64_t *code_va_out, int *code_needs_rx_out, uint64_t *code_slack_out,
    uint64_t *state_va_out, uint64_t *state_slack_out);
static void synapse_scan_elf_slacks(
    pid_t game_pid, uint64_t mod_base,
    uint64_t *code_va_out, int *code_needs_rx_out, uint64_t *code_slack_out,
    uint64_t *state_va_out, uint64_t *state_slack_out);
static size_t synapse_build_bootstrapper(uint8_t *out, uint64_t state_va, uint32_t init_sz);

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

/* ---- Hard Protocol-Level Blocklist (Save Data & System Protection) ---- */
static int is_blocked_protected_path(const char *path) {
    if (!path || !path[0]) return 0;
    char low[MAX_PATH_LEN];
    size_t i = 0;
    for (; i < sizeof(low) - 1 && path[i]; i++) {
        char c = path[i];
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = (char)(c | 0x20);
        low[i] = c;
    }
    low[i] = '\0';
    if (strstr(low, "/user/system/") != NULL || strcmp(low, "/user/system") == 0) return 1;
    if (strstr(low, "/savedata") != NULL) {
        if (strncmp(low, "/user/home/", 11) == 0 || strncmp(low, "/mnt/sandbox/", 13) == 0) return 1;
        return 1;
    }
    if (strstr(low, "savedata") != NULL &&
        (strstr(low, "/user/home/") != NULL || strstr(low, "/mnt/sandbox/") != NULL)) {
        return 1;
    }
    return 0;
}

/* ---- AFR Auto-Quarantine Watchdog (2 consecutive <15s crashes -> auto-disable) ---- */
static AfrWatchdogEntry *afr_wd_get_or_add(const char *tid) {
    for (int i = 0; i < g_afr_wd_cnt; i++) {
        if (strcmp(g_afr_wd[i].title_id, tid) == 0) return &g_afr_wd[i];
    }
    if (g_afr_wd_cnt < AFR_MAX_WD_ENTRIES) {
        AfrWatchdogEntry *e = &g_afr_wd[g_afr_wd_cnt++];
        memset(e, 0, sizeof(*e));
        snprintf(e->title_id, sizeof(e->title_id), "%s", tid);
        return e;
    }
    return NULL;
}

static void afr_wd_note_deploy(const char *tid) {
    if (!tid || !tid[0]) return;
    pthread_mutex_lock(&g_afr_wd_lock);
    AfrWatchdogEntry *e = afr_wd_get_or_add(tid);
    if (e) {
        e->crash_count = 0;
        e->disabled = 0;
        e->last_deploy_ts = time(NULL);
        snprintf(e->last_diag, sizeof(e->last_diag), "AFR deployed/armed");
    }
    pthread_mutex_unlock(&g_afr_wd_lock);
}

static int afr_wd_is_disabled(const char *tid, char *diag_out, size_t dsz) {
    if (!tid || !tid[0]) return 0;
    pthread_mutex_lock(&g_afr_wd_lock);
    for (int i = 0; i < g_afr_wd_cnt; i++) {
        if (strcmp(g_afr_wd[i].title_id, tid) == 0 && g_afr_wd[i].disabled) {
            if (diag_out && dsz > 0) snprintf(diag_out, dsz, "%s", g_afr_wd[i].last_diag);
            pthread_mutex_unlock(&g_afr_wd_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_afr_wd_lock);
    return 0;
}

static void afr_wd_clear(const char *tid) {
    pthread_mutex_lock(&g_afr_wd_lock);
    if (!tid || !tid[0]) {
        g_afr_wd_cnt = 0;
    } else {
        for (int i = 0; i < g_afr_wd_cnt; i++) {
            if (strcmp(g_afr_wd[i].title_id, tid) == 0) {
                g_afr_wd[i].crash_count = 0;
                g_afr_wd[i].disabled = 0;
                snprintf(g_afr_wd[i].last_diag, sizeof(g_afr_wd[i].last_diag), "cleared");
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_afr_wd_lock);
}

static void afr_wd_record_exit(const char *tid, long run_secs) {
    if (!tid || !tid[0]) return;
    pthread_mutex_lock(&g_afr_wd_lock);
    AfrWatchdogEntry *e = afr_wd_get_or_add(tid);
    if (e) {
        if (run_secs < 15) {
            e->crash_count++;
            snprintf(e->last_diag, sizeof(e->last_diag),
                     "Exited %lds (<15s) after AFR hook (crash %d/2)", run_secs, e->crash_count);
            if (e->crash_count >= 2) {
                e->disabled = 1;
                e->disabled_at = time(NULL);
                snprintf(e->last_diag, sizeof(e->last_diag),
                         "Auto-quarantined: 2 consecutive crashes <15s (last=%lds)", run_secs);
                fprintf(stderr, "[AFR-WD] %s: %s\n", tid, e->last_diag);
                char msg[256];
                snprintf(msg, sizeof(msg), "Arabi AFR: %s auto-disabled (2x <15s crash)", tid);
                afr_toast(msg);
            }
        } else {
            e->crash_count = 0;
            snprintf(e->last_diag, sizeof(e->last_diag), "Healthy run (%lds)", run_secs);
        }
    }
    pthread_mutex_unlock(&g_afr_wd_lock);
}

/* ---- Path Normalization & FNV-1a 64-bit Hash ---- */
static void afr_normalize_rel_path(const char *in, char *out, size_t out_sz) {
    char tmp[512];
    size_t w = 0;
    for (size_t i = 0; in[i] && w < sizeof(tmp) - 1; i++) {
        char c = in[i];
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = (char)(c | 0x20);
        if (c == '/' && w > 0 && tmp[w - 1] == '/') continue;
        tmp[w++] = c;
    }
    tmp[w] = '\0';

    const char *p = tmp;
    for (;;) {
        if (*p == '/') { p++; continue; }
        if (p[0] == '.' && p[1] == '/') { p += 2; continue; }
        if (strncmp(p, "app0-patch0/", 12) == 0) { p += 12; continue; }
        if (strncmp(p, "app0/", 5) == 0) { p += 5; continue; }
        if (strncmp(p, "patch0/", 7) == 0) { p += 7; continue; }
        break;
    }
    snprintf(out, out_sz, "%s", p);
}

static uint64_t afr_fnv1a64(const char *s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 0x100000001b3ULL;
    }
    return (h == 0) ? 1ULL : h;
}

static int afr_collect_pairs_ex(
    const char *base_dir,
    const char *alt_base_dir,
    const char *rel_prefix,
    AfrPair *pairs,
    int *count,
    int max_pairs
) {
    if (*count >= max_pairs) return *count;
    DIR *d = opendir(base_dir);
    if (!d) return *count;
    const char *eff_alt_base = (alt_base_dir && alt_base_dir[0]) ? alt_base_dir : base_dir;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *count < max_pairs) {
        /* Skip ., .., and all hidden files/dirs (e.g. .probe, .staging_*, .prev_*) */
        if (ent->d_name[0] == '.') continue;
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
            afr_normalize_rel_path(rel, pairs[idx].orig, sizeof(pairs[idx].orig));
            snprintf(pairs[idx].alt, sizeof(pairs[idx].alt), "%s/%s", eff_alt_base, rel);
            if (pairs[idx].orig[0]) (*count)++;
        } else if (S_ISDIR(st.st_mode)) {
            afr_collect_pairs_ex(full, eff_alt_base, rel, pairs, count, max_pairs);
        }
    }
    closedir(d);
    return *count;
}

static int afr_collect_pairs(const char *base_dir, const char *rel_prefix, AfrPair *pairs, int *count, int max_pairs) {
    return afr_collect_pairs_ex(base_dir, base_dir, rel_prefix, pairs, count, max_pairs);
}

static int afr_any_files_exist(void) {
    DIR *d = opendir("/data/arabi_afr");
    if (!d) return 0;
    struct dirent *ent;
    int found = 0;
    while ((ent = readdir(d)) != NULL && !found) {
        if (ent->d_name[0] == '.') continue;
        if (strncmp(ent->d_name, "PPSA", 4) != 0 && strncmp(ent->d_name, "CUSA", 4) != 0) continue;
        char sub[MAX_PATH_LEN];
        snprintf(sub, sizeof(sub), "/data/arabi_afr/%s", ent->d_name);
        AfrPair tmp[1];
        int cnt = 0;
        afr_collect_pairs(sub, "", tmp, &cnt, 1);
        if (cnt > 0) found = 1;
    }
    closedir(d);
    return found;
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
                    if (ki->ki_stat == SZOMB || ki->ki_stat == SIDL) continue;
                    if (ki->ki_flag & P_WEXIT) continue;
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

static pid_t vision_find_pid_by_comm(const char *target_comm) {
    pid_t found = -1;
    int mib_p[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t pbuf_sz = 0;
    if (sysctl(mib_p, 4, NULL, &pbuf_sz, NULL, 0) == 0 && pbuf_sz > 0) {
        void *pbuf = malloc(pbuf_sz);
        if (pbuf) {
            if (sysctl(mib_p, 4, pbuf, &pbuf_sz, NULL, 0) == 0) {
                for (char *ptr = (char *)pbuf; ptr < (char *)pbuf + pbuf_sz;) {
                    struct kinfo_vmentry; /* unused */
                    struct kinfo_proc *ki = (struct kinfo_proc *)ptr;
                    if (ki->ki_structsize <= 0) break;
                    ptr += ki->ki_structsize;
                    if (ki->ki_pid <= 1) continue;
                    if (strcmp(ki->ki_comm, target_comm) == 0 || strstr(ki->ki_comm, target_comm) != NULL) {
                        found = ki->ki_pid;
                        break;
                    }
                }
            }
            free(pbuf);
        }
    }
    return found;
}

/* Safe zero-mount file mirror into a writable directory already inside the game's sandbox.
 * Never calls mount/nmount/unionfs (zero Kernel Panic risk on game exit) and never touches saves. */
static int afr_copy_file_if_changed(const char *src_path, const char *dst_path) {
    struct stat sst, dst;
    if (stat(src_path, &sst) != 0 || !S_ISREG(sst.st_mode)) return -1;
    if (stat(dst_path, &dst) == 0 && S_ISREG(dst.st_mode)) {
        if (dst.st_dev == sst.st_dev && dst.st_ino == sst.st_ino) {
            chmod(dst_path, 0644);
            return 0; /* same inode — never copy/truncate self */
        }
        if (dst.st_size == sst.st_size && dst.st_mtime >= sst.st_mtime) {
            chmod(dst_path, 0644);
            return 0; /* already up-to-date */
        }
    }
    char tmp_path[MAX_PATH_LEN];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    int sfd = open(src_path, O_RDONLY);
    if (sfd < 0) return -1;
    int dfd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dfd < 0) {
        close(sfd);
        return -1;
    }
    unsigned char *buf = (unsigned char *)malloc(65536);
    if (!buf) {
        close(sfd);
        close(dfd);
        unlink(tmp_path);
        return -1;
    }
    int ok = 1;
    ssize_t nr;
    while ((nr = read(sfd, buf, 65536)) > 0) {
        ssize_t off = 0;
        while (off < nr) {
            ssize_t nw = write(dfd, buf + off, (size_t)(nr - off));
            if (nw <= 0) {
                if (nw < 0 && errno == EINTR) continue;
                ok = 0;
                break;
            }
            off += nw;
        }
        if (!ok) break;
    }
    if (nr < 0) ok = 0;
    free(buf);
    close(sfd);
    if (close(dfd) != 0) ok = 0;
    if (!ok) {
        unlink(tmp_path);
        return -1;
    }
    chmod(tmp_path, 0644);
    if (rename(tmp_path, dst_path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    chmod(dst_path, 0644);
    return 1;
}

static void afr_mkdir_p_0755(const char *path) {
    char tmp[MAX_PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) == 0) chmod(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
    chmod(tmp, 0755);
}

static int afr_sync_dir_to_sandbox(const char *src_dir, const char *dst_dir, int *copied_out) {
    DIR *d = opendir(src_dir);
    if (!d) return -1;
    afr_mkdir_p_0755(dst_dir);
    chmod(dst_dir, 0755);
    int rc = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char sfull[MAX_PATH_LEN], dfull[MAX_PATH_LEN];
        snprintf(sfull, sizeof(sfull), "%s/%s", src_dir, ent->d_name);
        snprintf(dfull, sizeof(dfull), "%s/%s", dst_dir, ent->d_name);
        struct stat st;
        if (stat(sfull, &st) != 0) continue;
        if (S_ISREG(st.st_mode)) {
            int cr = afr_copy_file_if_changed(sfull, dfull);
            if (cr < 0) {
                rc = -1;
                break;
            }
            if (cr > 0 && copied_out) (*copied_out)++;
        } else if (S_ISDIR(st.st_mode)) {
            if (afr_sync_dir_to_sandbox(sfull, dfull, copied_out) != 0) {
                rc = -1;
                break;
            }
        }
    }
    closedir(d);
    return rc;
}

static uint64_t afr_calc_dir_bytes(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    uint64_t total = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISREG(st.st_mode)) {
            if (st.st_size > 0) total += (uint64_t)st.st_size;
        } else if (S_ISDIR(st.st_mode)) {
            total += afr_calc_dir_bytes(full);
        }
    }
    closedir(d);
    return total;
}

static void afr_collect_sandbox_dirs(const char *sb_dir, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    DIR *d = opendir(sb_dir);
    if (!d) {
        snprintf(out, out_sz, "opendir_err=%d", errno);
        return;
    }
    uid_t eff_uid = geteuid();
    size_t pos = 0;
    int first = 1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full), "%s/%s", sb_dir, ent->d_name);
        struct stat lst;
        const char *kind = "?";
        unsigned int mode = 0;
        long long free_mb = -1;
        int wr_ok = 0;
        if (lstat(full, &lst) == 0) {
            mode = (unsigned int)(lst.st_mode & 0777);
            if (S_ISDIR(lst.st_mode)) kind = "d";
            else if (S_ISREG(lst.st_mode)) kind = "f";
            else if (S_ISLNK(lst.st_mode)) kind = "l";
            if (S_ISDIR(lst.st_mode)) {
                struct statvfs sv;
                if (statvfs(full, &sv) == 0) {
                    free_mb = (long long)(((uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize) / (1024ULL * 1024ULL));
                }
                struct statfs sf;
                if (statfs(full, &sf) == 0) {
                    int rdonly = (sf.f_flags & MNT_RDONLY) ? 1 : 0;
                    wr_ok = (!rdonly && (eff_uid == 0 || (lst.st_mode & 0222))) ? 1 : 0;
                }
            }
        }
        char item[128];
        if (free_mb >= 0) {
            snprintf(item, sizeof(item), "%s%s(%s,0%o,w=%d,%lldMB)",
                     first ? "" : ";", ent->d_name, kind, mode, wr_ok, free_mb);
        } else {
            snprintf(item, sizeof(item), "%s%s(%s,0%o,w=%d)",
                     first ? "" : ";", ent->d_name, kind, mode, wr_ok);
        }
        size_t ilen = strlen(item);
        if (pos + ilen + 1 >= out_sz) break;
        memcpy(out + pos, item, ilen + 1);
        pos += ilen;
        first = 0;
    }
    closedir(d);
    if (pos == 0) snprintf(out, out_sz, "(empty)");
}

/* ---- Sandbox Probe & Safe Mirror (standalone elfldr without etaHEN) ----
 * Priority:
 *   1) Direct /data/arabi_afr/<TID> if already visible inside /mnt/sandbox/<TID>_000/data
 *      (or when no chroot dir exists).
 *   2) If chroot_blocked, mirror changed AFR files (zero mount/kernel patch!) into a writable
 *      in-sandbox subdir: data -> temp0 -> download0 -> tmp -> common -> root(/arabi_afr/<TID>)
 *      under /mnt/sandbox/<TID>_000/, requiring writability + statvfs free > afr_bytes + 32 MB.
 *   3) Otherwise clear alt_root and report chroot_blocked honestly in AFR_PROBE (fail-safe: no hooks). */
/* Stage-2 isolated helpers (#139): official OS-mounted /user/av_contents (or /user/temp/common_temp)
 * hardlink bridge (Zero-Copy, zero nmount, zero unmount). ONLY reached when ok and mirrored fail. */
static void afr_rm_tree(const char *path, int depth) {
    if (!path || !path[0] || depth > 16) return;
    struct stat lst;
    if (lstat(path, &lst) != 0) return;
    if (!S_ISDIR(lst.st_mode) || S_ISLNK(lst.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char full[MAX_PATH_LEN];
            int n = snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
            if (n <= 0 || (size_t)n >= sizeof(full)) continue;
            afr_rm_tree(full, depth + 1);
        }
        closedir(d);
    }
    rmdir(path);
}

static void afr_cleanup_bridge_dir(const char *reason) {
    char bdir[MAX_PATH_LEN] = "";
    int keep_cached = 0;
    int is_exit = (reason && (strcmp(reason, "game_exit") == 0 || strcmp(reason, "retry_pid_exit") == 0));
    pthread_mutex_lock(&g_afr_bridge_lock);
    if (!g_afr_bridge_dir[0]) {
        pthread_mutex_unlock(&g_afr_bridge_lock);
        return;
    }
    if (is_exit && g_afr_bridge_isolated) {
        snprintf(bdir, sizeof(bdir), "%s", g_afr_bridge_dir);
        keep_cached = 1;
    } else {
        snprintf(bdir, sizeof(bdir), "%s", g_afr_bridge_dir);
        g_afr_bridge_dir[0] = '\0';
        g_afr_bridge_isolated = 0;
    }
    pthread_mutex_unlock(&g_afr_bridge_lock);

    if (keep_cached) {
        afr_trace("bridge: keep_cached reason=%s dir=%s", reason, bdir);
        return;
    }

    afr_rm_tree(bdir, 0);
    /* Try removing shared parent arabi_afr dir only if completely empty (ENOTEMPTY is expected otherwise) */
    char parent[MAX_PATH_LEN];
    snprintf(parent, sizeof(parent), "%s", bdir);
    char *slash = strrchr(parent, '/');
    if (slash && slash > parent) {
        *slash = '\0';
        (void)rmdir(parent);
    }
    afr_trace("bridge: cleanup reason=%s dir=%s", reason ? reason : "unspecified", bdir);
}

static int afr_copy_file_bytes(const char *src, const char *dst) {
    int sfd = open(src, O_RDONLY);
    if (sfd < 0) return -1;
    int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dfd < 0) {
        int e = errno;
        close(sfd);
        errno = e;
        return -1;
    }
    size_t buf_sz = 1024U * 1024U;
    uint8_t *buf = (uint8_t *)malloc(buf_sz);
    if (!buf) {
        buf_sz = 65536U;
        buf = (uint8_t *)malloc(buf_sz);
    }
    if (!buf) {
        close(sfd);
        close(dfd);
        errno = ENOMEM;
        return -1;
    }
    int rc = 0;
    ssize_t nr;
    while ((nr = read(sfd, buf, buf_sz)) > 0) {
        size_t off = 0;
        while (off < (size_t)nr) {
            ssize_t nw = write(dfd, buf + off, (size_t)nr - off);
            if (nw <= 0) {
                rc = -1;
                break;
            }
            off += (size_t)nw;
        }
        if (rc != 0) break;
    }
    if (nr < 0) rc = -1;
    int saved_err = (rc != 0) ? errno : 0;
    free(buf);
    close(sfd);
    close(dfd);
    if (rc == 0) chmod(dst, 0644);
    else errno = saved_err;
    return rc;
}

static void afr_bridge_prune_stale(const char *src_dir, const char *dst_dir, int depth) {
    if (!src_dir || !dst_dir || depth > 16) return;
    DIR *d = opendir(dst_dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (depth == 0 && strcmp(ent->d_name, ".probe") == 0) continue;
        char sfull[MAX_PATH_LEN], dfull[MAX_PATH_LEN];
        int sn = snprintf(sfull, sizeof(sfull), "%s/%s", src_dir, ent->d_name);
        int dn = snprintf(dfull, sizeof(dfull), "%s/%s", dst_dir, ent->d_name);
        if (sn <= 0 || (size_t)sn >= sizeof(sfull) || dn <= 0 || (size_t)dn >= sizeof(dfull)) continue;

        struct stat slst, dlst;
        if (lstat(dfull, &dlst) != 0) continue;
        if (lstat(sfull, &slst) != 0) {
            afr_rm_tree(dfull, 0);
            continue;
        }
        if (S_ISDIR(dlst.st_mode) && S_ISDIR(slst.st_mode)) {
            afr_bridge_prune_stale(sfull, dfull, depth + 1);
        } else if (S_ISDIR(dlst.st_mode) != S_ISDIR(slst.st_mode)) {
            afr_rm_tree(dfull, 0);
        }
    }
    closedir(d);
}

static void afr_bridge_sync_tree(
    const char *src_dir, const char *dst_dir,
    int *hl_cnt, int *cp_cnt, int *sk_cnt, int *fail_cnt, int *first_errno,
    int *link_err_out, long long *src_dev_out, long long *dst_dev_out,
    int *has_sdev, int *has_ddev,
    int depth
) {
    if (!src_dir || !dst_dir || depth > 16) return;
    afr_mkdir_p_0755(dst_dir);
    chmod(dst_dir, 0755);
    if (dst_dev_out && has_ddev && !(*has_ddev)) {
        struct stat dst_st;
        if (stat(dst_dir, &dst_st) == 0) {
            *dst_dev_out = (long long)dst_st.st_dev;
            *has_ddev = 1;
        }
    }
    DIR *d = opendir(src_dir);
    if (!d) {
        if (fail_cnt) (*fail_cnt)++;
        if (first_errno && *first_errno == 0) *first_errno = errno;
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char sfull[MAX_PATH_LEN], dfull[MAX_PATH_LEN];
        int sn = snprintf(sfull, sizeof(sfull), "%s/%s", src_dir, ent->d_name);
        int dn = snprintf(dfull, sizeof(dfull), "%s/%s", dst_dir, ent->d_name);
        if (sn <= 0 || (size_t)sn >= sizeof(sfull) || dn <= 0 || (size_t)dn >= sizeof(dfull)) continue;

        struct stat slst;
        if (stat(sfull, &slst) != 0) continue;
        if (S_ISDIR(slst.st_mode)) {
            afr_bridge_sync_tree(sfull, dfull, hl_cnt, cp_cnt, sk_cnt, fail_cnt, first_errno,
                                 link_err_out, src_dev_out, dst_dev_out, has_sdev, has_ddev, depth + 1);
        } else if (S_ISREG(slst.st_mode)) {
            if (src_dev_out && has_sdev && !(*has_sdev)) {
                *src_dev_out = (long long)slst.st_dev;
                *has_sdev = 1;
            }
            struct stat dlst;
            if (stat(dfull, &dlst) == 0 && S_ISREG(dlst.st_mode)) {
                if (dlst.st_dev == slst.st_dev && dlst.st_ino == slst.st_ino) {
                    if (hl_cnt) (*hl_cnt)++;
                    continue;
                }
                if (dlst.st_size == slst.st_size && dlst.st_mtime >= slst.st_mtime) {
                    if ((dlst.st_mode & 0777) != 0644) chmod(dfull, 0644);
                    if (sk_cnt) (*sk_cnt)++;
                    continue;
                }
            }
            chmod(sfull, 0644);
            unlink(dfull);
            errno = 0;
            if (link(sfull, dfull) == 0) {
                chmod(dfull, 0644);
                if (hl_cnt) (*hl_cnt)++;
            } else {
                int lerr = errno;
                if (link_err_out && *link_err_out == -999) *link_err_out = lerr;
                /* Fall back cleanly to fast 1MB buffered copy when link() fails */
                if (afr_copy_file_bytes(sfull, dfull) == 0) {
                    if (cp_cnt) (*cp_cnt)++;
                } else {
                    if (fail_cnt) (*fail_cnt)++;
                    if (first_errno && *first_errno == 0) *first_errno = lerr ? lerr : errno;
                }
            }
        }
    }
    closedir(d);
}

#define AFR_MAX_BRIDGE_CANDS 16

typedef struct {
    char host_base[MAX_PATH_LEN];
    char sb_on[MAX_PATH_LEN];
    char rel_on[256];
    unsigned long long free_mb;
    unsigned long long flags;
    int prio; /* 0 = common_temp, 1 = playready, 2 = content_tmp, 3 = other writable /user/ */
} AfrBridgeCand;

static int afr_ends_with(const char *s, const char *suffix) {
    if (!s || !suffix) return 0;
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    if (sl < xl) return 0;
    return (strcmp(s + (sl - xl), suffix) == 0) ? 1 : 0;
}

static int afr_cmp_bridge_cand(const void *a, const void *b) {
    const AfrBridgeCand *ca = (const AfrBridgeCand *)a;
    const AfrBridgeCand *cb = (const AfrBridgeCand *)b;
    if (ca->prio != cb->prio) return (ca->prio < cb->prio) ? -1 : 1;
    if (ca->free_mb != cb->free_mb) return (ca->free_mb > cb->free_mb) ? -1 : 1;
    return strcmp(ca->rel_on, cb->rel_on);
}

static void afr_append_trunc(char *buf, size_t buf_sz, size_t *pos, const char *txt) {
    if (!buf || buf_sz == 0 || !pos || !txt || *pos >= buf_sz - 1) return;
    size_t tlen = strlen(txt);
    size_t avail = (buf_sz - 1) - *pos;
    if (tlen > avail) tlen = avail;
    memcpy(buf + *pos, txt, tlen);
    *pos += tlen;
    buf[*pos] = '\0';
}

static int afr_probe_file_readable(const char *path) {
    struct stat st_pr;
    if (stat(path, &st_pr) != 0 || !S_ISREG(st_pr.st_mode)) return 0;
    int pfd = open(path, O_RDONLY);
    if (pfd < 0) return 0;
    char b[16];
    ssize_t nr = read(pfd, b, sizeof(b));
    close(pfd);
    return (nr > 0) ? 1 : 0;
}

/* Read-only mount discovery for /mnt/sandbox/<TID>_000/ (#141): zero nmount/unmount.
 * Uses getfsstat(..., MNT_NOWAIT) with dynamic buffer, falling back to locked getmntinfo(). */
static int afr_collect_sandbox_mounts_and_cands(
    const char *sb_dir,
    AfrBridgeCand *cands,
    int max_cands,
    char *summary_out,
    size_t summary_sz,
    int *sb_mnts_out,
    int *user_mnts_out,
    int *rdonly_out
) {
    static pthread_mutex_t s_afr_mntinfo_lock = PTHREAD_MUTEX_INITIALIZER;
    if (summary_out && summary_sz > 0) summary_out[0] = '\0';
    if (sb_mnts_out) *sb_mnts_out = 0;
    if (user_mnts_out) *user_mnts_out = 0;
    if (rdonly_out) *rdonly_out = 0;
    if (!sb_dir || !sb_dir[0]) return 0;

    char sb_prefix[MAX_PATH_LEN + 2];
    int pfx_len = snprintf(sb_prefix, sizeof(sb_prefix), "%s/", sb_dir);
    if (pfx_len <= 0 || (size_t)pfx_len >= sizeof(sb_prefix)) return 0;

    struct statfs *dyn_buf = NULL;
    struct statfs *mnts = NULL;
    int mnt_cnt = 0;
    int used_lock = 0;

    int est = getfsstat(NULL, 0, MNT_NOWAIT);
    if (est > 0) {
        int cap = est + 16;
        dyn_buf = (struct statfs *)malloc((size_t)cap * sizeof(struct statfs));
        if (dyn_buf) {
            int got = getfsstat(dyn_buf, (long)((size_t)cap * sizeof(struct statfs)), MNT_NOWAIT);
            if (got > 0) {
                mnts = dyn_buf;
                mnt_cnt = got;
            } else {
                free(dyn_buf);
                dyn_buf = NULL;
            }
        }
    }

    if (!mnts) {
        pthread_mutex_lock(&s_afr_mntinfo_lock);
        used_lock = 1;
        int got = getmntinfo(&mnts, MNT_NOWAIT);
        mnt_cnt = (got > 0 && mnts) ? got : 0;
    }

    int sb_mnt_cnt = 0;
    int user_mnt_cnt = 0;
    int rdonly_cnt = 0;
    int n_cands = 0;
    char ro_list[512] = "";
    size_t rlen = 0;
    char other_list[768] = "";
    size_t olen = 0;
    int other_emitted = 0;

    for (int i = 0; i < mnt_cnt; i++) {
        const char *on = mnts[i].f_mntonname;
        const char *from = mnts[i].f_mntfromname;
        if (strncmp(on, sb_prefix, (size_t)pfx_len) != 0) continue;
        sb_mnt_cnt++;

        const char *rel = on + pfx_len;
        if (!rel[0]) continue;
        char entry[320];
        if (strncmp(from, "/user/", 6) == 0) {
            int is_ro = (mnts[i].f_flags & MNT_RDONLY) ? 1 : 0;
            user_mnt_cnt++;
            if (is_ro) {
                rdonly_cnt++;
                snprintf(entry, sizeof(entry), "%s%s->%s(ro)", (rlen > 0) ? "," : "", from, rel);
                afr_append_trunc(ro_list, sizeof(ro_list), &rlen, entry);
            } else if (n_cands < max_cands) {
                int dup = 0;
                for (int j = 0; j < n_cands; j++) {
                    if (strcmp(cands[j].host_base, from) == 0 && strcmp(cands[j].rel_on, rel) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    AfrBridgeCand *c = &cands[n_cands];
                    memset(c, 0, sizeof(*c));
                    snprintf(c->host_base, sizeof(c->host_base), "%s", from);
                    snprintf(c->sb_on, sizeof(c->sb_on), "%s", on);
                    snprintf(c->rel_on, sizeof(c->rel_on), "%s", rel);
                    c->flags = (unsigned long long)mnts[i].f_flags;
                    if (afr_ends_with(rel, "/common_temp") || strcmp(rel, "common_temp") == 0 ||
                        afr_ends_with(from, "/common_temp")) {
                        c->prio = 0;
                    } else if (afr_ends_with(rel, "/playready") || strcmp(rel, "playready") == 0 ||
                               afr_ends_with(from, "/playready")) {
                        c->prio = 1;
                    } else if (afr_ends_with(rel, "/content_tmp") || strcmp(rel, "content_tmp") == 0 ||
                               afr_ends_with(from, "/content_tmp")) {
                        c->prio = 2;
                    } else {
                        c->prio = 3;
                    }
                    n_cands++;
                }
            }
        } else if (other_emitted < 12) {
            snprintf(entry, sizeof(entry), "%s%s->%s", (olen > 0) ? "," : "", from, rel);
            afr_append_trunc(other_list, sizeof(other_list), &olen, entry);
            other_emitted++;
        }
    }

    if (used_lock) {
        pthread_mutex_unlock(&s_afr_mntinfo_lock);
    }
    if (dyn_buf) {
        free(dyn_buf);
    }

    /* Enrich free_mb & (uid:gid:0mode) outside any getmntinfo lock (statvfs/stat on host_base only) */
    char user_list[768] = "";
    size_t ulen = 0;
    for (int i = 0; i < n_cands; i++) {
        struct statvfs sv;
        if (statvfs(cands[i].host_base, &sv) == 0) {
            cands[i].free_mb = ((unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize) / (1024ULL * 1024ULL);
        }
    }
    if (n_cands > 1) {
        qsort(cands, (size_t)n_cands, sizeof(AfrBridgeCand), afr_cmp_bridge_cand);
    }
    for (int i = 0; i < n_cands; i++) {
        struct stat ust;
        char entry[384];
        if (stat(cands[i].host_base, &ust) == 0) {
            snprintf(entry, sizeof(entry), "%s%s->%s(%u:%u:0%o)",
                     (ulen > 0) ? "," : "", cands[i].host_base, cands[i].rel_on,
                     (unsigned int)ust.st_uid, (unsigned int)ust.st_gid, (unsigned int)(ust.st_mode & 0777));
        } else {
            snprintf(entry, sizeof(entry), "%s%s->%s(stat_err=%d)",
                     (ulen > 0) ? "," : "", cands[i].host_base, cands[i].rel_on, errno);
        }
        afr_append_trunc(user_list, sizeof(user_list), &ulen, entry);
    }
    if (rlen > 0) {
        if (ulen > 0) afr_append_trunc(user_list, sizeof(user_list), &ulen, ",");
        afr_append_trunc(user_list, sizeof(user_list), &ulen, ro_list);
    }

    if (sb_mnts_out) *sb_mnts_out = sb_mnt_cnt;
    if (user_mnts_out) *user_mnts_out = user_mnt_cnt;
    if (rdonly_out) *rdonly_out = rdonly_cnt;
    if (summary_out && summary_sz > 0) {
        if (user_mnt_cnt > 0) {
            snprintf(summary_out, summary_sz, "mnts=%d user_mnts=[%s]", sb_mnt_cnt, user_list);
        } else {
            snprintf(summary_out, summary_sz, "mnts=%d user_mnts=[] src=[%s]", sb_mnt_cnt, other_list);
        }
    }
    return n_cands;
}

static void afr_run_sandbox_probe(const char *tid, char *alt_root_out, size_t alt_root_sz) {
    char tid_dir[MAX_PATH_LEN];
    char probe_path[MAX_PATH_LEN];
    snprintf(tid_dir, sizeof(tid_dir), "/data/arabi_afr/%s", tid);
    snprintf(probe_path, sizeof(probe_path), "%s/.probe", tid_dir);
    chmod("/data/arabi_afr", 0755);
    chmod(tid_dir, 0755);

    if (alt_root_out && alt_root_sz > 0) {
        alt_root_out[0] = '\0';
    }

    int fd = open(probe_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        const char *m = "ARABI_AFR_PROBE\n";
        (void)write(fd, m, strlen(m));
        close(fd);
        chmod(probe_path, 0644);
    }

    char sb_dir[MAX_PATH_LEN];
    snprintf(sb_dir, sizeof(sb_dir), "/mnt/sandbox/%s_000", tid);
    struct stat st;
    if (stat(sb_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        char dirs_diag[512] = "";
        afr_collect_sandbox_dirs(sb_dir, dirs_diag, sizeof(dirs_diag));
        pthread_mutex_lock(&g_afr_lock);
        snprintf(g_afr_sandbox_dirs, sizeof(g_afr_sandbox_dirs), "%s", dirs_diag);
        pthread_mutex_unlock(&g_afr_lock);

        char sb_data_probe[MAX_PATH_LEN];
        snprintf(sb_data_probe, sizeof(sb_data_probe), "%s/data/arabi_afr/%s/.probe", sb_dir, tid);
        if (stat(sb_data_probe, &st) == 0) {
            if (alt_root_out && alt_root_sz > 0) {
                snprintf(alt_root_out, alt_root_sz, "%s", tid_dir);
            }
            pthread_mutex_lock(&g_afr_lock);
            snprintf(g_afr_sandbox_status, sizeof(g_afr_sandbox_status), "ok");
            snprintf(g_afr_sandbox_root, sizeof(g_afr_sandbox_root), "%s", tid_dir);
            snprintf(g_afr_sandbox_msg, sizeof(g_afr_sandbox_msg), "Visible inside sandbox (%s)", sb_data_probe);
            pthread_mutex_unlock(&g_afr_lock);
            return;
        }

        uint64_t afr_bytes = afr_calc_dir_bytes(tid_dir);
        uint64_t req_bytes = afr_bytes + (32ULL * 1024ULL * 1024ULL);

        /* Try safe zero-mount mirroring into existing writable sandbox subdirs (no etaHEN required) */
        const char *cands[6] = {"data", "temp0", "download0", "tmp", "common", ""};
        for (int ci = 0; ci < 6; ci++) {
            char sb_base[MAX_PATH_LEN];
            if (cands[ci][0]) {
                snprintf(sb_base, sizeof(sb_base), "%s/%s", sb_dir, cands[ci]);
            } else {
                snprintf(sb_base, sizeof(sb_base), "%s", sb_dir);
            }
            if (stat(sb_base, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

            struct statvfs sv;
            uint64_t free_bytes = 0;
            int has_vfs = (statvfs(sb_base, &sv) == 0) ? 1 : 0;
            if (has_vfs) {
                free_bytes = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
                if (free_bytes <= req_bytes) {
                    afr_trace("sandbox: skip %s low space free=%lluMB req=%lluMB",
                              cands[ci][0] ? cands[ci] : "root",
                              (unsigned long long)(free_bytes / (1024ULL * 1024ULL)),
                              (unsigned long long)(req_bytes / (1024ULL * 1024ULL)));
                    continue;
                }
            } else {
                continue; /* require verified statvfs headroom */
            }

            char dst_afr_parent[MAX_PATH_LEN];
            char dst_afr[MAX_PATH_LEN];
            char dst_probe[MAX_PATH_LEN];
            snprintf(dst_afr_parent, sizeof(dst_afr_parent), "%s/arabi_afr", sb_base);
            snprintf(dst_afr, sizeof(dst_afr), "%s/%s", dst_afr_parent, tid);
            snprintf(dst_probe, sizeof(dst_probe), "%s/.probe", dst_afr);
            afr_mkdir_p_0755(dst_afr);
            chmod(dst_afr_parent, 0755);
            chmod(dst_afr, 0755);
            int pfd = open(dst_probe, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (pfd < 0) continue;
            const char *m = "ARABI_AFR_SANDBOX_MIRROR\n";
            ssize_t wr = write(pfd, m, strlen(m));
            close(pfd);
            if (wr <= 0) continue;
            chmod(dst_probe, 0644);

            int copied = 0;
            if (afr_sync_dir_to_sandbox(tid_dir, dst_afr, &copied) == 0) {
                char ingame_root[128];
                if (cands[ci][0]) {
                    snprintf(ingame_root, sizeof(ingame_root), "/%s/arabi_afr/%s", cands[ci], tid);
                } else {
                    snprintf(ingame_root, sizeof(ingame_root), "/arabi_afr/%s", tid);
                }
                if (alt_root_out && alt_root_sz > 0) {
                    snprintf(alt_root_out, alt_root_sz, "%s", ingame_root);
                }
                pthread_mutex_lock(&g_afr_lock);
                snprintf(g_afr_sandbox_status, sizeof(g_afr_sandbox_status), "mirrored");
                snprintf(g_afr_sandbox_root, sizeof(g_afr_sandbox_root), "%s", ingame_root);
                snprintf(g_afr_sandbox_msg, sizeof(g_afr_sandbox_msg),
                         "Safe sandbox mirror active: %s (in-game %s, copied=%d, free=%lluMB)",
                         dst_afr, ingame_root, copied,
                         (unsigned long long)(free_bytes / (1024ULL * 1024ULL)));
                pthread_mutex_unlock(&g_afr_lock);
                afr_trace("sandbox: mirrored %s -> %s (copied=%d, free=%lluMB)",
                          tid_dir, ingame_root, copied,
                          (unsigned long long)(free_bytes / (1024ULL * 1024ULL)));
                return;
            }
        }

        /* Stage-2 Isolated Branch (#141): reached ONLY when ok and mirrored paths failed
         * (e.g. 1MB sandbox without download0). Reads live mount table (read-only getfsstat/getmntinfo)
         * and dynamically tests writable user mounts inside /mnt/sandbox/<TID>_000/ with fast .probe
         * before transferring AFR files via hardlink (with copy fallback). Zero nmount, zero unmount.
         * Never checks st_dev equality (nullfs st_dev differs from bfs) and never uses access(W_OK). */
        {
            char user_tid_dir[MAX_PATH_LEN];
            snprintf(user_tid_dir, sizeof(user_tid_dir), "/user/data/arabi_afr/%s", tid);
            struct stat ust;
            const char *bridge_src = (stat(user_tid_dir, &ust) == 0 && S_ISDIR(ust.st_mode))
                                     ? user_tid_dir
                                     : tid_dir;

            AfrBridgeCand cands[AFR_MAX_BRIDGE_CANDS];
            char mnts_summary[1024] = "";
            int sb_mnts = 0, user_mnts = 0, rdonly_mnts = 0;
            int n_cands = afr_collect_sandbox_mounts_and_cands(
                sb_dir, cands, AFR_MAX_BRIDGE_CANDS, mnts_summary, sizeof(mnts_summary),
                &sb_mnts, &user_mnts, &rdonly_mnts);

            pthread_mutex_lock(&g_afr_lock);
            snprintf(g_afr_sandbox_mounts, sizeof(g_afr_sandbox_mounts), "%s", mnts_summary);
            pthread_mutex_unlock(&g_afr_lock);
            afr_trace("sandbox: mnts=%d user=%d cands=%d rdonly=%d",
                      sb_mnts, user_mnts, n_cands, rdonly_mnts);

            for (int ci = 0; ci < n_cands; ci++) {
                struct stat st_host;
                errno = 0;
                if (stat(cands[ci].host_base, &st_host) != 0 || !S_ISDIR(st_host.st_mode)) {
                    afr_trace("bridge_skip rel=%s why=stat_host err=%d", cands[ci].rel_on, errno);
                    continue;
                }

                struct statvfs sv_h;
                errno = 0;
                if (statvfs(cands[ci].host_base, &sv_h) != 0) {
                    afr_trace("bridge_skip rel=%s why=statvfs err=%d", cands[ci].rel_on, errno);
                    continue;
                }
                uint64_t free_h = (uint64_t)sv_h.f_bavail * (uint64_t)sv_h.f_frsize;
                if (free_h <= req_bytes) {
                    afr_trace("bridge_skip rel=%s why=low_space free=%lluMB req=%lluMB",
                              cands[ci].rel_on,
                              (unsigned long long)(free_h / (1024ULL * 1024ULL)),
                              (unsigned long long)(req_bytes / (1024ULL * 1024ULL)));
                    continue;
                }

                char host_parent[MAX_PATH_LEN];
                char host_dir[MAX_PATH_LEN];
                char sb_check_dir[MAX_PATH_LEN];
                char ingame_root[128];
                snprintf(host_parent, sizeof(host_parent), "%s/arabi_afr", cands[ci].host_base);
                snprintf(host_dir, sizeof(host_dir), "%s/%s", host_parent, tid);
                snprintf(sb_check_dir, sizeof(sb_check_dir), "%s/arabi_afr/%s", cands[ci].sb_on, tid);
                snprintf(ingame_root, sizeof(ingame_root), "/%s/arabi_afr/%s", cands[ci].rel_on, tid);

                char prev_bdir[MAX_PATH_LEN] = "";
                pthread_mutex_lock(&g_afr_bridge_lock);
                snprintf(prev_bdir, sizeof(prev_bdir), "%s", g_afr_bridge_dir);
                pthread_mutex_unlock(&g_afr_bridge_lock);
                if (prev_bdir[0] && strcmp(prev_bdir, host_dir) != 0) {
                    afr_cleanup_bridge_dir("switch_tid");
                }

                /* Fast 16-byte .probe check (skip write if cached .probe is already readable) */
                struct timespec bt0, bt1;
                clock_gettime(CLOCK_MONOTONIC, &bt0);
                errno = 0;
                afr_mkdir_p_0755(host_dir);
                struct stat st_hd;
                if (stat(host_dir, &st_hd) != 0 || !S_ISDIR(st_hd.st_mode)) {
                    afr_trace("bridge_skip rel=%s why=mkdir err=%d", cands[ci].rel_on, errno);
                    continue;
                }
                chmod(host_parent, 0755);
                chmod(host_dir, 0755);

                char host_probe[MAX_PATH_LEN];
                char sb_probe[MAX_PATH_LEN];
                snprintf(host_probe, sizeof(host_probe), "%s/.probe", host_dir);
                snprintf(sb_probe, sizeof(sb_probe), "%s/.probe", sb_check_dir);
                if (!afr_probe_file_readable(sb_probe)) {
                    errno = 0;
                    int pwr = open(host_probe, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    ssize_t pn = -1;
                    int pwerr = errno;
                    if (pwr >= 0) {
                        const char *pm = "ARABI_AFR_PROBE\n";
                        errno = 0;
                        pn = write(pwr, pm, 16);
                        pwerr = (pn == 16) ? 0 : errno;
                        close(pwr);
                        chmod(host_probe, 0644);
                    }
                    if (pn != 16) {
                        afr_trace("bridge_skip rel=%s why=probe_wr err=%d", cands[ci].rel_on, pwerr);
                        afr_rm_tree(host_dir, 0);
                        (void)rmdir(host_parent);
                        continue;
                    }
                    errno = 0;
                    if (!afr_probe_file_readable(sb_probe)) {
                        int perr = errno;
                        afr_trace("bridge_skip rel=%s why=probe_rd err=%d fl=0x%llx",
                                  cands[ci].rel_on, perr, cands[ci].flags);
                        afr_rm_tree(host_dir, 0);
                        (void)rmdir(host_parent);
                        continue;
                    }
                }

                afr_bridge_prune_stale(bridge_src, host_dir, 0);

                int hl_cnt = 0, cp_cnt = 0, sk_cnt = 0, fail_cnt = 0, first_err = 0, link_err = -999;
                long long src_dev = -1, dst_dev = -1;
                int has_sdev = 0, has_ddev = 0;
                afr_bridge_sync_tree(bridge_src, host_dir, &hl_cnt, &cp_cnt, &sk_cnt, &fail_cnt,
                                     &first_err, &link_err, &src_dev, &dst_dev,
                                     &has_sdev, &has_ddev, 0);
                clock_gettime(CLOCK_MONOTONIC, &bt1);
                long bridge_ms = (bt1.tv_sec - bt0.tv_sec) * 1000L +
                                 (bt1.tv_nsec - bt0.tv_nsec) / 1000000L;

                int probe_ok = (fail_cnt == 0 && (hl_cnt + cp_cnt + sk_cnt) > 0 && afr_probe_file_readable(sb_probe));
                if (probe_ok) {
                    /* Remove any stale bridge cache from other candidates (e.g. old content_tmp) */
                    for (int oj = 0; oj < n_cands; oj++) {
                        if (oj == ci) continue;
                        char oparent[MAX_PATH_LEN], odir[MAX_PATH_LEN];
                        snprintf(oparent, sizeof(oparent), "%s/arabi_afr", cands[oj].host_base);
                        snprintf(odir, sizeof(odir), "%s/%s", oparent, tid);
                        if (strcmp(odir, host_dir) == 0) continue;
                        struct stat ost;
                        if (stat(odir, &ost) == 0 && S_ISDIR(ost.st_mode)) {
                            afr_rm_tree(odir, 0);
                            (void)rmdir(oparent);
                            afr_trace("bridge: cleanup_old_cand dir=%s", odir);
                        }
                    }
                    int is_isolated = 1; /* Keep <host_from>/arabi_afr/<TID> cached across game_exit; clean on switch_tid/self_update/shutdown */
                    unsigned long long free_mb = (unsigned long long)(free_h / (1024ULL * 1024ULL));
                    pthread_mutex_lock(&g_afr_bridge_lock);
                    snprintf(g_afr_bridge_dir, sizeof(g_afr_bridge_dir), "%s", host_dir);
                    g_afr_bridge_isolated = is_isolated;
                    pthread_mutex_unlock(&g_afr_bridge_lock);
                    if (alt_root_out && alt_root_sz > 0) {
                        snprintf(alt_root_out, alt_root_sz, "%s", ingame_root);
                    }
                    pthread_mutex_lock(&g_afr_lock);
                    snprintf(g_afr_sandbox_status, sizeof(g_afr_sandbox_status), "av_bridge");
                    snprintf(g_afr_sandbox_root, sizeof(g_afr_sandbox_root), "%s", ingame_root);
                    snprintf(g_afr_sandbox_msg, sizeof(g_afr_sandbox_msg),
                             "av_bridge %s -> %s (bridge_ms=%ld src=%s hl=%d cp=%d sk=%d fail=%d lerr=%d sdev=%lld ddev=%lld iso=%d free=%lluMB)",
                             host_dir, ingame_root, bridge_ms, bridge_src, hl_cnt, cp_cnt, sk_cnt,
                             fail_cnt, link_err, src_dev, dst_dev, is_isolated, free_mb);
                    pthread_mutex_unlock(&g_afr_lock);
                    afr_trace("sandbox: av_bridge OK bridge_ms=%ld hl=%d cp=%d sk=%d fail=%d lerr=%d iso=%d sdev=%lld ddev=%lld",
                              bridge_ms, hl_cnt, cp_cnt, sk_cnt, fail_cnt, link_err, is_isolated, src_dev, dst_dev);
                    return;
                } else {
                    afr_trace("bridge_skip rel=%s why=sync_fail bridge_ms=%ld hl=%d cp=%d sk=%d fail=%d err=%d lerr=%d",
                              cands[ci].rel_on, bridge_ms, hl_cnt, cp_cnt, sk_cnt, fail_cnt, first_err, link_err);
                    afr_rm_tree(host_dir, 0);
                    (void)rmdir(host_parent);
                }
            }
        }

        pthread_mutex_lock(&g_afr_lock);
        snprintf(g_afr_sandbox_status, sizeof(g_afr_sandbox_status), "chroot_blocked");
        snprintf(g_afr_sandbox_root, sizeof(g_afr_sandbox_root), "%s", "");
        snprintf(g_afr_sandbox_msg, sizeof(g_afr_sandbox_msg),
                 "Sandbox %s blocks /data; no writable mirror (>=%lluMB free) and av_bridge unavailable [%s]",
                 sb_dir, (unsigned long long)(req_bytes / (1024ULL * 1024ULL)), g_afr_sandbox_mounts);
        pthread_mutex_unlock(&g_afr_lock);
        fprintf(stderr, "[AFR-SANDBOX] WARNING %s: %s [dirs=%s]\n", tid, g_afr_sandbox_msg, dirs_diag);
    } else {
        pthread_mutex_lock(&g_afr_lock);
        snprintf(g_afr_sandbox_dirs, sizeof(g_afr_sandbox_dirs), "no_sandbox_dir");
        pthread_mutex_unlock(&g_afr_lock);
        if (stat(probe_path, &st) == 0) {
            if (alt_root_out && alt_root_sz > 0) {
                snprintf(alt_root_out, alt_root_sz, "%s", tid_dir);
            }
            pthread_mutex_lock(&g_afr_lock);
            snprintf(g_afr_sandbox_status, sizeof(g_afr_sandbox_status), "ok");
            snprintf(g_afr_sandbox_root, sizeof(g_afr_sandbox_root), "%s", tid_dir);
            snprintf(g_afr_sandbox_msg, sizeof(g_afr_sandbox_msg), "Probe ready at %s (no chroot dir)", probe_path);
            pthread_mutex_unlock(&g_afr_lock);
        } else {
            pthread_mutex_lock(&g_afr_lock);
            snprintf(g_afr_sandbox_status, sizeof(g_afr_sandbox_status), "chroot_blocked");
            snprintf(g_afr_sandbox_root, sizeof(g_afr_sandbox_root), "%s", "");
            snprintf(g_afr_sandbox_msg, sizeof(g_afr_sandbox_msg), "Cannot create/stat %s", probe_path);
            pthread_mutex_unlock(&g_afr_lock);
        }
    }
}

#define AFR_BOOT_STATE_MAGIC 0xA4F119B00757A7E1ULL

/* ---- Strict W^X Split Arena Allocator (stub_code=RX only, stub_data=RW only; zero .rodata RWX) ---- */
typedef struct __attribute__((packed)) {
    uint64_t state;      /* +0x00: 0=idle, 1=busy, 2=done */
    uint64_t arena_base; /* +0x08: mmap result */
    uint64_t mmap_addr;  /* +0x10: libkernel mmap address */
    uint64_t orig_func;  /* +0x18: original GOT target (read dynamically from RW state page) */
    uint64_t call_count; /* +0x20: atomic entry counter */
    uint64_t arena_size; /* +0x28: actual allocated arena size */
    uint64_t req_size;   /* +0x30: requested mmap size (read dynamically from RW state page) */
    uint64_t magic;      /* +0x38: 64-bit integrity sentinel (AFR_BOOT_STATE_MAGIC) */
} AfrBootstrapState;
_Static_assert(sizeof(AfrBootstrapState) == 64, "AfrBootstrapState must be 64 bytes");

/* Candidate- & pass-invariant bootstrapper: reads orig_func ([r11+0x18]),
 * mmap_addr ([r11+0x10]), and req_size ([r11+0x30]) dynamically from RW state_va
 * so boot_code_va is written once and locked PROT_READ|PROT_EXEC once without
 * ever stripping PROT_EXEC during candidate rotation. */
static size_t afr_build_bootstrapper(uint8_t *out, uint64_t state_va) {
    uint32_t prot_rw = (uint32_t)(PROT_READ | PROT_WRITE);
    uint32_t map_flags = (uint32_t)(MAP_PRIVATE | MAP_ANON);
    size_t p = 0;

    /* movabs r11, state_va */
    out[p++] = 0x49; out[p++] = 0xBB;
    memcpy(out + p, &state_va, 8); p += 8;
    /* lock inc qword ptr [r11 + 0x20] */
    out[p++] = 0xF0; out[p++] = 0x49; out[p++] = 0xFF; out[p++] = 0x43; out[p++] = 0x20;
    /* cmp qword ptr [r11], 0 */
    out[p++] = 0x49; out[p++] = 0x83; out[p++] = 0x3B; out[p++] = 0x00;
    /* jne fast_exit (+17) */
    out[p++] = 0x75; out[p++] = 0x11;
    /* push rax */
    out[p++] = 0x50;
    /* xor eax, eax */
    out[p++] = 0x31; out[p++] = 0xC0;
    /* mov r10d, 1 */
    out[p++] = 0x41; out[p++] = 0xBA;
    out[p++] = 0x01; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00;
    /* lock cmpxchg qword ptr [r11], r10 */
    out[p++] = 0xF0; out[p++] = 0x4D; out[p++] = 0x0F; out[p++] = 0xB1; out[p++] = 0x13;
    /* je winner (+5) */
    out[p++] = 0x74; out[p++] = 0x05;
    /* pop rax */
    out[p++] = 0x58;
    /* fast_exit: jmp qword ptr [r11 + 0x18] */
    out[p++] = 0x41; out[p++] = 0xFF; out[p++] = 0x63; out[p++] = 0x18;

    /* winner: (RSP is 16-byte aligned from push rax) */
    out[p++] = 0x57; /* push rdi */
    out[p++] = 0x56; /* push rsi */
    out[p++] = 0x52; /* push rdx */
    out[p++] = 0x51; /* push rcx */
    out[p++] = 0x41; out[p++] = 0x50; /* push r8 */
    out[p++] = 0x41; out[p++] = 0x51; /* push r9 */
    out[p++] = 0x41; out[p++] = 0x53; /* push r11 */
    out[p++] = 0x48; out[p++] = 0x83; out[p++] = 0xEC; out[p++] = 0x08; /* sub rsp, 8 */

    /* mov esi, dword ptr [r11 + 0x30] (dynamic req_size from RW state_va) */
    out[p++] = 0x41; out[p++] = 0x8B; out[p++] = 0x73; out[p++] = 0x30;

    size_t retry_off = p;
    /* mov dword ptr [rsp], esi */
    out[p++] = 0x89; out[p++] = 0x34; out[p++] = 0x24;
    /* xor edi, edi */
    out[p++] = 0x31; out[p++] = 0xFF;
    /* mov edx, PROT_READ|PROT_WRITE */
    out[p++] = 0xBA; memcpy(out + p, &prot_rw, 4); p += 4;
    /* mov ecx, MAP_PRIVATE|MAP_ANON */
    out[p++] = 0xB9; memcpy(out + p, &map_flags, 4); p += 4;
    /* mov r8, -1 */
    out[p++] = 0x49; out[p++] = 0xC7; out[p++] = 0xC0;
    out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF;
    /* xor r9d, r9d */
    out[p++] = 0x45; out[p++] = 0x31; out[p++] = 0xC9;
    /* mov r11, [rsp + 8] */
    out[p++] = 0x4C; out[p++] = 0x8B; out[p++] = 0x5C; out[p++] = 0x24; out[p++] = 0x08;
    /* mov rax, [r11 + 0x10] */
    out[p++] = 0x49; out[p++] = 0x8B; out[p++] = 0x43; out[p++] = 0x10;
    /* call rax */
    out[p++] = 0xFF; out[p++] = 0xD0;
    /* mov esi, dword ptr [rsp] */
    out[p++] = 0x8B; out[p++] = 0x34; out[p++] = 0x24;
    /* cmp rax, -1 */
    out[p++] = 0x48; out[p++] = 0x83; out[p++] = 0xF8; out[p++] = 0xFF;
    /* jne got_arena */
    out[p++] = 0x75;
    size_t jne_got_arena_disp = p++;
    /* shr esi, 1 */
    out[p++] = 0xD1; out[p++] = 0xEE;
    /* cmp esi, 0x01000000 (16 MB -> skip to 8 MB) */
    out[p++] = 0x81; out[p++] = 0xFE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x01;
    /* jne +2 */
    out[p++] = 0x75; out[p++] = 0x02;
    /* shr esi, 1 */
    out[p++] = 0xD1; out[p++] = 0xEE;

    /* cmp esi, 0x00080000 (512 KB) */
    out[p++] = 0x81; out[p++] = 0xFE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x08; out[p++] = 0x00;
    /* jae retry_mmap */
    out[p++] = 0x73;
    {
        int disp = (int)retry_off - (int)(p + 1);
        out[p++] = (uint8_t)disp;
    }
    /* xor esi, esi */
    out[p++] = 0x31; out[p++] = 0xF6;

    /* got_arena: */
    out[jne_got_arena_disp] = (uint8_t)(p - (jne_got_arena_disp + 1));
    /* mov r11, [rsp + 8] */
    out[p++] = 0x4C; out[p++] = 0x8B; out[p++] = 0x5C; out[p++] = 0x24; out[p++] = 0x08;
    /* mov [r11 + 0x08], rax */
    out[p++] = 0x49; out[p++] = 0x89; out[p++] = 0x43; out[p++] = 0x08;
    /* mov [r11 + 0x28], rsi */
    out[p++] = 0x49; out[p++] = 0x89; out[p++] = 0x73; out[p++] = 0x28;
    /* mov qword ptr [r11], 2 */
    out[p++] = 0x49; out[p++] = 0xC7; out[p++] = 0x03;
    out[p++] = 0x02; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00;

    /* add rsp, 8 */
    out[p++] = 0x48; out[p++] = 0x83; out[p++] = 0xC4; out[p++] = 0x08;
    out[p++] = 0x41; out[p++] = 0x5B; /* pop r11 */
    out[p++] = 0x41; out[p++] = 0x59; /* pop r9 */
    out[p++] = 0x41; out[p++] = 0x58; /* pop r8 */
    out[p++] = 0x59; /* pop rcx */
    out[p++] = 0x5A; /* pop rdx */
    out[p++] = 0x5E; /* pop rsi */
    out[p++] = 0x5F; /* pop rdi */
    out[p++] = 0x58; /* pop rax */
    /* jmp qword ptr [r11 + 0x18] */
    out[p++] = 0x41; out[p++] = 0xFF; out[p++] = 0x63; out[p++] = 0x18;

    return p;
}

/* ---- Shared Module-Only VMA Filter (excludes Stack, distant Heap, stub_code, stub_data) ---- */
typedef struct {
    uint64_t rx_start;
    uint64_t rx_end;
} AfrModRange;

static int afr_is_system_module_path(const char *path) {
    if (!path || !path[0]) return 0;
    return (strstr(path, "libkernel") != NULL || strstr(path, "libSce") != NULL);
}

static int afr_is_eboot_low(pid_t pid) {
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) return 1;
    void *vmbuf = malloc(vmsz);
    if (!vmbuf) return 1;
    int low = 1;
    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
        for (const char *vp = (const char *)vmbuf; vp < (const char *)vmbuf + vmsz;) {
            const struct kinfo_vmentry *kve = (const struct kinfo_vmentry *)vp;
            if (kve->kve_structsize <= 0) break;
            vp += kve->kve_structsize;
            if (!(kve->kve_protection & KVME_PROT_EXEC)) continue;
            if (strstr(kve->kve_path, "eboot.bin") != NULL) {
                low = (kve->kve_start < 0x100000000ULL) ? 1 : 0;
                break;
            }
        }
    }
    free(vmbuf);
    return low;
}

static int afr_collect_mod_rx_ranges(
    const void *vmbuf,
    size_t vmsz,
    uint64_t code_base,
    uint64_t code_end,
    AfrModRange *mods,
    int max_mods
) {
    int n_mods = 0;
    for (const char *vp = (const char *)vmbuf; vp < (const char *)vmbuf + vmsz && n_mods < max_mods;) {
        const struct kinfo_vmentry *kve = (const struct kinfo_vmentry *)vp;
        if (kve->kve_structsize <= 0) break;
        vp += kve->kve_structsize;
        if (!(kve->kve_protection & KVME_PROT_EXEC)) continue;
        if (kve->kve_start >= 0x700000000000ULL) continue;
        if (code_end > code_base && kve->kve_start < code_end && kve->kve_end > code_base) continue;
        if (afr_is_system_module_path(kve->kve_path)) continue;
        int is_mod = (strstr(kve->kve_path, "eboot.bin") != NULL ||
                      strstr(kve->kve_path, ".sprx") != NULL ||
                      strstr(kve->kve_path, ".prx") != NULL ||
                      kve->kve_start < 0x100000000ULL);
        if (is_mod) {
            mods[n_mods].rx_start = kve->kve_start;
            mods[n_mods].rx_end = kve->kve_end;
            n_mods++;
        }
    }
    return n_mods;
}

static int afr_is_module_data_vma_ex(
    const struct kinfo_vmentry *kve,
    const AfrModRange *mods,
    int n_mods,
    uint64_t code_base,
    uint64_t code_end,
    uint64_t data_base,
    uint64_t data_end,
    int low_addr_only,
    int allow_anon,
    uint64_t *seg_sz_out,
    const char **skip_reason_out
) {
    if (skip_reason_out) *skip_reason_out = NULL;
    int prot = kve->kve_protection;
    if (!((prot & KVME_PROT_READ) && !(prot & KVME_PROT_EXEC))) return 0;
    if (kve->kve_start >= 0x700000000000ULL) return 0; /* Exclude Stack */
    if (low_addr_only && kve->kve_start >= 0x100000000ULL) return 0;
    if (afr_is_system_module_path(kve->kve_path)) return 0;

    int is_low_game = (kve->kve_start < 0x100000000ULL);
    uint64_t seg_sz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
    uint64_t max_seg_sz = is_low_game ? (96ULL * 1024 * 1024) : (16ULL * 1024 * 1024);
    if (seg_sz == 0) return 0;
    if (seg_sz > max_seg_sz) {
        if (is_low_game && skip_reason_out) *skip_reason_out = "gt_96mb";
        return 0;
    }

    /* Explicit exclusion: never scan stub_code or stub_data */
    if (code_end > code_base && kve->kve_start < code_end && kve->kve_end > code_base) {
        if (is_low_game && skip_reason_out) *skip_reason_out = "stub_code";
        return 0;
    }
    if (data_end > data_base && kve->kve_start < data_end && kve->kve_end > data_base) {
        if (is_low_game && skip_reason_out) *skip_reason_out = "stub_data";
        return 0;
    }

    int is_mod_seg = (strstr(kve->kve_path, "eboot.bin") != NULL ||
                      strstr(kve->kve_path, ".sprx") != NULL ||
                      strstr(kve->kve_path, ".prx") != NULL);
    if (!is_mod_seg && allow_anon && kve->kve_path[0] == '\0') {
        /* Allow COW/anonymous data/RELRO segment after a loaded game module RX end.
         * Widened safely to 256 MB for low_game (< 0x100000000ULL) only (#136). */
        uint64_t max_gap = is_low_game ? (256ULL * 1024ULL * 1024ULL) : (64ULL * 1024ULL * 1024ULL);
        for (int mi = 0; mi < n_mods; mi++) {
            if (kve->kve_start >= mods[mi].rx_end &&
                kve->kve_start <= mods[mi].rx_end + max_gap) {
                is_mod_seg = 1;
                break;
            }
        }
        if (!is_mod_seg && is_low_game && prot == KVME_PROT_READ && seg_sz <= (16ULL * 1024 * 1024)) {
            is_mod_seg = 1;
        }
    }
    if (!is_mod_seg) {
        if (is_low_game && skip_reason_out) *skip_reason_out = "no_mod_match";
        return 0; /* Reject Heap, system libs, and unknown regions */
    }
    if (seg_sz_out) *seg_sz_out = seg_sz;
    return 1;
}

static int afr_is_module_data_vma(
    const struct kinfo_vmentry *kve,
    const AfrModRange *mods,
    int n_mods,
    uint64_t code_base,
    uint64_t code_end,
    uint64_t data_base,
    uint64_t data_end,
    int low_addr_only,
    int allow_anon,
    uint64_t *seg_sz_out
) {
    return afr_is_module_data_vma_ex(
        kve, mods, n_mods, code_base, code_end, data_base, data_end,
        low_addr_only, allow_anon, seg_sz_out, NULL);
}

static int afr_alloc_wx_pages(
    pid_t pid,
    const char *tid_hint,
    const char *app0_hint,
    uint64_t *code_va_out,
    uint64_t *data_va_out,
    int wait_timeout_ms,
    char *err_out,
    size_t err_sz
) {
    uint64_t incoming_code_va = *code_va_out;
    *code_va_out = 0;
    *data_va_out = 0;

    uint64_t mapbase = 0, first_vaddr = 0;
    int from_file = 0;
    Elf64_Ehdr ehdr;
    Elf64_Phdr *phdrs = (Elf64_Phdr *)calloc(64, sizeof(Elf64_Phdr));
    if (!phdrs) {
        snprintf(err_out, err_sz, "oom phdrs");
        return -1;
    }
    char layout_err[256] = "";
    uint64_t boot_code_va = 0, boot_code_slack = 0, boot_state_va = 0, boot_state_slack = 0;
    int boot_needs_rx = 0;
    const char *code_src = "none";
    const char *state_src = "none";

    afr_trace("wx: find_eboot_layout pid=%d", (int)pid);
    if (synapse_find_eboot_layout_ex(pid, app0_hint, tid_hint, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, layout_err, sizeof(layout_err)) == 0) {
        afr_trace("wx: scan_eboot_slacks from_file=%d", from_file);
        if (from_file) {
            synapse_scan_eboot_slacks(pid, mapbase, &ehdr, phdrs, first_vaddr, from_file,
                                      &boot_code_va, &boot_needs_rx, &boot_code_slack,
                                      &boot_state_va, &boot_state_slack);
            if (boot_code_va != 0) code_src = "eboot_memsz";
            if (boot_state_va != 0) state_src = "eboot_memsz";
        }
    }
    free(phdrs);

    /* Fast retry (#120): if eboot headers aren't readable from file yet (or yielded no
     * mathematical p_memsz slack), return -2 immediately in <1ms BEFORE expensive dlsym
     * and full KERN_PROC_VMMAP GOT scanning during early boot. */
    if (!from_file || boot_code_va == 0 || boot_state_va == 0) {
        uint64_t t_fast_ms = 0;
        synapse_note_seen_pid(pid, &t_fast_ms);
        afr_trace("wx: fast_retry from_file=%d code=0x%llx(%s) state=0x%llx(%s) t_ms=%llu",
                  from_file,
                  (unsigned long long)boot_code_va, code_src,
                  (unsigned long long)boot_state_va, state_src,
                  (unsigned long long)t_fast_ms);
        snprintf(err_out, err_sz, "wx fast_retry (from_file=%d, code=%s, state=%s)",
                 from_file, code_src, state_src);
        return -2;
    }

    afr_trace("wx: dlsym libkernel");
    uint32_t hk = 0;
    const char *lk_cands[3] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
    for (int li = 0; li < 3; li++) {
        if (kernel_dynlib_handle(pid, lk_cands[li], &hk) == 0 && hk != 0) break;
    }
    if (!hk) {
        snprintf(err_out, err_sz, "libkernel handle not found");
        return -1;
    }
    intptr_t pm = kernel_dynlib_dlsym(pid, hk, "mmap");
    if (pm <= 0) {
        snprintf(err_out, err_sz, "mmap symbol not found");
        return -1;
    }
    uint64_t mmap_addr = (uint64_t)pm;

    enum { NUM_HOT_NAMES = 8 };
    const char *hot_names[NUM_HOT_NAMES] = {
        "sceKernelClockGettime", "sceKernelGetProcessTimeCounter", "sceKernelGetProcessTime",
        "clock_gettime", "gettimeofday", "sceKernelUsleep", "usleep", "nanosleep"
    };
    uint64_t hot_addrs[NUM_HOT_NAMES] = {0};
    uint32_t hc = 0;
    const char *libc_cands[3] = {"libc.prx", "libSceLibcInternal.sprx", "libc.sprx"};
    for (int ci = 0; ci < 3; ci++) {
        if (kernel_dynlib_handle(pid, libc_cands[ci], &hc) == 0 && hc != 0) break;
    }
    for (int hi = 0; hi < NUM_HOT_NAMES; hi++) {
        intptr_t p = kernel_dynlib_dlsym(pid, hk, hot_names[hi]);
        if (p <= 0 && hc != 0) p = kernel_dynlib_dlsym(pid, hc, hot_names[hi]);
        if (p > 0) hot_addrs[hi] = (uint64_t)p;
    }

    typedef struct {
        uint64_t got_addr;
        uint64_t orig_addr;
        int prio;
    } AfrHotCand;
    enum { MAX_HOT_CANDS = 32 };
    AfrHotCand cands[MAX_HOT_CANDS];
    int n_cands = 0;

    uint8_t *io_buf = (uint8_t *)malloc(CHUNK_BUF_SIZE);
    if (!io_buf) {
        snprintf(err_out, err_sz, "oom io_buf");
        return -1;
    }

    uint64_t t_scan_ms = 0;
    synapse_note_seen_pid(pid, &t_scan_ms);
    afr_trace("wx: scan_vmmap_got t_ms=%llu", (unsigned long long)t_scan_ms);
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    void *vmbuf = NULL;
    size_t vmsz = 0;
    for (int vm_try = 0; vm_try < 3; vm_try++) {
        size_t need = 0;
        if (sysctl(mib_vm, 4, NULL, &need, NULL, 0) != 0 || need == 0) break;
        if (need > (size_t)128 * 1024 * 1024) break;
        size_t cap = need + (need / 4) + 16384U;
        void *buf = malloc(cap);
        if (!buf) break;
        size_t got = cap;
        if (sysctl(mib_vm, 4, buf, &got, NULL, 0) == 0) {
            if (got > 0) {
                vmbuf = buf;
                vmsz = got;
            } else {
                free(buf);
            }
            break;
        }
        int err = errno;
        free(buf);
        if (err != ENOMEM) break;
    }
    if (vmbuf) {
        AfrModRange *mods = (AfrModRange *)calloc(256, sizeof(AfrModRange));
        int n_mods = mods ? afr_collect_mod_rx_ranges(vmbuf, vmsz, 0, 0, mods, 256) : 0;
        for (char *vp = (char *)vmbuf; mods && vp < (char *)vmbuf + vmsz && n_cands < MAX_HOT_CANDS;) {
            struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
            if (kve->kve_structsize <= 0 || (size_t)kve->kve_structsize > (size_t)(((char *)vmbuf + vmsz) - vp)) break;
            vp += kve->kve_structsize;
            uint64_t seg_sz = 0;
            if (!afr_is_module_data_vma(kve, mods, n_mods, 0, 0, 0, 0, 0, 1, &seg_sz)) continue;
            for (uint64_t off = 0; off < seg_sz && n_cands < MAX_HOT_CANDS; off += CHUNK_BUF_SIZE) {
                size_t to_rd = CHUNK_BUF_SIZE;
                if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                if (mdbg_copyout(pid, (intptr_t)(kve->kve_start + off), io_buf, to_rd) != 0) break;
                for (size_t b = 0; b + 8 <= to_rd && n_cands < MAX_HOT_CANDS; b += 8) {
                    uint64_t val = 0;
                    memcpy(&val, io_buf + b, 8);
                    if (val < 0x10000ULL) continue;
                    for (int hi = 0; hi < NUM_HOT_NAMES; hi++) {
                        if (hot_addrs[hi] && val == hot_addrs[hi]) {
                            cands[n_cands].got_addr = kve->kve_start + off + b;
                            cands[n_cands].orig_addr = val;
                            cands[n_cands].prio = hi;
                            n_cands++;
                            break;
                        }
                    }
                }
            }
        }
        free(mods);
        free(vmbuf);
    }
    free(io_buf);

    /* Sort candidates: cached winning symbol/GOT first ONLY if same TID & PID (#136),
     * clearing stale cross-game/cross-launch cache automatically. */
    char cached_wx_name[64] = "";
    uint64_t cached_wx_got = 0;
    pthread_mutex_lock(&g_afr_lock);
    if (tid_hint && tid_hint[0] &&
        g_afr_wx_win_pid == pid &&
        strcmp(g_afr_wx_win_tid, tid_hint) == 0) {
        snprintf(cached_wx_name, sizeof(cached_wx_name), "%s", g_afr_wx_win_name);
        cached_wx_got = g_afr_wx_win_got;
    } else {
        g_afr_wx_win_name[0] = '\0';
        g_afr_wx_win_got = 0;
        g_afr_wx_win_tid[0] = '\0';
        g_afr_wx_win_pid = -1;
    }
    pthread_mutex_unlock(&g_afr_lock);

    for (int i = 0; i < n_cands; i++) {
        for (int j = i + 1; j < n_cands; j++) {
            int igot = (cached_wx_got && cands[i].got_addr == cached_wx_got) ? 0 : 1;
            int jgot = (cached_wx_got && cands[j].got_addr == cached_wx_got) ? 0 : 1;
            int inm = (cached_wx_name[0] && strcmp(hot_names[cands[i].prio], cached_wx_name) == 0) ? 0 : 1;
            int jnm = (cached_wx_name[0] && strcmp(hot_names[cands[j].prio], cached_wx_name) == 0) ? 0 : 1;
            if (jgot < igot ||
                (jgot == igot && jnm < inm) ||
                (jgot == igot && jnm == inm &&
                 (cands[j].prio < cands[i].prio ||
                  (cands[j].prio == cands[i].prio && cands[j].got_addr < cands[i].got_addr)))) {
                AfrHotCand sw = cands[i];
                cands[i] = cands[j];
                cands[j] = sw;
            }
        }
    }

    uint64_t first_got = (n_cands > 0) ? cands[0].got_addr : 0;
    uint64_t t_gate_ms = 0;
    synapse_note_seen_pid(pid, &t_gate_ms);
    afr_trace("wx: prereq from_file=%d code=0x%llx(%s) state=0x%llx(%s) cands=%d first_got=0x%llx t_ms=%llu",
              from_file,
              (unsigned long long)boot_code_va, code_src,
              (unsigned long long)boot_state_va, state_src,
              n_cands, (unsigned long long)first_got,
              (unsigned long long)t_gate_ms);

    if (boot_code_va == 0 || boot_state_va == 0 || n_cands == 0) {
        snprintf(err_out, err_sz, "wx arena prereq missing from_file=%d code=0x%llx(%s) state=0x%llx(%s) cands=%d",
                 from_file, (unsigned long long)boot_code_va, code_src,
                 (unsigned long long)boot_state_va, state_src, n_cands);
        return -2;
    }
    /* Safe early-boot gate (#146): in-place wait up to 500ms when n_cands > 0 so we don't
     * discard bridge/vmmap work with return -2; keep return -2 when n_cands == 0 above.
     * Titles whose watch_ms is already >= 500ms pass immediately with zero delay. */
    while (t_gate_ms < 500ULL) {
        if (kill(pid, 0) != 0) {
            snprintf(err_out, err_sz, "process exited during early-boot wait (pid=%d)", (int)pid);
            return -1;
        }
        usleep(10000);
        synapse_note_seen_pid(pid, &t_gate_ms);
    }
    if (!synapse_verify_rw_state_va(pid, &boot_state_va, &boot_state_slack)) {
        snprintf(err_out, err_sz, "boot state_va outside RW vmmap (%s)", state_src);
        return -2;
    }

    /* Write candidate- & pass-invariant bootstrapper ONCE and lock boot_pg to RX ONCE
     * before patching any GOT slot. Never strip PROT_EXEC during candidate rotation. */
    intptr_t boot_pg = (intptr_t)(boot_code_va & ~0x3FFFULL);
    uint8_t boot[192];
    memset(boot, 0xCC, sizeof(boot));
    size_t boot_len = afr_build_bootstrapper(boot, boot_state_va);
    if (boot_len == 0 || boot_len > sizeof(boot)) {
        snprintf(err_out, err_sz, "invalid bootstrapper size=%zu", boot_len);
        return -1;
    }
    if (mdbg_copyin(pid, boot, (intptr_t)boot_code_va, boot_len) != 0) {
        snprintf(err_out, err_sz, "boot_code initial copyin failed");
        return -1;
    }
    if (boot_needs_rx) {
        if (kernel_set_vmem_protection(pid, boot_pg, 0x4000, PROT_READ | PROT_EXEC) != 0 &&
            kernel_mprotect(pid, boot_pg, 0x4000, PROT_READ | PROT_EXEC) != 0) {
            snprintf(err_out, err_sz, "boot_code RX mprotect failed");
            return -1;
        }
    }

    uint64_t alloc_code = (incoming_code_va && synapse_is_arena_in_vmmap(pid, incoming_code_va, (uint64_t)AFR_STUB_CODE_SIZE))
                          ? incoming_code_va
                          : 0;
    uint64_t alloc_data = 0;
    int win_idx = -1;
    int ever_entered_boot = 0;
    if (alloc_code) {
        *code_va_out = alloc_code;
        afr_trace("wx: reuse pass=0 code=0x%llx", (unsigned long long)alloc_code);
    }

    for (int pass = (alloc_code ? 1 : 0); pass < 2; pass++) {
        uint32_t req_sz = (pass == 0) ? (uint32_t)AFR_STUB_CODE_SIZE : (uint32_t)AFR_STUB_DATA_SIZE;
        int pass_done = 0;
        int any_state0_retry = 0;
        /* #139: Adaptive candidate-count scaling:
         * - When n_cands <= 8 (e.g. RDR2): keep exact #137 golden timings (pass=0: 50/60ms, pass=1: 100/40ms, max_rounds=3).
         * - When n_cands > 8 (e.g. Unity 16+ cands): single fast round (max_rounds=1), long wait ONLY on winner (oi==0),
         *   and fast 12ms rotation across remaining candidates so GOT slots are never hammered. */
        int many_cands = (n_cands > 8) ? 1 : 0;
        int max_rounds = many_cands ? 1 : ((pass == 0) ? 2 : 3);
        struct timespec t_pass_start;
        clock_gettime(CLOCK_MONOTONIC, &t_pass_start);
        long pass1_total_cap_ms = (wait_timeout_ms > 0 && wait_timeout_ms < 1200) ? (long)wait_timeout_ms : 1200L;

        for (int round = 0; round < max_rounds && !pass_done; round++) {
            if (pass == 1 && round > 0) {
                struct timespec t_rnow;
                clock_gettime(CLOCK_MONOTONIC, &t_rnow);
                long pass1_elapsed = (t_rnow.tv_sec - t_pass_start.tv_sec) * 1000L +
                                     (t_rnow.tv_nsec - t_pass_start.tv_nsec) / 1000000L;
                if (pass1_elapsed >= pass1_total_cap_ms) break;
                usleep(2000);
            }
            int order_idx[MAX_HOT_CANDS];
            int n_order = 0;
            if (pass == 1 && win_idx >= 0 && win_idx < n_cands) {
                order_idx[n_order++] = win_idx;
                for (int k = 0; k < n_cands; k++) {
                    if (k != win_idx) order_idx[n_order++] = k;
                }
            } else {
                for (int k = 0; k < n_cands; k++) order_idx[n_order++] = k;
            }

            for (int oi = 0; oi < n_order && !pass_done; oi++) {
                int ci = order_idx[oi];
                uint64_t got_slot_va = cands[ci].got_addr;
                uint64_t orig_func_va = cands[ci].orig_addr;
                const char *cand_name = hot_names[cands[ci].prio];
                long max_wait_ms;
                if (many_cands) {
                    max_wait_ms = (pass == 0)
                                  ? ((oi == 0 && cached_wx_name[0]) ? 50L : 12L)
                                  : ((oi == 0) ? 100L : 12L);
                } else {
                    max_wait_ms = (pass == 0)
                                  ? ((round == 0)
                                     ? (((oi == 0 && cached_wx_name[0]) || n_cands <= 4) ? 50L : 16L)
                                     : 60L)
                                  : ((oi == 0) ? 100L : 40L);
                }
                if (pass == 1) {
                    struct timespec t_cnow;
                    clock_gettime(CLOCK_MONOTONIC, &t_cnow);
                    long pass1_elapsed = (t_cnow.tv_sec - t_pass_start.tv_sec) * 1000L +
                                         (t_cnow.tv_nsec - t_pass_start.tv_nsec) / 1000000L;
                    if (pass1_elapsed >= pass1_total_cap_ms) {
                        oi = n_order;
                        round = max_rounds;
                        break;
                    }
                    long rem = pass1_total_cap_ms - pass1_elapsed;
                    if (rem < max_wait_ms) max_wait_ms = rem;
                }

                AfrBootstrapState st_init;
                memset(&st_init, 0, sizeof(st_init));
                st_init.mmap_addr = mmap_addr;
                st_init.orig_func = orig_func_va;
                st_init.req_size  = (uint64_t)req_sz;
                st_init.magic     = AFR_BOOT_STATE_MAGIC;

                /* Only update RW boot_state_va; boot_code_va stays strictly RX untouched. */
                if (mdbg_copyin(pid, &st_init, (intptr_t)boot_state_va, sizeof(st_init)) != 0 ||
                    mdbg_copyin(pid, &boot_code_va, (intptr_t)got_slot_va, 8) != 0) {
                    if (boot_needs_rx && synapse_is_pid_alive(pid)) {
                        usleep(2000);
                        if (kernel_set_vmem_protection(pid, boot_pg, 0x4000, PROT_READ) != 0)
                            kernel_mprotect(pid, boot_pg, 0x4000, PROT_READ);
                    }
                    snprintf(err_out, err_sz, "wx bootstrapper GOT write failed (pass=%d, %s)", pass, cand_name);
                    return -1;
                }

                AfrBootstrapState st_cur;
                memset(&st_cur, 0, sizeof(st_cur));
                st_cur.magic = AFR_BOOT_STATE_MAGIC;
                struct timespec t_start, t_now;
                clock_gettime(CLOCK_MONOTONIC, &t_start);
                for (;;) {
                    usleep(2000);
                    if (!synapse_is_pid_alive(pid)) break;
                    if (mdbg_copyout(pid, (intptr_t)boot_state_va, &st_cur, sizeof(st_cur)) == 0 &&
                        (st_cur.magic != AFR_BOOT_STATE_MAGIC || st_cur.state == 2)) break;
                    clock_gettime(CLOCK_MONOTONIC, &t_now);
                    long elapsed_ms = (t_now.tv_sec - t_start.tv_sec) * 1000L + (t_now.tv_nsec - t_start.tv_nsec) / 1000000L;
                    if (elapsed_ms >= max_wait_ms) break;
                }

                /* 1) Restore previous GOT slot FIRST before checking quiescence or moving on */
                int restore_ok = 1;
                if (synapse_is_pid_alive(pid)) {
                    restore_ok = (mdbg_copyin(pid, &orig_func_va, (intptr_t)got_slot_va, 8) == 0);
                }
                if (!restore_ok) {
                    /* Keep boot_pg RX because GOT slot may still point to boot_code_va! */
                    afr_trace("wx: pass=%d got_restore_failed name=%s keep_rx=1", pass, cand_name);
                    snprintf(err_out, err_sz, "wx GOT restore failed (pass=%d, %s)", pass, cand_name);
                    return -1;
                }

                /* 2) Mandatory safety quiescence barrier (#128): wait >= 5ms when call_count > 0
                 *    (and >= 1ms when idle) after restoring the GOT slot so any in-flight thread
                 *    finishes exiting boot_code_va before boot_state_va is reused or PROT_EXEC stripped. */
                if (synapse_is_pid_alive(pid) && st_cur.state != 2) {
                    uint64_t prev_calls = st_cur.call_count;
                    if (prev_calls > 0 || st_cur.state != 0) ever_entered_boot = 1;
                    usleep((prev_calls > 0) ? 5000 : 1000);
                    if (mdbg_copyout(pid, (intptr_t)boot_state_va, &st_cur, sizeof(st_cur)) == 0) {
                        prev_calls = st_cur.call_count;
                        if (prev_calls > 0 || st_cur.state != 0) ever_entered_boot = 1;
                    }
                    if (st_cur.state == 0 && st_cur.call_count > 0) {
                        struct timespec tq0, tq1;
                        clock_gettime(CLOCK_MONOTONIC, &tq0);
                        for (;;) {
                            usleep(1000);
                            if (!synapse_is_pid_alive(pid)) break;
                            if (mdbg_copyout(pid, (intptr_t)boot_state_va, &st_cur, sizeof(st_cur)) != 0) break;
                            if (st_cur.state != 0) break;
                            clock_gettime(CLOCK_MONOTONIC, &tq1);
                            long qms = (tq1.tv_sec - tq0.tv_sec) * 1000L + (tq1.tv_nsec - tq0.tv_nsec) / 1000000L;
                            if (st_cur.call_count == prev_calls || qms >= 4L) break;
                            prev_calls = st_cur.call_count;
                        }
                    }
                    if (synapse_is_pid_alive(pid) && st_cur.state == 1) {
                        struct timespec tw0, tw1;
                        clock_gettime(CLOCK_MONOTONIC, &tw0);
                        for (;;) {
                            usleep(1000);
                            if (!synapse_is_pid_alive(pid)) break;
                            if (mdbg_copyout(pid, (intptr_t)boot_state_va, &st_cur, sizeof(st_cur)) == 0 &&
                                (st_cur.magic != AFR_BOOT_STATE_MAGIC || st_cur.state == 2)) break;
                            clock_gettime(CLOCK_MONOTONIC, &tw1);
                            long wms = (tw1.tv_sec - tw0.tv_sec) * 1000L + (tw1.tv_nsec - tw0.tv_nsec) / 1000000L;
                            if (wms >= 1500L) break;
                        }
                    }
                }

                uint64_t t_pass_ms = 0;
                synapse_note_seen_pid(pid, &t_pass_ms);

                /* Magic integrity guard (#119): abort immediately if foreign write altered boot_state_va. */
                if (synapse_is_pid_alive(pid) && st_cur.magic != AFR_BOOT_STATE_MAGIC) {
                    afr_trace("wx: magic_mismatch pass=%d name=%s got_magic=0x%llx state=%u arena=0x%llx keep_rx=1 t_ms=%llu",
                              pass, cand_name, (unsigned long long)st_cur.magic,
                              (unsigned)st_cur.state, (unsigned long long)st_cur.arena_base,
                              (unsigned long long)t_pass_ms);
                    snprintf(err_out, err_sz, "wx boot_state magic_mismatch (pass=%d, %s)", pass, cand_name);
                    return -1;
                }

                if (synapse_is_pid_alive(pid) &&
                    st_cur.magic == AFR_BOOT_STATE_MAGIC &&
                    st_cur.call_count > 0 &&
                    st_cur.state == 2 &&
                    st_cur.arena_base >= 0x10000000ULL &&
                    (st_cur.arena_base & 0x3FFFULL) == 0 &&
                    synapse_is_arena_in_vmmap(pid, st_cur.arena_base, (uint64_t)req_sz)) {
                    if (pass == 0) {
                        alloc_code = st_cur.arena_base;
                        *code_va_out = alloc_code;
                        win_idx = ci;
                        pthread_mutex_lock(&g_afr_lock);
                        snprintf(g_afr_wx_win_name, sizeof(g_afr_wx_win_name), "%s", cand_name);
                        g_afr_wx_win_got = got_slot_va;
                        snprintf(g_afr_wx_win_tid, sizeof(g_afr_wx_win_tid), "%s", tid_hint ? tid_hint : "");
                        g_afr_wx_win_pid = pid;
                        pthread_mutex_unlock(&g_afr_lock);
                        afr_trace("wx: pass=0 hit r=%d name=%s got=0x%llx arena=0x%llx calls=%llu t_ms=%llu",
                                  round, cand_name, (unsigned long long)got_slot_va,
                                  (unsigned long long)alloc_code,
                                  (unsigned long long)st_cur.call_count,
                                  (unsigned long long)t_pass_ms);
                    } else {
                        alloc_data = st_cur.arena_base;
                        pthread_mutex_lock(&g_afr_lock);
                        snprintf(g_afr_wx_win_name, sizeof(g_afr_wx_win_name), "%s", cand_name);
                        g_afr_wx_win_got = got_slot_va;
                        snprintf(g_afr_wx_win_tid, sizeof(g_afr_wx_win_tid), "%s", tid_hint ? tid_hint : "");
                        g_afr_wx_win_pid = pid;
                        pthread_mutex_unlock(&g_afr_lock);
                        afr_trace("wx: pass=1 wait_done r=%d name=%s state=2 arena=0x%llx calls=%llu restore_ok=1 t_ms=%llu",
                                  round, cand_name, (unsigned long long)alloc_data,
                                  (unsigned long long)st_cur.call_count,
                                  (unsigned long long)t_pass_ms);
                    }
                    pass_done = 1;
                    break;
                }

                if (!synapse_is_pid_alive(pid)) {
                    snprintf(err_out, err_sz, "target process exited during pass=%d", pass);
                    return -1;
                }
                if (st_cur.state == 0) {
                    any_state0_retry = 1;
                    afr_trace("wx: skip pass=%d r=%d name=%s got=0x%llx calls=%llu t_ms=%llu",
                              pass, round, cand_name, (unsigned long long)got_slot_va,
                              (unsigned long long)st_cur.call_count,
                              (unsigned long long)t_pass_ms);
                } else {
                    /* CRITICAL SAFETY (#117/#128): Never strip PROT_EXEC while a game thread may
                     * still be executing inside boot_code_va (state == 1 or uncertain entry). */
                    int keep_rx = (st_cur.state == 1 || (ever_entered_boot && st_cur.state != 2));
                    afr_trace("wx: pass=%d wait_done name=%s state=%u arena=0x%llx restore_ok=%d keep_rx=%d t_ms=%llu",
                              pass, cand_name, (unsigned)st_cur.state, (unsigned long long)st_cur.arena_base,
                              restore_ok, keep_rx, (unsigned long long)t_pass_ms);
                    if (!keep_rx && boot_needs_rx && synapse_is_pid_alive(pid)) {
                        usleep(5000);
                        if (kernel_set_vmem_protection(pid, boot_pg, 0x4000, PROT_READ) != 0)
                            kernel_mprotect(pid, boot_pg, 0x4000, PROT_READ);
                    }
                    snprintf(err_out, err_sz, "wx bootstrapper timeout (pass=%d, %s, state=%u)",
                             pass, cand_name, (unsigned)st_cur.state);
                    return -1;
                }
            }
        }

        if (!pass_done) {
            if (!ever_entered_boot && boot_needs_rx && synapse_is_pid_alive(pid)) {
                usleep(5000);
                if (kernel_set_vmem_protection(pid, boot_pg, 0x4000, PROT_READ) != 0)
                    kernel_mprotect(pid, boot_pg, 0x4000, PROT_READ);
            }
            if (any_state0_retry) {
                snprintf(err_out, err_sz, "wx bootstrapper idle across %d cands (pass=%d) — retryable",
                         n_cands, pass);
                return -2;
            }
            snprintf(err_out, err_sz, "wx bootstrapper failed (pass=%d)", pass);
            return -1;
        }
    }

    if (boot_needs_rx && synapse_is_pid_alive(pid)) {
        usleep(5000);
        if (kernel_set_vmem_protection(pid, boot_pg, 0x4000, PROT_READ) != 0)
            kernel_mprotect(pid, boot_pg, 0x4000, PROT_READ);
    }

    if (!alloc_code || !alloc_data || alloc_code == alloc_data) {
        snprintf(err_out, err_sz, "failed allocating distinct code/data pages");
        return -1;
    }

    int dprot = 0;
    if (!synapse_query_arena_vmmap(pid, alloc_data, AFR_STUB_DATA_SIZE, &dprot) ||
        (dprot & (PROT_READ | PROT_WRITE)) != (PROT_READ | PROT_WRITE) || (dprot & PROT_EXEC)) {
        kernel_set_vmem_protection(pid, (intptr_t)alloc_data, (size_t)AFR_STUB_DATA_SIZE, PROT_READ | PROT_WRITE);
    }

    *code_va_out = alloc_code;
    *data_va_out = alloc_data;
    return 0;
}

static void afr_emit_rel32_patch(uint8_t *page, size_t disp_off, size_t target_off) {
    int32_t disp = (int32_t)((int64_t)target_off - (int64_t)(disp_off + 4));
    memcpy(page + disp_off, &disp, 4);
}

static void afr_emit_disp8_patch(uint8_t *page, size_t disp_off, size_t target_off) {
    int8_t disp = (int8_t)((int64_t)target_off - (int64_t)(disp_off + 1));
    page[disp_off] = (uint8_t)disp;
}

static void afr_build_stub_v2(
    uint8_t *code_page, size_t code_size,
    uint8_t *data_page, size_t data_size, uint64_t remote_data_base,
    const uint64_t orig_funcs[AFR_NUM_FUNCS],
    const AfrPair *pairs, int num_pairs,
    size_t *code_len_out, size_t *str_end_out
) {
    if (!code_page || !data_page || !orig_funcs || (!pairs && num_pairs > 0)) return;
    if (code_size < 0x1000 || data_size < (size_t)AFR_STR_POOL_OFF) return;
    memset(code_page, 0xCC, code_size);
    memset(data_page, 0, data_size);

    /* ---- Populate stub_data (RW): Header + 4096-Bucket Hash Table + String Pool ---- */
    if (num_pairs > AFR_MAX_PAIRS) num_pairs = AFR_MAX_PAIRS;
    uint64_t mask64 = (uint64_t)AFR_HASH_MASK;
    memcpy(data_page + 8, &mask64, 8);

    AfrHashSlot *slots = (AfrHashSlot *)(data_page + AFR_HASH_TABLE_OFF);
    size_t str_cur = (size_t)AFR_STR_POOL_OFF;
    uint64_t inserted = 0;

    for (int i = 0; i < num_pairs; i++) {
        size_t olen = strlen(pairs[i].orig) + 1;
        size_t alen = strlen(pairs[i].alt) + 1;
        if (str_cur + olen + alen > data_size) break;

        uint64_t h = afr_fnv1a64(pairs[i].orig);
        uint32_t idx = (uint32_t)(h & AFR_HASH_MASK);
        int placed = 0;
        for (int p = 0; p < AFR_HASH_BUCKETS; p++) {
            uint32_t cur = (idx + (uint32_t)p) & AFR_HASH_MASK;
            if (slots[cur].hash == 0) {
                uint64_t r_orig = remote_data_base + (uint64_t)str_cur;
                memcpy(data_page + str_cur, pairs[i].orig, olen);
                str_cur += olen;
                uint64_t r_alt = remote_data_base + (uint64_t)str_cur;
                memcpy(data_page + str_cur, pairs[i].alt, alen);
                str_cur += alen;

                slots[cur].hash = h;
                slots[cur].orig_ptr = r_orig;
                slots[cur].alt_ptr = r_alt;
                slots[cur].open_hits = 0;
                slots[cur].stat_hits = 0;
                inserted++;
                placed = 1;
                break;
            }
        }
        if (!placed) break;
    }
    memcpy(data_page + 0, &inserted, 8);

    /* ---- Populate stub_code (RX): Entry stubs + Constants + 3 ABI Dispatchers + Hash Matcher ---- */
    const size_t OFF_SLOTS     = 0x0400; /* up to 32 slots * 8 = 256 bytes */
    const size_t OFF_STUB_DATA = 0x0500; /* 8 bytes */
    const size_t OFF_CODE      = 0x0510;

    for (int i = 0; i < AFR_NUM_FUNCS; i++) {
        memcpy(code_page + OFF_SLOTS + (size_t)i * 8, &orig_funcs[i], 8);
    }
    memcpy(code_page + OFF_STUB_DATA, &remote_data_base, 8);

    size_t c = OFF_CODE;

    /* Helper macro-like pattern for 5 ABI+kind dispatchers (zero RSP change):
     *  0: rdi (rsp+32), open_hits (0x18)
     *  1: rdi (rsp+32), stat_hits (0x1C)
     *  2: rsi (rsp+40), open_hits (0x18)
     *  3: rsi (rsp+40), stat_hits (0x1C)
     *  4: rdx (rsp+48), open_hits (0x18) */
    size_t off_lookup[5] = {0, 0, 0, 0, 0};
    size_t call_match_patch[5] = {0, 0, 0, 0, 0};
    const uint8_t test_modrm[5]    = {0xFF, 0xFF, 0xF6, 0xF6, 0xD2};
    const uint8_t mov_rax_modrm[5] = {0xF8, 0xF8, 0xF0, 0xF0, 0xD0};
    const uint8_t rsp_off[5]       = {0x20, 0x20, 0x28, 0x28, 0x30};
    const uint8_t hit_off[5]       = {0x18, 0x1C, 0x18, 0x1C, 0x18};

    for (int d = 0; d < 5; d++) {
        off_lookup[d] = c;
        /* test reg, reg; jz ret_early */
        code_page[c++] = 0x48; code_page[c++] = 0x85; code_page[c++] = test_modrm[d];
        size_t jz_ret = c; code_page[c++] = 0x74; code_page[c++] = 0x00;

        /* push rax, rbx, rcx, rdx, rsi, rdi, r8, r9, r10, r11 */
        code_page[c++] = 0x50; code_page[c++] = 0x53; code_page[c++] = 0x51; code_page[c++] = 0x52;
        code_page[c++] = 0x56; code_page[c++] = 0x57;
        code_page[c++] = 0x41; code_page[c++] = 0x50; code_page[c++] = 0x41; code_page[c++] = 0x51;
        code_page[c++] = 0x41; code_page[c++] = 0x52; code_page[c++] = 0x41; code_page[c++] = 0x53;

        /* mov rax, reg */
        code_page[c++] = 0x48; code_page[c++] = 0x89; code_page[c++] = mov_rax_modrm[d];

        /* mov r11d, hit_off[d] (0x18 for open_hits, 0x1C for stat_hits) */
        code_page[c++] = 0x41; code_page[c++] = 0xBB;
        code_page[c++] = hit_off[d]; code_page[c++] = 0x00; code_page[c++] = 0x00; code_page[c++] = 0x00;

        /* call afr_match_path */
        code_page[c++] = 0xE8;
        call_match_patch[d] = c; c += 4;

        /* test rax, rax; jz +5; mov [rsp + rsp_off], rax */
        code_page[c++] = 0x48; code_page[c++] = 0x85; code_page[c++] = 0xC0;
        code_page[c++] = 0x74; code_page[c++] = 0x05;
        code_page[c++] = 0x48; code_page[c++] = 0x89; code_page[c++] = 0x44;
        code_page[c++] = 0x24; code_page[c++] = rsp_off[d];

        /* pop r11, r10, r9, r8, rdi, rsi, rdx, rcx, rbx, rax */
        code_page[c++] = 0x41; code_page[c++] = 0x5B; code_page[c++] = 0x41; code_page[c++] = 0x5A;
        code_page[c++] = 0x41; code_page[c++] = 0x59; code_page[c++] = 0x41; code_page[c++] = 0x58;
        code_page[c++] = 0x5F; code_page[c++] = 0x5E;
        code_page[c++] = 0x5A; code_page[c++] = 0x59; code_page[c++] = 0x5B; code_page[c++] = 0x58;

        size_t ret_early = c;
        code_page[c++] = 0xC3;
        afr_emit_disp8_patch(code_page, jz_ret + 1, ret_early);
    }

    /* ---- afr_match_path(rax = non-NULL path, r11d = hit_off 0x18|0x1C) -> rax = alt_ptr or 0 ---- */
    size_t off_match_path = c;
    for (int d = 0; d < 5; d++) {
        afr_emit_rel32_patch(code_page, call_match_patch[d], off_match_path);
    }

    /* sub rsp, 512 */
    code_page[c++] = 0x48; code_page[c++] = 0x81; code_page[c++] = 0xEC;
    code_page[c++] = 0x00; code_page[c++] = 0x02; code_page[c++] = 0x00; code_page[c++] = 0x00;

    /* mov dword ptr [rsp + 508], r11d (saved outside 504-byte path buffer) */
    code_page[c++] = 0x44; code_page[c++] = 0x89; code_page[c++] = 0x9C;
    code_page[c++] = 0x24; code_page[c++] = 0xFC; code_page[c++] = 0x01; code_page[c++] = 0x00; code_page[c++] = 0x00;

    /* mov rsi, rax; mov rdi, rsp; xor ecx, ecx */
    code_page[c++] = 0x48; code_page[c++] = 0x89; code_page[c++] = 0xC6;
    code_page[c++] = 0x48; code_page[c++] = 0x89; code_page[c++] = 0xE7;
    code_page[c++] = 0x31; code_page[c++] = 0xC9;

    /* norm_loop: */
    size_t norm_loop_off = c;
    /* cmp ecx, 504; jae norm_end */
    code_page[c++] = 0x81; code_page[c++] = 0xF9;
    code_page[c++] = 0xF8; code_page[c++] = 0x01; code_page[c++] = 0x00; code_page[c++] = 0x00;
    size_t jae_norm_end = c; code_page[c++] = 0x73; code_page[c++] = 0x00;
    /* mov al, [rsi]; test al, al; jz norm_end; inc rsi */
    code_page[c++] = 0x8A; code_page[c++] = 0x06;
    code_page[c++] = 0x84; code_page[c++] = 0xC0;
    size_t jz_norm_end = c; code_page[c++] = 0x74; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0xFF; code_page[c++] = 0xC6;
    /* cmp al, '\\'; jne +2; mov al, '/' */
    code_page[c++] = 0x3C; code_page[c++] = 0x5C;
    code_page[c++] = 0x75; code_page[c++] = 0x02;
    code_page[c++] = 0xB0; code_page[c++] = 0x2F;
    /* cmp al, 'A'; jb +6; cmp al, 'Z'; ja +2; or al, 0x20 */
    code_page[c++] = 0x3C; code_page[c++] = 0x41;
    code_page[c++] = 0x72; code_page[c++] = 0x06;
    code_page[c++] = 0x3C; code_page[c++] = 0x5A;
    code_page[c++] = 0x77; code_page[c++] = 0x02;
    code_page[c++] = 0x0C; code_page[c++] = 0x20;
    /* cmp al, '/'; jne store_ch; test ecx, ecx; jz store_ch; cmp byte [rdi-1], '/'; je norm_loop */
    code_page[c++] = 0x3C; code_page[c++] = 0x2F;
    size_t jne_store = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x85; code_page[c++] = 0xC9;
    size_t jz_store = c; code_page[c++] = 0x74; code_page[c++] = 0x00;
    code_page[c++] = 0x80; code_page[c++] = 0x7F; code_page[c++] = 0xFF; code_page[c++] = 0x2F;
    code_page[c++] = 0x74;
    size_t je_norm_loop = c; code_page[c++] = 0x00;
    afr_emit_disp8_patch(code_page, je_norm_loop, norm_loop_off);

    size_t store_ch_off = c;
    afr_emit_disp8_patch(code_page, jne_store + 1, store_ch_off);
    afr_emit_disp8_patch(code_page, jz_store + 1, store_ch_off);
    /* mov [rdi], al; inc rdi; inc ecx; jmp norm_loop */
    code_page[c++] = 0x88; code_page[c++] = 0x07;
    code_page[c++] = 0x48; code_page[c++] = 0xFF; code_page[c++] = 0xC7;
    code_page[c++] = 0xFF; code_page[c++] = 0xC1;
    code_page[c++] = 0xEB;
    size_t jmp_norm_loop = c; code_page[c++] = 0x00;
    afr_emit_disp8_patch(code_page, jmp_norm_loop, norm_loop_off);

    size_t norm_end_off = c;
    afr_emit_disp8_patch(code_page, jae_norm_end + 1, norm_end_off);
    afr_emit_disp8_patch(code_page, jz_norm_end + 1, norm_end_off);
    /* mov byte [rdi], 0; mov rsi, rsp */
    code_page[c++] = 0xC6; code_page[c++] = 0x07; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x89; code_page[c++] = 0xE6;

    /* prefix_loop: strip leading '/', './', 'app0-patch0/', 'app0/', 'patch0/' */
    size_t prefix_loop_off = c;
    /* if (*rsi == '/') { rsi++; jmp prefix_loop; } */
    code_page[c++] = 0x80; code_page[c++] = 0x3E; code_page[c++] = '/';
    size_t jne_p1 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0xFF; code_page[c++] = 0xC6;
    code_page[c++] = 0xEB; size_t j_p1 = c; code_page[c++] = 0x00;
    afr_emit_disp8_patch(code_page, j_p1, prefix_loop_off);
    afr_emit_disp8_patch(code_page, jne_p1 + 1, c);

    /* if (word [rsi] == './' (0x2F2E)) { rsi += 2; jmp prefix_loop; } */
    code_page[c++] = 0x66; code_page[c++] = 0x81; code_page[c++] = 0x3E;
    code_page[c++] = '.'; code_page[c++] = '/';
    size_t jne_p2 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC6; code_page[c++] = 0x02;
    code_page[c++] = 0xEB; size_t j_p2 = c; code_page[c++] = 0x00;
    afr_emit_disp8_patch(code_page, j_p2, prefix_loop_off);
    afr_emit_disp8_patch(code_page, jne_p2 + 1, c);

    /* if (dword [rsi] == 'app0') */
    code_page[c++] = 0x81; code_page[c++] = 0x3E;
    code_page[c++] = 'a'; code_page[c++] = 'p'; code_page[c++] = 'p'; code_page[c++] = '0';
    size_t jne_not_app0 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    /* check 'app0/' */
    code_page[c++] = 0x80; code_page[c++] = 0x7E; code_page[c++] = 0x04; code_page[c++] = '/';
    size_t jne_app0_slash = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC6; code_page[c++] = 0x05;
    code_page[c++] = 0xE9; afr_emit_rel32_patch(code_page, c, prefix_loop_off); c += 4;
    afr_emit_disp8_patch(code_page, jne_app0_slash + 1, c);
    /* check 'app0:/' */
    code_page[c++] = 0x66; code_page[c++] = 0x81; code_page[c++] = 0x7E; code_page[c++] = 0x04;
    code_page[c++] = ':'; code_page[c++] = '/';
    size_t jne_app0_colon = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC6; code_page[c++] = 0x06;
    code_page[c++] = 0xE9; afr_emit_rel32_patch(code_page, c, prefix_loop_off); c += 4;
    afr_emit_disp8_patch(code_page, jne_app0_colon + 1, c);
    /* check 'app0-patch0/' or 'app0-patch0:/' */
    code_page[c++] = 0x81; code_page[c++] = 0x7E; code_page[c++] = 0x04;
    code_page[c++] = '-'; code_page[c++] = 'p'; code_page[c++] = 'a'; code_page[c++] = 't';
    size_t jne_ap1 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x81; code_page[c++] = 0x7E; code_page[c++] = 0x08;
    code_page[c++] = 'c'; code_page[c++] = 'h'; code_page[c++] = '0'; code_page[c++] = '/';
    size_t jne_ap2 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC6; code_page[c++] = 0x0C;
    code_page[c++] = 0xE9; afr_emit_rel32_patch(code_page, c, prefix_loop_off); c += 4;
    afr_emit_disp8_patch(code_page, jne_ap2 + 1, c);
    /* check 'app0-patch0:/' */
    code_page[c++] = 0x81; code_page[c++] = 0x7E; code_page[c++] = 0x08;
    code_page[c++] = 'c'; code_page[c++] = 'h'; code_page[c++] = '0'; code_page[c++] = ':';
    size_t jne_ap3 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x80; code_page[c++] = 0x7E; code_page[c++] = 0x0C; code_page[c++] = '/';
    size_t jne_ap4 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC6; code_page[c++] = 0x0D;
    code_page[c++] = 0xE9; afr_emit_rel32_patch(code_page, c, prefix_loop_off); c += 4;
    afr_emit_disp8_patch(code_page, jne_not_app0 + 1, c);
    afr_emit_disp8_patch(code_page, jne_ap1 + 1, c);
    afr_emit_disp8_patch(code_page, jne_ap3 + 1, c);
    afr_emit_disp8_patch(code_page, jne_ap4 + 1, c);

    /* check 'patch0/' or 'patch0:/' */
    code_page[c++] = 0x81; code_page[c++] = 0x3E;
    code_page[c++] = 'p'; code_page[c++] = 'a'; code_page[c++] = 't'; code_page[c++] = 'c';
    size_t jne_pt1 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x66; code_page[c++] = 0x81; code_page[c++] = 0x7E; code_page[c++] = 0x04;
    code_page[c++] = 'h'; code_page[c++] = '0';
    size_t jne_pt2 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x80; code_page[c++] = 0x7E; code_page[c++] = 0x06; code_page[c++] = '/';
    size_t jne_pt3 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC6; code_page[c++] = 0x07;
    code_page[c++] = 0xE9; afr_emit_rel32_patch(code_page, c, prefix_loop_off); c += 4;
    afr_emit_disp8_patch(code_page, jne_pt3 + 1, c);
    /* check 'patch0:/' */
    code_page[c++] = 0x66; code_page[c++] = 0x81; code_page[c++] = 0x7E; code_page[c++] = 0x06;
    code_page[c++] = ':'; code_page[c++] = '/';
    size_t jne_pt4 = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC6; code_page[c++] = 0x08;
    code_page[c++] = 0xE9; afr_emit_rel32_patch(code_page, c, prefix_loop_off); c += 4;
    afr_emit_disp8_patch(code_page, jne_pt1 + 1, c);
    afr_emit_disp8_patch(code_page, jne_pt2 + 1, c);
    afr_emit_disp8_patch(code_page, jne_pt4 + 1, c);

    /* if (*rsi == '\0') goto no_match */
    code_page[c++] = 0x80; code_page[c++] = 0x3E; code_page[c++] = 0x00;
    code_page[c++] = 0x0F; code_page[c++] = 0x84; size_t jz_empty_nm = c; c += 4;

    /* FNV-1a 64-bit hash of rsi -> r8 */
    uint64_t fnv_off = 0xcbf29ce484222325ULL;
    uint64_t fnv_prime = 0x100000001b3ULL;
    code_page[c++] = 0x49; code_page[c++] = 0xB8; memcpy(code_page + c, &fnv_off, 8); c += 8;
    code_page[c++] = 0x49; code_page[c++] = 0xB9; memcpy(code_page + c, &fnv_prime, 8); c += 8;
    /* mov rdx, rsi */
    code_page[c++] = 0x48; code_page[c++] = 0x89; code_page[c++] = 0xF2;
    size_t hash_loop_off = c;
    /* movzx eax, byte [rdx]; test al, al; jz hash_done */
    code_page[c++] = 0x0F; code_page[c++] = 0xB6; code_page[c++] = 0x02;
    code_page[c++] = 0x84; code_page[c++] = 0xC0;
    size_t jz_hash_done = c; code_page[c++] = 0x74; code_page[c++] = 0x00;
    /* xor r8, rax; imul r8, r9; inc rdx; jmp hash_loop */
    code_page[c++] = 0x49; code_page[c++] = 0x31; code_page[c++] = 0xC0;
    code_page[c++] = 0x4D; code_page[c++] = 0x0F; code_page[c++] = 0xAF; code_page[c++] = 0xC1;
    code_page[c++] = 0x48; code_page[c++] = 0xFF; code_page[c++] = 0xC2;
    code_page[c++] = 0xEB; size_t jmp_hash_loop = c; code_page[c++] = 0x00;
    afr_emit_disp8_patch(code_page, jmp_hash_loop, hash_loop_off);
    afr_emit_disp8_patch(code_page, jz_hash_done + 1, c);

    /* if (r8 == 0) r8 = 1 */
    code_page[c++] = 0x4D; code_page[c++] = 0x85; code_page[c++] = 0xC0;
    code_page[c++] = 0x75; code_page[c++] = 0x03;
    code_page[c++] = 0x49; code_page[c++] = 0xFF; code_page[c++] = 0xC0;

    /* mov r10, [rip + OFF_STUB_DATA] */
    code_page[c++] = 0x4C; code_page[c++] = 0x8B; code_page[c++] = 0x15;
    afr_emit_rel32_patch(code_page, c, OFF_STUB_DATA); c += 4;
    /* mov rcx, r8; and ecx, 0xFFF; mov r11d, 4096 */
    code_page[c++] = 0x4C; code_page[c++] = 0x89; code_page[c++] = 0xC1;
    code_page[c++] = 0x81; code_page[c++] = 0xE1;
    code_page[c++] = 0xFF; code_page[c++] = 0x0F; code_page[c++] = 0x00; code_page[c++] = 0x00;
    code_page[c++] = 0x41; code_page[c++] = 0xBB;
    code_page[c++] = 0x00; code_page[c++] = 0x10; code_page[c++] = 0x00; code_page[c++] = 0x00;

    /* probe_loop: */
    size_t probe_loop_off = c;
    /* mov rbx, rcx; shl rbx, 5; lea rbx, [r10 + rbx + 0x40] */
    code_page[c++] = 0x48; code_page[c++] = 0x89; code_page[c++] = 0xCB;
    code_page[c++] = 0x48; code_page[c++] = 0xC1; code_page[c++] = 0xE3; code_page[c++] = 0x05;
    code_page[c++] = 0x49; code_page[c++] = 0x8D; code_page[c++] = 0x5C; code_page[c++] = 0x1A; code_page[c++] = 0x40;
    /* mov rax, [rbx]; test rax, rax; jz no_match */
    code_page[c++] = 0x48; code_page[c++] = 0x8B; code_page[c++] = 0x03;
    code_page[c++] = 0x48; code_page[c++] = 0x85; code_page[c++] = 0xC0;
    code_page[c++] = 0x0F; code_page[c++] = 0x84; size_t jz_slot_empty_nm = c; c += 4;
    /* cmp rax, r8; jne next_slot */
    code_page[c++] = 0x4C; code_page[c++] = 0x39; code_page[c++] = 0xC0;
    size_t jne_hash_next = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    /* mov rdi, [rbx + 8]; xor edx, edx */
    code_page[c++] = 0x48; code_page[c++] = 0x8B; code_page[c++] = 0x7B; code_page[c++] = 0x08;
    code_page[c++] = 0x31; code_page[c++] = 0xD2;

    size_t str_cmp_off = c;
    /* mov al, [rsi + rdx]; cmp al, [rdi + rdx]; jne next_slot */
    code_page[c++] = 0x8A; code_page[c++] = 0x04; code_page[c++] = 0x16;
    code_page[c++] = 0x3A; code_page[c++] = 0x04; code_page[c++] = 0x17;
    size_t jne_str_next = c; code_page[c++] = 0x75; code_page[c++] = 0x00;
    /* test al, al; jz matched; inc rdx; jmp str_cmp_loop */
    code_page[c++] = 0x84; code_page[c++] = 0xC0;
    size_t jz_matched = c; code_page[c++] = 0x74; code_page[c++] = 0x00;
    code_page[c++] = 0x48; code_page[c++] = 0xFF; code_page[c++] = 0xC2;
    code_page[c++] = 0xEB; size_t jmp_str_cmp = c; code_page[c++] = 0x00;
    afr_emit_disp8_patch(code_page, jmp_str_cmp, str_cmp_off);

    size_t next_slot_off = c;
    afr_emit_disp8_patch(code_page, jne_hash_next + 1, next_slot_off);
    afr_emit_disp8_patch(code_page, jne_str_next + 1, next_slot_off);
    /* inc ecx; and ecx, 0xFFF; dec r11d; jnz probe_loop */
    code_page[c++] = 0xFF; code_page[c++] = 0xC1;
    code_page[c++] = 0x81; code_page[c++] = 0xE1;
    code_page[c++] = 0xFF; code_page[c++] = 0x0F; code_page[c++] = 0x00; code_page[c++] = 0x00;
    code_page[c++] = 0x41; code_page[c++] = 0xFF; code_page[c++] = 0xCB;
    code_page[c++] = 0x75; size_t jnz_probe = c; code_page[c++] = 0x00;
    afr_emit_disp8_patch(code_page, jnz_probe, probe_loop_off);

    /* no_match: */
    size_t no_match_off = c;
    afr_emit_rel32_patch(code_page, jz_empty_nm, no_match_off);
    afr_emit_rel32_patch(code_page, jz_slot_empty_nm, no_match_off);
    code_page[c++] = 0x48; code_page[c++] = 0x81; code_page[c++] = 0xC4;
    code_page[c++] = 0x00; code_page[c++] = 0x02; code_page[c++] = 0x00; code_page[c++] = 0x00;
    code_page[c++] = 0x31; code_page[c++] = 0xC0;
    code_page[c++] = 0xC3;

    /* matched: */
    size_t matched_off = c;
    afr_emit_disp8_patch(code_page, jz_matched + 1, matched_off);
    /* mov ecx, dword ptr [rsp + 508]; lock inc dword ptr [rbx + rcx]; mov rax, [rbx + 16]; add rsp, 512; ret */
    code_page[c++] = 0x8B; code_page[c++] = 0x8C; code_page[c++] = 0x24;
    code_page[c++] = 0xFC; code_page[c++] = 0x01; code_page[c++] = 0x00; code_page[c++] = 0x00;
    code_page[c++] = 0xF0; code_page[c++] = 0xFF; code_page[c++] = 0x04; code_page[c++] = 0x0B;
    code_page[c++] = 0x48; code_page[c++] = 0x8B; code_page[c++] = 0x43; code_page[c++] = 0x10;
    code_page[c++] = 0x48; code_page[c++] = 0x81; code_page[c++] = 0xC4;
    code_page[c++] = 0x00; code_page[c++] = 0x02; code_page[c++] = 0x00; code_page[c++] = 0x00;
    code_page[c++] = 0xC3;

    /* Emit AFR_NUM_FUNCS (21) entry stubs at 0x0000 + i * 0x20:
     *  0,1,2,7 -> off_lookup[0] (rdi, open_hits)
     *  3,4,5,6 -> off_lookup[1] (rdi, stat_hits)
     *  8       -> off_lookup[2] (rsi, open_hits)
     *  9..15   -> off_lookup[3] (rsi, stat_hits)
     *  16..20  -> off_lookup[4] (rdx, open_hits)
     *
     * #145: ALL slots 0..20 use a 16-byte ABI-aligned fallback wrapper + slot_hit_mask:
     *  - Miss fast-path: identical tail-jump jmp [OFF_SLOTS + i*8] (zero overhead)
     *  - Match: lock or dword ptr [stub_data+0x1C], (1u << i), call [OFF_SLOTS + i*8]
     *    * 0..6  (open/_open/sceKernelOpen/stat/sceKernelStat/lstat/access): rdi, int32 (test eax,eax; jns)
     *    * 7     (fopen):                                                    rdi, ptr   (test rax,rax; jnz; ret=0)
     *    * 8     (openat):                                                   rsi, int32 (test eax,eax; jns)
     *    * 9     (sceFiosFileExistsSync):                                    rsi, bool  (test al,al;   jnz; ret=0)
     *    * 11    (sceFiosFileGetSizeSync):                                   rsi, int64 (test rax,rax; jns)
     *    * 10,12..15 (Fios2 stat/resolve):                                   rsi, int32 (test eax,eax; jns)
     *    * 16..20    (Fios2 FHOpen/DHOpen):                                  rdx, int32 (test eax,eax; jns)
     *    On failure: fail_hits++, record last_fail_ret & last_fail_slot=i, xor eax,eax,
     *    restore orig arg regs (rdi/rsi/rdx/rcx/r8/r9), tail-jump to original path! */
    const int stub_disp[AFR_NUM_FUNCS] = {
        0, 0, 0, 1, 1, 1, 1, 0,
        2, 3, 3, 3, 3, 3, 3, 3,
        4, 4, 4, 4, 4
    };
    for (int i = 0; i < AFR_NUM_FUNCS; i++) {
        size_t p = (size_t)i * 0x20;
        int d = stub_disp[i];
        if (i <= 20 && (c + 160 < code_size)) {
            /* path_kind: 0=rdi (0..7), 1=rsi (8..15), 2=rdx (16..20) */
            int path_kind = (i >= 16) ? 2 : ((i >= 8) ? 1 : 0);
            /* ret_kind: 0=int32, 1=ptr(fopen=7), 2=bool(ExistsSync=9), 3=int64(GetSizeSync=11) */
            int ret_kind = (i == 7) ? 1 : ((i == 9) ? 2 : ((i == 11) ? 3 : 0));
            const uint8_t push_path[3]  = {0x57, 0x56, 0x52}; /* rdi, rsi, rdx */
            const uint8_t pop_path[3]   = {0x5F, 0x5E, 0x5A}; /* rdi, rsi, rdx */
            const uint8_t cmp_modrm[3]  = {0x3C, 0x34, 0x14}; /* cmp rdi|rsi|rdx, [rsp] */
            const uint8_t push_oth1[3]  = {0x56, 0x57, 0x57}; /* rsi, rdi, rdi */
            const uint8_t pop_oth1[3]   = {0x5E, 0x5F, 0x5F};
            const uint8_t push_oth2[3]  = {0x52, 0x52, 0x56}; /* rdx, rdx, rsi */
            const uint8_t pop_oth2[3]   = {0x5A, 0x5A, 0x5E};
            uint32_t slot_bit = (uint32_t)(1U << i);
            size_t off_wrap = c;

            /* Entry stub: jmp off_wrap (5 bytes, preserves RSP % 16 == 8) */
            code_page[p + 0] = 0xE9;
            afr_emit_rel32_patch(code_page, p + 1, off_wrap);

            /* Save primary path reg (RSP % 16 == 0, [rsp] = orig_path) */
            code_page[c++] = push_path[path_kind];
            /* call off_lookup[d] */
            code_page[c++] = 0xE8;
            afr_emit_rel32_patch(code_page, c, off_lookup[d]); c += 4;
            /* cmp path_reg, [rsp] */
            code_page[c++] = 0x48; code_page[c++] = 0x3B;
            code_page[c++] = cmp_modrm[path_kind];
            code_page[c++] = 0x24;
            /* jne .matched */
            code_page[c++] = 0x75;
            size_t jne_matched = c++;
            /* Miss fast-path: pop path_reg; jmp [OFF_SLOTS + i*8] */
            code_page[c++] = pop_path[path_kind];
            code_page[c++] = 0xFF; code_page[c++] = 0x25;
            afr_emit_rel32_patch(code_page, c, OFF_SLOTS + (size_t)i * 8); c += 4;

            /* .matched: (RSP % 16 == 0, [rsp] = orig_path, path_reg = alt_ptr) */
            afr_emit_disp8_patch(code_page, jne_matched, c);
            /* Save other 5 SysV arg regs + 8B pad (total -48B -> RSP % 16 == 0) */
            code_page[c++] = push_oth1[path_kind];
            code_page[c++] = push_oth2[path_kind];
            code_page[c++] = 0x51;                      /* push rcx */
            code_page[c++] = 0x41; code_page[c++] = 0x50; /* push r8 */
            code_page[c++] = 0x41; code_page[c++] = 0x51; /* push r9 */
            code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xEC; code_page[c++] = 0x08; /* sub rsp, 8 */

            /* Record slot_hit_mask bit atomically in stub_data + 0x1C (r10 is SysV scratch) */
            code_page[c++] = 0x4C; code_page[c++] = 0x8B; code_page[c++] = 0x15;
            afr_emit_rel32_patch(code_page, c, OFF_STUB_DATA); c += 4;
            code_page[c++] = 0xF0; code_page[c++] = 0x41; code_page[c++] = 0x81;
            code_page[c++] = 0x4A; code_page[c++] = 0x1C;
            memcpy(code_page + c, &slot_bit, 4);
            c += 4;

            /* call [OFF_SLOTS + i*8] (callee enters with RSP % 16 == 8) */
            code_page[c++] = 0xFF; code_page[c++] = 0x15;
            afr_emit_rel32_patch(code_page, c, OFF_SLOTS + (size_t)i * 8); c += 4;

            size_t j_ok = 0;
            if (ret_kind == 1) {
                /* ptr (fopen=7): test rax, rax; jnz .ok */
                code_page[c++] = 0x48; code_page[c++] = 0x85; code_page[c++] = 0xC0;
                code_page[c++] = 0x75;
                j_ok = c++;
            } else if (ret_kind == 2) {
                /* bool (sceFiosFileExistsSync=9): test al, al; jnz .ok */
                code_page[c++] = 0x84; code_page[c++] = 0xC0;
                code_page[c++] = 0x75;
                j_ok = c++;
            } else if (ret_kind == 3) {
                /* int64_t (sceFiosFileGetSizeSync=11): test rax, rax; jns .ok */
                code_page[c++] = 0x48; code_page[c++] = 0x85; code_page[c++] = 0xC0;
                code_page[c++] = 0x79;
                j_ok = c++;
            } else {
                /* int32_t / SceFiosOp: test eax, eax; jns .ok */
                code_page[c++] = 0x85; code_page[c++] = 0xC0;
                code_page[c++] = 0x79;
                j_ok = c++;
            }

            /* Failure telemetry in stub_data header (+0x10 fail_hits, +0x14 last_fail_ret, +0x18 last_fail_slot) */
            code_page[c++] = 0x4C; code_page[c++] = 0x8B; code_page[c++] = 0x15;
            afr_emit_rel32_patch(code_page, c, OFF_STUB_DATA); c += 4;
            code_page[c++] = 0xF0; code_page[c++] = 0x41; code_page[c++] = 0xFF; code_page[c++] = 0x42; code_page[c++] = 0x10;
            if (ret_kind == 1 || ret_kind == 2) {
                /* mov dword ptr [r10 + 0x14], 0 (NULL / false) */
                code_page[c++] = 0x41; code_page[c++] = 0xC7; code_page[c++] = 0x42; code_page[c++] = 0x14;
                memset(code_page + c, 0, 4);
                c += 4;
            } else {
                /* mov dword ptr [r10 + 0x14], eax */
                code_page[c++] = 0x41; code_page[c++] = 0x89; code_page[c++] = 0x42; code_page[c++] = 0x14;
            }
            /* mov dword ptr [r10 + 0x18], imm32(i) */
            code_page[c++] = 0x41; code_page[c++] = 0xC7; code_page[c++] = 0x42; code_page[c++] = 0x18;
            {
                uint32_t slot_u32 = (uint32_t)i;
                memcpy(code_page + c, &slot_u32, 4);
                c += 4;
            }
            /* xor eax, eax (safe al=0 for variadic retry) */
            code_page[c++] = 0x31; code_page[c++] = 0xC0;
            /* Restore pad + r9, r8, rcx, oth2, oth1, orig_path_reg -> RSP % 16 == 8 */
            code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC4; code_page[c++] = 0x08;
            code_page[c++] = 0x41; code_page[c++] = 0x59; /* pop r9 */
            code_page[c++] = 0x41; code_page[c++] = 0x58; /* pop r8 */
            code_page[c++] = 0x59;                      /* pop rcx */
            code_page[c++] = pop_oth2[path_kind];
            code_page[c++] = pop_oth1[path_kind];
            code_page[c++] = pop_path[path_kind];
            /* Tail-jump fallback to original function with original path */
            code_page[c++] = 0xFF; code_page[c++] = 0x25;
            afr_emit_rel32_patch(code_page, c, OFF_SLOTS + (size_t)i * 8); c += 4;
            /* .ok: discard 0x38 bytes (pad + 6 regs) -> RSP % 16 == 8, return exact rax */
            afr_emit_disp8_patch(code_page, j_ok, c);
            code_page[c++] = 0x48; code_page[c++] = 0x83; code_page[c++] = 0xC4; code_page[c++] = 0x38;
            code_page[c++] = 0xC3;
        } else {
            code_page[p + 0] = 0xE8;
            afr_emit_rel32_patch(code_page, p + 1, off_lookup[d]);
            code_page[p + 5] = 0xFF;
            code_page[p + 6] = 0x25;
            afr_emit_rel32_patch(code_page, p + 7, OFF_SLOTS + (size_t)i * 8);
        }
    }

    if (code_len_out) {
        size_t used_end = c;
        if (used_end < OFF_STUB_DATA + 8) used_end = OFF_STUB_DATA + 8;
        size_t rounded = (used_end + 63ULL) & ~63ULL;
        if (rounded > code_size) rounded = code_size;
        *code_len_out = rounded;
    }
    if (str_end_out) {
        size_t s_end = str_cur;
        if (s_end < (size_t)AFR_STR_POOL_OFF) s_end = (size_t)AFR_STR_POOL_OFF;
        if (s_end > data_size) s_end = data_size;
        *str_end_out = s_end;
    }
}

static void afr_resolve_orig_funcs(pid_t pid, uint64_t orig_funcs[AFR_NUM_FUNCS], char *err_out, size_t err_sz) {
    memset(orig_funcs, 0, sizeof(uint64_t) * AFR_NUM_FUNCS);
    uint32_t hk = 0;
    const char *lk_cands[3] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
    for (int li = 0; li < 3; li++) {
        if (kernel_dynlib_handle(pid, lk_cands[li], &hk) == 0 && hk != 0) break;
    }
    if (!hk) {
        snprintf(err_out, err_sz, "libkernel handle not found");
        return;
    }
    const char *lk_syms[8] = {
        "open", "_open", "sceKernelOpen", "stat", "sceKernelStat", "lstat", "access", "openat"
    };
    const int lk_idx[8] = {0, 1, 2, 3, 4, 5, 6, 8};
    intptr_t p;
    for (int i = 0; i < 8; i++) {
        if ((p = kernel_dynlib_dlsym(pid, hk, lk_syms[i])) > 0) {
            orig_funcs[lk_idx[i]] = (uint64_t)p;
        }
    }

    uint32_t hc = 0;
    const char *libc_cands[3] = {"libc.prx", "libSceLibcInternal.sprx", "libc.sprx"};
    for (int ci = 0; ci < 3; ci++) {
        if (kernel_dynlib_handle(pid, libc_cands[ci], &hc) == 0 && hc != 0) {
            if ((p = kernel_dynlib_dlsym(pid, hc, "fopen")) > 0) {
                orig_funcs[7] = (uint64_t)p;
                break;
            }
        }
    }

    /* Optional non-fatal libSceFios2 resolution (skipped silently if not loaded) */
    uint32_t hf = 0;
    const char *fios_cands[2] = {"libSceFios2.sprx", "libSceFios2.prx"};
    for (int fi = 0; fi < 2; fi++) {
        if (kernel_dynlib_handle(pid, fios_cands[fi], &hf) == 0 && hf != 0) break;
    }
    if (hf != 0) {
        const char *fios_syms[12] = {
            /* rsi (arg 2): 9..15 */
            "sceFiosFileExistsSync",
            "sceFiosFileExists",
            "sceFiosFileGetSizeSync",
            "sceFiosFileGetSize",
            "sceFiosStatSync",
            "sceFiosStat",
            "sceFiosResolveSync",
            /* rdx (arg 3): 16..20 */
            "sceFiosFHOpenSync",
            "sceFiosFHOpen",
            "sceFiosFHOpenWithModeSync",
            "sceFiosFHOpenWithMode",
            "sceFiosDHOpenSync",
        };
        const int fios_idx[12] = {9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
        for (int i = 0; i < 12; i++) {
            if ((p = kernel_dynlib_dlsym(pid, hf, fios_syms[i])) > 0) {
                orig_funcs[fios_idx[i]] = (uint64_t)p;
            }
        }
    }
}

/* ---- Module-Only GOT/RELRO Scanner (uses shared afr_is_module_data_vma) ---- */
static int afr_scan_and_patch_got(
    pid_t pid,
    uint64_t stub_code, size_t stub_code_sz,
    uint64_t stub_data, size_t stub_data_sz,
    const uint64_t orig_funcs[AFR_NUM_FUNCS],
    int low_addr_only, int allow_anon, int already_patched_count
) {
    if (stub_code == 0 || stub_code_sz == 0) return 0;

    uint64_t code_base = stub_code & ~0x3FFFULL;
    uint64_t code_end  = (stub_code + (uint64_t)stub_code_sz + 0x3FFFULL) & ~0x3FFFULL;
    uint64_t data_base = stub_data ? (stub_data & ~0x3FFFULL) : 0;
    uint64_t data_end  = stub_data ? ((stub_data + (uint64_t)stub_data_sz + 0x3FFFULL) & ~0x3FFFULL) : 0;

    uint8_t *scan_buf = (uint8_t *)malloc(CHUNK_BUF_SIZE);
    if (!scan_buf) return 0;

    int max_new = AFR_MAX_HOOKS - already_patched_count;
    if (max_new <= 0) {
        free(scan_buf);
        return 0;
    }

    AfrGotTarget *targets = (AfrGotTarget *)malloc(sizeof(AfrGotTarget) * (size_t)AFR_MAX_HOOKS);
    if (!targets) {
        free(scan_buf);
        return 0;
    }
    int n_targets = 0;

    /* Fresh independent sysctl(KERN_PROC_VMMAP) with +25% + 16KB headroom & 3 ENOMEM retries */
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    void *vmbuf = NULL;
    size_t vmsz = 0;
    int vm_errno = 0;
    for (int vm_try = 0; vm_try < 3; vm_try++) {
        size_t need = 0;
        if (sysctl(mib_vm, 4, NULL, &need, NULL, 0) != 0 || need == 0) {
            vm_errno = errno;
            break;
        }
        if (need > (size_t)128 * 1024 * 1024) {
            vm_errno = E2BIG;
            break;
        }
        size_t cap = need + (need / 4) + 16384U;
        void *buf = malloc(cap);
        if (!buf) {
            vm_errno = ENOMEM;
            break;
        }
        size_t got = cap;
        if (sysctl(mib_vm, 4, buf, &got, NULL, 0) == 0) {
            if (got > 0) {
                vmbuf = buf;
                vmsz = got;
            } else {
                free(buf);
                vm_errno = EAGAIN;
            }
            break;
        }
        vm_errno = errno;
        free(buf);
        if (vm_errno != ENOMEM) break;
    }

    int n_mods_trace = 0;
    int vma_scanned = 0;
    if (vmbuf) {
        /* Pass 1: Collect loaded module RX ranges (eboot.bin, .prx, .sprx) */
        AfrModRange *mods = (AfrModRange *)calloc(256, sizeof(AfrModRange));
        int n_mods = mods ? afr_collect_mod_rx_ranges(vmbuf, vmsz, code_base, code_end, mods, 256) : 0;
        n_mods_trace = n_mods;

        /* Pass 2: Scan ONLY data/RELRO segments belonging to loaded modules (plus safe low_game anon #136) */
        int skip_logged = 0;
        for (char *vp = (char *)vmbuf; mods && vp < (char *)vmbuf + vmsz && n_targets < max_new;) {
            struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
            if (kve->kve_structsize <= 0) break;
            vp += kve->kve_structsize;
            int prot = kve->kve_protection;
            uint64_t seg_sz = 0;
            const char *skip_reason = NULL;
            if (!afr_is_module_data_vma_ex(kve, mods, n_mods, code_base, code_end, data_base, data_end, low_addr_only, allow_anon, &seg_sz, &skip_reason)) {
                if (skip_reason && already_patched_count == 0 && skip_logged < 6) {
                    uint64_t rsz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                    afr_trace("skip_low_vma: start=0x%llx sz=%lluMB prot=%d reason=%s",
                              (unsigned long long)kve->kve_start,
                              (unsigned long long)(rsz / (1024ULL * 1024ULL)),
                              prot, skip_reason);
                    skip_logged++;
                }
                continue;
            }
            vma_scanned++;

            for (uint64_t off = 0; off < seg_sz && n_targets < max_new; off += CHUNK_BUF_SIZE) {
                size_t to_rd = CHUNK_BUF_SIZE;
                if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                if (mdbg_copyout(pid, (intptr_t)(kve->kve_start + off), scan_buf, to_rd) != 0) break;
                for (size_t b = 0; b + 8 <= to_rd && n_targets < max_new; b += 8) {
                    uint64_t cand_addr = kve->kve_start + off + b;
                    if (cand_addr >= code_base && cand_addr < code_end) continue;
                    if (data_end > data_base && cand_addr >= data_base && cand_addr < data_end) continue;
                    uint64_t val = 0;
                    memcpy(&val, scan_buf + b, 8);
                    if (val < 0x10000ULL) continue;
                    if (val >= code_base && val < code_end) continue;
                    if (data_end > data_base && val >= data_base && val < data_end) continue;
                    for (int fi = 0; fi < AFR_NUM_FUNCS; fi++) {
                        if (orig_funcs[fi] && val == orig_funcs[fi]) {
                            targets[n_targets].got_addr = cand_addr;
                            targets[n_targets].stub_addr = stub_code + (uint64_t)fi * 0x20ULL;
                            targets[n_targets].prot = prot;
                            n_targets++;
                            break;
                        }
                    }
                }
            }
        }
        free(mods);
        free(vmbuf);
    } else if (already_patched_count == 0) {
        afr_trace("scan_got: sysctl_fail errno=%d low=%d anon=%d", vm_errno, low_addr_only, allow_anon);
    }
    free(scan_buf);
    if (n_targets == 0 && already_patched_count == 0 && vmbuf != NULL) {
        afr_trace("scan_got: n_targets=0 n_mods=%d vma=%d low=%d anon=%d",
                  n_mods_trace, vma_scanned, low_addr_only, allow_anon);
    }

    int patched = 0;
    int diag_logged = 0;
    for (int i = 0; i < n_targets; i++) {
        if (targets[i].got_addr >= code_base && targets[i].got_addr < code_end) continue;
        if (data_end > data_base && targets[i].got_addr >= data_base && targets[i].got_addr < data_end) continue;
        uint64_t page_base = targets[i].got_addr & ~0x3FFFULL;
        if (page_base >= code_base && page_base < code_end) continue;
        if (data_end > data_base && page_base >= data_base && page_base < data_end) continue;
        int need_prot = !(targets[i].prot & KVME_PROT_WRITE);
        int mp_rc = 0, vm_rc = 0;
        if (need_prot) {
            mp_rc = kernel_mprotect(pid, (intptr_t)page_base, 0x4000, targets[i].prot | KVME_PROT_WRITE);
            if (mp_rc != 0) {
                vm_rc = kernel_set_vmem_protection(pid, (intptr_t)page_base, 0x4000, targets[i].prot | KVME_PROT_WRITE);
            }
            if (mp_rc != 0 && vm_rc != 0) {
                /* Fallback for low_game prot=1 ONLY (< 4GB; NEVER touch high_sys >= 0x100000000ULL):
                 * direct mdbg_copyin + immediate mdbg_copyout readback verification (#136). */
                if (targets[i].got_addr < 0x100000000ULL && targets[i].prot == KVME_PROT_READ) {
                    int ci_rc = mdbg_copyin(pid, &targets[i].stub_addr, (intptr_t)targets[i].got_addr, 8);
                    uint64_t rb = 0;
                    int co_rc = (ci_rc == 0) ? mdbg_copyout(pid, (intptr_t)targets[i].got_addr, &rb, 8) : -1;
                    int rb_ok = (ci_rc == 0 && co_rc == 0 && rb == targets[i].stub_addr) ? 1 : 0;
                    if (rb_ok) {
                        patched++;
                        if (diag_logged < 8) {
                            afr_trace("got_ro_fb: addr=0x%llx ok=1 mp=%d vm=%d",
                                      (unsigned long long)targets[i].got_addr, mp_rc, vm_rc);
                            diag_logged++;
                        }
                    } else if (diag_logged < 8) {
                        afr_trace("got_fail: addr=0x%llx prot=%d mp=%d vm=%d ci=%d co=%d rb_ok=0",
                                  (unsigned long long)targets[i].got_addr, targets[i].prot,
                                  mp_rc, vm_rc, ci_rc, co_rc);
                        diag_logged++;
                    }
                } else if (diag_logged < 8) {
                    afr_trace("got_fail: addr=0x%llx prot=%d mp=%d vm=%d ci=-1",
                              (unsigned long long)targets[i].got_addr, targets[i].prot, mp_rc, vm_rc);
                    diag_logged++;
                }
                continue;
            }
            /* Keep PROT_READ|PROT_WRITE (non-EXEC, W^X safe) to prevent SIGSEGV races with rtld/boot threads */
        }
        int ci_rc = mdbg_copyin(pid, &targets[i].stub_addr, (intptr_t)targets[i].got_addr, 8);
        if (ci_rc == 0) {
            patched++;
        } else if (diag_logged < 8) {
            afr_trace("got_fail: addr=0x%llx prot=%d mp=%d vm=%d ci=%d",
                      (unsigned long long)targets[i].got_addr, targets[i].prot, mp_rc, vm_rc, ci_rc);
            diag_logged++;
        }
    }
    free(targets);
    return patched;
}

/* Lightweight zero-mdbg_copyout readiness check: vm_cnt >= 4 + libkernel handle resolved */
static int afr_is_eboot_got_ready(pid_t pid, int low_addr_only) {
    (void)low_addr_only;
    if (!synapse_is_pid_alive(pid)) return 0;
    uint32_t hk = 0;
    const char *lk_cands[3] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
    for (int li = 0; li < 3; li++) {
        if (kernel_dynlib_handle(pid, lk_cands[li], &hk) == 0 && hk != 0) break;
    }
    if (!hk) return 0;

    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) return 0;
    void *vmbuf = malloc(vmsz);
    if (!vmbuf) return 0;

    int vm_cnt = 0;
    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
        for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
            const struct kinfo_vmentry *kve = (const struct kinfo_vmentry *)vp;
            if (kve->kve_structsize <= 0) break;
            vp += kve->kve_structsize;
            vm_cnt++;
        }
    }
    free(vmbuf);
    return (vm_cnt >= 4) ? 1 : 0;
}

static int afr_install_hooks(
    pid_t pid, const char *tid, const char *app0_hint, int low_addr_only,
    int retry_count, const char *last_retry_reason,
    uint64_t orig_funcs_out[AFR_NUM_FUNCS], char *err_out, size_t err_sz
) {
    uint64_t t_start_ms = 0;
    synapse_note_seen_pid(pid, &t_start_ms);
    afr_trace("hook: start tid=%s pid=%d low=%d retry=%d last=%s t_ms=%llu",
              tid ? tid : "", (int)pid, low_addr_only, retry_count,
              (last_retry_reason && last_retry_reason[0]) ? last_retry_reason : "none",
              (unsigned long long)t_start_ms);

    char wd_diag[256] = "";
    if (afr_wd_is_disabled(tid, wd_diag, sizeof(wd_diag))) {
        snprintf(err_out, err_sz, "AFR quarantined: %s", wd_diag);
        afr_trace("hook: quarantined %s", wd_diag);
        return -1;
    }

    char afr_dir[MAX_PATH_LEN];
    snprintf(afr_dir, sizeof(afr_dir), "/data/arabi_afr/%s", tid);
    /* Resolve sandbox-visible alt root BEFORE collecting pairs (standalone elfldr without etaHEN) */
    char resolved_alt_root[128] = "";
    afr_run_sandbox_probe(tid, resolved_alt_root, sizeof(resolved_alt_root));
    /* Mandatory fail-safe: NEVER install hooks pointing to an unreachable /data path on chroot_blocked. */
    {
        char sb_st[32] = "", sb_msg[512] = "";
        pthread_mutex_lock(&g_afr_lock);
        snprintf(sb_st, sizeof(sb_st), "%s", g_afr_sandbox_status);
        snprintf(sb_msg, sizeof(sb_msg), "%s", g_afr_sandbox_msg);
        pthread_mutex_unlock(&g_afr_lock);
        if (strcmp(sb_st, "chroot_blocked") == 0 || !resolved_alt_root[0]) {
            snprintf(err_out, err_sz, "AFR fail-safe skip (chroot_blocked): %s", sb_msg);
            pthread_mutex_lock(&g_afr_lock);
            snprintf(g_afr_last_error, sizeof(g_afr_last_error), "%s", err_out);
            g_afr_hooks_installed = 0;
            pthread_mutex_unlock(&g_afr_lock);
            afr_trace("hook: skipped fail-safe chroot_blocked: %s", sb_msg);
            return -3;
        }
    }
    AfrPair *pairs = (AfrPair *)malloc(sizeof(AfrPair) * AFR_MAX_PAIRS);
    if (!pairs) {
        snprintf(err_out, err_sz, "oom pairs");
        return -1;
    }
    int num_pairs = 0;
    afr_collect_pairs_ex(afr_dir, resolved_alt_root[0] ? resolved_alt_root : afr_dir, "", pairs, &num_pairs, AFR_MAX_PAIRS);
    afr_trace("hook: collected pairs=%d alt_root=%s", num_pairs, resolved_alt_root[0] ? resolved_alt_root : afr_dir);
    if (num_pairs <= 0) {
        free(pairs);
        snprintf(err_out, err_sz, "no files in %s", afr_dir);
        return -1;
    }

    afr_trace("hook: resolve_orig_funcs");
    uint64_t orig_funcs[AFR_NUM_FUNCS];
    afr_resolve_orig_funcs(pid, orig_funcs, err_out, err_sz);
    if (!orig_funcs[0] && !orig_funcs[1] && !orig_funcs[2] && !orig_funcs[7]) {
        free(pairs);
        if (!err_out[0]) snprintf(err_out, err_sz, "no target functions resolved");
        afr_trace("hook: resolve failed");
        return -1;
    }
    if (orig_funcs_out) memcpy(orig_funcs_out, orig_funcs, sizeof(orig_funcs));

    afr_trace("hook: alloc_wx_pages");
    static pid_t s_pending_wx_pid = -1;
    static uint64_t s_pending_wx_code = 0;
    uint64_t stub_code = 0, stub_data = 0;
    pthread_mutex_lock(&g_afr_lock);
    if (s_pending_wx_pid == pid && s_pending_wx_code != 0) {
        stub_code = s_pending_wx_code;
    } else if (s_pending_wx_pid != pid) {
        s_pending_wx_pid = -1;
        s_pending_wx_code = 0;
    }
    pthread_mutex_unlock(&g_afr_lock);

    int wx_wait_ms = low_addr_only ? 3000 : 4000;
    struct timespec t_wx0, t_wx1;
    clock_gettime(CLOCK_MONOTONIC, &t_wx0);
    int wx_rc = afr_alloc_wx_pages(pid, tid, app0_hint, &stub_code, &stub_data, wx_wait_ms, err_out, err_sz);
    clock_gettime(CLOCK_MONOTONIC, &t_wx1);
    long wx_ms = (t_wx1.tv_sec - t_wx0.tv_sec) * 1000L + (t_wx1.tv_nsec - t_wx0.tv_nsec) / 1000000L;
    if (wx_rc != 0) {
        pthread_mutex_lock(&g_afr_lock);
        if (wx_rc == -2 && stub_code != 0) {
            s_pending_wx_pid = pid;
            s_pending_wx_code = stub_code;
        } else if (wx_rc != -2) {
            s_pending_wx_pid = -1;
            s_pending_wx_code = 0;
        }
        pthread_mutex_unlock(&g_afr_lock);
        afr_trace("hook: alloc_wx_pages %s: %s", (wx_rc == -2) ? "retryable" : "failed", err_out);
        free(pairs);
        return (wx_rc == -2) ? -2 : -1;
    }
    pthread_mutex_lock(&g_afr_lock);
    s_pending_wx_pid = -1;
    s_pending_wx_code = 0;
    pthread_mutex_unlock(&g_afr_lock);
    afr_trace("hook: alloc_wx_pages ok code=0x%llx data=0x%llx",
              (unsigned long long)stub_code, (unsigned long long)stub_data);

    pthread_mutex_lock(&g_afr_lock);
    g_afr_stub_page = stub_code;
    g_afr_stub_size = (size_t)AFR_STUB_CODE_SIZE;
    g_afr_stub_data = stub_data;
    g_afr_stub_data_size = (size_t)AFR_STUB_DATA_SIZE;
    pthread_mutex_unlock(&g_afr_lock);

    uint8_t *local_code = (uint8_t *)malloc((size_t)AFR_STUB_CODE_SIZE);
    uint8_t *local_data = (uint8_t *)malloc((size_t)AFR_STUB_DATA_SIZE);
    if (!local_code || !local_data) {
        free(local_code);
        free(local_data);
        free(pairs);
        pthread_mutex_lock(&g_afr_lock);
        g_afr_stub_page = 0; g_afr_stub_size = 0;
        g_afr_stub_data = 0; g_afr_stub_data_size = 0;
        pthread_mutex_unlock(&g_afr_lock);
        snprintf(err_out, err_sz, "oom local_code/data");
        return -1;
    }

    size_t code_copy_len = (size_t)AFR_STUB_CODE_SIZE;
    size_t str_end_off = (size_t)AFR_STR_POOL_OFF;
    afr_trace("hook: build_stub_v2");
    afr_build_stub_v2(
        local_code, (size_t)AFR_STUB_CODE_SIZE,
        local_data, (size_t)AFR_STUB_DATA_SIZE, stub_data,
        orig_funcs, pairs, num_pairs,
        &code_copy_len, &str_end_off
    );
    free(pairs);

    afr_trace("hook: copyin stub_data/code");
    /* #146: Copy only used portions (MAP_ANON remote pages are kernel-zeroed):
     *  - stub_data header [0 .. AFR_DATA_HDR_SIZE)
     *  - occupied AfrHashSlot entries (contiguous runs if <= 64 runs, else [AFR_HASH_TABLE_OFF .. (max_slot+1)*32))
     *  - used string pool [AFR_STR_POOL_OFF .. str_end_off) rounded to 64B
     *  - stub_code [0 .. code_copy_len) where code_copy_len is rounded to 64B */
    size_t data_copy_bytes = 0;
    int data_runs_copied = 0;
    int wr_ok = (mdbg_copyin(pid, local_data, (intptr_t)stub_data, (size_t)AFR_DATA_HDR_SIZE) == 0);
    if (wr_ok) {
        data_copy_bytes += (size_t)AFR_DATA_HDR_SIZE;
        data_runs_copied++;
    }
    if (wr_ok) {
        const AfrHashSlot *slots = (const AfrHashSlot *)(local_data + AFR_HASH_TABLE_OFF);
        int max_slot = -1;
        int n_runs = 0;
        int in_run = 0;
        for (int bi = 0; bi < AFR_HASH_BUCKETS; bi++) {
            if (slots[bi].hash != 0) {
                max_slot = bi;
                if (!in_run) {
                    n_runs++;
                    in_run = 1;
                }
            } else {
                in_run = 0;
            }
        }
        if (max_slot >= 0) {
            if (n_runs <= 64) {
                int bi = 0;
                while (wr_ok && bi < AFR_HASH_BUCKETS) {
                    if (slots[bi].hash == 0) {
                        bi++;
                        continue;
                    }
                    int r_start = bi;
                    while (bi < AFR_HASH_BUCKETS && slots[bi].hash != 0) bi++;
                    size_t off = (size_t)AFR_HASH_TABLE_OFF + (size_t)r_start * sizeof(AfrHashSlot);
                    size_t len = (size_t)(bi - r_start) * sizeof(AfrHashSlot);
                    wr_ok = (mdbg_copyin(pid, local_data + off, (intptr_t)(stub_data + off), len) == 0);
                    if (wr_ok) {
                        data_copy_bytes += len;
                        data_runs_copied++;
                    }
                }
            } else {
                size_t len = (size_t)(max_slot + 1) * sizeof(AfrHashSlot);
                wr_ok = (mdbg_copyin(pid, local_data + AFR_HASH_TABLE_OFF,
                                     (intptr_t)(stub_data + AFR_HASH_TABLE_OFF), len) == 0);
                if (wr_ok) {
                    data_copy_bytes += len;
                    data_runs_copied++;
                }
            }
        }
    }
    if (wr_ok && str_end_off > (size_t)AFR_STR_POOL_OFF) {
        size_t str_len = str_end_off - (size_t)AFR_STR_POOL_OFF;
        size_t str_len_aligned = (str_len + 63ULL) & ~63ULL;
        if ((size_t)AFR_STR_POOL_OFF + str_len_aligned > (size_t)AFR_STUB_DATA_SIZE) {
            str_len_aligned = (size_t)AFR_STUB_DATA_SIZE - (size_t)AFR_STR_POOL_OFF;
        }
        wr_ok = (mdbg_copyin(pid, local_data + AFR_STR_POOL_OFF,
                             (intptr_t)(stub_data + AFR_STR_POOL_OFF), str_len_aligned) == 0);
        if (wr_ok) {
            data_copy_bytes += str_len_aligned;
            data_runs_copied++;
        }
    }
    if (wr_ok) {
        wr_ok = (mdbg_copyin(pid, local_code, (intptr_t)stub_code, code_copy_len) == 0);
    }
    afr_trace("hook: copyin done ok=%d data=%zu/%zu(runs=%d) code=%zu/%zu",
              wr_ok, data_copy_bytes, (size_t)AFR_STUB_DATA_SIZE, data_runs_copied,
              code_copy_len, (size_t)AFR_STUB_CODE_SIZE);
    free(local_code);
    free(local_data);

    if (!wr_ok) {
        pthread_mutex_lock(&g_afr_lock);
        g_afr_stub_page = 0; g_afr_stub_size = 0;
        g_afr_stub_data = 0; g_afr_stub_data_size = 0;
        pthread_mutex_unlock(&g_afr_lock);
        snprintf(err_out, err_sz, "mdbg_copyin stub_code/data failed");
        afr_trace("hook: copyin failed");
        return -1;
    }

    /* Lock stub_code to strict RX (PROT_READ | PROT_EXEC, never RWX) */
    afr_trace("hook: rx_lock stub_code");
    int mp_rc = -1;
    int vm_ok = 0;
    int cprot = 0;
    int rx_ok = 0;
    for (int rx_try = 0; rx_try < 3; rx_try++) {
        cprot = 0;
        mp_rc = kernel_set_vmem_protection(pid, (intptr_t)stub_code, (size_t)AFR_STUB_CODE_SIZE, PROT_READ | PROT_EXEC);
        if (mp_rc != 0) {
            mp_rc = kernel_mprotect(pid, (intptr_t)stub_code, (size_t)AFR_STUB_CODE_SIZE, PROT_READ | PROT_EXEC);
        }
        vm_ok = synapse_query_arena_vmmap(pid, stub_code, AFR_STUB_CODE_SIZE, &cprot);
        if (mp_rc == 0 && vm_ok && (cprot & 5) == 5 && (cprot & 2) == 0) {
            rx_ok = 1;
            break;
        }
        if (rx_try < 2 && synapse_is_pid_alive(pid)) {
            usleep(5000);
        } else {
            break;
        }
    }
    if (!rx_ok) {
        pthread_mutex_lock(&g_afr_lock);
        g_afr_stub_page = 0; g_afr_stub_size = 0;
        g_afr_stub_data = 0; g_afr_stub_data_size = 0;
        pthread_mutex_unlock(&g_afr_lock);
        snprintf(err_out, err_sz, "stub_code W^X RX lock failed (mp=%d vm=%d prot=0x%x)", mp_rc, vm_ok, cprot);
        afr_trace("hook: rx_lock failed mp=%d vm=%d prot=0x%x", mp_rc, vm_ok, cprot);
        return -1;
    }

    afr_trace("hook: scan_and_patch_got");
    int patched = afr_scan_and_patch_got(
        pid, stub_code, (size_t)AFR_STUB_CODE_SIZE,
        stub_data, (size_t)AFR_STUB_DATA_SIZE,
        orig_funcs, low_addr_only, 1, 0
    );
    uint64_t hook_elapsed_ms = 0;
    synapse_note_seen_pid(pid, &hook_elapsed_ms);
    afr_trace("hook: done patched=%d watch_ms=%llu wx_ms=%ld elapsed_ms=%llu",
              patched, (unsigned long long)t_start_ms, wx_ms, (unsigned long long)hook_elapsed_ms);

    pthread_mutex_lock(&g_afr_lock);
    g_afr_hooked_pid = (patched > 0 || !low_addr_only) ? pid : -1;
    snprintf(g_afr_hooked_tid, sizeof(g_afr_hooked_tid), "%s", (patched > 0 || !low_addr_only) ? tid : "");
    g_afr_hooks_installed = patched;
    g_afr_stub_page = stub_code;
    g_afr_stub_size = (size_t)AFR_STUB_CODE_SIZE;
    g_afr_stub_data = stub_data;
    g_afr_stub_data_size = (size_t)AFR_STUB_DATA_SIZE;
    g_afr_last_error[0] = '\0';
    g_afr_wx_win_name[0] = '\0';
    g_afr_wx_win_got = 0;
    g_afr_wx_win_tid[0] = '\0';
    g_afr_wx_win_pid = -1;
    pthread_mutex_unlock(&g_afr_lock);

    if (patched > 0) {
        char tmsg[256];
        snprintf(tmsg, sizeof(tmsg), "Arabi AFR v2.0: %s (%d hooks, %d paths)", tid, patched, num_pairs);
        afr_toast(tmsg);
    }
    return patched;
}

static int detect_running_game(char *title_out, size_t tsz, char *app0_out, size_t asz);

static void afr_reset_state(void) {
    pthread_mutex_lock(&g_afr_lock);
    g_afr_hooked_pid = -1;
    g_afr_hooked_tid[0] = '\0';
    g_afr_hooks_installed = 0;
    g_afr_stub_page = 0;
    g_afr_stub_size = 0;
    g_afr_stub_data = 0;
    g_afr_stub_data_size = 0;
    g_afr_last_error[0] = '\0';
    g_afr_wx_win_name[0] = '\0';
    g_afr_wx_win_got = 0;
    g_afr_wx_win_tid[0] = '\0';
    g_afr_wx_win_pid = -1;
    pthread_mutex_unlock(&g_afr_lock);
}

static void *afr_watcher_thread(void *arg) {
    (void)arg;
    pid_t last_hooked_pid = -1;
    char last_hooked_tid_local[16] = "";
    pid_t retry_pid = -1;
    int retry_exhausted = 0;
    int retry_count = 0;
    char last_retry_reason[128] = "";
    struct timespec retry_start_ts = {0, 0};
    uint64_t cached_orig_funcs[AFR_NUM_FUNCS] = {0};
    uint64_t cached_stub_code = 0, cached_stub_data = 0;
    size_t cached_stub_size = 0, cached_data_size = 0;
    int stage = 0; /* 0=idle, 1=watching late PRXs (every 250ms for 10s), 3=all_done */
    struct timespec hook_ts = {0, 0};
    long last_scan_ms = 0;
    int attempt_lock_armed = 0;
    struct timespec attempt_lock_ts = {0, 0};
    enum { MAX_AFR_RETRY_COUNT = 20 };

    if (access(AFR_ATTEMPT_LOCK, F_OK) == 0) {
        char last_tr[96] = "";
        afr_read_last_trace_line(last_tr, sizeof(last_tr));
        g_afr_auto_disabled = 1;
        pthread_mutex_lock(&g_afr_lock);
        snprintf(g_afr_last_error, sizeof(g_afr_last_error),
                 "auto-hook disabled (crash lock); trace=%s", last_tr[0] ? last_tr : "none");
        pthread_mutex_unlock(&g_afr_lock);
    }

    while (g_afr_running) {
        if (g_afr_auto_disabled) {
            usleep(250000);
            continue;
        }
        if (last_hooked_pid > 0) {
            if (kill(last_hooked_pid, 0) != 0) {
                if (last_hooked_tid_local[0] && hook_ts.tv_sec > 0) {
                    struct timespec exit_ts;
                    clock_gettime(CLOCK_MONOTONIC, &exit_ts);
                    long run_s = (long)(exit_ts.tv_sec - hook_ts.tv_sec);
                    afr_wd_record_exit(last_hooked_tid_local, run_s);
                }
                if (attempt_lock_armed) {
                    unlink(AFR_ATTEMPT_LOCK);
                    attempt_lock_armed = 0;
                }
                afr_cleanup_bridge_dir("game_exit");
                afr_reset_state();
                last_hooked_pid = -1;
                last_hooked_tid_local[0] = '\0';
                retry_pid = -1;
                retry_exhausted = 0;
                cached_stub_code = 0;
                cached_stub_data = 0;
                cached_stub_size = 0;
                cached_data_size = 0;
                stage = 0;
                last_scan_ms = 0;
                memset(cached_orig_funcs, 0, sizeof(cached_orig_funcs));
            } else {
                if (attempt_lock_armed) {
                    struct timespec lk_now;
                    clock_gettime(CLOCK_MONOTONIC, &lk_now);
                    if ((long)(lk_now.tv_sec - attempt_lock_ts.tv_sec) >= 15L) {
                        unlink(AFR_ATTEMPT_LOCK);
                        attempt_lock_armed = 0;
                        afr_trace("wd: stability window passed (15s), attempt lock cleared");
                    }
                }
                if (stage == 1) {
                    struct timespec now;
                    clock_gettime(CLOCK_MONOTONIC, &now);
                    long elapsed_ms = (now.tv_sec - hook_ts.tv_sec) * 1000L + (now.tv_nsec - hook_ts.tv_nsec) / 1000000L;
                    if (elapsed_ms - last_scan_ms >= 250L) {
                        last_scan_ms = elapsed_ms;
                        if (cached_stub_code && cached_stub_size > 0) {
                            int cur_total = 0;
                            pthread_mutex_lock(&g_afr_lock);
                            cur_total = g_afr_hooks_installed;
                            pthread_mutex_unlock(&g_afr_lock);
                            int stage_low = afr_is_eboot_low(last_hooked_pid);
                            int added = afr_scan_and_patch_got(
                                last_hooked_pid,
                                cached_stub_code, cached_stub_size,
                                cached_stub_data, cached_data_size,
                                cached_orig_funcs, stage_low, 1, cur_total);
                            if (added > 0) {
                                pthread_mutex_lock(&g_afr_lock);
                                g_afr_hooks_installed += added;
                                cur_total = g_afr_hooks_installed;
                                pthread_mutex_unlock(&g_afr_lock);
                                afr_trace("hook: stage1 added=%d total=%d", added, cur_total);
                                char tmsg[256];
                                snprintf(tmsg, sizeof(tmsg), "Arabi AFR v2.0: %s (+%d -> %d hooks)", g_afr_hooked_tid, added, cur_total);
                                afr_toast(tmsg);
                            }
                        }
                        if (elapsed_ms >= 10000L) {
                            stage = 3;
                        }
                    }
                    usleep(25000);
                    continue;
                } else {
                    usleep(100000);
                    continue;
                }
            }
        }

        if (retry_pid > 0 && kill(retry_pid, 0) != 0) {
            afr_cleanup_bridge_dir("retry_pid_exit");
            afr_reset_state();
            retry_pid = -1;
            retry_exhausted = 0;
            retry_count = 0;
            last_retry_reason[0] = '\0';
            cached_stub_code = 0;
            cached_stub_data = 0;
            cached_stub_size = 0;
            cached_data_size = 0;
            memset(cached_orig_funcs, 0, sizeof(cached_orig_funcs));
        }

        if (!afr_any_files_exist()) {
            usleep(250000);
            continue;
        }

        char cur_tid[64] = "", cur_app0[MAX_PATH_LEN] = "", found_tid[16] = "";
        detect_running_game(cur_tid, sizeof(cur_tid), cur_app0, sizeof(cur_app0));
        if (cur_app0[0]) {
            pthread_mutex_lock(&g_active_app0_lock);
            snprintf(g_active_app0, sizeof(g_active_app0), "%s", cur_app0);
            pthread_mutex_unlock(&g_active_app0_lock);
        }
        pid_t pid = afr_find_game_pid(cur_tid[0] ? cur_tid : NULL, found_tid, sizeof(found_tid));
        const char *use_tid = cur_tid[0] ? cur_tid : found_tid;

        if (pid > 0 && kill(pid, 0) != 0) {
            /* Clean exit/rest-mode guard: never touch a dying PID */
            usleep(250000);
            continue;
        }

        if (pid > 0 && use_tid[0]) {
            char wd_diag[256] = "";
            if (afr_wd_is_disabled(use_tid, wd_diag, sizeof(wd_diag))) {
                pthread_mutex_lock(&g_afr_lock);
                snprintf(g_afr_last_error, sizeof(g_afr_last_error), "quarantined: %s", wd_diag);
                pthread_mutex_unlock(&g_afr_lock);
                usleep(250000);
                continue;
            }
            synapse_note_seen_pid(pid, NULL);
            if (pid != retry_pid) {
                retry_pid = pid;
                retry_exhausted = 0;
                retry_count = 0;
                last_retry_reason[0] = '\0';
                cached_stub_code = 0;
                cached_stub_data = 0;
                cached_stub_size = 0;
                cached_data_size = 0;
                memset(cached_orig_funcs, 0, sizeof(cached_orig_funcs));
                clock_gettime(CLOCK_MONOTONIC, &retry_start_ts);
                uint64_t t_watch_ms = 0;
                synapse_note_seen_pid(pid, &t_watch_ms);
                afr_trace_reset();
                afr_trace("watch: pid=%d tid=%s t_ms=%llu", (int)pid, use_tid, (unsigned long long)t_watch_ms);
            }
            if (!retry_exhausted) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                long retry_ms = (now.tv_sec - retry_start_ts.tv_sec) * 1000L + (now.tv_nsec - retry_start_ts.tv_nsec) / 1000000L;
                if (retry_ms >= 15000L) {
                    retry_exhausted = 1;
                    last_hooked_pid = pid;
                    snprintf(last_hooked_tid_local, sizeof(last_hooked_tid_local), "%s", use_tid);
                    stage = 3;
                    usleep(100000);
                    continue;
                }
                char ready_err[192] = "";
                if (kill(pid, 0) != 0) {
                    usleep(250000);
                    continue;
                }
                int init_low = afr_is_eboot_low(pid);
                if (!synapse_is_proc_eboot_ready(pid, ready_err, sizeof(ready_err)) ||
                    (!afr_is_eboot_got_ready(pid, init_low) && retry_ms < 600L)) {
                    usleep(5000);
                    continue;
                }

                char afr_dir[MAX_PATH_LEN];
                snprintf(afr_dir, sizeof(afr_dir), "/data/arabi_afr/%s", use_tid);
                AfrPair tmp_pairs[1];
                int has_files = 0;
                afr_collect_pairs(afr_dir, "", tmp_pairs, &has_files, 1);
                if (has_files > 0) {
                    if (cached_stub_code == 0) {
                        char err[128] = "";
                        int lfd = open(AFR_ATTEMPT_LOCK, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                        if (lfd >= 0) {
                            (void)write(lfd, use_tid, strlen(use_tid));
                            close(lfd);
                        }
                        int n = afr_install_hooks(pid, use_tid, cur_app0, init_low,
                                                  retry_count, last_retry_reason,
                                                  cached_orig_funcs, err, sizeof(err));
                        if (n > 0) {
                            unlink(AFR_ATTEMPT_LOCK);
                            attempt_lock_armed = 0;
                            last_hooked_pid = pid;
                            snprintf(last_hooked_tid_local, sizeof(last_hooked_tid_local), "%s", use_tid);
                            pthread_mutex_lock(&g_afr_lock);
                            cached_stub_code = g_afr_stub_page;
                            cached_stub_size = g_afr_stub_size;
                            cached_stub_data = g_afr_stub_data;
                            cached_data_size = g_afr_stub_data_size;
                            pthread_mutex_unlock(&g_afr_lock);
                            clock_gettime(CLOCK_MONOTONIC, &hook_ts);
                            stage = 1;
                        } else if (n == 0) {
                            unlink(AFR_ATTEMPT_LOCK);
                            attempt_lock_armed = 0;
                            pthread_mutex_lock(&g_afr_lock);
                            cached_stub_code = g_afr_stub_page;
                            cached_stub_size = g_afr_stub_size;
                            cached_stub_data = g_afr_stub_data;
                            cached_data_size = g_afr_stub_data_size;
                            snprintf(g_afr_last_error, sizeof(g_afr_last_error), "waiting for eboot.bin GOT slots (0 hooks)");
                            pthread_mutex_unlock(&g_afr_lock);
                        } else if (n == -3) {
                            /* Clean fail-safe skip (e.g. chroot_blocked): never retry, never quarantine, no hooks installed. */
                            unlink(AFR_ATTEMPT_LOCK);
                            attempt_lock_armed = 0;
                            retry_exhausted = 1;
                            last_hooked_pid = pid;
                            snprintf(last_hooked_tid_local, sizeof(last_hooked_tid_local), "%s", use_tid);
                            hook_ts.tv_sec = 0;
                            hook_ts.tv_nsec = 0;
                            stage = 3;
                            continue;
                        } else if (n == -2) {
                            /* Clean retryable (state == 0, no stuck thread): unlink lock, pace >=100ms, enforce cap. */
                            unlink(AFR_ATTEMPT_LOCK);
                            attempt_lock_armed = 0;
                            retry_count++;
                            if (retry_count == 1 || strcmp(err, last_retry_reason) != 0) {
                                snprintf(last_retry_reason, sizeof(last_retry_reason), "%s", err);
                                uint64_t t_retry_ms = 0;
                                synapse_note_seen_pid(pid, &t_retry_ms);
                                afr_trace("retry: count=%d/%d reason=%s t_ms=%llu",
                                          retry_count, (int)MAX_AFR_RETRY_COUNT, err, (unsigned long long)t_retry_ms);
                            }
                            pthread_mutex_lock(&g_afr_lock);
                            snprintf(g_afr_last_error, sizeof(g_afr_last_error), "%s", err);
                            pthread_mutex_unlock(&g_afr_lock);
                            if (retry_count >= MAX_AFR_RETRY_COUNT) {
                                retry_exhausted = 1;
                                last_hooked_pid = pid;
                                snprintf(last_hooked_tid_local, sizeof(last_hooked_tid_local), "%s", use_tid);
                                hook_ts.tv_sec = 0;
                                hook_ts.tv_nsec = 0;
                                stage = 3;
                                afr_trace("retry: exhausted cap=%d for pid=%d tid=%s",
                                          (int)MAX_AFR_RETRY_COUNT, (int)pid, use_tid);
                                continue;
                            }
                            /* Safe 50ms retry pacing during the first 1s of boot (#139), 100ms afterwards */
                            usleep((retry_ms < 1000L) ? 50000 : 100000);
                            continue;
                        } else {
                            /* CRITICAL SAFETY (#117): On fatal/unsafe failure (n == -1, e.g. state == 1 timeout),
                             * IMMEDIATELY stop retrying this PID so we never overwrite boot_code/boot_state while
                             * a thread may still be inside it. Keep AFR_ATTEMPT_LOCK armed for the 15s stability
                             * window and track this PID so watchdog catches an immediate crash without false
                             * quarantine if the game continues running cleanly. */
                            retry_exhausted = 1;
                            last_hooked_pid = pid;
                            snprintf(last_hooked_tid_local, sizeof(last_hooked_tid_local), "%s", use_tid);
                            clock_gettime(CLOCK_MONOTONIC, &hook_ts);
                            attempt_lock_armed = 1;
                            attempt_lock_ts = hook_ts;
                            stage = 3;
                            afr_trace("hook: fatal_abort pid=%d tid=%s err=%s (retry_exhausted=1, lock_armed=1)",
                                      (int)pid, use_tid, err);
                            pthread_mutex_lock(&g_afr_lock);
                            snprintf(g_afr_last_error, sizeof(g_afr_last_error), "%s", err);
                            pthread_mutex_unlock(&g_afr_lock);
                        }
                    } else {
                        int n = afr_scan_and_patch_got(
                            pid, cached_stub_code, cached_stub_size,
                            cached_stub_data, cached_data_size,
                            cached_orig_funcs, init_low, 1, 0);
                        if (n > 0) {
                            uint64_t t_rp_ms = 0;
                            synapse_note_seen_pid(pid, &t_rp_ms);
                            afr_trace("hook: retry_patch n=%d t_ms=%llu", n, (unsigned long long)t_rp_ms);
                            pthread_mutex_lock(&g_afr_lock);
                            g_afr_hooked_pid = pid;
                            snprintf(g_afr_hooked_tid, sizeof(g_afr_hooked_tid), "%s", use_tid);
                            g_afr_hooks_installed = n;
                            g_afr_stub_page = cached_stub_code;
                            g_afr_stub_size = cached_stub_size;
                            g_afr_stub_data = cached_stub_data;
                            g_afr_stub_data_size = cached_data_size;
                            g_afr_last_error[0] = '\0';
                            pthread_mutex_unlock(&g_afr_lock);
                            char tmsg[256];
                            snprintf(tmsg, sizeof(tmsg), "Arabi AFR v2.0: %s (%d hooks)", use_tid, n);
                            afr_toast(tmsg);
                            last_hooked_pid = pid;
                            snprintf(last_hooked_tid_local, sizeof(last_hooked_tid_local), "%s", use_tid);
                            clock_gettime(CLOCK_MONOTONIC, &hook_ts);
                            stage = 1;
                        }
                    }
                }
            }
        }
        /* Fast 30ms poll whenever /data/arabi_afr/ has active files (#136); 250ms when truly idle */
        usleep(((pid > 0 && !retry_exhausted) || afr_any_files_exist()) ? 30000 : 250000);
    }
    g_afr_exited = 1;
    return NULL;
}

static void hub_start_afr_watcher(void) {
    g_afr_exited = 0;
    g_afr_running = 1;
    pthread_t ath;
    pthread_attr_t athr_attr;
    pthread_attr_init(&athr_attr);
    pthread_attr_setstacksize(&athr_attr, 512 * 1024);
    if (pthread_create(&ath, &athr_attr, afr_watcher_thread, NULL) == 0) {
        pthread_detach(ath);
    } else {
        g_afr_exited = 1;
    }
    pthread_attr_destroy(&athr_attr);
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
        } else if (*s == '\n') {
            sb_append(sb, "\\n");
        } else if (*s == '\r') {
            sb_append(sb, "\\r");
        } else if (*s == '\t') {
            sb_append(sb, "\\t");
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

/* ==================== ARABI-SYNAPSE v3.5 Phase 1 Hardened Helpers ==================== */
#define SYNAPSE_PAGE_SIZE 0x4000ULL
#define SYNAPSE_ARENA_TOTAL (32ULL * 1024ULL * 1024ULL)
#define SYNAPSE_ARENA_RX_SIZE (64ULL * 1024ULL)
#define SYNAPSE_CODE_MIN_SLACK 192ULL
#define SYNAPSE_STATE_MIN_SLACK 64ULL
#define SYNAPSE_MAX_DISABLED 16

typedef struct __attribute__((packed)) {
    uint64_t state;      /* +0x00: 0=idle, 1=busy, 2=done */
    uint64_t arena_base; /* +0x08: mmap result */
    uint64_t mmap_addr;  /* +0x10: libkernel mmap address */
    uint64_t orig_func;  /* +0x18: original GOT target */
    uint64_t call_count; /* +0x20: diagnostic call counter */
    uint64_t arena_size; /* +0x28: actual allocated arena size */
    uint64_t reserved[2];/* +0x30..0x3F (total 64 bytes) */
} SynapseState;

typedef struct {
    char title_id[16];
    char reason[128];
    time_t disabled_at;
} SynapseDisabledEntry;

static pthread_mutex_t g_synapse_wd_lock = PTHREAD_MUTEX_INITIALIZER;
static SynapseDisabledEntry g_synapse_disabled[SYNAPSE_MAX_DISABLED];
static int g_synapse_disabled_cnt = 0;

static struct {
    pid_t pid;
    uint64_t arena_base;
    uint64_t arena_size;
    uint64_t arena_rw;
    uint64_t arena_rw_size;
} g_synapse_last_arena = {0, 0, 0, 0, 0};

static struct {
    int active;
    int hook_cnt;
    uint32_t hook_mask;
    pid_t pid;
    uint64_t arena_rx;
    uint64_t arena_rw;
    uint64_t arena_tramp_va[7];
    uint64_t tramp_va[7];
    uint64_t orig_get_text_va[7];
    uint8_t orig_prol[7][16];
    uint8_t orig_prol_len[7];
    uint8_t orig_tramp[7][12];
} g_rdr2_hook = {0};

static uint64_t json_get_u64_hex(const char *json, const char *key, uint64_t def_val) {
    char buf[64] = "";
    if (!json_get_str(json, key, buf, sizeof(buf)) || !buf[0]) return def_val;
    return strtoull(buf, NULL, 0);
}

static int synapse_is_pid_alive(pid_t pid) {
    if (pid <= 1) return 0;
    if (kill(pid, 0) == 0) return 1;
    return (errno == EPERM) ? 1 : 0;
}

static int synapse_is_valid_user_arena(uint64_t base) {
    if (base == 0 || base == (uint64_t)-1) return 0;
    if ((base & (SYNAPSE_PAGE_SIZE - 1ULL)) != 0) return 0;
    if (base < 0x10000ULL || base >= 0x800000000000ULL) return 0;
    return 1;
}

static void synapse_save_arena_state(pid_t pid, uint64_t arena_rx, uint64_t rx_size,
                                     uint64_t arena_rw, uint64_t rw_size) {
    const char *paths[2] = {"/data/arabi_arena.state", "/tmp/arabi_arena.state"};
    for (int i = 0; i < 2; i++) {
        FILE *fp = fopen(paths[i], "wb");
        if (fp) {
            fprintf(fp, "%d 0x%llx 0x%llx 0x%llx 0x%llx\n", (int)pid,
                    (unsigned long long)arena_rx, (unsigned long long)rx_size,
                    (unsigned long long)arena_rw, (unsigned long long)rw_size);
            fclose(fp);
            return;
        }
    }
}

static void synapse_load_arena_state(void) {
    const char *paths[2] = {"/data/arabi_arena.state", "/tmp/arabi_arena.state"};
    for (int i = 0; i < 2; i++) {
        FILE *fp = fopen(paths[i], "rb");
        if (fp) {
            int fpid = 0;
            unsigned long long rx_b = 0, rx_sz = 0, rw_b = 0, rw_sz = 0;
            int n = fscanf(fp, "%d 0x%llx 0x%llx 0x%llx 0x%llx", &fpid, &rx_b, &rx_sz, &rw_b, &rw_sz);
            if (n >= 3 && fpid > 0 && synapse_is_valid_user_arena((uint64_t)rx_b)) {
                g_synapse_last_arena.pid = (pid_t)fpid;
                g_synapse_last_arena.arena_base = (uint64_t)rx_b;
                g_synapse_last_arena.arena_size = (uint64_t)rx_sz;
                if (n == 5 && synapse_is_valid_user_arena((uint64_t)rw_b)) {
                    g_synapse_last_arena.arena_rw = (uint64_t)rw_b;
                    g_synapse_last_arena.arena_rw_size = (uint64_t)rw_sz;
                } else {
                    g_synapse_last_arena.arena_rw = 0;
                    g_synapse_last_arena.arena_rw_size = 0;
                }
            }
            fclose(fp);
            if (g_synapse_last_arena.pid > 0) return;
        }
    }
}

static int synapse_query_arena_vmmap(pid_t pid, uint64_t base, uint64_t min_size, int *out_prot) {
    if (out_prot) *out_prot = 0;
    if (!synapse_is_valid_user_arena(base)) return 0;
    if (min_size < SYNAPSE_PAGE_SIZE) min_size = SYNAPSE_PAGE_SIZE;
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    int found = 0;
    for (int vm_try = 0; vm_try < 3; vm_try++) {
        size_t vmsz = 0;
        if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) break;
        if (vmsz > (size_t)128 * 1024 * 1024) break;
        size_t cap = vmsz + (vmsz / 4) + 16384U;
        void *vmbuf = malloc(cap);
        if (!vmbuf) break;
        if (sysctl(mib_vm, 4, vmbuf, &cap, NULL, 0) == 0) {
            for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + cap;) {
                struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                if (kve->kve_structsize <= 0 || (size_t)kve->kve_structsize > (size_t)(((char *)vmbuf + cap) - vp)) break;
                vp += kve->kve_structsize;
                if (base >= kve->kve_start && (base + min_size) <= kve->kve_end) {
                    if (out_prot) *out_prot = kve->kve_protection;
                    found = 1;
                    break;
                }
            }
            free(vmbuf);
            break;
        }
        int err = errno;
        free(vmbuf);
        if (err != ENOMEM) break;
    }
    return found;
}

static int synapse_is_arena_in_vmmap(pid_t pid, uint64_t base, uint64_t min_size) {
    return synapse_query_arena_vmmap(pid, base, min_size, NULL);
}

static int synapse_mdbg_copyin_chunked(pid_t pid, const void *src, uint64_t dst_va, size_t len) {
    const uint8_t *p = (const uint8_t *)src;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 65536U) chunk = 65536U;
        if (mdbg_copyin(pid, p + off, (intptr_t)(dst_va + off), chunk) != 0) return -1;
        off += chunk;
    }
    return 0;
}

static int synapse_mdbg_copyout_chunked(pid_t pid, uint64_t src_va, void *dst, size_t len) {
    uint8_t *p = (uint8_t *)dst;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 65536U) chunk = 65536U;
        if (mdbg_copyout(pid, (intptr_t)(src_va + off), p + off, chunk) != 0) return -1;
        off += chunk;
    }
    return 0;
}

static uint64_t arabi_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static pid_t g_seen_pid = -1;
static uint64_t g_seen_mono_ms = 0;
static pthread_mutex_t g_seen_lock = PTHREAD_MUTEX_INITIALIZER;

static void synapse_note_seen_pid(pid_t pid, uint64_t *elapsed_ms_out) {
    pthread_mutex_lock(&g_seen_lock);
    if (pid <= 1) {
        g_seen_pid = -1;
        g_seen_mono_ms = 0;
        if (elapsed_ms_out) *elapsed_ms_out = 0;
        pthread_mutex_unlock(&g_seen_lock);
        return;
    }
    uint64_t now_ms = arabi_mono_ms();
    if (pid != g_seen_pid || g_seen_mono_ms == 0) {
        g_seen_pid = pid;
        g_seen_mono_ms = now_ms;
    }
    uint64_t elapsed = (now_ms >= g_seen_mono_ms) ? (now_ms - g_seen_mono_ms) : 0;
    if (elapsed_ms_out) *elapsed_ms_out = elapsed;
    pthread_mutex_unlock(&g_seen_lock);
}

/* Fast early-boot readiness check (no 6s sleep wall): verifies pid alive + eboot/vmmap mapped */
static int synapse_is_proc_eboot_ready(pid_t pid, char *reason_out, size_t reason_sz) {
    if (!synapse_is_pid_alive(pid)) {
        synapse_note_seen_pid(-1, NULL);
        if (reason_out && reason_sz > 0) {
            snprintf(reason_out, reason_sz, "process not alive (pid=%d, errno=%d)", (int)pid, errno);
        }
        return 0;
    }
    synapse_note_seen_pid(pid, NULL);
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) {
        if (reason_out && reason_sz > 0) snprintf(reason_out, reason_sz, "game vmmap not ready");
        return 0;
    }
    void *vmbuf = malloc(vmsz);
    if (!vmbuf) return 0;
    int vm_cnt = 0;
    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
        for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
            struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
            if (kve->kve_structsize <= 0) break;
            vp += kve->kve_structsize;
            vm_cnt++;
        }
    }
    free(vmbuf);
    if (vm_cnt < 2) {
        if (reason_out && reason_sz > 0) snprintf(reason_out, reason_sz, "game still mapping (vmmap=%d)", vm_cnt);
        return 0;
    }
    return 1;
}

static uint8_t synapse_safe_prol_len(const uint8_t *c, size_t max_len) {
    size_t off = 0;
    while (off < 6 && off < max_len) {
        uint8_t b0 = c[off];
        size_t ilen = 0;
        if ((b0 >= 0x50 && b0 <= 0x57) || b0 == 0x90) {
            ilen = 1;
        } else if (b0 == 0x41 && off + 1 < max_len && (c[off + 1] >= 0x50 && c[off + 1] <= 0x57)) {
            ilen = 2;
        } else if ((b0 == 0x48 || b0 == 0x4C) && off + 2 < max_len &&
                   (c[off + 1] == 0x89 || c[off + 1] == 0x8B) && (c[off + 2] & 0xC0) == 0xC0) {
            ilen = 3;
        } else if (b0 == 0x48 && off + 3 < max_len && c[off + 1] == 0x83 && c[off + 2] == 0xEC) {
            ilen = 4;
        } else if (b0 == 0x48 && off + 6 < max_len && c[off + 1] == 0x81 && c[off + 2] == 0xEC) {
            ilen = 7;
        } else if (b0 == 0x48 && off + 4 < max_len && c[off + 1] == 0x89 &&
                   (c[off + 2] & 0xC7) == 0x44 && c[off + 3] == 0x24) {
            ilen = 5;
        } else {
            return 0;
        }
        if (off + ilen > 16) return 0;
        off += ilen;
    }
    return (off >= 6 && off <= 16) ? (uint8_t)off : 0;
}

static uint64_t synapse_scan_str_range(
    pid_t pid, uint64_t start_va, uint64_t seg_sz,
    const char *needle, size_t needle_len, uint8_t *io_buf
) {
    if (!io_buf || seg_sz < needle_len || needle_len == 0 || needle_len > 64) return 0;
    size_t overlap = needle_len - 1;
    uint64_t off = 0;
    while (off < seg_sz) {
        size_t to_rd = CHUNK_BUF_SIZE;
        if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
        if (mdbg_copyout(pid, (intptr_t)(start_va + off), io_buf, to_rd) != 0) break;
        for (size_t i = 0; i + needle_len <= to_rd; i++) {
            if (io_buf[i] == (uint8_t)needle[0] && memcmp(io_buf + i, needle, needle_len) == 0) {
                return start_va + off + i;
            }
        }
        if (off + to_rd >= seg_sz) break;
        off += (to_rd > overlap) ? (to_rd - overlap) : to_rd;
    }
    return 0;
}

static uint64_t synapse_scan_lea_for_str(
    pid_t pid, uint64_t text_va, uint64_t text_sz, uint64_t str_va,
    size_t back_win, uint8_t *io_buf, uint8_t *prol_out, uint8_t *prol_len_out
) {
    if (!io_buf || text_sz < 16 || str_va == 0) return 0;
    if (back_win < 128U) back_win = 128U;
    if (back_win > 8192U) back_win = 8192U;
    uint8_t *win = (uint8_t *)malloc(back_win);
    if (!win) return 0;

    uint64_t off = 0;
    while (off < text_sz) {
        size_t to_rd = CHUNK_BUF_SIZE;
        if (off + to_rd > text_sz) to_rd = (size_t)(text_sz - off);
        if (mdbg_copyout(pid, (intptr_t)(text_va + off), io_buf, to_rd) != 0) break;
        for (size_t i = 0; i + 7 <= to_rd; i++) {
            if ((io_buf[i] == 0x48 || io_buf[i] == 0x4C) && io_buf[i + 1] == 0x8D &&
                (io_buf[i + 2] & 0xC7) == 0x05) {
                int32_t disp = 0;
                memcpy(&disp, io_buf + i + 3, 4);
                uint64_t cur_va = text_va + off + i;
                if (cur_va + 7ULL + (int64_t)disp == str_va) {
                    uint64_t win_start = (cur_va > text_va + back_win) ? (cur_va - back_win) : text_va;
                    size_t win_sz = (size_t)(cur_va - win_start);
                    if (win_sz >= 8 && win_sz <= back_win &&
                        mdbg_copyout(pid, (intptr_t)win_start, win, win_sz) == 0) {
                        for (size_t k = win_sz - 6; ; k--) {
                            if (win[k] == 0x55 && win[k + 1] == 0x48 && win[k + 2] == 0x89 && win[k + 3] == 0xE5) {
                                int bnd_ok = (back_win <= 128U) || (k == 0) ||
                                             (win[k - 1] == 0x90 || win[k - 1] == 0xCC || win[k - 1] == 0xC3 || win[k - 1] == 0x00);
                                if (bnd_ok) {
                                    uint8_t plen = synapse_safe_prol_len(win + k, win_sz - k);
                                    if (plen >= 6) {
                                        memcpy(prol_out, win + k, plen);
                                        *prol_len_out = plen;
                                        free(win);
                                        return win_start + k;
                                    }
                                }
                            }
                            if (k == 0) break;
                        }
                    }
                }
            }
        }
        if (off + to_rd >= text_sz) break;
        off += (to_rd > 8) ? (to_rd - 8) : to_rd;
    }
    free(win);
    return 0;
}

static int synapse_find_fn_by_rodata_str(
    pid_t pid, uint64_t mapbase, const Elf64_Ehdr *eh, const Elf64_Phdr *phdrs, uint64_t first_vaddr,
    const char *needle, size_t needle_len, size_t back_win,
    uint8_t *io_buf, uint64_t *fn_va_out, uint64_t *str_va_out, uint8_t *prol_out, uint8_t *prol_len_out
) {
    uint64_t str_va = 0;
    for (int pass = 0; pass < 2 && str_va == 0; pass++) {
        for (int pi = 0; pi < eh->e_phnum && pi < 64; pi++) {
            if (phdrs[pi].p_type != PT_LOAD || phdrs[pi].p_memsz == 0) continue;
            if (!(phdrs[pi].p_flags & PF_R) || (phdrs[pi].p_flags & PF_W)) continue;
            int is_exec = (phdrs[pi].p_flags & PF_X) ? 1 : 0;
            if ((pass == 0 && is_exec) || (pass == 1 && !is_exec)) continue;
            uint64_t seg_va = mapbase + (phdrs[pi].p_vaddr - first_vaddr);
            uint64_t seg_sz = phdrs[pi].p_filesz ? phdrs[pi].p_filesz : phdrs[pi].p_memsz;
            str_va = synapse_scan_str_range(pid, seg_va, seg_sz, needle, needle_len, io_buf);
            if (str_va != 0) break;
        }
    }
    if (str_va != 0) {
        for (int pi = 0; pi < eh->e_phnum && pi < 64; pi++) {
            if (phdrs[pi].p_type != PT_LOAD || phdrs[pi].p_memsz == 0) continue;
            if (!(phdrs[pi].p_flags & PF_X)) continue;
            uint64_t seg_va = mapbase + (phdrs[pi].p_vaddr - first_vaddr);
            uint64_t seg_sz = phdrs[pi].p_filesz ? phdrs[pi].p_filesz : phdrs[pi].p_memsz;
            uint64_t fn = synapse_scan_lea_for_str(pid, seg_va, seg_sz, str_va, back_win, io_buf, prol_out, prol_len_out);
            if (fn != 0) {
                *fn_va_out = fn;
                *str_va_out = str_va;
                return 0;
            }
        }
    }
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
        void *vmbuf = malloc(vmsz);
        if (vmbuf) {
            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                if (str_va == 0) {
                    for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                        struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                        if (kve->kve_structsize <= 0) break;
                        vp += kve->kve_structsize;
                        if (!(kve->kve_protection & KVME_PROT_READ) || (kve->kve_protection & KVME_PROT_WRITE)) continue;
                        uint64_t ssz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                        if (ssz == 0 || ssz > 32ULL * 1024 * 1024) continue;
                        str_va = synapse_scan_str_range(pid, kve->kve_start, ssz, needle, needle_len, io_buf);
                        if (str_va != 0) break;
                    }
                }
                if (str_va != 0) {
                    for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                        struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                        if (kve->kve_structsize <= 0) break;
                        vp += kve->kve_structsize;
                        if (!(kve->kve_protection & KVME_PROT_EXEC)) continue;
                        uint64_t ssz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                        if (ssz == 0 || ssz > 128ULL * 1024 * 1024) continue;
                        uint64_t fn = synapse_scan_lea_for_str(pid, kve->kve_start, ssz, str_va, back_win, io_buf, prol_out, prol_len_out);
                        if (fn != 0) {
                            free(vmbuf);
                            *fn_va_out = fn;
                            *str_va_out = str_va;
                            return 0;
                        }
                    }
                }
            }
            free(vmbuf);
        }
    }
    return -1;
}

static int synapse_check_decode_some_target(
    pid_t pid, uint64_t cal_tgt, uint8_t *prol_out, uint8_t *prol_len_out
) {
    uint8_t prol[16] = {0};
    if (mdbg_copyout(pid, (intptr_t)cal_tgt, prol, sizeof(prol)) != 0) return 0;
    if (prol[0] == 0xE9 && prol[5] == 0x90 &&
        g_rdr2_hook.orig_prol_len[5] >= 6 &&
        g_rdr2_hook.orig_get_text_va[5] == cal_tgt) {
        memcpy(prol_out, g_rdr2_hook.orig_prol[5], g_rdr2_hook.orig_prol_len[5]);
        *prol_len_out = g_rdr2_hook.orig_prol_len[5];
        return 1;
    }
    int is_fn_head = (prol[0] == 0x55 && prol[1] == 0x48 && prol[2] == 0x89 && prol[3] == 0xE5) ||
                     (prol[0] == 0x41 && prol[1] >= 0x54 && prol[1] <= 0x57);
    if (!is_fn_head) return 0;
    uint8_t plen = synapse_safe_prol_len(prol, sizeof(prol));
    if (plen < 6) return 0;
    memcpy(prol_out, prol, plen);
    *prol_len_out = plen;
    return 1;
}

static uint64_t synapse_resolve_cstr_start(pid_t pid, uint64_t seg_va, uint64_t hit_va) {
    if (hit_va <= seg_va) return hit_va;
    uint64_t back = (hit_va - seg_va < 96ULL) ? (hit_va - seg_va) : 96ULL;
    uint8_t pre[96];
    if (mdbg_copyout(pid, (intptr_t)(hit_va - back), pre, (size_t)back) != 0) return hit_va;
    size_t k = (size_t)back;
    while (k > 0) {
        uint8_t c = pre[k - 1];
        if (c == 0 || (c < 0x20 && c != '\t' && c != '\n' && c != '\r') || c > 0x7E) break;
        k--;
    }
    return (hit_va - back) + (uint64_t)k;
}

static uint64_t synapse_scan_call_before_str_ref(
    pid_t pid, uint64_t text_va, uint64_t text_sz,
    uint64_t cstr_va, uint64_t hit_va, size_t back_win,
    uint8_t *io_buf, uint8_t *prol_out, uint8_t *prol_len_out
) {
    if (!io_buf || text_sz < 32 || (cstr_va == 0 && hit_va == 0)) return 0;
    if (back_win < 128U) back_win = 128U;
    if (back_win > 2048U) back_win = 2048U;
    uint8_t *win = (uint8_t *)malloc(back_win);
    if (!win) return 0;

    uint64_t off = 0;
    while (off < text_sz) {
        size_t to_rd = CHUNK_BUF_SIZE;
        if (off + to_rd > text_sz) to_rd = (size_t)(text_sz - off);
        if (mdbg_copyout(pid, (intptr_t)(text_va + off), io_buf, to_rd) != 0) break;
        for (size_t i = 0; i + 7 <= to_rd; i++) {
            if ((io_buf[i] == 0x48 || io_buf[i] == 0x4C) && io_buf[i + 1] == 0x8D &&
                (io_buf[i + 2] & 0xC7) == 0x05) {
                int32_t disp = 0;
                memcpy(&disp, io_buf + i + 3, 4);
                uint64_t cur_va = text_va + off + i;
                uint64_t tgt = cur_va + 7ULL + (int64_t)disp;
                if (tgt == cstr_va || tgt == hit_va) {
                    uint64_t win_start = (cur_va > text_va + back_win) ? (cur_va - back_win) : text_va;
                    size_t win_sz = (size_t)(cur_va - win_start);
                    if (win_sz >= 8 && win_sz <= back_win &&
                        mdbg_copyout(pid, (intptr_t)win_start, win, win_sz) == 0) {
                        for (int pass = 0; pass < 2; pass++) {
                            for (size_t k = win_sz - 5; ; k--) {
                                if (win[k] == 0xE8) {
                                    int32_t rel = 0;
                                    memcpy(&rel, win + k + 1, 4);
                                    uint64_t call_va = win_start + (uint64_t)k;
                                    uint64_t cal_tgt = call_va + 5ULL + (int64_t)rel;
                                    if (cal_tgt >= text_va && cal_tgt + 16ULL <= text_va + text_sz) {
                                        int pass_ok = (pass == 1);
                                        if (pass == 0 && (cal_tgt & 0xFULL) == 0ULL) {
                                            size_t post_end = (k + 17 < win_sz) ? (k + 17) : win_sz;
                                            for (size_t p = k + 5; p + 2 <= post_end; p++) {
                                                if ((p + 4 <= post_end && win[p] == 0x48 && win[p + 1] == 0x83 &&
                                                     win[p + 2] == 0xC4 && win[p + 3] == 0x30) ||
                                                    ((win[p] == 0x85 || win[p] == 0x84) && win[p + 1] == 0xC0)) {
                                                    pass_ok = 1;
                                                    break;
                                                }
                                            }
                                        }
                                        if (pass_ok &&
                                            synapse_check_decode_some_target(pid, cal_tgt, prol_out, prol_len_out)) {
                                            free(win);
                                            return cal_tgt;
                                        }
                                    }
                                }
                                if (k == 0) break;
                            }
                        }
                    }
                }
            }
        }
        if (off + to_rd >= text_sz) break;
        off += (to_rd > 8) ? (to_rd - 8) : to_rd;
    }
    free(win);
    return 0;
}

static int synapse_find_oodle_decode_some(
    pid_t pid, const char *tid, uint64_t mapbase,
    const Elf64_Ehdr *eh, const Elf64_Phdr *phdrs, uint64_t first_vaddr,
    uint8_t *io_buf, uint64_t *fn_va_out, uint64_t *str_va_out,
    uint8_t *prol_out, uint8_t *prol_len_out, int *used_fallback_out
) {
    *fn_va_out = 0;
    *str_va_out = 0;
    *prol_len_out = 0;
    if (used_fallback_out) *used_fallback_out = 0;

    static const char DEC_STR[] = "DecodeSome wanted more";
    size_t dec_str_len = sizeof(DEC_STR) - 1;
    uint64_t slide = (mapbase >= 0x400000ULL) ? (mapbase - 0x400000ULL) : 0;

    /* Fast verified path for CUSA08519: verifies "DecodeSome wanted more" -> LEA -> call rel32 */
    if (tid && strncmp(tid, "CUSA08519", 9) == 0) {
        uint64_t fast_str = 0x5e9c54bULL + slide;
        uint64_t fast_lea = 0x457f41ULL + slide;
        uint64_t fast_call = 0x457e6fULL + slide;
        char sbuf[64] = {0};
        uint8_t lbuf[8] = {0};
        uint8_t cbuf[8] = {0};
        if (mdbg_copyout(pid, (intptr_t)fast_str, sbuf, sizeof(sbuf) - 1) == 0 &&
            strstr(sbuf, DEC_STR) != NULL &&
            mdbg_copyout(pid, (intptr_t)fast_lea, lbuf, 7) == 0 &&
            (lbuf[0] == 0x48 || lbuf[0] == 0x4C) && lbuf[1] == 0x8D && (lbuf[2] & 0xC7) == 0x05 &&
            mdbg_copyout(pid, (intptr_t)fast_call, cbuf, 5) == 0 &&
            cbuf[0] == 0xE8) {
            int32_t ldisp = 0, crel = 0;
            memcpy(&ldisp, lbuf + 3, 4);
            memcpy(&crel, cbuf + 1, 4);
            if (fast_lea + 7ULL + (int64_t)ldisp == fast_str) {
                uint64_t cal_tgt = fast_call + 5ULL + (int64_t)crel;
                if (synapse_check_decode_some_target(pid, cal_tgt, prol_out, prol_len_out)) {
                    *fn_va_out = cal_tgt;
                    *str_va_out = fast_str;
                    return 0;
                }
            }
        }
    }

    /* Universal Oodle scan: find "DecodeSome wanted more" -> LEA xref -> preceding call rel32 */
    uint64_t hit_va = 0, cstr_va = 0;
    for (int pass = 0; pass < 2 && hit_va == 0; pass++) {
        for (int pi = 0; pi < eh->e_phnum && pi < 64; pi++) {
            if (phdrs[pi].p_type != PT_LOAD || phdrs[pi].p_memsz == 0) continue;
            if (!(phdrs[pi].p_flags & PF_R) || (phdrs[pi].p_flags & PF_W)) continue;
            int is_exec = (phdrs[pi].p_flags & PF_X) ? 1 : 0;
            if ((pass == 0 && is_exec) || (pass == 1 && !is_exec)) continue;
            uint64_t seg_va = mapbase + (phdrs[pi].p_vaddr - first_vaddr);
            uint64_t seg_sz = phdrs[pi].p_filesz ? phdrs[pi].p_filesz : phdrs[pi].p_memsz;
            hit_va = synapse_scan_str_range(pid, seg_va, seg_sz, DEC_STR, dec_str_len, io_buf);
            if (hit_va != 0) {
                cstr_va = synapse_resolve_cstr_start(pid, seg_va, hit_va);
                break;
            }
        }
    }
    if (hit_va != 0) {
        for (int pi = 0; pi < eh->e_phnum && pi < 64; pi++) {
            if (phdrs[pi].p_type != PT_LOAD || phdrs[pi].p_memsz == 0) continue;
            if (!(phdrs[pi].p_flags & PF_X)) continue;
            uint64_t seg_va = mapbase + (phdrs[pi].p_vaddr - first_vaddr);
            uint64_t seg_sz = phdrs[pi].p_filesz ? phdrs[pi].p_filesz : phdrs[pi].p_memsz;
            uint64_t fn = synapse_scan_call_before_str_ref(
                pid, seg_va, seg_sz, cstr_va, hit_va, 512U, io_buf, prol_out, prol_len_out);
            if (fn != 0) {
                *fn_va_out = fn;
                *str_va_out = cstr_va;
                return 0;
            }
        }
    }

    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
        void *vmbuf = malloc(vmsz);
        if (vmbuf) {
            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                if (hit_va == 0) {
                    for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                        struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                        if (kve->kve_structsize <= 0) break;
                        vp += kve->kve_structsize;
                        if (!(kve->kve_protection & KVME_PROT_READ) || (kve->kve_protection & KVME_PROT_WRITE)) continue;
                        uint64_t ssz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                        if (ssz == 0 || ssz > 32ULL * 1024 * 1024) continue;
                        hit_va = synapse_scan_str_range(pid, kve->kve_start, ssz, DEC_STR, dec_str_len, io_buf);
                        if (hit_va != 0) {
                            cstr_va = synapse_resolve_cstr_start(pid, kve->kve_start, hit_va);
                            break;
                        }
                    }
                }
                if (hit_va != 0) {
                    for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                        struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                        if (kve->kve_structsize <= 0) break;
                        vp += kve->kve_structsize;
                        if (!(kve->kve_protection & KVME_PROT_EXEC)) continue;
                        uint64_t ssz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                        if (ssz == 0 || ssz > 128ULL * 1024 * 1024) continue;
                        uint64_t fn = synapse_scan_call_before_str_ref(
                            pid, kve->kve_start, ssz, cstr_va, hit_va, 512U, io_buf, prol_out, prol_len_out);
                        if (fn != 0) {
                            free(vmbuf);
                            *fn_va_out = fn;
                            *str_va_out = cstr_va;
                            return 0;
                        }
                    }
                }
            }
            free(vmbuf);
        }
    }

    /* Fallback ELF offset 0x56260 for CUSA08519 */
    if (tid && strncmp(tid, "CUSA08519", 9) == 0) {
        uint64_t fb_va = mapbase + (0x56260ULL - first_vaddr);
        if (synapse_check_decode_some_target(pid, fb_va, prol_out, prol_len_out)) {
            *fn_va_out = fb_va;
            if (used_fallback_out) *used_fallback_out = 1;
            return 0;
        }
    }
    return -1;
}

static int synapse_find_zlib_inflate(
    pid_t pid, const char *tid, uint64_t mapbase,
    const Elf64_Ehdr *eh, const Elf64_Phdr *phdrs, uint64_t first_vaddr,
    uint8_t *io_buf, uint64_t *fn_va_out, uint64_t *str_va_out,
    uint8_t *prol_out, uint8_t *prol_len_out, int *used_fallback_out
) {
    *fn_va_out = 0;
    *str_va_out = 0;
    *prol_len_out = 0;
    if (used_fallback_out) *used_fallback_out = 0;

    static const char ZLIB_STR1[] = "too many length or distance symbols";
    static const char ZLIB_STR2[] = "incorrect data check";
    uint64_t slide = (mapbase >= 0x400000ULL) ? (mapbase - 0x400000ULL) : 0;

    if (tid && strncmp(tid, "CUSA08519", 9) == 0) {
        uint64_t fast_fn = 0x49b6610ULL + slide;
        uint64_t fast_lea = 0x49b706eULL + slide;
        uint64_t fast_str = 0x60c3db9ULL + slide;
        char sbuf[40] = {0};
        uint8_t fbuf[16] = {0};
        uint8_t lbuf[8] = {0};
        if (mdbg_copyout(pid, (intptr_t)fast_str, sbuf, sizeof(ZLIB_STR1)) == 0 &&
            memcmp(sbuf, ZLIB_STR1, sizeof(ZLIB_STR1)) == 0 &&
            mdbg_copyout(pid, (intptr_t)fast_lea, lbuf, 7) == 0 &&
            (lbuf[0] == 0x48 || lbuf[0] == 0x4C) && lbuf[1] == 0x8D && (lbuf[2] & 0xC7) == 0x05) {
            int32_t disp = 0;
            memcpy(&disp, lbuf + 3, 4);
            if (fast_lea + 7ULL + (int64_t)disp == fast_str &&
                mdbg_copyout(pid, (intptr_t)fast_fn, fbuf, sizeof(fbuf)) == 0) {
                if (fbuf[0] == 0xE9 && fbuf[5] == 0x90 && g_rdr2_hook.orig_prol_len[6] >= 6) {
                    memcpy(prol_out, g_rdr2_hook.orig_prol[6], g_rdr2_hook.orig_prol_len[6]);
                    *prol_len_out = g_rdr2_hook.orig_prol_len[6];
                    *fn_va_out = fast_fn;
                    *str_va_out = fast_str;
                    return 0;
                }
                if (fbuf[0] == 0x55 && fbuf[1] == 0x48 && fbuf[2] == 0x89 && fbuf[3] == 0xE5) {
                    uint8_t plen = synapse_safe_prol_len(fbuf, sizeof(fbuf));
                    if (plen >= 6) {
                        memcpy(prol_out, fbuf, plen);
                        *prol_len_out = plen;
                        *fn_va_out = fast_fn;
                        *str_va_out = fast_str;
                        return 0;
                    }
                }
            }
        }
    }

    if (synapse_find_fn_by_rodata_str(pid, mapbase, eh, phdrs, first_vaddr,
                                      ZLIB_STR1, sizeof(ZLIB_STR1), 8192U, io_buf,
                                      fn_va_out, str_va_out, prol_out, prol_len_out) == 0 ||
        synapse_find_fn_by_rodata_str(pid, mapbase, eh, phdrs, first_vaddr,
                                      ZLIB_STR2, sizeof(ZLIB_STR2), 8192U, io_buf,
                                      fn_va_out, str_va_out, prol_out, prol_len_out) == 0) {
        return 0;
    }

    if (tid && strncmp(tid, "CUSA08519", 9) == 0) {
        uint64_t fb_va = 0x49b6610ULL + slide;
        uint8_t fb[16] = {0};
        if (mdbg_copyout(pid, (intptr_t)fb_va, fb, sizeof(fb)) == 0 &&
            fb[0] == 0x55 && fb[1] == 0x48 && fb[2] == 0x89 && fb[3] == 0xE5) {
            uint8_t plen = synapse_safe_prol_len(fb, sizeof(fb));
            if (plen >= 6) {
                memcpy(prol_out, fb, plen);
                *prol_len_out = plen;
                *fn_va_out = fb_va;
                if (used_fallback_out) *used_fallback_out = 1;
                return 0;
            }
        }
    }
    return -1;
}

static int synapse_is_proc_ready(pid_t pid, char *reason_out, size_t reason_sz) {
    if (!synapse_is_pid_alive(pid)) {
        synapse_note_seen_pid(-1, NULL);
        if (reason_out && reason_sz > 0) {
            snprintf(reason_out, reason_sz, "process not alive (pid=%d, errno=%d)", (int)pid, errno);
        }
        return 0;
    }

    uint64_t elapsed_ms = 0;
    synapse_note_seen_pid(pid, &elapsed_ms);

    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) {
        if (reason_out && reason_sz > 0) {
            snprintf(reason_out, reason_sz, "game still booting (elapsed=%llus, vmmap=0)",
                     (unsigned long long)(elapsed_ms / 1000ULL));
        }
        return 0;
    }
    void *vmbuf = malloc(vmsz);
    if (!vmbuf) {
        if (reason_out && reason_sz > 0) {
            snprintf(reason_out, reason_sz, "vmmap alloc failed (elapsed=%llus)",
                     (unsigned long long)(elapsed_ms / 1000ULL));
        }
        return 0;
    }
    int vm_cnt = 0;
    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
        for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
            struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
            if (kve->kve_structsize <= 0) break;
            vp += kve->kve_structsize;
            vm_cnt++;
        }
    }
    free(vmbuf);

    if (elapsed_ms < 6000ULL) {
        if (reason_out && reason_sz > 0) {
            uint64_t rem_s = (6000ULL - elapsed_ms + 999ULL) / 1000ULL;
            snprintf(reason_out, reason_sz, "game still booting (elapsed=%llus, remaining=%llus, vmmap=%d)",
                     (unsigned long long)(elapsed_ms / 1000ULL),
                     (unsigned long long)rem_s,
                     vm_cnt);
        }
        return 0;
    }
    if (vm_cnt < 10) {
        if (reason_out && reason_sz > 0) {
            snprintf(reason_out, reason_sz, "game still booting (elapsed=%llus, vmmap=%d)",
                     (unsigned long long)(elapsed_ms / 1000ULL),
                     vm_cnt);
        }
        return 0;
    }
    return 1;
}

static int synapse_verify_rw_state_va(pid_t pid, uint64_t *state_va_io, uint64_t *state_slack_io) {
    (void)state_slack_io;
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) return 0;
    void *vmbuf = malloc(vmsz);
    if (!vmbuf) return 0;
    int ok = 0;
    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
        uint64_t cand = *state_va_io;
        if (cand != 0) {
            for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                if (kve->kve_structsize <= 0) break;
                vp += kve->kve_structsize;
                if (kve->kve_protection == (KVME_PROT_READ | KVME_PROT_WRITE) &&
                    cand >= kve->kve_start && cand + 64ULL <= kve->kve_end) {
                    ok = 1;
                    break;
                }
            }
        }
        /* Strictly NO zero-tail fallback on arbitrary RW segments (#119):
         * state_va must come from verified mathematical PT_LOAD p_memsz slack. */
    }
    free(vmbuf);
    if (!ok) return 0;

    /* Final round-trip mdbg_copyin/mdbg_copyout verification before touching GOT */
    uint8_t probe_z[64];
    uint8_t probe_rd[64];
    memset(probe_z, 0, sizeof(probe_z));
    memset(probe_rd, 0xAA, sizeof(probe_rd));
    if (mdbg_copyin(pid, probe_z, (intptr_t)(*state_va_io), sizeof(probe_z)) != 0) return 0;
    if (mdbg_copyout(pid, (intptr_t)(*state_va_io), probe_rd, sizeof(probe_rd)) != 0) return 0;
    return (memcmp(probe_z, probe_rd, sizeof(probe_z)) == 0) ? 1 : 0;
}

static void synapse_disable_title(const char *tid, const char *reason) {
    if (!tid || !tid[0]) return;
    pthread_mutex_lock(&g_synapse_wd_lock);
    for (int i = 0; i < g_synapse_disabled_cnt; i++) {
        if (strcmp(g_synapse_disabled[i].title_id, tid) == 0) {
            snprintf(g_synapse_disabled[i].reason, sizeof(g_synapse_disabled[i].reason), "%s", reason);
            g_synapse_disabled[i].disabled_at = time(NULL);
            pthread_mutex_unlock(&g_synapse_wd_lock);
            return;
        }
    }
    if (g_synapse_disabled_cnt < SYNAPSE_MAX_DISABLED) {
        snprintf(g_synapse_disabled[g_synapse_disabled_cnt].title_id, 16, "%s", tid);
        snprintf(g_synapse_disabled[g_synapse_disabled_cnt].reason, 128, "%s", reason);
        g_synapse_disabled[g_synapse_disabled_cnt].disabled_at = time(NULL);
        g_synapse_disabled_cnt++;
    }
    pthread_mutex_unlock(&g_synapse_wd_lock);
}

static void synapse_clear_disabled(const char *tid) {
    pthread_mutex_lock(&g_synapse_wd_lock);
    if (!tid || !tid[0]) {
        g_synapse_disabled_cnt = 0;
    } else {
        for (int i = 0; i < g_synapse_disabled_cnt; ) {
            if (strcmp(g_synapse_disabled[i].title_id, tid) == 0) {
                g_synapse_disabled[i] = g_synapse_disabled[--g_synapse_disabled_cnt];
            } else {
                i++;
            }
        }
    }
    pthread_mutex_unlock(&g_synapse_wd_lock);
}

static int synapse_is_disabled(const char *tid, char *reason_out, size_t rsz) {
    if (!tid || !tid[0]) return 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&g_synapse_wd_lock);
    for (int i = 0; i < g_synapse_disabled_cnt; i++) {
        if (strcmp(g_synapse_disabled[i].title_id, tid) == 0) {
            if (now - g_synapse_disabled[i].disabled_at >= 15) {
                g_synapse_disabled[i] = g_synapse_disabled[--g_synapse_disabled_cnt];
                pthread_mutex_unlock(&g_synapse_wd_lock);
                return 0;
            }
            if (reason_out && rsz > 0) {
                snprintf(reason_out, rsz, "%s", g_synapse_disabled[i].reason);
            }
            pthread_mutex_unlock(&g_synapse_wd_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_synapse_wd_lock);
    return 0;
}

/* Synapse watchdog removed: Mode 0 Pure Capture runs without 10s kill-switch */

typedef struct {
    uint64_t start;
    uint64_t end;
    int prot;
} SynapseVmSeg;

static int synapse_read_eboot_self_phdrs(
    const char *path,
    Elf64_Ehdr *eh_out,
    Elf64_Phdr *phdrs_out,
    uint64_t *first_vaddr_out
) {
    if (!path || !path[0]) return -1;
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    uint8_t *buf = (uint8_t *)malloc(16384);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    size_t rd = fread(buf, 1, 16384, fp);
    fclose(fp);
    if (rd < sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr)) {
        free(buf);
        return -1;
    }

    int found = 0;
    for (size_t off = 0; off + sizeof(Elf64_Ehdr) <= rd; off += 4) {
        if (buf[off] != ELFMAG0 || buf[off + 1] != ELFMAG1 ||
            buf[off + 2] != ELFMAG2 || buf[off + 3] != ELFMAG3) continue;
        if (buf[off + EI_CLASS] != ELFCLASS64 || buf[off + EI_DATA] != ELFDATA2LSB ||
            buf[off + EI_VERSION] != EV_CURRENT) continue;

        Elf64_Ehdr eh;
        memcpy(&eh, buf + off, sizeof(eh));
        if (eh.e_machine != 62 /* EM_X86_64 */) continue;
        if (eh.e_phentsize != sizeof(Elf64_Phdr)) continue;
        if (eh.e_phnum == 0 || eh.e_phnum > 64) continue;
        if (eh.e_phoff > rd || off + eh.e_phoff + (size_t)eh.e_phnum * sizeof(Elf64_Phdr) > rd) continue;

        Elf64_Phdr phdrs[64];
        memcpy(phdrs, buf + off + eh.e_phoff, (size_t)eh.e_phnum * sizeof(Elf64_Phdr));
        int has_load = 0;
        uint64_t first_va = 0;
        for (uint16_t i = 0; i < eh.e_phnum; i++) {
            if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_memsz > 0) {
                if (!has_load) first_va = phdrs[i].p_vaddr;
                has_load = 1;
            }
        }
        if (!has_load) continue;

        *eh_out = eh;
        memcpy(phdrs_out, phdrs, (size_t)eh.e_phnum * sizeof(Elf64_Phdr));
        if (first_vaddr_out) *first_vaddr_out = first_va;
        found = 1;
        break;
    }

    free(buf);
    return found ? 0 : -1;
}

static int synapse_find_eboot_layout_ex(
    pid_t game_pid,
    const char *app0_hint,
    const char *tid_hint,
    uint64_t *mapbase_out,
    Elf64_Ehdr *ehdr_out,
    Elf64_Phdr *phdrs_out,
    uint64_t *first_vaddr_out,
    int *from_file_out,
    char *err_out,
    size_t err_sz
) {
    uint64_t mb = 0;

    /* Attempt 1: handle 0 is the main executable in PS4/PS5 */
    {
        intptr_t p0 = kernel_dynlib_mapbase_addr(game_pid, 0);
        if (p0 > 0 && (uint64_t)p0 < 0x800000000ULL) {
            mb = (uint64_t)p0;
        }
    }

    /* Attempt 2: kernel_dynlib_handle with "/app0/eboot.bin" / "eboot.bin" */
    if (mb == 0) {
        const char *eboot_names[2] = {"/app0/eboot.bin", "eboot.bin"};
        for (int i = 0; i < 2; i++) {
            uint32_t h_eboot = 0;
            if (kernel_dynlib_handle(game_pid, eboot_names[i], &h_eboot) == 0) {
                intptr_t p = kernel_dynlib_mapbase_addr(game_pid, h_eboot);
                if (p > 0 && (uint64_t)p < 0x800000000ULL) {
                    mb = (uint64_t)p;
                    break;
                }
            }
        }
    }

    /* Attempt 3 + vmmap segment collection */
    char vm_diag[512] = "";
    size_t vm_diag_len = 0;
    SynapseVmSeg vm_segs[32];
    int vm_seg_cnt = 0;

    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, game_pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
        void *vmbuf = malloc(vmsz);
        if (vmbuf) {
            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                int vm_idx = 0;
                uint64_t prev_end = 0;
                for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                    struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                    if (kve->kve_structsize <= 0) break;
                    vp += kve->kve_structsize;

                    if (vm_idx < 5 && vm_diag_len + 80 < sizeof(vm_diag)) {
                        char safe_path[48];
                        size_t pi = 0;
                        for (; pi < sizeof(safe_path) - 1 && kve->kve_path[pi]; pi++) {
                            unsigned char c = (unsigned char)kve->kve_path[pi];
                            safe_path[pi] = (c >= 32 && c < 127 && c != '"' && c != '\\') ? (char)c : '_';
                        }
                        safe_path[pi] = '\0';
                        int n = snprintf(vm_diag + vm_diag_len, sizeof(vm_diag) - vm_diag_len,
                                         "%s[0x%llx-0x%llx p=%x %s]",
                                         vm_idx > 0 ? " " : "",
                                         (unsigned long long)kve->kve_start,
                                         (unsigned long long)kve->kve_end,
                                         (unsigned)kve->kve_protection,
                                         safe_path[0] ? safe_path : "-");
                        if (n > 0) vm_diag_len += (size_t)n;
                    }
                    vm_idx++;

                    if (kve->kve_start == 0 || kve->kve_start >= 0x800000000ULL) continue;
                    int is_eboot_path = (strstr(kve->kve_path, "eboot.bin") != NULL);
                    int is_prx = (strstr(kve->kve_path, ".sprx") != NULL || strstr(kve->kve_path, ".prx") != NULL);

                    if (mb == 0) {
                        if (is_eboot_path || (!is_prx && (kve->kve_protection & KVME_PROT_EXEC))) {
                            mb = kve->kve_start;
                        }
                    }

                    if (mb != 0 && kve->kve_start >= mb && !is_prx && vm_seg_cnt < 32) {
                        if (prev_end != 0 && kve->kve_start > prev_end + (128ULL * 1024ULL * 1024ULL)) {
                            break;
                        }
                        if (kve->kve_protection & (KVME_PROT_READ | KVME_PROT_WRITE | KVME_PROT_EXEC)) {
                            vm_segs[vm_seg_cnt].start = kve->kve_start;
                            vm_segs[vm_seg_cnt].end = kve->kve_end;
                            vm_segs[vm_seg_cnt].prot = kve->kve_protection;
                            vm_seg_cnt++;
                            prev_end = kve->kve_end;
                        }
                    }
                }
            }
            free(vmbuf);
        }
    }

    if (mb == 0) {
        snprintf(err_out, err_sz, "eboot.bin mapbase not found; vmmap: %s", vm_diag[0] ? vm_diag : "unavailable");
        return -1;
    }

    Elf64_Ehdr eh;
    Elf64_Phdr phdrs[64];
    memset(&eh, 0, sizeof(eh));
    memset(phdrs, 0, sizeof(phdrs));
    uint64_t first_vaddr = 0;
    int from_file = 0;

    /* Priority eboot.bin search (#120):
     *   1) <app0_hint>/eboot.bin (handles PS4 and randomized PS5 sandbox paths immediately)
     *   2) <g_active_app0>/eboot.bin (thread-safe snapshot)
     *   3) /mnt/sandbox/<tid_hint>_000/app0/eboot.bin
     *   4) /app0/eboot.bin */
    char global_app0[MAX_PATH_LEN] = "";
    pthread_mutex_lock(&g_active_app0_lock);
    snprintf(global_app0, sizeof(global_app0), "%s", g_active_app0);
    pthread_mutex_unlock(&g_active_app0_lock);

    char cand_paths[4][MAX_PATH_LEN];
    int n_paths = 0;
    if (app0_hint && app0_hint[0]) {
        snprintf(cand_paths[n_paths++], MAX_PATH_LEN, "%s/eboot.bin", app0_hint);
    }
    if (global_app0[0] && (!app0_hint || strcmp(global_app0, app0_hint) != 0)) {
        snprintf(cand_paths[n_paths++], MAX_PATH_LEN, "%s/eboot.bin", global_app0);
    }
    if (tid_hint && tid_hint[0] && strcmp(tid_hint, "IDLE") != 0) {
        snprintf(cand_paths[n_paths++], MAX_PATH_LEN, "/mnt/sandbox/%s_000/app0/eboot.bin", tid_hint);
    }
    snprintf(cand_paths[n_paths++], MAX_PATH_LEN, "/app0/eboot.bin");

    char try_diag[512] = "";
    size_t td_len = 0;
    for (int ci = 0; ci < n_paths; ci++) {
        errno = 0;
        if (synapse_read_eboot_self_phdrs(cand_paths[ci], &eh, phdrs, &first_vaddr) == 0) {
            from_file = 1;
            afr_trace("wx: eboot_hdr ok path=%s", cand_paths[ci]);
            break;
        }
        int e = errno;
        if (td_len + 80 < sizeof(try_diag)) {
            int wn = snprintf(try_diag + td_len, sizeof(try_diag) - td_len,
                              "%s%s(e=%d)", td_len > 0 ? " " : "", cand_paths[ci], e);
            if (wn > 0) td_len += (size_t)wn;
        }
    }
    if (!from_file) {
        afr_trace("wx: eboot_hdr miss %s", try_diag[0] ? try_diag : "none");
    }
    if (!from_file) {
        if (vm_seg_cnt > 0) {
            /* Synthesize Elf64_Ehdr + PT_LOAD[] directly from KERN_PROC_VMMAP */
            eh.e_ident[EI_MAG0] = ELFMAG0;
            eh.e_ident[EI_MAG1] = ELFMAG1;
            eh.e_ident[EI_MAG2] = ELFMAG2;
            eh.e_ident[EI_MAG3] = ELFMAG3;
            eh.e_ident[EI_CLASS] = ELFCLASS64;
            eh.e_ident[EI_DATA] = ELFDATA2LSB;
            eh.e_ident[EI_VERSION] = EV_CURRENT;
            eh.e_type = ET_DYN;
            eh.e_machine = 62;
            eh.e_version = 1;
            eh.e_phoff = sizeof(Elf64_Ehdr);
            eh.e_ehsize = sizeof(Elf64_Ehdr);
            eh.e_phentsize = sizeof(Elf64_Phdr);
            eh.e_phnum = (uint16_t)vm_seg_cnt;

            uint64_t foff = 0x4000ULL;
            for (int i = 0; i < vm_seg_cnt; i++) {
                uint64_t sz = (vm_segs[i].end > vm_segs[i].start) ? (vm_segs[i].end - vm_segs[i].start) : 0;
                phdrs[i].p_type = PT_LOAD;
                if (vm_segs[i].prot & KVME_PROT_READ) phdrs[i].p_flags |= PF_R;
                if (vm_segs[i].prot & KVME_PROT_WRITE) phdrs[i].p_flags |= PF_W;
                if (vm_segs[i].prot & KVME_PROT_EXEC) phdrs[i].p_flags |= PF_X;
                phdrs[i].p_offset = foff;
                phdrs[i].p_vaddr = vm_segs[i].start - mb;
                phdrs[i].p_paddr = phdrs[i].p_vaddr;
                phdrs[i].p_filesz = sz;
                phdrs[i].p_memsz = sz;
                phdrs[i].p_align = SYNAPSE_PAGE_SIZE;
                foff += (sz + SYNAPSE_PAGE_SIZE - 1ULL) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
            }
            first_vaddr = 0;
            from_file = 0;
        } else {
            snprintf(err_out, err_sz, "eboot.bin segments not found in vmmap at 0x%llx", (unsigned long long)mb);
            return -1;
        }
    }

    *mapbase_out = mb;
    if (ehdr_out) *ehdr_out = eh;
    if (phdrs_out) memcpy(phdrs_out, phdrs, (size_t)eh.e_phnum * sizeof(Elf64_Phdr));
    if (first_vaddr_out) *first_vaddr_out = first_vaddr;
    if (from_file_out) *from_file_out = from_file;
    return 0;
}

static int synapse_find_eboot_layout(
    pid_t game_pid,
    uint64_t *mapbase_out,
    Elf64_Ehdr *ehdr_out,
    Elf64_Phdr *phdrs_out,
    uint64_t *first_vaddr_out,
    int *from_file_out,
    char *err_out,
    size_t err_sz
) {
    return synapse_find_eboot_layout_ex(
        game_pid, NULL, NULL,
        mapbase_out, ehdr_out, phdrs_out, first_vaddr_out, from_file_out, err_out, err_sz
    );
}

static __attribute__((unused)) void synapse_tail_pad_scan(
    pid_t game_pid, uint64_t seg_start, uint64_t seg_end,
    uint64_t min_bytes, int allow_cc,
    uint64_t *va_out, uint64_t *slack_out
) {
    if (seg_end <= seg_start || seg_end - seg_start < min_bytes) return;
    size_t scan_len = (size_t)((seg_end - seg_start > 4096ULL) ? 4096ULL : (seg_end - seg_start));
    uint64_t scan_base = seg_end - scan_len;
    uint8_t buf[4096];
    if (mdbg_copyout(game_pid, (intptr_t)scan_base, buf, scan_len) != 0) return;

    uint8_t pad = buf[scan_len - 1];
    if (pad != 0x00 && !(allow_cc && pad == 0xCC)) return;

    size_t run = 0;
    for (size_t i = scan_len; i > 0; i--) {
        if (buf[i - 1] == pad) run++;
        else break;
    }
    if (run < min_bytes) return;

    uint64_t raw_start = seg_end - run;
    uint64_t aligned_start = (raw_start + 15ULL) & ~15ULL;
    if (seg_end > aligned_start && (seg_end - aligned_start) >= min_bytes) {
        *va_out = aligned_start;
        *slack_out = seg_end - aligned_start;
    }
}

static void synapse_scan_eboot_slacks(
    pid_t game_pid, uint64_t mod_base,
    const Elf64_Ehdr *eh, const Elf64_Phdr *phdrs,
    uint64_t first_vaddr, int from_file,
    uint64_t *code_va_out, int *code_needs_rx_out, uint64_t *code_slack_out,
    uint64_t *state_va_out, uint64_t *state_slack_out
) {
    if (from_file) {
        /* Exact p_memsz page-alignment slack from on-disk SELF/ELF headers */
        for (int i = 0; i < eh->e_phnum; i++) {
            if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
            uint64_t seg_va = mod_base + (phdrs[i].p_vaddr - first_vaddr);
            uint64_t end_mem = (seg_va + phdrs[i].p_memsz + 15ULL) & ~15ULL;
            uint64_t end_fil = (seg_va + phdrs[i].p_filesz + 15ULL) & ~15ULL;
            uint64_t start_align = (end_mem > end_fil) ? end_mem : end_fil;
            uint64_t page_end = (seg_va + phdrs[i].p_memsz + (SYNAPSE_PAGE_SIZE - 1ULL)) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
            uint64_t slack = (page_end > start_align) ? (page_end - start_align) : 0;

            if (*code_va_out == 0 && (phdrs[i].p_flags & PF_X) && !(phdrs[i].p_flags & PF_W)) {
                if (slack >= SYNAPSE_CODE_MIN_SLACK) {
                    *code_va_out = start_align;
                    *code_needs_rx_out = 0;
                    *code_slack_out = slack;
                }
            }
            if (*state_va_out == 0 && (phdrs[i].p_flags & PF_R) && (phdrs[i].p_flags & PF_W)) {
                uint64_t rw_slack = (page_end > end_mem) ? (page_end - end_mem) : 0;
                if (rw_slack >= SYNAPSE_STATE_MIN_SLACK) {
                    *state_va_out = end_mem;
                    *state_slack_out = rw_slack;
                }
            }
        }
    }

    /* NEVER guess .text/.bss via zero-byte tail scanning when !from_file (#119):
     * code_va and state_va must come strictly from real PT_LOAD p_memsz slack. */
    if (!from_file) {
        return;
    }

    if (*code_va_out == 0 && from_file) {
        for (int i = 0; i < eh->e_phnum; i++) {
            if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
            if ((phdrs[i].p_flags & PF_R) && !(phdrs[i].p_flags & PF_W) && !(phdrs[i].p_flags & PF_X)) {
                uint64_t seg_va = mod_base + (phdrs[i].p_vaddr - first_vaddr);
                uint64_t end_mem = (seg_va + phdrs[i].p_memsz + 15ULL) & ~15ULL;
                uint64_t page_end = (seg_va + phdrs[i].p_memsz + (SYNAPSE_PAGE_SIZE - 1ULL)) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
                uint64_t slack = (page_end > end_mem) ? (page_end - end_mem) : 0;
                if (slack >= SYNAPSE_CODE_MIN_SLACK) {
                    *code_va_out = end_mem;
                    *code_needs_rx_out = 1;
                    *code_slack_out = slack;
                    break;
                }
            }
        }
    }
}

static void synapse_scan_elf_slacks(
    pid_t game_pid, uint64_t mod_base,
    uint64_t *code_va_out, int *code_needs_rx_out, uint64_t *code_slack_out,
    uint64_t *state_va_out, uint64_t *state_slack_out
) {
    Elf64_Ehdr eh;
    if (mdbg_copyout(game_pid, (intptr_t)mod_base, &eh, sizeof(eh)) != 0) return;
    if (eh.e_ident[EI_MAG0] != ELFMAG0 || eh.e_ident[EI_MAG1] != ELFMAG1 ||
        eh.e_ident[EI_MAG2] != ELFMAG2 || eh.e_ident[EI_MAG3] != ELFMAG3) return;
    if (eh.e_phnum == 0 || eh.e_phnum > 64) return;

    Elf64_Phdr phdrs[64];
    if (mdbg_copyout(game_pid, (intptr_t)(mod_base + eh.e_phoff), phdrs,
                     (size_t)eh.e_phnum * sizeof(Elf64_Phdr)) != 0) return;

    /* Pass 1: .text tail (already RX, zero mprotect) + RW mathematical page-alignment slack after (p_vaddr + p_memsz) */
    for (int i = 0; i < eh.e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
        uint64_t seg_va = (eh.e_type == ET_EXEC) ? phdrs[i].p_vaddr : (mod_base + phdrs[i].p_vaddr);
        uint64_t end_mem = (seg_va + phdrs[i].p_memsz + 15ULL) & ~15ULL;
        uint64_t end_fil = (seg_va + phdrs[i].p_filesz + 15ULL) & ~15ULL;
        uint64_t start_align = (end_mem > end_fil) ? end_mem : end_fil;
        uint64_t page_end = (seg_va + phdrs[i].p_memsz + (SYNAPSE_PAGE_SIZE - 1ULL)) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
        uint64_t slack = (page_end > start_align) ? (page_end - start_align) : 0;

        if (*code_va_out == 0 && (phdrs[i].p_flags & PF_X) && !(phdrs[i].p_flags & PF_W)) {
            if (slack >= SYNAPSE_CODE_MIN_SLACK) {
                *code_va_out = start_align;
                *code_needs_rx_out = 0;
                *code_slack_out = slack;
            }
        }
        if (*state_va_out == 0 && (phdrs[i].p_flags & PF_R) && (phdrs[i].p_flags & PF_W)) {
            /* Strictly mathematical page-alignment slack after (p_vaddr + p_memsz) up to 0x4000, never inside live .bss */
            uint64_t rw_slack = (page_end > end_mem) ? (page_end - end_mem) : 0;
            if (rw_slack >= SYNAPSE_STATE_MIN_SLACK) {
                *state_va_out = end_mem;
                *state_slack_out = rw_slack;
            }
        }
    }

    /* Pass 2: if .text lacked >= 160B slack, check .rodata tail (PROT_READ only, last page promoted to RX=5) */
    if (*code_va_out == 0) {
        for (int i = 0; i < eh.e_phnum; i++) {
            if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
            if ((phdrs[i].p_flags & PF_R) && !(phdrs[i].p_flags & PF_W) && !(phdrs[i].p_flags & PF_X)) {
                uint64_t seg_va = (eh.e_type == ET_EXEC) ? phdrs[i].p_vaddr : (mod_base + phdrs[i].p_vaddr);
                uint64_t end_mem = (seg_va + phdrs[i].p_memsz + 15ULL) & ~15ULL;
                uint64_t page_end = (seg_va + phdrs[i].p_memsz + (SYNAPSE_PAGE_SIZE - 1ULL)) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
                uint64_t slack = (page_end > end_mem) ? (page_end - end_mem) : 0;
                if (slack >= SYNAPSE_CODE_MIN_SLACK) {
                    *code_va_out = end_mem;
                    *code_needs_rx_out = 1;
                    *code_slack_out = slack;
                    break;
                }
            }
        }
    }
}

static size_t synapse_build_bootstrapper(uint8_t *out, uint64_t state_va, uint32_t init_sz) {
    uint32_t prot_rw = (uint32_t)(PROT_READ | PROT_WRITE);
    uint32_t map_flags = (uint32_t)(MAP_PRIVATE | MAP_ANON);
    size_t p = 0;

    /* movabs r11, state_va */
    out[p++] = 0x49; out[p++] = 0xBB;
    memcpy(out + p, &state_va, 8); p += 8;
    /* lock inc qword ptr [r11 + 0x20] */
    out[p++] = 0xF0; out[p++] = 0x49; out[p++] = 0xFF; out[p++] = 0x43; out[p++] = 0x20;
    /* cmp qword ptr [r11], 0 */
    out[p++] = 0x49; out[p++] = 0x83; out[p++] = 0x3B; out[p++] = 0x00;
    /* jne fast_exit (+17) */
    out[p++] = 0x75; out[p++] = 0x11;
    /* push rax */
    out[p++] = 0x50;
    /* xor eax, eax */
    out[p++] = 0x31; out[p++] = 0xC0;
    /* mov r10d, 1 */
    out[p++] = 0x41; out[p++] = 0xBA;
    out[p++] = 0x01; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00;
    /* lock cmpxchg qword ptr [r11], r10 */
    out[p++] = 0xF0; out[p++] = 0x4D; out[p++] = 0x0F; out[p++] = 0xB1; out[p++] = 0x13;
    /* je winner (+5) */
    out[p++] = 0x74; out[p++] = 0x05;
    /* pop rax */
    out[p++] = 0x58;
    /* fast_exit: jmp qword ptr [r11 + 0x18] */
    out[p++] = 0x41; out[p++] = 0xFF; out[p++] = 0x63; out[p++] = 0x18;

    /* winner: (RSP is 16-byte aligned from push rax) */
    out[p++] = 0x57; /* push rdi */
    out[p++] = 0x56; /* push rsi */
    out[p++] = 0x52; /* push rdx */
    out[p++] = 0x51; /* push rcx */
    out[p++] = 0x41; out[p++] = 0x50; /* push r8 */
    out[p++] = 0x41; out[p++] = 0x51; /* push r9 */
    out[p++] = 0x41; out[p++] = 0x53; /* push r11 */
    out[p++] = 0x48; out[p++] = 0x83; out[p++] = 0xEC; out[p++] = 0x08; /* sub rsp, 8 */

    /* mov esi, init_sz (e.g. 4 MB -> 2 MB -> 1 MB -> 512 KB fallback) */
    out[p++] = 0xBE; memcpy(out + p, &init_sz, 4); p += 4;

    size_t retry_off = p;
    /* mov dword ptr [rsp], esi */
    out[p++] = 0x89; out[p++] = 0x34; out[p++] = 0x24;
    /* xor edi, edi */
    out[p++] = 0x31; out[p++] = 0xFF;
    /* mov edx, PROT_READ|PROT_WRITE */
    out[p++] = 0xBA; memcpy(out + p, &prot_rw, 4); p += 4;
    /* mov ecx, MAP_PRIVATE|MAP_ANON */
    out[p++] = 0xB9; memcpy(out + p, &map_flags, 4); p += 4;
    /* mov r8, -1 */
    out[p++] = 0x49; out[p++] = 0xC7; out[p++] = 0xC0;
    out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF;
    /* xor r9d, r9d */
    out[p++] = 0x45; out[p++] = 0x31; out[p++] = 0xC9;
    /* mov r11, [rsp + 8] */
    out[p++] = 0x4C; out[p++] = 0x8B; out[p++] = 0x5C; out[p++] = 0x24; out[p++] = 0x08;
    /* mov rax, [r11 + 0x10] */
    out[p++] = 0x49; out[p++] = 0x8B; out[p++] = 0x43; out[p++] = 0x10;
    /* call rax */
    out[p++] = 0xFF; out[p++] = 0xD0;
    /* mov esi, dword ptr [rsp] */
    out[p++] = 0x8B; out[p++] = 0x34; out[p++] = 0x24;
    /* cmp rax, -1 */
    out[p++] = 0x48; out[p++] = 0x83; out[p++] = 0xF8; out[p++] = 0xFF;
    /* jne got_arena */
    out[p++] = 0x75;
    size_t jne_got_arena_disp = p++;
    /* shr esi, 1 */
    out[p++] = 0xD1; out[p++] = 0xEE;
    /* cmp esi, 0x01000000 (16 MB -> skip to 8 MB) */
    out[p++] = 0x81; out[p++] = 0xFE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x01;
    /* jne +2 */
    out[p++] = 0x75; out[p++] = 0x02;
    /* shr esi, 1 */
    out[p++] = 0xD1; out[p++] = 0xEE;

    /* check_min: cmp esi, 0x00080000 (512 KB) */
    out[p++] = 0x81; out[p++] = 0xFE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x08; out[p++] = 0x00;
    /* jae retry_mmap */
    out[p++] = 0x73;
    {
        int disp = (int)retry_off - (int)(p + 1);
        out[p++] = (uint8_t)disp;
    }
    /* xor esi, esi */
    out[p++] = 0x31; out[p++] = 0xF6;

    /* got_arena: */
    out[jne_got_arena_disp] = (uint8_t)(p - (jne_got_arena_disp + 1));
    /* mov r11, [rsp + 8] */
    out[p++] = 0x4C; out[p++] = 0x8B; out[p++] = 0x5C; out[p++] = 0x24; out[p++] = 0x08;
    /* mov [r11 + 0x08], rax */
    out[p++] = 0x49; out[p++] = 0x89; out[p++] = 0x43; out[p++] = 0x08;
    /* mov [r11 + 0x28], rsi */
    out[p++] = 0x49; out[p++] = 0x89; out[p++] = 0x73; out[p++] = 0x28;
    /* mov qword ptr [r11], 2 */
    out[p++] = 0x49; out[p++] = 0xC7; out[p++] = 0x03;
    out[p++] = 0x02; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00;

    /* add rsp, 8 */
    out[p++] = 0x48; out[p++] = 0x83; out[p++] = 0xC4; out[p++] = 0x08;
    out[p++] = 0x41; out[p++] = 0x5B; /* pop r11 */
    out[p++] = 0x41; out[p++] = 0x59; /* pop r9 */
    out[p++] = 0x41; out[p++] = 0x58; /* pop r8 */
    out[p++] = 0x59; /* pop rcx */
    out[p++] = 0x5A; /* pop rdx */
    out[p++] = 0x5E; /* pop rsi */
    out[p++] = 0x5F; /* pop rdi */
    out[p++] = 0x58; /* pop rax */
    /* jmp qword ptr [r11 + 0x18] */
    out[p++] = 0x41; out[p++] = 0xFF; out[p++] = 0x63; out[p++] = 0x18;

    return p;
}

static int synapse_ensure_arenas(
    pid_t gpid, const char *found_tid, uint64_t mapbase,
    const Elf64_Ehdr *ehdr, const Elf64_Phdr *phdrs, uint64_t first_vaddr, int from_file,
    uint8_t *io_buf, uint64_t *arena_rx_out, uint64_t *arena_rw_out, uint64_t *rw_sz_out,
    char *err_out, size_t err_sz
) {
    if (g_synapse_last_arena.pid != gpid) synapse_load_arena_state();
    int rx_prot = 0, rw_prot = 0;
    int have_rx = (g_synapse_last_arena.pid == gpid && g_synapse_last_arena.arena_base != 0 &&
                   synapse_query_arena_vmmap(gpid, g_synapse_last_arena.arena_base, SYNAPSE_ARENA_RX_SIZE, &rx_prot) &&
                   (rx_prot & 5) == 5);
    int have_rw = (g_synapse_last_arena.pid == gpid && g_synapse_last_arena.arena_rw != 0 &&
                   g_synapse_last_arena.arena_rw != g_synapse_last_arena.arena_base &&
                   synapse_query_arena_vmmap(gpid, g_synapse_last_arena.arena_rw, sizeof(Rdr2HookState), &rw_prot) &&
                   (rw_prot & 3) == 3 && !(rw_prot & 4));
    if (have_rx && have_rw) {
        *arena_rx_out = g_synapse_last_arena.arena_base;
        *arena_rw_out = g_synapse_last_arena.arena_rw;
        if (rw_sz_out) *rw_sz_out = g_synapse_last_arena.arena_rw_size;
        return 0;
    }

    uint64_t code_va = 0, code_slack = 0, state_va = 0, state_slack = 0;
    int code_needs_rx = 0;
    synapse_scan_eboot_slacks(gpid, mapbase, ehdr, phdrs, first_vaddr, from_file,
                              &code_va, &code_needs_rx, &code_slack, &state_va, &state_slack);
    if (code_va == 0 || state_va == 0) {
        int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, gpid};
        size_t vmsz = 0;
        if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
            void *vmbuf = malloc(vmsz);
            if (vmbuf) {
                if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                    for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz && (code_va == 0 || state_va == 0);) {
                        struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                        if (kve->kve_structsize <= 0) break;
                        vp += kve->kve_structsize;
                        if ((kve->kve_start & (SYNAPSE_PAGE_SIZE - 1ULL)) != 0) continue;
                        if (!(kve->kve_protection & KVME_PROT_READ)) continue;
                        synapse_scan_elf_slacks(gpid, kve->kve_start, &code_va, &code_needs_rx, &code_slack, &state_va, &state_slack);
                    }
                }
                free(vmbuf);
            }
        }
    }

    uint32_t hk = 0;
    const char *lk_cands[3] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
    for (int li = 0; li < 3; li++) {
        if (kernel_dynlib_handle(gpid, lk_cands[li], &hk) == 0 && hk != 0) break;
    }
    uint64_t mmap_addr = 0;
    if (hk) {
        intptr_t pm = kernel_dynlib_dlsym(gpid, hk, "mmap");
        if (pm > 0) mmap_addr = (uint64_t)pm;
    }
    const char *hot_names[5] = {
        "sceKernelUsleep", "clock_gettime", "sceKernelGetProcessTime", "open", "sceKernelOpen"
    };
    uint64_t hot_addrs[5] = {0};
    if (hk) {
        for (int hi = 0; hi < 5; hi++) {
            intptr_t p = kernel_dynlib_dlsym(gpid, hk, hot_names[hi]);
            if (p > 0) hot_addrs[hi] = (uint64_t)p;
        }
    }
    uint64_t got_slot_va = 0, orig_func_va = 0;
    int best_prio = 99;
    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, gpid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
        void *vmbuf = malloc(vmsz);
        if (vmbuf) {
            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz && best_prio > 0;) {
                    struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                    if (kve->kve_structsize <= 0) break;
                    vp += kve->kve_structsize;
                    int prot = kve->kve_protection;
                    if (!((prot & KVME_PROT_READ) && !(prot & KVME_PROT_EXEC))) continue;
                    uint64_t seg_sz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                    if (seg_sz == 0 || seg_sz > 16ULL * 1024 * 1024) continue;
                    for (uint64_t off = 0; off < seg_sz && best_prio > 0; off += CHUNK_BUF_SIZE) {
                        size_t to_rd = CHUNK_BUF_SIZE;
                        if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                        if (mdbg_copyout(gpid, (intptr_t)(kve->kve_start + off), io_buf, to_rd) != 0) break;
                        for (size_t b = 0; b + 8 <= to_rd; b += 8) {
                            uint64_t val = 0;
                            memcpy(&val, io_buf + b, 8);
                            for (int hi = 0; hi < 5 && hi < best_prio; hi++) {
                                if (hot_addrs[hi] && val == hot_addrs[hi]) {
                                    best_prio = hi;
                                    got_slot_va = kve->kve_start + off + b;
                                    orig_func_va = val;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            free(vmbuf);
        }
    }

    if (code_va == 0 || state_va == 0 || mmap_addr == 0 || got_slot_va == 0) {
        if (err_out && err_sz > 0) {
            snprintf(err_out, err_sz, "arena prereq missing code=0x%llx state=0x%llx mmap=0x%llx got=0x%llx",
                     (unsigned long long)code_va, (unsigned long long)state_va,
                     (unsigned long long)mmap_addr, (unsigned long long)got_slot_va);
        }
        return -1;
    }
    if (!synapse_verify_rw_state_va(gpid, &state_va, &state_slack)) {
        if (err_out && err_sz > 0) snprintf(err_out, err_sz, "state_va outside RW vmmap");
        return -1;
    }

    intptr_t rodata_pg = (intptr_t)(code_va & ~(SYNAPSE_PAGE_SIZE - 1ULL));
    if (code_needs_rx) {
        if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0 &&
            kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0) {
            if (err_out && err_sz > 0) snprintf(err_out, err_sz, "code page RX mprotect failed");
            return -1;
        }
    }

    uint64_t final_rx_base = have_rx ? g_synapse_last_arena.arena_base : 0;
    uint64_t final_rx_size = have_rx ? g_synapse_last_arena.arena_size : 0;
    uint64_t final_rw_base = 0, final_rw_size = 0;

    for (int pass = have_rx ? 1 : 0; pass < 2; pass++) {
        uint32_t req_sz = (pass == 0) ? (1U * 1024U * 1024U) : (4U * 1024U * 1024U);
        SynapseState st_init;
        memset(&st_init, 0, sizeof(st_init));
        st_init.mmap_addr = mmap_addr;
        st_init.orig_func = orig_func_va;

        uint8_t boot[192];
        memset(boot, 0xCC, sizeof(boot));
        size_t boot_len = synapse_build_bootstrapper(boot, state_va, req_sz);
        if (code_needs_rx && pass > 0) {
            kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_WRITE);
        }
        int wr_ok = (mdbg_copyin(gpid, &st_init, (intptr_t)state_va, sizeof(st_init)) == 0 &&
                     mdbg_copyin(gpid, boot, (intptr_t)code_va, boot_len) == 0);
        if (code_needs_rx && pass > 0) {
            kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_EXEC);
        }
        if (!wr_ok || mdbg_copyin(gpid, &code_va, (intptr_t)got_slot_va, 8) != 0) {
            if (code_needs_rx && synapse_is_pid_alive(gpid)) {
                if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0)
                    kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
            }
            if (err_out && err_sz > 0) snprintf(err_out, err_sz, "arena GOT hook write failed");
            return -1;
        }
        SynapseState st_cur;
        memset(&st_cur, 0, sizeof(st_cur));
        for (int it = 0; it < 1500; it++) {
            usleep(2000);
            if (!synapse_is_pid_alive(gpid)) break;
            if (mdbg_copyout(gpid, (intptr_t)state_va, &st_cur, sizeof(st_cur)) == 0 && st_cur.state == 2) break;
        }
        if (synapse_is_pid_alive(gpid)) mdbg_copyin(gpid, &orig_func_va, (intptr_t)got_slot_va, 8);
        if (!synapse_is_pid_alive(gpid) || st_cur.state != 2 ||
            !synapse_is_arena_in_vmmap(gpid, st_cur.arena_base, SYNAPSE_ARENA_RX_SIZE)) {
            if (code_needs_rx && synapse_is_pid_alive(gpid)) {
                if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0)
                    kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
            }
            if (err_out && err_sz > 0) snprintf(err_out, err_sz, "arena bootstrapper timeout (pass=%d)", pass);
            return -1;
        }
        if (pass == 0) {
            final_rx_base = st_cur.arena_base;
            final_rx_size = st_cur.arena_size;
            int pval = 0;
            if ((kernel_set_vmem_protection(gpid, (intptr_t)final_rx_base, (size_t)SYNAPSE_ARENA_RX_SIZE, PROT_READ | PROT_EXEC) != 0 &&
                 kernel_mprotect(gpid, (intptr_t)final_rx_base, (size_t)SYNAPSE_ARENA_RX_SIZE, PROT_READ | PROT_EXEC) != 0) ||
                !synapse_query_arena_vmmap(gpid, final_rx_base, SYNAPSE_ARENA_RX_SIZE, &pval) || (pval & 5) != 5) {
                if (code_needs_rx && synapse_is_pid_alive(gpid)) {
                    if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0)
                        kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
                }
                if (err_out && err_sz > 0) snprintf(err_out, err_sz, "arena_rx mprotect(RX) failed");
                return -1;
            }
        } else {
            int rwp2 = 0;
            if (st_cur.arena_base != final_rx_base &&
                synapse_query_arena_vmmap(gpid, st_cur.arena_base, sizeof(Rdr2HookState), &rwp2) &&
                (rwp2 & 3) == 3 && !(rwp2 & 4)) {
                final_rw_base = st_cur.arena_base;
                final_rw_size = st_cur.arena_size;
            }
        }
    }

    if (code_needs_rx && synapse_is_pid_alive(gpid)) {
        if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0)
            kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
    }
    if (final_rx_base == 0 || final_rw_base == 0) {
        if (err_out && err_sz > 0) snprintf(err_out, err_sz, "failed allocating split RX/RW arenas");
        return -1;
    }

    g_synapse_last_arena.pid = gpid;
    g_synapse_last_arena.arena_base = final_rx_base;
    g_synapse_last_arena.arena_size = final_rx_size;
    g_synapse_last_arena.arena_rw = final_rw_base;
    g_synapse_last_arena.arena_rw_size = final_rw_size;
    synapse_save_arena_state(gpid, final_rx_base, final_rx_size, final_rw_base, final_rw_size);
    *arena_rx_out = final_rx_base;
    *arena_rw_out = final_rw_base;
    if (rw_sz_out) *rw_sz_out = final_rw_size;
    (void)found_tid;
    return 0;
}

static int gfx_buf_has_word_ci(const uint8_t *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || len < nlen) return 0;
    for (size_t i = 0; i + nlen <= len; i++) {
        size_t j = 0;
        for (; j < nlen; j++) {
            uint8_t c = buf[i + j];
            if (c >= 'A' && c <= 'Z') c += 32;
            if (c != (uint8_t)needle[j]) break;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

/* Universal RAM Scaleform font scanner: scans readable non-exec regions of pid for GFX/CFX 0x08/0x09 */
static int ram_scan_scaleform_font(pid_t pid, uint64_t skip_rx, uint64_t skip_rw,
                                   uint64_t *out_va, uint32_t *out_size, int *out_gfx_count) {
    if (out_va) *out_va = 0;
    if (out_size) *out_size = 0;
    if (out_gfx_count) *out_gfx_count = 0;
    if (pid <= 0) return -1;

    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t vmsz = 0;
    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) != 0 || vmsz == 0) return -1;
    void *vmbuf = malloc(vmsz);
    if (!vmbuf) return -1;
    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) != 0) {
        free(vmbuf);
        return -1;
    }

    const size_t SCAN_CHUNK = 512U * 1024U;
    const uint64_t MAX_SCAN_BYTES = 4096ULL * 1024ULL * 1024ULL;
    const uint64_t MAX_SEG_BYTES = 4096ULL * 1024ULL * 1024ULL;
    uint8_t *scan_buf = (uint8_t *)malloc(SCAN_CHUNK);
    if (!scan_buf) {
        free(vmbuf);
        return -1;
    }

    uint64_t best_va = 0;
    uint32_t best_size = 0;
    int gfx_count = 0;
    uint64_t bytes_scanned = 0;

    for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz && bytes_scanned < MAX_SCAN_BYTES;) {
        struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
        if (kve->kve_structsize <= 0) break;
        vp += kve->kve_structsize;

        int prot = kve->kve_protection;
        if (!(prot & KVME_PROT_READ)) continue;
        if (prot & KVME_PROT_EXEC) continue;
        if (kve->kve_end <= kve->kve_start) continue;
        uint64_t seg_sz = kve->kve_end - kve->kve_start;
        if (seg_sz < 20000ULL || seg_sz > MAX_SEG_BYTES) continue;
        if ((skip_rx && kve->kve_start == skip_rx) || (skip_rw && kve->kve_start == skip_rw)) continue;

        for (uint64_t off = 0; off < seg_sz && bytes_scanned < MAX_SCAN_BYTES;) {
            size_t to_rd = SCAN_CHUNK;
            if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
            if (mdbg_copyout(pid, (intptr_t)(kve->kve_start + off), scan_buf, to_rd) != 0) break;
            bytes_scanned += to_rd;

            for (size_t b = 0; b + 8 <= to_rd; b += 4) {
                uint32_t magic = 0;
                memcpy(&magic, scan_buf + b, 4);
                if (magic != 0x08584647U && magic != 0x08584643U &&
                    magic != 0x09584647U && magic != 0x09584643U) {
                    continue;
                }
                uint32_t flen = 0;
                memcpy(&flen, scan_buf + b + 4, 4);
                if (flen < 20000U || flen > 3000000U) continue;

                uint64_t cand_va = kve->kve_start + off + b;
                if (skip_rw && cand_va >= skip_rw && cand_va < skip_rw + sizeof(Rdr2HookState)) continue;
                gfx_count++;

                /* Tag parsing requires uncompressed GFX header */
                if (magic != 0x08584647U && magic != 0x09584647U) continue;

                uint8_t hdr512[512];
                if (mdbg_copyout(pid, (intptr_t)cand_va, hdr512, sizeof(hdr512)) != 0) continue;
                uint8_t nb = hdr512[8] >> 3;
                size_t rect_bytes = (5U + 4U * (size_t)nb + 7U) / 8U;
                size_t tag_off = 8U + rect_bytes + 4U;
                if (tag_off >= 64U) continue;

                int matched = 0;
                size_t p = tag_off;
                while (p + 2 <= sizeof(hdr512)) {
                    uint16_t cl = (uint16_t)hdr512[p] | ((uint16_t)hdr512[p + 1] << 8);
                    uint16_t tc = cl >> 6;
                    uint32_t tl = cl & 0x3FU;
                    p += 2;
                    if (tl == 0x3FU) {
                        if (p + 4 > sizeof(hdr512)) break;
                        memcpy(&tl, hdr512 + p, 4);
                        p += 4;
                    }
                    if (tc == 0) break;
                    if (tc == 1000) {
                        size_t avail = sizeof(hdr512) - p;
                        if (tl < avail) avail = tl;
                        if (gfx_buf_has_word_ci(hdr512 + p, avail, "font") ||
                            gfx_buf_has_word_ci(hdr512 + p, avail, "efigs")) {
                            matched = 1;
                        }
                        break;
                    }
                    if (tl > sizeof(hdr512) - p) break;
                    p += tl;
                }

                if (!matched && flen > 50000U) {
                    uint8_t *fbuf = (uint8_t *)malloc(flen);
                    if (fbuf) {
                        if (mdbg_copyout(pid, (intptr_t)cand_va, fbuf, flen) == 0) {
                            size_t fp = tag_off;
                            while (fp + 2 <= flen) {
                                uint16_t cl = (uint16_t)fbuf[fp] | ((uint16_t)fbuf[fp + 1] << 8);
                                uint16_t tc = cl >> 6;
                                uint32_t tl = cl & 0x3FU;
                                fp += 2;
                                if (tl == 0x3FU) {
                                    if (fp + 4 > flen) break;
                                    memcpy(&tl, fbuf + fp, 4);
                                    fp += 4;
                                }
                                if (tl > flen - fp) break;
                                if (tc == 0) break;
                                if (tc == 1000) {
                                    if (gfx_buf_has_word_ci(fbuf + fp, tl, "font") ||
                                        gfx_buf_has_word_ci(fbuf + fp, tl, "efigs")) {
                                        matched = 1;
                                        break;
                                    }
                                } else if ((tc == 1005 || tc == 75) && tl > 50000U) {
                                    matched = 1;
                                    break;
                                }
                                fp += tl;
                            }
                        }
                        free(fbuf);
                    }
                }

                if (matched && flen > best_size) {
                    best_size = flen;
                    best_va = cand_va;
                }
            }

            if (to_rd < SCAN_CHUNK) break;
            off += SCAN_CHUNK - 16U;
        }
    }

    free(scan_buf);
    free(vmbuf);
    if (out_va) *out_va = best_va;
    if (out_size) *out_size = best_size;
    if (out_gfx_count) *out_gfx_count = gfx_count;
    return (best_va != 0 && best_size > 0) ? 0 : -1;
}

/* ---- Auto-Hook (Universal Early-Boot): non-blocking 5ms tick, no SYNAPSE_ARENA_TEST round-trip ---- */
static pid_t g_ah_pid = -1;        /* pid currently being processed */
static pid_t g_ah_done_pid = -1;   /* pid already hooked (or given up) */
static int g_ah_tries = 0;
static int g_ah_hook_pending = 0;
static uint64_t g_ah_next_ms = 0;
/* 0 idle/no game, 1 wait proc ready, 2 wait eboot layout, 3 text not readable, 4 arena retry,
 * 5 hook sent, 6 hooked, 7 gave up (40 retries) */
static int g_ah_state = 0;
static const char *autohook_state_name(int st) {
    switch (st) {
        case 0: return "idle";
        case 1: return "wait_proc_ready";
        case 2: return "wait_eboot_layout";
        case 3: return "prologue_mismatch";
        case 4: return "arena_retry";
        case 5: return "hook_sent";
        case 6: return "hooked";
        case 7: return "gave_up";
    }
    return "unknown";
}

static int autohook_next_cmd(char *out, size_t out_sz) {
    uint64_t now = arabi_mono_ms();
    if (now < g_ah_next_ms) return 0;
    g_ah_next_ms = now + 1000;
    char found_tid[16] = "";
    pid_t pid = afr_find_game_pid("", found_tid, sizeof(found_tid));
    if (pid <= 0) { g_ah_pid = -1; g_ah_tries = 0; g_ah_hook_pending = 0; g_ah_state = 0; if (g_ah_done_pid > 0) g_ah_done_pid = -1; return 0; }
    if (pid == g_ah_done_pid) return 0;
    if (pid != g_ah_pid) { g_ah_pid = pid; g_ah_tries = 0; g_ah_hook_pending = 0; }
    int is_rdr2 = (strcmp(found_tid, "CUSA03041") == 0 ||
                   strcmp(found_tid, "CUSA08519") == 0 ||
                   strcmp(found_tid, "CUSA08568") == 0 ||
                   strcmp(found_tid, "CUSA08511") == 0);
    if (!is_rdr2) {
        g_ah_done_pid = pid;
        g_ah_state = 6;
        return 0;
    }
    if (found_tid[0]) {
        char afr_dir[MAX_PATH_LEN];
        snprintf(afr_dir, sizeof(afr_dir), "/data/arabi_afr/%s", found_tid);
        AfrPair tmp_pairs[1];
        int has_afr = 0;
        afr_collect_pairs(afr_dir, "", tmp_pairs, &has_afr, 1);
        if (has_afr > 0) {
            /* Arabi AFR v2 manages this title; skip legacy SYNAPSE_RDR2_HOOK to avoid slack/GOT conflict & bridge stall */
            g_ah_done_pid = pid;
            g_ah_state = 6;
            return 0;
        }
    }
    if (g_rdr2_hook.active && g_rdr2_hook.pid == pid) {
        g_ah_done_pid = pid;
        g_ah_state = 6;
        return 0;
    }
    char rerr[192] = "";
    if (!synapse_is_proc_eboot_ready(pid, rerr, sizeof(rerr))) { g_ah_state = 1; return 0; }
    uint64_t mapbase = 0, first_vaddr = 0;
    int from_file = 0;
    Elf64_Ehdr ehdr;
    Elf64_Phdr phdrs[64];
    char emsg[256] = "";
    if (synapse_find_eboot_layout(pid, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, emsg, sizeof(emsg)) != 0) { g_ah_state = 2; return 0; }
    uint8_t eh4[4] = {0};
    if (mdbg_copyout(pid, (intptr_t)mapbase, eh4, 4) != 0) { g_ah_state = 3; return 0; }
    if (g_ah_tries >= 40) { g_ah_done_pid = pid; g_ah_state = 7; return 0; }
    g_ah_tries++;
    g_ah_hook_pending = 1;
    g_ah_state = 5;
    snprintf(out, out_sz, "{\"cmd\":\"SYNAPSE_RDR2_HOOK\",\"title_id\":\"%s\",\"mode\":0}", found_tid);
    return 1;
}

static void autohook_consume(int sink_rd) {
    char buf[2048];
    size_t n = 0;
    ssize_t r;
    while ((r = recv(sink_rd, buf + n, sizeof(buf) - 1 - n, MSG_DONTWAIT)) > 0) {
        n += (size_t)r;
        if (n >= sizeof(buf) - 1) { n = 0; }
    }
    buf[n] = '\0';
    if (g_ah_hook_pending) {
        g_ah_hook_pending = 0;
        if (strstr(buf, "\"ok\":true")) { g_ah_done_pid = g_ah_pid; g_ah_state = 6; }
        else if (g_ah_tries >= 40) { g_ah_done_pid = g_ah_pid; g_ah_state = 7; }
        else { g_ah_state = 4; g_ah_next_ms = arabi_mono_ms() + 5; }
    }
}

/* ---- Self-contained SHA-256 & Atomic Staging/Rollback Transaction Helpers ---- */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} ArabiSha256Ctx;

static const uint32_t ARABI_SHA256_K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define SHA_ROTR(a,b) (((a) >> (b)) | ((a) << (32 - (b))))

static void sha256_transform(ArabiSha256Ctx *ctx, const uint8_t data[64]) {
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4)
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1] << 16) |
               ((uint32_t)data[j + 2] << 8) | ((uint32_t)data[j + 3]);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = SHA_ROTR(m[i - 15], 7) ^ SHA_ROTR(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = SHA_ROTR(m[i - 2], 17) ^ SHA_ROTR(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = SHA_ROTR(e, 6) ^ SHA_ROTR(e, 11) ^ SHA_ROTR(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + ARABI_SHA256_K[i] + m[i];
        uint32_t S0 = SHA_ROTR(a, 2) ^ SHA_ROTR(a, 13) ^ SHA_ROTR(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(ArabiSha256Ctx *ctx) {
    ctx->datalen = 0; ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
}

static void sha256_update(ArabiSha256Ctx *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void sha256_final(ArabiSha256Ctx *ctx, uint8_t hash[32]) {
    size_t i = ctx->datalen;
    if (ctx->datalen < 56) {
        ctx->data[i++] = 0x80;
        while (i < 56) ctx->data[i++] = 0x00;
    } else {
        ctx->data[i++] = 0x80;
        while (i < 64) ctx->data[i++] = 0x00;
        sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56);
    }
    ctx->bitlen += (uint64_t)ctx->datalen * 8ULL;
    for (int b = 0; b < 8; ++b) {
        ctx->data[63 - b] = (uint8_t)((ctx->bitlen >> (b * 8)) & 0xFFU);
    }
    sha256_transform(ctx, ctx->data);
    for (int w = 0; w < 8; ++w) {
        hash[w * 4 + 0] = (uint8_t)((ctx->state[w] >> 24) & 0xFFU);
        hash[w * 4 + 1] = (uint8_t)((ctx->state[w] >> 16) & 0xFFU);
        hash[w * 4 + 2] = (uint8_t)((ctx->state[w] >> 8) & 0xFFU);
        hash[w * 4 + 3] = (uint8_t)(ctx->state[w] & 0xFFU);
    }
}

static int sha256_file(const char *path, char hex_out[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) {
        close(fd);
        return -1;
    }
    ArabiSha256Ctx ctx;
    sha256_init(&ctx);
    ssize_t n;
    while ((n = read(fd, buf, 65536)) > 0) {
        sha256_update(&ctx, buf, (size_t)n);
    }
    free(buf);
    close(fd);
    if (n < 0) return -1;
    uint8_t digest[32];
    sha256_final(&ctx, digest);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex_out[i * 2] = hx[(digest[i] >> 4) & 0xF];
        hex_out[i * 2 + 1] = hx[digest[i] & 0xF];
    }
    hex_out[64] = '\0';
    return 0;
}

/* ---- BearSSL Direct IPv4 HTTPS Client (#124 — Zero PS5 DNS, Zero IPv6, Zero Stack Buffers) ---- */
typedef struct {
    const br_x509_class *vtable;
    br_x509_decoder_context dc;
    int first_cert_done;
} ArabiX509NoVerify;

static void arabi_x509_start_chain(const br_x509_class **ctx, const char *server_name) {
    ArabiX509NoVerify *xc = (ArabiX509NoVerify *)ctx;
    (void)server_name;
    br_x509_decoder_init(&xc->dc, 0, 0);
    xc->first_cert_done = 0;
}

static void arabi_x509_start_cert(const br_x509_class **ctx, uint32_t length) {
    (void)ctx;
    (void)length;
}

static void arabi_x509_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
    ArabiX509NoVerify *xc = (ArabiX509NoVerify *)ctx;
    if (!xc->first_cert_done) {
        br_x509_decoder_push(&xc->dc, buf, len);
    }
}

static void arabi_x509_end_cert(const br_x509_class **ctx) {
    ArabiX509NoVerify *xc = (ArabiX509NoVerify *)ctx;
    xc->first_cert_done = 1;
}

static unsigned arabi_x509_end_chain(const br_x509_class **ctx) {
    ArabiX509NoVerify *xc = (ArabiX509NoVerify *)ctx;
    return br_x509_decoder_get_pkey(&xc->dc) ? 0U : BR_ERR_X509_EMPTY_CHAIN;
}

static const br_x509_pkey *arabi_x509_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
    const ArabiX509NoVerify *xc = (const ArabiX509NoVerify *)ctx;
    if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
    return br_x509_decoder_get_pkey((br_x509_decoder_context *)&xc->dc);
}

static const br_x509_class g_arabi_x509_vtable = {
    sizeof(ArabiX509NoVerify),
    arabi_x509_start_chain,
    arabi_x509_start_cert,
    arabi_x509_append,
    arabi_x509_end_cert,
    arabi_x509_end_chain,
    arabi_x509_get_pkey,
};

static void arabi_fill_entropy(unsigned char out[32]) {
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        while (got < 32) {
            ssize_t n = read(fd, out + got, 32 - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        close(fd);
    }
    if (got < 32) {
        static uint64_t s_ent_ctr = 0x9e3779b97f4a7c15ULL;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t v = ((uint64_t)ts.tv_sec * 1000000003ULL) ^ (uint64_t)ts.tv_nsec ^
                     ((uint64_t)getpid() << 17) ^ (uint64_t)(uintptr_t)&ts ^ (++s_ent_ctr);
        while (got < 32) {
            v ^= v << 13;
            v ^= v >> 7;
            v ^= v << 17;
            out[got++] = (unsigned char)(v & 0xFFU);
        }
    }
}

typedef struct {
    int sock;
    int io_timeout_ms;
    uint64_t deadline_ms;
    int last_errno;
    unsigned long long tx_bytes;
    unsigned long long rx_bytes;
    br_ssl_client_context *cc;
    br_x509_minimal_context *dummy_xc;
    ArabiX509NoVerify *noverify_xc;
    unsigned char *iobuf;
    br_sslio_context *ioc;
} ArabiTlsConn;

static int arabi_br_calc_wait_ms(const ArabiTlsConn *tc) {
    int wait_ms = (tc->io_timeout_ms > 0) ? tc->io_timeout_ms : 20000;
    if (tc->deadline_ms > 0) {
        uint64_t now = arabi_mono_ms();
        if (now >= tc->deadline_ms) return 0;
        uint64_t rem = tc->deadline_ms - now;
        if (rem < (uint64_t)wait_ms) wait_ms = (int)rem;
        if (wait_ms <= 0) wait_ms = 1;
    }
    return wait_ms;
}

static int arabi_br_sock_read(void *ctx, unsigned char *buf, size_t len) {
    ArabiTlsConn *tc = (ArabiTlsConn *)ctx;
    for (;;) {
        int wait_ms = arabi_br_calc_wait_ms(tc);
        if (wait_ms <= 0) {
            tc->last_errno = ETIMEDOUT;
            return -1;
        }
        int w = wait_fd(tc->sock, POLLIN, wait_ms);
        if (w == 0) {
            tc->last_errno = ETIMEDOUT;
            return -1;
        }
        if (w < 0) {
            tc->last_errno = errno ? errno : EIO;
            return -1;
        }
        ssize_t n = recv(tc->sock, buf, len, 0);
        if (n > 0) {
            tc->rx_bytes += (unsigned long long)n;
            return (int)n;
        }
        if (n == 0) {
            tc->last_errno = 0;
            return -1;
        }
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        tc->last_errno = errno;
        return -1;
    }
}

static int arabi_br_sock_write(void *ctx, const unsigned char *buf, size_t len) {
    ArabiTlsConn *tc = (ArabiTlsConn *)ctx;
    for (;;) {
        int wait_ms = arabi_br_calc_wait_ms(tc);
        if (wait_ms <= 0) {
            tc->last_errno = ETIMEDOUT;
            return -1;
        }
        int w = wait_fd(tc->sock, POLLOUT, wait_ms);
        if (w == 0) {
            tc->last_errno = ETIMEDOUT;
            return -1;
        }
        if (w < 0) {
            tc->last_errno = errno ? errno : EIO;
            return -1;
        }
        ssize_t n = send(tc->sock, buf, len, MSG_NOSIGNAL);
        if (n > 0) {
            tc->tx_bytes += (unsigned long long)n;
            return (int)n;
        }
        if (n == 0) {
            tc->last_errno = EPIPE;
            return -1;
        }
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        tc->last_errno = errno;
        return -1;
    }
}

static int arabi_tcp_connect_ipv4(const char *ip_str, int port, int timeout_ms, char *err_out, size_t err_sz) {
    if (!ip_str || !ip_str[0] || port <= 0 || port > 65535) {
        if (err_out) snprintf(err_out, err_sz, "invalid ipv4/port");
        return -1;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (!inet_aton(ip_str, &sa.sin_addr)) {
        if (err_out) snprintf(err_out, err_sz, "resolved_ip not IPv4: %s", ip_str);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        if (err_out) snprintf(err_out, err_sz, "socket failed errno=%d", errno);
        return -1;
    }
#ifdef TCP_NODELAY
    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#endif
    const int buf_tries[3] = {1024 * 1024, 512 * 1024, 256 * 1024};
    for (int bi = 0; bi < 3; bi++) {
        int sz = buf_tries[bi];
        if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0) break;
    }
    for (int bi = 0; bi < 3; bi++) {
        int sz = buf_tries[bi];
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0) break;
    }
    struct timeval tv = { .tv_sec = 20, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect_with_timeout(fd, (struct sockaddr *)&sa, sizeof(sa), timeout_ms) != 0) {
        int e = errno;
        close(fd);
        if (err_out) snprintf(err_out, err_sz, "ipv4 connect %s:%d failed errno=%d", ip_str, port, e);
        return -1;
    }
    return fd;
}

static void arabi_parse_url_fallback(const char *url, char *host, size_t hsz, int *port_io, char *path, size_t psz) {
    if (!url || !url[0]) return;
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0) {
        p += 8;
        if (*port_io <= 0) *port_io = 443;
    } else if (strncmp(p, "http://", 7) == 0) {
        p += 7;
        if (*port_io <= 0) *port_io = 80;
    }
    const char *slash = strchr(p, '/');
    size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
    if (!host[0] && hlen > 0 && hlen < hsz) {
        const char *colon = (const char *)memchr(p, ':', hlen);
        if (colon) {
            size_t only_h = (size_t)(colon - p);
            if (only_h < hsz) {
                memcpy(host, p, only_h);
                host[only_h] = '\0';
            }
            int parsed_p = atoi(colon + 1);
            if (parsed_p > 0 && parsed_p <= 65535) *port_io = parsed_p;
        } else {
            memcpy(host, p, hlen);
            host[hlen] = '\0';
        }
    }
    if (!path[0]) {
        snprintf(path, psz, "%s", slash ? slash : "/");
    }
}

static int arabi_ascii_casecmp_n(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
    }
    return 0;
}

static int arabi_http_read_headers(
    br_sslio_context *ioc,
    char *hdr_buf,
    size_t hdr_cap,
    int *status_out,
    long long *content_len_out,
    int *chunked_out
) {
    size_t used = 0;
    *status_out = 0;
    *content_len_out = -1;
    *chunked_out = 0;
    while (used + 1 < hdr_cap) {
        unsigned char ch = 0;
        if (br_sslio_read(ioc, &ch, 1) != 1) {
            return -1;
        }
        hdr_buf[used++] = (char)ch;
        if (used >= 4 &&
            hdr_buf[used - 4] == '\r' && hdr_buf[used - 3] == '\n' &&
            hdr_buf[used - 2] == '\r' && hdr_buf[used - 1] == '\n') {
            break;
        }
    }
    hdr_buf[used] = '\0';
    if (used < 12 || strncmp(hdr_buf, "HTTP/", 5) != 0) return -1;
    const char *sp = strchr(hdr_buf, ' ');
    if (!sp) return -1;
    *status_out = atoi(sp + 1);

    const char *ln = strstr(hdr_buf, "\r\n");
    while (ln && ln[2] != '\0') {
        ln += 2;
        if (ln[0] == '\r' && ln[1] == '\n') break;
        const char *eol = strstr(ln, "\r\n");
        size_t llen = eol ? (size_t)(eol - ln) : strlen(ln);
        if (llen > 15 && arabi_ascii_casecmp_n(ln, "Content-Length:", 15) == 0) {
            const char *v = ln + 15;
            while (*v == ' ' || *v == '\t') v++;
            *content_len_out = atoll(v);
        } else if (llen > 18 && arabi_ascii_casecmp_n(ln, "Transfer-Encoding:", 18) == 0) {
            if (strstr(ln + 18, "chunked") != NULL || strstr(ln + 18, "CHUNKED") != NULL) {
                *chunked_out = 1;
            }
        }
        ln = eol;
    }
    return 0;
}

static int arabi_br_read_line(br_sslio_context *ioc, char *line, size_t cap) {
    size_t i = 0;
    while (i + 1 < cap) {
        unsigned char c = 0;
        if (br_sslio_read(ioc, &c, 1) != 1) return -1;
        line[i++] = (char)c;
        if (c == '\n') break;
    }
    line[i] = '\0';
    return (int)i;
}

static int arabi_http_stream_body_to_fd(
    br_sslio_context *ioc,
    int fd,
    long long base_off,
    long long content_len,
    int is_chunked,
    unsigned char *buf,
    size_t buf_sz,
    long long *got_out,
    char *err_out,
    size_t err_sz
) {
    long long got = 0;
    if (is_chunked) {
        char sz_line[128];
        for (;;) {
            if (arabi_br_read_line(ioc, sz_line, sizeof(sz_line)) <= 0) {
                if (err_out) snprintf(err_out, err_sz, "chunk size read failed");
                return -1;
            }
            unsigned long long clen = strtoull(sz_line, NULL, 16);
            if (clen == 0ULL) {
                /* Consume trailing CRLF */
                (void)arabi_br_read_line(ioc, sz_line, sizeof(sz_line));
                break;
            }
            unsigned long long rem = clen;
            while (rem > 0ULL) {
                size_t to_rd = (rem < (unsigned long long)buf_sz) ? (size_t)rem : buf_sz;
                int n = br_sslio_read(ioc, buf, to_rd);
                if (n <= 0) {
                    if (err_out) snprintf(err_out, err_sz, "chunk data read failed");
                    return -1;
                }
                if (pwrite_all(fd, buf, (size_t)n, (off_t)(base_off + got)) != 0) {
                    if (err_out) snprintf(err_out, err_sz, "pwrite tmp failed errno=%d", errno);
                    return -1;
                }
                got += n;
                rem -= (unsigned long long)n;
            }
            if (arabi_br_read_line(ioc, sz_line, sizeof(sz_line)) <= 0) {
                if (err_out) snprintf(err_out, err_sz, "chunk crlf read failed");
                return -1;
            }
        }
    } else if (content_len >= 0) {
        long long rem = content_len;
        while (rem > 0) {
            size_t to_rd = ((unsigned long long)rem < (unsigned long long)buf_sz) ? (size_t)rem : buf_sz;
            int n = br_sslio_read(ioc, buf, to_rd);
            if (n <= 0) {
                if (err_out) snprintf(err_out, err_sz, "body read short got=%lld exp=%lld", got, content_len);
                return -1;
            }
            if (pwrite_all(fd, buf, (size_t)n, (off_t)(base_off + got)) != 0) {
                if (err_out) snprintf(err_out, err_sz, "pwrite tmp failed errno=%d", errno);
                return -1;
            }
            got += n;
            rem -= n;
        }
    } else {
        for (;;) {
            int n = br_sslio_read(ioc, buf, buf_sz);
            if (n <= 0) break;
            if (pwrite_all(fd, buf, (size_t)n, (off_t)(base_off + got)) != 0) {
                if (err_out) snprintf(err_out, err_sz, "pwrite tmp failed errno=%d", errno);
                return -1;
            }
            got += n;
        }
    }
    *got_out = got;
    return 0;
}

static int arabi_tls_open(ArabiTlsConn *tc, const char *ip_str, const char *sni_host, int port, char *err_out, size_t err_sz) {
    memset(tc, 0, sizeof(*tc));
    tc->sock = -1;
    tc->io_timeout_ms = 20000;
    tc->deadline_ms = 0;
    tc->cc = (br_ssl_client_context *)calloc(1, sizeof(*tc->cc));
    tc->dummy_xc = (br_x509_minimal_context *)calloc(1, sizeof(*tc->dummy_xc));
    tc->noverify_xc = (ArabiX509NoVerify *)calloc(1, sizeof(*tc->noverify_xc));
    tc->iobuf = (unsigned char *)malloc(BR_SSL_BUFSIZE_BIDI);
    tc->ioc = (br_sslio_context *)calloc(1, sizeof(*tc->ioc));
    if (!tc->cc || !tc->dummy_xc || !tc->noverify_xc || !tc->iobuf || !tc->ioc) {
        if (err_out) snprintf(err_out, err_sz, "oom bearssl ctx");
        return -1;
    }
    tc->sock = arabi_tcp_connect_ipv4(ip_str, port, 15000, err_out, err_sz);
    if (tc->sock < 0) return -1;

    tc->noverify_xc->vtable = &g_arabi_x509_vtable;
    br_ssl_client_init_full(tc->cc, tc->dummy_xc, NULL, 0);
    br_ssl_engine_set_x509(&tc->cc->eng, &tc->noverify_xc->vtable);
    br_ssl_engine_set_buffer(&tc->cc->eng, tc->iobuf, BR_SSL_BUFSIZE_BIDI, 1);

    unsigned char seed[32];
    arabi_fill_entropy(seed);
    br_ssl_engine_inject_entropy(&tc->cc->eng, seed, sizeof(seed));

    if (!br_ssl_client_reset(tc->cc, sni_host, 0)) {
        if (err_out) snprintf(err_out, err_sz, "br_ssl_client_reset err=%d", br_ssl_engine_last_error(&tc->cc->eng));
        return -1;
    }
    br_sslio_init(tc->ioc, &tc->cc->eng, arabi_br_sock_read, tc, arabi_br_sock_write, tc);
    return 0;
}

static void arabi_tls_close(ArabiTlsConn *tc) {
    if (tc->ioc && tc->sock >= 0 && tc->cc && br_ssl_engine_last_error(&tc->cc->eng) == 0) {
        (void)br_sslio_close(tc->ioc);
    }
    if (tc->sock >= 0) {
        close(tc->sock);
        tc->sock = -1;
    }
    free(tc->ioc);
    free(tc->iobuf);
    free(tc->noverify_xc);
    free(tc->dummy_xc);
    free(tc->cc);
    memset(tc, 0, sizeof(*tc));
    tc->sock = -1;
}

static int eq_hex_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'F') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'F') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0');
}

/* ---- Offline Persistent Auto-Chain Helpers (#125 — Heap-Only Buffers, Zero Network Needed) ---- */
static int arabi_write_text_atomic(const char *path, const char *content) {
    if (!path || !content) return -1;
    char *tmp = (char *)malloc(MAX_PATH_LEN);
    if (!tmp) return -1;
    snprintf(tmp, MAX_PATH_LEN, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        free(tmp);
        return -1;
    }
    size_t len = strlen(content);
    int ok = (len == 0 || pwrite_all(fd, content, len, 0) == 0);
    if (ok) fsync(fd);
    close(fd);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

static int arabi_copy_file_atomic(const char *src, const char *dst, mode_t mode) {
    if (!src || !dst) return -1;
    char *tmp = (char *)malloc(MAX_PATH_LEN);
    unsigned char *buf = (unsigned char *)malloc(65536);
    if (!tmp || !buf) {
        free(tmp);
        free(buf);
        return -1;
    }
    snprintf(tmp, MAX_PATH_LEN, "%s.tmp", dst);
    int sfd = open(src, O_RDONLY);
    int dfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (sfd < 0 || dfd < 0) {
        if (sfd >= 0) close(sfd);
        if (dfd >= 0) { close(dfd); unlink(tmp); }
        free(tmp);
        free(buf);
        return -1;
    }
    int ok = 1;
    off_t off = 0;
    ssize_t nr;
    while ((nr = read(sfd, buf, 65536)) > 0) {
        if (pwrite_all(dfd, buf, (size_t)nr, off) != 0) {
            ok = 0;
            break;
        }
        off += nr;
    }
    if (nr < 0) ok = 0;
    if (ok) fsync(dfd);
    close(sfd);
    close(dfd);
    free(buf);
    if (!ok) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    chmod(tmp, mode);
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

static int arabi_verify_elf_file(const char *path, long long *size_out) {
    if (size_out) *size_out = 0;
    if (!path) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    unsigned char magic[4] = {0, 0, 0, 0};
    int ok = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
              st.st_size >= (off_t)ARABI_CHAIN_MIN_SIZE &&
              st.st_size <= (off_t)ARABI_CHAIN_MAX_SIZE &&
              read(fd, magic, 4) == 4 &&
              magic[0] == 0x7F && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');
    close(fd);
    if (ok && size_out) *size_out = (long long)st.st_size;
    return ok ? 0 : -1;
}

static int arabi_scan_elf_build_tag(const char *path, int *build_out) {
    if (build_out) *build_out = 0;
    const char *needle = "ARABI_HUB_BUILD_TAG:";
    const size_t nlen = strlen(needle);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char *buf = (unsigned char *)malloc(65536 + 64);
    if (!buf) {
        close(fd);
        return -1;
    }
    size_t carry = 0;
    ssize_t nr;
    int found_build = 0;
    while ((nr = read(fd, buf + carry, 65536)) > 0) {
        size_t total = carry + (size_t)nr;
        for (size_t i = 0; i + nlen < total; i++) {
            if (buf[i] == 'A' && memcmp(buf + i, needle, nlen) == 0) {
                size_t j = i + nlen;
                int val = 0;
                int digits = 0;
                while (j < total && buf[j] >= '0' && buf[j] <= '9' && digits < 8) {
                    val = val * 10 + (int)(buf[j] - '0');
                    j++;
                    digits++;
                }
                if (digits > 0 && val > 0) {
                    found_build = val;
                    break;
                }
            }
        }
        if (found_build > 0) break;
        carry = (total > 64) ? 64 : total;
        memmove(buf, buf + total - carry, carry);
    }
    free(buf);
    close(fd);
    if (found_build > 0 && build_out) *build_out = found_build;
    return (found_build > 0) ? 0 : -1;
}

static int arabi_chain_save_latest(const char *new_elf_path) {
    long long fsize = 0;
    if (arabi_verify_elf_file(new_elf_path, &fsize) != 0) return -1;
    char *sha = (char *)calloc(1, 65);
    char *meta = (char *)calloc(1, 512);
    if (!sha || !meta) {
        free(sha);
        free(meta);
        return -1;
    }
    if (sha256_file(new_elf_path, sha) != 0) {
        free(sha);
        free(meta);
        return -1;
    }
    int parsed_build = 0;
    (void)arabi_scan_elf_build_tag(new_elf_path, &parsed_build);
    /* Keep ARABI_BUILD_TAG referenced so linker never strips it */
    if (ARABI_BUILD_TAG[0] == '\0') {
        free(sha);
        free(meta);
        return -1;
    }
    if (arabi_copy_file_atomic(new_elf_path, ARABI_CHAIN_ELF_PATH, 0777) != 0) {
        free(sha);
        free(meta);
        return -1;
    }
    snprintf(meta, 512, "build=%d\nsize=%lld\nsha256=%s\n", parsed_build, fsize, sha);
    int rc = arabi_write_text_atomic(ARABI_CHAIN_META_PATH, meta);
    if (rc == 0) {
        (void)arabi_write_text_atomic(ARABI_CHAIN_TRIES_PATH, "0\n");
    }
    free(sha);
    free(meta);
    return rc;
}

static int arabi_chain_read_tries(void) {
    int fd = open(ARABI_CHAIN_TRIES_PATH, O_RDONLY);
    if (fd < 0) return 0;
    char *buf = (char *)calloc(1, 64);
    if (!buf) {
        close(fd);
        return 0;
    }
    ssize_t nr = read(fd, buf, 63);
    close(fd);
    int tries = (nr > 0) ? atoi(buf) : 0;
    free(buf);
    return (tries < 0) ? 0 : tries;
}

static void arabi_chain_reset_tries(void) {
    if (arabi_chain_read_tries() > 0) {
        (void)arabi_write_text_atomic(ARABI_CHAIN_TRIES_PATH, "0\n");
    }
}

static int arabi_chain_send_all_deadline(int fd, const unsigned char *buf, size_t len, uint64_t deadline_ms) {
    size_t sent = 0;
    while (sent < len) {
        uint64_t now = arabi_mono_ms();
        if (now >= deadline_ms) return -1;
        int rem = (int)(deadline_ms - now);
        if (rem <= 0) return -1;
        if (wait_fd(fd, POLLOUT, rem) <= 0) return -1;
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static void arabi_chain_try_boot_latest(void) {
    int mfd = open(ARABI_CHAIN_META_PATH, O_RDONLY);
    if (mfd < 0) return;
    char *meta = (char *)calloc(1, 512);
    char *exp_sha = (char *)calloc(1, 96);
    char *got_sha = (char *)calloc(1, 65);
    char *tries_s = (char *)calloc(1, 32);
    unsigned char *buf = NULL;
    if (!meta || !exp_sha || !got_sha || !tries_s) {
        close(mfd);
        free(meta); free(exp_sha); free(got_sha); free(tries_s);
        return;
    }
    ssize_t mr = read(mfd, meta, 511);
    close(mfd);
    if (mr <= 0) {
        free(meta); free(exp_sha); free(got_sha); free(tries_s);
        return;
    }

    int meta_build = 0;
    long long meta_size = 0;
    char *p = meta;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        if (strncmp(p, "build=", 6) == 0) meta_build = atoi(p + 6);
        else if (strncmp(p, "size=", 5) == 0) meta_size = atoll(p + 5);
        else if (strncmp(p, "sha256=", 7) == 0) {
            snprintf(exp_sha, 96, "%s", p + 7);
            size_t sl = strlen(exp_sha);
            while (sl > 0 && (exp_sha[sl - 1] == '\r' || exp_sha[sl - 1] == ' ')) exp_sha[--sl] = '\0';
        }
        if (!eol) break;
        p = eol + 1;
    }

    int tries = arabi_chain_read_tries();
    long long actual_size = 0;
    if (meta_build <= ARABI_HUB_BUILD ||
        meta_size < ARABI_CHAIN_MIN_SIZE || meta_size > ARABI_CHAIN_MAX_SIZE ||
        strlen(exp_sha) != 64 || tries >= 2 ||
        arabi_verify_elf_file(ARABI_CHAIN_ELF_PATH, &actual_size) != 0 ||
        actual_size != meta_size ||
        sha256_file(ARABI_CHAIN_ELF_PATH, got_sha) != 0 ||
        !eq_hex_ci(got_sha, exp_sha)) {
        free(meta); free(exp_sha); free(got_sha); free(tries_s);
        return;
    }

    snprintf(tries_s, 32, "%d\n", tries + 1);
    (void)arabi_write_text_atomic(ARABI_CHAIN_TRIES_PATH, tries_s);

    buf = (unsigned char *)malloc(65536);
    if (!buf) {
        free(meta); free(exp_sha); free(got_sha); free(tries_s);
        return;
    }

    /* Release singleton lock & PID file before sending to elfldr (9021) */
    hub_remove_pid_if_owner();
    hub_release_lock();

    int sent_ok = 0;
    int ldr = socket(AF_INET, SOCK_STREAM, 0);
    if (ldr >= 0) {
        struct timeval snd_tv = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(ldr, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
        struct sockaddr_in lsa;
        memset(&lsa, 0, sizeof(lsa));
        lsa.sin_family = AF_INET;
        lsa.sin_port = htons(9021);
        inet_pton(AF_INET, "127.0.0.1", &lsa.sin_addr);
        if (connect_with_timeout(ldr, (struct sockaddr *)&lsa, sizeof(lsa), 2000) == 0) {
            int efd = open(ARABI_CHAIN_ELF_PATH, O_RDONLY);
            if (efd >= 0) {
                uint64_t deadline = arabi_mono_ms() + 5000ULL;
                sent_ok = 1;
                ssize_t nr;
                long long total_sent = 0;
                while ((nr = read(efd, buf, 65536)) > 0) {
                    if (arabi_chain_send_all_deadline(ldr, buf, (size_t)nr, deadline) != 0) {
                        sent_ok = 0;
                        break;
                    }
                    total_sent += nr;
                }
                if (nr < 0 || total_sent != actual_size) sent_ok = 0;
                close(efd);
            }
        }
        close(ldr);
    }

    free(buf);
    free(meta);
    free(exp_sha);
    free(got_sha);
    free(tries_s);

    if (sent_ok) {
        _exit(0);
    }
    /* Handoff failed: reclaim lock & PID file and boot this build normally */
    (void)hub_try_acquire_lock();
    hub_write_pid_file();
}

static int tx_ensure_parent(const char *path, int is_afr) {
    char tmp[MAX_PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(tmp);
        if (is_afr) chmod(tmp, 0755);
    }
    return 0;
}

static int tx_commit_tree(
    const char *stage_dir, const char *dest_dir, const char *prev_dir,
    const char *rel_prefix, int is_afr, int *committed_out
) {
    DIR *d = opendir(stage_dir);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char s_path[MAX_PATH_LEN], d_path[MAX_PATH_LEN], p_path[MAX_PATH_LEN], rel[MAX_PATH_LEN];
        if (rel_prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, ent->d_name);
        else snprintf(rel, sizeof(rel), "%s", ent->d_name);
        snprintf(s_path, sizeof(s_path), "%s/%s", stage_dir, ent->d_name);
        snprintf(d_path, sizeof(d_path), "%s/%s", dest_dir, ent->d_name);
        snprintf(p_path, sizeof(p_path), "%s/%s", prev_dir, ent->d_name);

        if (is_blocked_protected_path(d_path) || is_blocked_protected_path(p_path)) {
            rc = -1;
            break;
        }

        struct stat st;
        if (lstat(s_path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            mkdir_p(d_path);
            if (is_afr) chmod(d_path, 0755);
            if (tx_commit_tree(s_path, d_path, p_path, rel, is_afr, committed_out) != 0) {
                rc = -1;
                break;
            }
            rmdir(s_path);
        } else if (S_ISREG(st.st_mode)) {
            struct stat dst_st;
            if (lstat(d_path, &dst_st) == 0 && S_ISREG(dst_st.st_mode)) {
                tx_ensure_parent(p_path, is_afr);
                if (rename(d_path, p_path) != 0) {
                    rc = -1;
                    break;
                }
            }
            tx_ensure_parent(d_path, is_afr);
            if (rename(s_path, d_path) != 0) {
                /* Restore previous file if commit failed */
                if (lstat(p_path, &dst_st) == 0) rename(p_path, d_path);
                rc = -1;
                break;
            }
            if (is_afr) chmod(d_path, 0644);
            if (committed_out) (*committed_out)++;
        }
    }
    closedir(d);
    return rc;
}

static int tx_rollback_tree(const char *prev_dir, const char *dest_dir, int is_afr, int *restored_out) {
    DIR *d = opendir(prev_dir);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char p_path[MAX_PATH_LEN], d_path[MAX_PATH_LEN];
        snprintf(p_path, sizeof(p_path), "%s/%s", prev_dir, ent->d_name);
        snprintf(d_path, sizeof(d_path), "%s/%s", dest_dir, ent->d_name);
        if (is_blocked_protected_path(d_path)) { rc = -1; break; }
        struct stat st;
        if (lstat(p_path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            mkdir_p(d_path);
            if (tx_rollback_tree(p_path, d_path, is_afr, restored_out) != 0) { rc = -1; break; }
            rmdir(p_path);
        } else if (S_ISREG(st.st_mode)) {
            tx_ensure_parent(d_path, is_afr);
            if (rename(p_path, d_path) != 0) { rc = -1; break; }
            if (is_afr) chmod(d_path, 0644);
            if (restored_out) (*restored_out)++;
        }
    }
    closedir(d);
    return rc;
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
#ifdef TCP_NODELAY
        int nodelay = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#endif
        const int buf_tries[3] = {1024 * 1024, 512 * 1024, 256 * 1024};
        for (int bi = 0; bi < 3; bi++) {
            int sz = buf_tries[bi];
            if (setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0) break;
        }
        for (int bi = 0; bi < 3; bi++) {
            int sz = buf_tries[bi];
            if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0) break;
        }
        struct timeval rcv_tv = { .tv_sec = 25, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
        struct timeval snd_tv = { .tv_sec = 25, .tv_usec = 0 };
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

        char hello[512];
        pthread_mutex_lock(&g_afr_lock);
        snprintf(hello, sizeof(hello),
                 "{\"title_id\":\"%s\",\"ip\":\"ps5\",\"version\":\"%s\",\"build\":%d,\"hub_pid\":%d,"
                 "\"priv_ok\":%s,\"uid\":%d,\"euid\":%d,\"data_ok\":%s,\"pfsmnt_ok\":%s,\"kern_ok\":%s}\n",
                 g_active_title, ARABI_HUB_VERSION, ARABI_HUB_BUILD, (int)getpid(),
                 (g_priv_euid == 0 && g_priv_data_ok && g_priv_kern_ok) ? "true" : "false",
                 g_priv_uid, g_priv_euid,
                 g_priv_data_ok ? "true" : "false",
                 g_priv_pfsmnt_ok ? "true" : "false",
                 g_priv_kern_ok ? "true" : "false");
        pthread_mutex_unlock(&g_afr_lock);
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
        int synth = 0, real_sock = sock, sink[2] = {-1, -1};
        uint64_t last_idle_ms = 0;
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sink) != 0) { sink[0] = sink[1] = -1; }
        while (g_bridge_running) {
            if (synth) { sock = real_sock; synth = 0; autohook_consume(sink[1]); }
            struct pollfd pfd;
            pfd.fd = sock;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int poll_ms = (g_ah_state != 6) ? 5 : 25;
            int prc = poll(&pfd, 1, poll_ms);
            if (prc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (prc == 0) {
                if (sink[0] >= 0 && autohook_next_cmd(line, sizeof(line))) {
                    synth = 1;
                    sock = sink[0];
                    goto dispatch_cmd;
                }
                uint64_t idle_int_ms = (strcmp(g_active_title, "IDLE") == 0) ? 50ULL : 2000ULL;
                if (arabi_mono_ms() - last_idle_ms < idle_int_ms) continue;
                last_idle_ms = arabi_mono_ms();
                /* Periodic check while idle: detect game launch/exit/switch within 2s */
                char cur_title[64] = "", cur_app0[MAX_PATH_LEN] = "";
                if (!detect_running_game(cur_title, sizeof(cur_title), cur_app0, sizeof(cur_app0))) {
                    snprintf(cur_title, sizeof(cur_title), "IDLE");
                    synapse_note_seen_pid(-1, NULL);
                } else {
                    pid_t spid = afr_find_game_pid(cur_title, NULL, 0);
                    synapse_note_seen_pid(spid, NULL);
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

            dispatch_cmd: ;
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
                char pong[128];
                snprintf(pong, sizeof(pong),
                         "{\"ok\":true,\"version\":\"%s\",\"build\":%d}\n",
                         ARABI_HUB_VERSION, ARABI_HUB_BUILD);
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
                char tid[64] = "", rel[MAX_PATH_LEN] = "", target_kind[32] = "", tx_id[64] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                json_get_str(line, "path", rel, sizeof(rel));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                json_get_str(line, "tx_id", tx_id, sizeof(tx_id));
                long long off = json_get_ll(line, "offset", 0);
                long long blen = json_get_ll(line, "bin_len", 0);
                long long is_final = json_get_ll(line, "final", 0);
                if (blen < 0) blen = 0;
                if (blen > CHUNK_BUF_SIZE) blen = CHUNK_BUF_SIZE;

                const char *p_rel = rel;
                while (*p_rel == '/') p_rel++;
                char root_dir[128] = "";
                char final_path[MAX_PATH_LEN] = "", tmp_path[MAX_PATH_LEN] = "", parent_dir[MAX_PATH_LEN] = "";
                int tx_ok = (!tx_id[0] || is_safe_name(tx_id));
                int valid = tx_ok && is_safe_name(tid) && is_safe_rel_path(p_rel) && off >= 0 &&
                            !is_blocked_protected_path(rel) &&
                            resolve_target_root(target_kind, root_dir, sizeof(root_dir));
                if (valid) {
                    if (tx_id[0]) {
                        snprintf(final_path, sizeof(final_path), "%s/%s/.staging_%s/%s", root_dir, tid, tx_id, p_rel);
                    } else {
                        snprintf(final_path, sizeof(final_path), "%s/%s/%s", root_dir, tid, p_rel);
                    }
                    if (is_blocked_protected_path(final_path)) {
                        valid = 0;
                    }
                    size_t rlen = strlen(root_dir);
                    if (!valid || strncmp(final_path, root_dir, rlen) != 0 || final_path[rlen] != '/') {
                        valid = 0;
                    } else {
                        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
                        if (off == 0 || is_final) {
                            snprintf(parent_dir, sizeof(parent_dir), "%s", final_path);
                            char *slash = strrchr(parent_dir, '/');
                            if (slash) { *slash = '\0'; mkdir_p(parent_dir); }
                            if (strcmp(target_kind, "afr") == 0) {
                                char tid_dir[MAX_PATH_LEN];
                                chmod(root_dir, 0755);
                                snprintf(tid_dir, sizeof(tid_dir), "%s/%s", root_dir, tid);
                                chmod(tid_dir, 0755);
                                for (char *p = parent_dir + strlen(tid_dir); *p; p++) {
                                    if (*p == '/') {
                                        *p = '\0';
                                        chmod(parent_dir, 0755);
                                        *p = '/';
                                    }
                                }
                                chmod(parent_dir, 0755);
                            }
                        }
                    }
                }

                if (blen > 0 && recv_exact(sock, io_buf, (size_t)blen) != 0) {
                    /* Preserve .tmp on transient network disconnect so PUSH can resume cleanly (#123). */
                    break;
                }

                int ok = 0;
                int saved_errno = 0;
                long long written_size = 0;
                char sha_hex[65] = "";
                if (valid) {
                    int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
                    int fd = open(tmp_path, flags, 0666);
                    if (fd >= 0) {
                        if (blen == 0 || pwrite_all(fd, io_buf, (size_t)blen, (off_t)off) == 0) {
                            ok = 1;
                            written_size = off + blen;
                        } else {
                            saved_errno = errno;
                        }
                        close(fd);
                    } else {
                        saved_errno = errno;
                    }
                    if (!ok) {
                        unlink(tmp_path);
                    } else if (is_final) {
                        if (rename(tmp_path, final_path) != 0) {
                            saved_errno = errno;
                            ok = 0;
                            unlink(tmp_path);
                        } else {
                            struct stat st;
                            if (stat(final_path, &st) == 0) {
                                written_size = (long long)st.st_size;
                                if (strcmp(target_kind, "afr") == 0) {
                                    chmod(final_path, 0644);
                                    if (!tx_id[0]) afr_wd_note_deploy(tid);
                                }
                                if (sha256_file(final_path, sha_hex) != 0) {
                                    sha_hex[0] = '\0';
                                }
                            } else {
                                saved_errno = errno;
                                ok = 0;
                            }
                        }
                    }
                } else {
                    saved_errno = is_blocked_protected_path(rel) ? EACCES : EINVAL;
                }
                char resp[640];
                if (ok) {
                    if (sha_hex[0]) {
                        snprintf(resp, sizeof(resp), "{\"ok\":true,\"written_size\":%lld,\"sha256\":\"%s\"}\n",
                                 written_size, sha_hex);
                    } else {
                        snprintf(resp, sizeof(resp), "{\"ok\":true,\"written_size\":%lld}\n", written_size);
                    }
                } else {
                    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"write failed (errno=%d: %s)\"}\n",
                             saved_errno, strerror(saved_errno));
                }
                send_all(sock, resp, strlen(resp));
            } else if (strcmp(cmd, "COMMIT_TX") == 0) {
                char tid[64] = "", target_kind[32] = "", tx_id[64] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                json_get_str(line, "tx_id", tx_id, sizeof(tx_id));
                char root_dir[128] = "";
                if (!is_safe_name(tid) || !is_safe_name(tx_id) || !resolve_target_root(target_kind, root_dir, sizeof(root_dir))) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid COMMIT_TX args\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char dest_dir[MAX_PATH_LEN], stage_dir[MAX_PATH_LEN], prev_dir[MAX_PATH_LEN];
                    snprintf(dest_dir, sizeof(dest_dir), "%s/%s", root_dir, tid);
                    snprintf(stage_dir, sizeof(stage_dir), "%s/%s/.staging_%s", root_dir, tid, tx_id);
                    snprintf(prev_dir, sizeof(prev_dir), "%s/%s/.prev_%s", root_dir, tid, tx_id);
                    int is_afr = (strcmp(target_kind, "afr") == 0);
                    int committed = 0;
                    if (tx_commit_tree(stage_dir, dest_dir, prev_dir, "", is_afr, &committed) == 0) {
                        rmdir(stage_dir);
                        if (is_afr) afr_wd_note_deploy(tid);
                        char resp[256];
                        snprintf(resp, sizeof(resp), "{\"ok\":true,\"tx_id\":\"%s\",\"committed\":%d}\n", tx_id, committed);
                        send_all(sock, resp, strlen(resp));
                    } else {
                        int dummy = 0;
                        tx_rollback_tree(prev_dir, dest_dir, is_afr, &dummy);
                        const char *err = "{\"ok\":false,\"error\":\"COMMIT_TX failed and rolled back\"}\n";
                        send_all(sock, err, strlen(err));
                    }
                }
            } else if (strcmp(cmd, "ROLLBACK_TX") == 0) {
                char tid[64] = "", target_kind[32] = "", tx_id[64] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                json_get_str(line, "tx_id", tx_id, sizeof(tx_id));
                char root_dir[128] = "";
                if (!is_safe_name(tid) || !is_safe_name(tx_id) || !resolve_target_root(target_kind, root_dir, sizeof(root_dir))) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid ROLLBACK_TX args\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char dest_dir[MAX_PATH_LEN], prev_dir[MAX_PATH_LEN];
                    snprintf(dest_dir, sizeof(dest_dir), "%s/%s", root_dir, tid);
                    snprintf(prev_dir, sizeof(prev_dir), "%s/%s/.prev_%s", root_dir, tid, tx_id);
                    int is_afr = (strcmp(target_kind, "afr") == 0);
                    int restored = 0;
                    if (tx_rollback_tree(prev_dir, dest_dir, is_afr, &restored) == 0) {
                        rmdir(prev_dir);
                        char resp[256];
                        snprintf(resp, sizeof(resp), "{\"ok\":true,\"tx_id\":\"%s\",\"restored\":%d}\n", tx_id, restored);
                        send_all(sock, resp, strlen(resp));
                    } else {
                        const char *err = "{\"ok\":false,\"error\":\"ROLLBACK_TX failed\"}\n";
                        send_all(sock, err, strlen(err));
                    }
                }
            } else if (strcmp(cmd, "AFR_WATCHDOG_CLEAR") == 0) {
                char tid[64] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                afr_wd_clear(tid);
                unlink(AFR_ATTEMPT_LOCK);
                g_afr_auto_disabled = 0;
                const char *ok_resp = "{\"ok\":true}\n";
                send_all(sock, ok_resp, strlen(ok_resp));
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
                } else if (!is_safe_rel_path(p_rel) || is_blocked_protected_path(rel)) {
                    const char *err = "{\"ok\":false,\"error\":\"unsafe or protected path\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    char target[MAX_PATH_LEN];
                    snprintf(target, sizeof(target), "%s/%s/%s", root_dir, tid, p_rel);
                    size_t rlen = strlen(root_dir);
                    int ok = 0;
                    if (!is_blocked_protected_path(target) &&
                        strncmp(target, root_dir, rlen) == 0 && target[rlen] == '/') {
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
                        if (blen == 0 || pwrite_all(fd, io_buf, (size_t)blen, (off_t)off) == 0) ok = 1;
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
            } else if (strcmp(cmd, "HTTP_PULL") == 0) {
                char *url = (char *)calloc(1, MAX_PATH_LEN);
                char *resolved_ip = (char *)calloc(1, 64);
                char *host = (char *)calloc(1, 256);
                char *req_path = (char *)calloc(1, MAX_PATH_LEN);
                char *token = (char *)calloc(1, 256);
                char *tid = (char *)calloc(1, 64);
                char *rel = (char *)calloc(1, MAX_PATH_LEN);
                char *target_kind = (char *)calloc(1, 32);
                char *exp_sha = (char *)calloc(1, 96);
                char *root_dir = (char *)calloc(1, 128);
                char *final_path = (char *)calloc(1, MAX_PATH_LEN);
                char *tmp_path = (char *)calloc(1, MAX_PATH_LEN);
                char *parent_dir = (char *)calloc(1, MAX_PATH_LEN);
                char *req_hdr = (char *)calloc(1, 2048);
                char *hdr_buf = (char *)calloc(1, 16384);
                char *err_msg = (char *)calloc(1, 320);
                char *resp = (char *)calloc(1, 768);
                unsigned char *hbuf = (unsigned char *)malloc(64 * 1024);
                ArabiTlsConn tc;
                memset(&tc, 0, sizeof(tc));
                tc.sock = -1;
                int fd = -1;

                if (!url || !resolved_ip || !host || !req_path || !token || !tid || !rel ||
                    !target_kind || !exp_sha || !root_dir || !final_path || !tmp_path ||
                    !parent_dir || !req_hdr || !hdr_buf || !err_msg || !resp || !hbuf) {
                    const char *oom = "{\"ok\":false,\"error\":\"oom http_pull\"}\n";
                    send_all(sock, oom, strlen(oom));
                } else {
                    json_get_str(line, "url", url, MAX_PATH_LEN);
                    json_get_str(line, "resolved_ip", resolved_ip, 64);
                    json_get_str(line, "host", host, 256);
                    json_get_str(line, "http_path", req_path, MAX_PATH_LEN);
                    json_get_str(line, "token", token, 256);
                    json_get_str(line, "title_id", tid, 64);
                    json_get_str(line, "path", rel, MAX_PATH_LEN);
                    json_get_str(line, "target", target_kind, 32);
                    json_get_str(line, "expected_sha256", exp_sha, 96);
                    int port = (int)json_get_ll(line, "port", 443);
                    long long off = json_get_ll(line, "offset", 0);
                    long long req_len = json_get_ll(line, "length", 16LL * 1024 * 1024);
                    long long is_final = json_get_ll(line, "final", 0);
                    long long exp_size = json_get_ll(line, "expected_size", 0);
                    if (req_len <= 0 || req_len > 32LL * 1024 * 1024) req_len = 16LL * 1024 * 1024;
                    arabi_parse_url_fallback(url, host, 256, &port, req_path, MAX_PATH_LEN);

                    const char *p_rel = rel;
                    while (*p_rel == '/') p_rel++;
                    int valid = resolved_ip[0] && host[0] && req_path[0] && port > 0 && port <= 65535 &&
                                is_safe_name(tid) && is_safe_rel_path(p_rel) &&
                                off >= 0 && !is_blocked_protected_path(rel) &&
                                resolve_target_root(target_kind, root_dir, 128);
                    int ok = 0;
                    int http_status = 0;
                    long long got_total = 0;
                    long long file_size = 0;
                    char sha_hex[65] = "";

                    if (!valid) {
                        snprintf(err_msg, 320, "invalid HTTP_PULL args (ip=%s host=%s port=%d)", resolved_ip, host, port);
                    } else if (arabi_tls_open(&tc, resolved_ip, host, port, err_msg, 320) != 0) {
                        /* err_msg populated */
                    } else {
                        snprintf(final_path, MAX_PATH_LEN, "%s/%s/%s", root_dir, tid, p_rel);
                        snprintf(tmp_path, MAX_PATH_LEN, "%s.tmp", final_path);
                        if (off == 0 || is_final) {
                            snprintf(parent_dir, MAX_PATH_LEN, "%s", final_path);
                            char *slash = strrchr(parent_dir, '/');
                            if (slash) { *slash = '\0'; mkdir_p(parent_dir); }
                            if (strcmp(target_kind, "afr") == 0) {
                                char tid_dir[MAX_PATH_LEN];
                                chmod(root_dir, 0755);
                                snprintf(tid_dir, sizeof(tid_dir), "%s/%s", root_dir, tid);
                                chmod(tid_dir, 0755);
                                for (char *p = parent_dir + strlen(tid_dir); *p; p++) {
                                    if (*p == '/') {
                                        *p = '\0';
                                        chmod(parent_dir, 0755);
                                        *p = '/';
                                    }
                                }
                                chmod(parent_dir, 0755);
                            }
                        }

                        long long end_byte = off + req_len - 1;
                        if (exp_size > 0 && end_byte >= exp_size) end_byte = exp_size - 1;
                        int rlen = snprintf(req_hdr, 2048,
                                            "GET %s HTTP/1.1\r\n"
                                            "Host: %s\r\n"
                                            "User-Agent: PS5-Arabi-Hub/124\r\n"
                                            "Range: bytes=%lld-%lld\r\n"
                                            "X-Arabi-Token: %s\r\n"
                                            "Connection: close\r\n\r\n",
                                            req_path, host, off, end_byte, token);
                        if (rlen <= 0 || rlen >= 2048 ||
                            br_sslio_write_all(tc.ioc, req_hdr, (size_t)rlen) != 0 ||
                            br_sslio_flush(tc.ioc) != 0) {
                            snprintf(err_msg, 320, "bearssl write req failed err=%d",
                                     tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1);
                        } else {
                            long long clen = -1;
                            int is_chunked = 0;
                            if (arabi_http_read_headers(tc.ioc, hdr_buf, 16384, &http_status, &clen, &is_chunked) != 0) {
                                snprintf(err_msg, 320, "bearssl read hdr failed err=%d",
                                         tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1);
                            } else if (http_status != 200 && http_status != 206) {
                                snprintf(err_msg, 320, "HTTP status=%d", http_status);
                            } else {
                                int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
                                fd = open(tmp_path, flags, 0666);
                                if (fd < 0) {
                                    snprintf(err_msg, 320, "open tmp failed errno=%d", errno);
                                } else if (arabi_http_stream_body_to_fd(tc.ioc, fd, off, clen, is_chunked, hbuf, 64 * 1024, &got_total, err_msg, 320) == 0) {
                                    close(fd);
                                    fd = -1;
                                    file_size = off + got_total;
                                    if (is_final) {
                                        struct stat st;
                                        if (stat(tmp_path, &st) != 0) {
                                            snprintf(err_msg, 320, "stat tmp failed errno=%d", errno);
                                        } else {
                                            file_size = (long long)st.st_size;
                                            if (exp_size > 0 && file_size != exp_size) {
                                                snprintf(err_msg, 320, "size mismatch got=%lld exp=%lld", file_size, exp_size);
                                            } else if (sha256_file(tmp_path, sha_hex) != 0) {
                                                snprintf(err_msg, 320, "sha256_file failed");
                                            } else if (exp_sha[0] && !eq_hex_ci(sha_hex, exp_sha)) {
                                                snprintf(err_msg, 320, "sha256 mismatch got=%s", sha_hex);
                                            } else if (rename(tmp_path, final_path) != 0) {
                                                snprintf(err_msg, 320, "rename failed errno=%d", errno);
                                            } else {
                                                if (strcmp(target_kind, "afr") == 0) {
                                                    chmod(final_path, 0644);
                                                    afr_wd_note_deploy(tid);
                                                }
                                                ok = 1;
                                            }
                                        }
                                    } else {
                                        ok = 1;
                                    }
                                }
                            }
                        }
                    }

                    if (ok) {
                        if (sha_hex[0]) {
                            snprintf(resp, 768,
                                     "{\"ok\":true,\"status\":%d,\"received\":%lld,\"written_size\":%lld,\"sha256\":\"%s\"}\n",
                                     http_status, got_total, file_size, sha_hex);
                        } else {
                            snprintf(resp, 768,
                                     "{\"ok\":true,\"status\":%d,\"received\":%lld,\"written_size\":%lld}\n",
                                     http_status, got_total, file_size);
                        }
                    } else {
                        snprintf(resp, 768, "{\"ok\":false,\"status\":%d,\"error\":\"%s\"}\n",
                                 http_status, err_msg[0] ? err_msg : "http_pull failed");
                    }
                    send_all(sock, resp, strlen(resp));
                    last_rx = time(NULL);
                }

                if (fd >= 0) close(fd);
                arabi_tls_close(&tc);
                free(hbuf); free(resp); free(err_msg); free(hdr_buf); free(req_hdr);
                free(parent_dir); free(tmp_path); free(final_path); free(root_dir);
                free(exp_sha); free(target_kind); free(rel); free(tid); free(token);
                free(req_path); free(host); free(resolved_ip); free(url);
            } else if (strcmp(cmd, "HTTP_PUT") == 0) {
                uint64_t t_start_ms = arabi_mono_ms();
                char *url = (char *)calloc(1, MAX_PATH_LEN);
                char *resolved_ip = (char *)calloc(1, 64);
                char *host = (char *)calloc(1, 256);
                char *req_path = (char *)calloc(1, MAX_PATH_LEN);
                char *token = (char *)calloc(1, 256);
                char *tid = (char *)calloc(1, 64);
                char *rel = (char *)calloc(1, MAX_PATH_LEN);
                char *target_kind = (char *)calloc(1, 32);
                char *root_dir = (char *)calloc(1, 128);
                char *full_path = (char *)calloc(1, MAX_PATH_LEN);
                char *req_hdr = (char *)calloc(1, 2048);
                char *hdr_buf = (char *)calloc(1, 8192);
                char *err_msg = (char *)calloc(1, 320);
                char *resp = (char *)calloc(1, 768);
                unsigned char *pbuf = (unsigned char *)malloc(64 * 1024);
                ArabiTlsConn tc;
                memset(&tc, 0, sizeof(tc));
                tc.sock = -1;
                int fd = -1;

                if (!url || !resolved_ip || !host || !req_path || !token || !tid || !rel ||
                    !target_kind || !root_dir || !full_path || !req_hdr || !hdr_buf || !err_msg || !resp || !pbuf) {
                    const char *oom = "{\"ok\":false,\"phase\":\"init\",\"error\":\"oom http_put\"}\n";
                    send_all(sock, oom, strlen(oom));
                } else {
                    json_get_str(line, "url", url, MAX_PATH_LEN);
                    json_get_str(line, "resolved_ip", resolved_ip, 64);
                    json_get_str(line, "host", host, 256);
                    json_get_str(line, "http_path", req_path, MAX_PATH_LEN);
                    json_get_str(line, "token", token, 256);
                    json_get_str(line, "title_id", tid, 64);
                    json_get_str(line, "path", rel, MAX_PATH_LEN);
                    json_get_str(line, "target", target_kind, 32);
                    int port = (int)json_get_ll(line, "port", 443);
                    long long off = json_get_ll(line, "offset", 0);
                    long long req_len = json_get_ll(line, "length", 512LL * 1024);
                    long long is_final = json_get_ll(line, "final", 0);
                    if (req_len <= 0 || req_len > 16LL * 1024 * 1024) req_len = 512LL * 1024;
                    arabi_parse_url_fallback(url, host, 256, &port, req_path, MAX_PATH_LEN);

                    const char *p_rel = rel;
                    while (*p_rel == '/') p_rel++;
                    const char *phase = "init";
                    int ok = 0;
                    int http_status = 0;
                    int br_err = 0;
                    int saved_errno = 0;
                    long long fsize = 0;
                    unsigned long long sent_len = 0;

                    int path_ok = 0;
                    if (!resolved_ip[0] || !host[0] || !req_path[0] || !p_rel[0] || strstr(p_rel, "..") != NULL || off < 0) {
                        snprintf(err_msg, 320, "invalid HTTP_PUT args");
                    } else if (!target_kind[0] || strcmp(target_kind, "app0") == 0) {
                        if (g_active_app0[0]) {
                            snprintf(full_path, MAX_PATH_LEN, "%s/%s", g_active_app0, p_rel);
                            path_ok = 1;
                        } else {
                            snprintf(err_msg, 320, "no active app0 mounted");
                        }
                    } else if (is_safe_name(tid) && resolve_target_root(target_kind, root_dir, 128)) {
                        snprintf(full_path, MAX_PATH_LEN, "%s/%s/%s", root_dir, tid, p_rel);
                        path_ok = 1;
                    } else {
                        snprintf(err_msg, 320, "invalid target args");
                    }

                    if (path_ok) {
                        fd = open(full_path, O_RDONLY);
                        struct stat st;
                        if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
                            saved_errno = errno;
                            snprintf(err_msg, 320, "cannot open source file");
                        } else {
                            fsize = (long long)st.st_size;
                            long long avail = (off < fsize) ? (fsize - off) : 0;
                            long long to_send = (avail < req_len) ? avail : req_len;
                            phase = "tls_open";
                            if (arabi_tls_open(&tc, resolved_ip, host, port, err_msg, 320) != 0) {
                                saved_errno = tc.last_errno ? tc.last_errno : errno;
                                br_err = tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1;
                            } else {
                                /* 40s total chunk deadline (safely below bridge 45s timeout so diagnostics always arrive) */
                                tc.io_timeout_ms = 20000;
                                tc.deadline_ms = t_start_ms + 40000ULL;
                                phase = "write_hdr";
                                int rlen = snprintf(req_hdr, 2048,
                                                    "POST %s HTTP/1.1\r\n"
                                                    "Host: %s\r\n"
                                                    "User-Agent: PS5-Arabi-Hub/%d\r\n"
                                                    "Content-Type: application/octet-stream\r\n"
                                                    "Content-Length: %lld\r\n"
                                                    "X-Arabi-Token: %s\r\n"
                                                    "X-Arabi-Offset: %lld\r\n"
                                                    "X-Arabi-Total: %lld\r\n"
                                                    "X-Arabi-Final: %d\r\n"
                                                    "Connection: close\r\n\r\n",
                                                    req_path, host, ARABI_HUB_BUILD, to_send, token, off, fsize, is_final ? 1 : 0);
                                if (rlen <= 0 || rlen >= 2048) {
                                    snprintf(err_msg, 320, "req_hdr overflow");
                                } else if (br_sslio_write_all(tc.ioc, req_hdr, (size_t)rlen) != 0) {
                                    saved_errno = tc.last_errno;
                                    br_err = tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1;
                                    snprintf(err_msg, 320, "bearssl write_hdr failed");
                                } else {
                                    phase = "write_body";
                                    int body_ok = 1;
                                    long long rem = to_send;
                                    while (rem > 0) {
                                        if (arabi_mono_ms() >= tc.deadline_ms) {
                                            saved_errno = ETIMEDOUT;
                                            snprintf(err_msg, 320, "chunk deadline exceeded during write_body");
                                            body_ok = 0;
                                            break;
                                        }
                                        size_t want = (rem > (long long)(64 * 1024)) ? (size_t)(64 * 1024) : (size_t)rem;
                                        ssize_t n = pread(fd, pbuf, want, (off_t)(off + (long long)sent_len));
                                        if (n <= 0) {
                                            saved_errno = (n < 0) ? errno : EIO;
                                            snprintf(err_msg, 320, "short pread");
                                            body_ok = 0;
                                            break;
                                        }
                                        if (br_sslio_write_all(tc.ioc, pbuf, (size_t)n) != 0) {
                                            saved_errno = tc.last_errno;
                                            br_err = tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1;
                                            snprintf(err_msg, 320, "bearssl write_body failed");
                                            body_ok = 0;
                                            break;
                                        }
                                        sent_len += (unsigned long long)n;
                                        rem -= (long long)n;
                                    }
                                    close(fd);
                                    fd = -1;
                                    if (body_ok) {
                                        phase = "flush";
                                        if (br_sslio_flush(tc.ioc) != 0) {
                                            saved_errno = tc.last_errno;
                                            br_err = tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1;
                                            snprintf(err_msg, 320, "bearssl flush failed");
                                        } else {
                                            phase = "read_hdr";
                                            long long clen = -1;
                                            int is_chunked = 0;
                                            if (arabi_http_read_headers(tc.ioc, hdr_buf, 8192, &http_status, &clen, &is_chunked) != 0) {
                                                saved_errno = tc.last_errno;
                                                br_err = tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1;
                                                snprintf(err_msg, 320, "bearssl read_hdr failed");
                                            } else if (http_status != 200 && http_status != 201 && http_status != 204) {
                                                snprintf(err_msg, 320, "HTTP status=%d", http_status);
                                            } else {
                                                /* Safely drain small response body (up to 4 KB / 3s) before closing TLS */
                                                uint64_t drain_end = arabi_mono_ms() + 3000ULL;
                                                if (drain_end < tc.deadline_ms) tc.deadline_ms = drain_end;
                                                size_t drained = 0;
                                                while (drained < 4096) {
                                                    if (clen >= 0 && (long long)drained >= clen) break;
                                                    if (arabi_mono_ms() >= tc.deadline_ms) break;
                                                    int r = br_sslio_read(tc.ioc, pbuf, 512);
                                                    if (r <= 0) break;
                                                    drained += (size_t)r;
                                                }
                                                ok = 1;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    unsigned long long elapsed_ms = (unsigned long long)(arabi_mono_ms() - t_start_ms);
                    if (ok) {
                        snprintf(resp, 768,
                                 "{\"ok\":true,\"status\":%d,\"sent\":%llu,\"size\":%lld,\"elapsed_ms\":%llu}\n",
                                 http_status, sent_len, fsize, elapsed_ms);
                    } else {
                        snprintf(resp, 768,
                                 "{\"ok\":false,\"status\":%d,\"phase\":\"%s\",\"bytes_sent\":%llu,\"br_err\":%d,\"errno\":%d,\"elapsed_ms\":%llu,\"error\":\"%s\"}\n",
                                 http_status, phase, sent_len, br_err, saved_errno, elapsed_ms,
                                 err_msg[0] ? err_msg : "http_put failed");
                    }
                    send_all(sock, resp, strlen(resp));
                    last_rx = time(NULL);
                }

                if (fd >= 0) close(fd);
                arabi_tls_close(&tc);
                free(pbuf); free(resp); free(err_msg); free(hdr_buf); free(req_hdr);
                free(full_path); free(root_dir); free(target_kind); free(rel); free(tid);
                free(token); free(req_path); free(host); free(resolved_ip); free(url);
            } else if (strcmp(cmd, "SELF_UPDATE") == 0) {
                synapse_clear_disabled(NULL);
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
                        if (blen == 0 || pwrite_all(fd, io_buf, (size_t)blen, (off_t)off) == 0) {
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
                    long long verified_size = 0;
                    int sent_ok = 0;
                    if (arabi_verify_elf_file(new_elf, &verified_size) == 0) {
                        written_size = verified_size;
                        /* Persist verified ELF atomically for offline Auto-Chain across PS5 reboots (#125) */
                        (void)arabi_chain_save_latest(new_elf);
                        /* Stop afr_watcher_thread cleanly and wait for g_afr_exited (up to 2000ms) */
                        g_afr_running = 0;
                        for (int wi = 0; wi < 100 && !g_afr_exited; wi++) {
                            usleep(20000);
                        }
                        afr_cleanup_bridge_dir("self_update");
                        /* Release HTTP 8080, PID file, and singleton lock BEFORE handing off to elfldr (9021) */
                        if (g_http_srv_fd >= 0) {
                            close(g_http_srv_fd);
                            g_http_srv_fd = -1;
                        }
                        hub_remove_pid_if_owner();
                        hub_release_lock();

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
                        /* Recover singleton lock, PID file, and AFR watcher if elfldr handoff failed */
                        (void)hub_try_acquire_lock();
                        hub_write_pid_file();
                        hub_start_afr_watcher();
                        const char *err = "{\"ok\":false,\"error\":\"elf_loader_9021_failed\"}\n";
                        send_all(sock, err, strlen(err));
                    } else {
                        char resp[192];
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":true,\"written_size\":%lld,\"reloading\":true,\"old_pid\":%d}\n",
                                 written_size, (int)getpid());
                        send_all(sock, resp, strlen(resp));
                        pthread_mutex_lock(&g_sock_lock);
                        g_active_sock = -1;
                        pthread_mutex_unlock(&g_sock_lock);
                        shutdown(sock, SHUT_RDWR);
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
                    StrBuf sb = {0};
                    char tmp[2560];
                    char wd_diag[256] = "";
                    const char *wd_tid = req_tid[0] ? req_tid : g_active_title;
                    int wd_quarantined = (wd_tid && wd_tid[0] && strcmp(wd_tid, "IDLE") != 0)
                                         ? afr_wd_is_disabled(wd_tid, wd_diag, sizeof(wd_diag))
                                         : 0;
                    pthread_mutex_lock(&g_afr_lock);
                    char sb_mnts_copy[1024];
                    snprintf(sb_mnts_copy, sizeof(sb_mnts_copy), "%s", g_afr_sandbox_mounts);
                    snprintf(tmp, sizeof(tmp),
                             "{\"ok\":true,\"pid\":0,\"title_id\":\"IDLE\",\"hub_version\":\"%s\",\"hub_build\":%d,\"hub_pid\":%d,"
                             "\"total_matches\":0,\"matches\":[],"
                             "\"afr_status\":{\"hooked_pid\":%d,\"hooked_tid\":\"%s\","
                             "\"hooks_installed\":%d,\"stub_page\":\"0x%llx\",\"stub_data\":\"0x%llx\","
                             "\"sandbox_status\":\"%s\",\"sandbox_root\":\"%s\",\"sandbox_msg\":\"%s\",\"sandbox_dirs\":\"%s\","
                             "\"priv_ok\":%s,\"priv_diag\":\"%s\","
                             "\"quarantined\":%s,\"wd_diag\":\"%s\",\"last_error\":\"%s\",\"files\":[],\"sandbox_mounts\":",
                             ARABI_HUB_VERSION, ARABI_HUB_BUILD, (int)getpid(),
                             (int)g_afr_hooked_pid, g_afr_hooked_tid,
                             g_afr_hooks_installed, (unsigned long long)g_afr_stub_page,
                             (unsigned long long)g_afr_stub_data,
                             g_afr_sandbox_status, g_afr_sandbox_root, g_afr_sandbox_msg, g_afr_sandbox_dirs,
                             (g_priv_euid == 0 && g_priv_data_ok && g_priv_kern_ok) ? "true" : "false", g_priv_summary,
                             wd_quarantined ? "true" : "false", wd_diag, g_afr_last_error);
                    pthread_mutex_unlock(&g_afr_lock);
                    sb_append(&sb, tmp);
                    sb_append_json_escaped(&sb, sb_mnts_copy);
                    sb_append(&sb, ",\"trace_tail\":");
                    char trace_tail[1025];
                    afr_read_trace_tail(trace_tail, sizeof(trace_tail));
                    sb_append_json_escaped(&sb, trace_tail);
                    char prev_tail[1025];
                    afr_read_prev_trace_tail(prev_tail, sizeof(prev_tail));
                    sb_append(&sb, ",\"prev_trace_tail\":");
                    sb_append_json_escaped(&sb, prev_tail);
                    sb_append(&sb, "}}");
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                    send_all(sock, hdr, strlen(hdr));
                    if (sb.len > 0) send_all(sock, sb.data, sb.len);
                    free(sb.data);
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
                    int low_game_matches = 0;
                    int high_sys_matches = 0;
                    int open_matches = 0;
                    int sce_open_matches = 0;
                    int fopen_matches = 0;
                    int fios_matches = 0;
                    int ro_rw_segs_scanned = 0;
                    int probe_eboot_low = afr_is_eboot_low(game_pid);
                    typedef struct {
                        uint64_t addr;
                        const char *sym;
                        const char *scope;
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
                                        if (!synapse_is_pid_alive(game_pid)) break;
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
                                                uint64_t maddr = kve->kve_start + off + b;
                                                int is_sys = afr_is_system_module_path(kve->kve_path);
                                                int is_low_game = (!is_sys && (!probe_eboot_low || maddr < 0x100000000ULL));
                                                total_matches++;
                                                if (is_low_game) low_game_matches++;
                                                else high_sys_matches++;
                                                if (n_hits < 20) {
                                                    hits[n_hits].addr = maddr;
                                                    hits[n_hits].sym = msym;
                                                    hits[n_hits].scope = is_low_game ? "low_game" : "high_sys";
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
                    char tmp[2560];
                    snprintf(tmp, sizeof(tmp),
                             "{\"ok\":true,\"pid\":%d,\"title_id\":\"%s\",\"hub_version\":\"%s\",\"hub_build\":%d,\"hub_pid\":%d,"
                             "\"libkernel\":\"%s\",\"libc\":\"%s\","
                             "\"orig_open_addr\":\"0x%llx\",\"orig_sceKernelOpen_addr\":\"0x%llx\","
                             "\"orig_fopen_addr\":\"0x%llx\",\"orig_sceFiosFHOpenSync_addr\":\"0x%llx\","
                             "\"segs_scanned\":%d,\"total_matches\":%d,\"low_game_matches\":%d,\"high_sys_matches\":%d,"
                             "\"open_matches\":%d,\"sceKernelOpen_matches\":%d,\"fopen_matches\":%d,\"sceFiosFHOpenSync_matches\":%d,\"matches\":[",
                             (int)game_pid, game_tid, ARABI_HUB_VERSION, ARABI_HUB_BUILD, (int)getpid(), lk_name, libc_name,
                             (unsigned long long)orig_open, (unsigned long long)orig_sce_open,
                             (unsigned long long)orig_fopen, (unsigned long long)orig_fios_open,
                             ro_rw_segs_scanned, total_matches, low_game_matches, high_sys_matches,
                             open_matches, sce_open_matches, fopen_matches, fios_matches);
                    sb_append(&sb, tmp);
                    for (int hi = 0; hi < n_hits; hi++) {
                        if (hi > 0) sb_append(&sb, ",");
                        snprintf(tmp, sizeof(tmp),
                                 "{\"addr\":\"0x%llx\",\"sym\":\"%s\",\"scope\":\"%s\",\"prot\":%d,\"path\":\"%s\"}",
                                 (unsigned long long)hits[hi].addr, hits[hi].sym, hits[hi].scope, hits[hi].prot, hits[hi].path);
                        sb_append(&sb, tmp);
                    }
                    sb_append(&sb, "],");
                    char wd_diag[256] = "";
                    int wd_quarantined = afr_wd_is_disabled(game_tid, wd_diag, sizeof(wd_diag));
                    pthread_mutex_lock(&g_afr_lock);
                    pid_t hpid = g_afr_hooked_pid;
                    uint64_t hdata = g_afr_stub_data;
                    int h_installed = g_afr_hooks_installed;
                    uint64_t h_page = g_afr_stub_page;
                    char h_tid[16];
                    snprintf(h_tid, sizeof(h_tid), "%s", g_afr_hooked_tid);
                    char sb_st_c[32], sb_rt_c[128], sb_msg_c[512], sb_dirs_c[512], sb_mnts_copy[1024], priv_c[192], lerr_c[128];
                    snprintf(sb_st_c, sizeof(sb_st_c), "%s", g_afr_sandbox_status);
                    snprintf(sb_rt_c, sizeof(sb_rt_c), "%s", g_afr_sandbox_root);
                    snprintf(sb_msg_c, sizeof(sb_msg_c), "%s", g_afr_sandbox_msg);
                    snprintf(sb_dirs_c, sizeof(sb_dirs_c), "%s", g_afr_sandbox_dirs);
                    snprintf(sb_mnts_copy, sizeof(sb_mnts_copy), "%s", g_afr_sandbox_mounts);
                    snprintf(priv_c, sizeof(priv_c), "%s", g_priv_summary);
                    snprintf(lerr_c, sizeof(lerr_c), "%s", g_afr_last_error);
                    int p_ok = (g_priv_euid == 0 && g_priv_data_ok && g_priv_kern_ok) ? 1 : 0;
                    pthread_mutex_unlock(&g_afr_lock);

                    uint32_t fail_hits = 0, last_fail_ret = 0, slot_hit_mask = 0;
                    int last_fail_slot = -1;
                    if (hpid > 0 && hpid == game_pid && hdata != 0) {
                        uint8_t s_hdr[32] = {0};
                        if (mdbg_copyout(hpid, (intptr_t)hdata, s_hdr, sizeof(s_hdr)) == 0) {
                            memcpy(&fail_hits, s_hdr + 0x10, 4);
                            memcpy(&slot_hit_mask, s_hdr + 0x1C, 4);
                            if (fail_hits > 0) {
                                memcpy(&last_fail_ret, s_hdr + 0x14, 4);
                                uint32_t sf = 0;
                                memcpy(&sf, s_hdr + 0x18, 4);
                                last_fail_slot = (int)sf;
                            }
                        }
                    }
                    snprintf(tmp, sizeof(tmp),
                             "\"afr_status\":{\"hooked_pid\":%d,\"hooked_tid\":\"%s\","
                             "\"hooks_installed\":%d,\"stub_page\":\"0x%llx\",\"stub_data\":\"0x%llx\","
                             "\"fail_hits\":%u,\"last_fail_ret\":\"0x%x\",\"last_fail_slot\":%d,\"slot_hit_mask\":\"0x%x\","
                             "\"sandbox_status\":\"%s\",\"sandbox_root\":\"%s\",\"sandbox_msg\":\"%s\",\"sandbox_dirs\":\"%s\","
                             "\"priv_ok\":%s,\"priv_diag\":\"%s\","
                             "\"quarantined\":%s,\"wd_diag\":\"%s\",\"last_error\":\"%s\",\"sandbox_mounts\":",
                             (int)hpid, h_tid,
                             h_installed, (unsigned long long)h_page,
                             (unsigned long long)hdata,
                             fail_hits, last_fail_ret, last_fail_slot, slot_hit_mask,
                             sb_st_c, sb_rt_c, sb_msg_c, sb_dirs_c,
                             p_ok ? "true" : "false", priv_c,
                             wd_quarantined ? "true" : "false", wd_diag, lerr_c);
                    sb_append(&sb, tmp);
                    sb_append_json_escaped(&sb, sb_mnts_copy);
                    sb_append(&sb, ",\"files\":[");
                    if (hpid > 0 && hpid == game_pid && hdata != 0) {
                        size_t tbl_bytes = (size_t)AFR_HASH_BUCKETS * sizeof(AfrHashSlot);
                        AfrHashSlot *tbl = (AfrHashSlot *)malloc(tbl_bytes);
                        if (tbl) {
                            if (mdbg_copyout(hpid, (intptr_t)(hdata + AFR_HASH_TABLE_OFF), tbl, tbl_bytes) == 0) {
                                int emitted = 0;
                                for (int bi = 0; bi < AFR_HASH_BUCKETS && emitted < 256; bi++) {
                                    if (tbl[bi].hash == 0) continue;
                                    char fpath[256] = "";
                                    if (tbl[bi].orig_ptr) {
                                        mdbg_copyout(hpid, (intptr_t)tbl[bi].orig_ptr, fpath, sizeof(fpath) - 1);
                                        fpath[sizeof(fpath) - 1] = '\0';
                                    }
                                    if (emitted > 0) sb_append(&sb, ",");
                                    uint32_t oh = tbl[bi].open_hits;
                                    uint32_t sh = tbl[bi].stat_hits;
                                    uint64_t tot_hits = (uint64_t)oh + (uint64_t)sh;
                                    snprintf(tmp, sizeof(tmp),
                                             "{\"path\":\"%s\",\"hits\":%llu,\"open_hits\":%u,\"stat_hits\":%u}",
                                             fpath, (unsigned long long)tot_hits, oh, sh);
                                    sb_append(&sb, tmp);
                                    emitted++;
                                }
                            }
                            free(tbl);
                        }
                    }
                    sb_append(&sb, "]");
                    char trace_tail[1025];
                    afr_read_trace_tail(trace_tail, sizeof(trace_tail));
                    sb_append(&sb, ",\"trace_tail\":");
                    sb_append_json_escaped(&sb, trace_tail);
                    char prev_tail[1025];
                    afr_read_prev_trace_tail(prev_tail, sizeof(prev_tail));
                    sb_append(&sb, ",\"prev_trace_tail\":");
                    sb_append_json_escaped(&sb, prev_tail);
                    sb_append(&sb, "}}");
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                    send_all(sock, hdr, strlen(hdr));
                    if (sb.len > 0) send_all(sock, sb.data, sb.len);
                    free(sb.data);
                }
            } else if (strcmp(cmd, "RAM_SCAN_GXT2") == 0) {
                char req_tid[64] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                char game_tid[16] = "";
                pid_t game_pid = afr_find_game_pid(req_tid, game_tid, sizeof(game_tid));
                if (game_pid <= 0) {
                    StrBuf sb = {0};
                    char tmp[2560];
                    char wd_diag[256] = "";
                    const char *wd_tid = req_tid[0] ? req_tid : g_active_title;
                    int wd_quarantined = (wd_tid && wd_tid[0] && strcmp(wd_tid, "IDLE") != 0)
                                         ? afr_wd_is_disabled(wd_tid, wd_diag, sizeof(wd_diag))
                                         : 0;
                    pthread_mutex_lock(&g_afr_lock);
                    char sb_mnts_copy[1024];
                    snprintf(sb_mnts_copy, sizeof(sb_mnts_copy), "%s", g_afr_sandbox_mounts);
                    snprintf(tmp, sizeof(tmp),
                             "{\"ok\":true,\"pid\":0,\"title_id\":\"IDLE\",\"hub_version\":\"%s\",\"hub_build\":%d,\"hub_pid\":%d,"
                             "\"total_matches\":0,\"matches\":[],"
                             "\"afr_status\":{\"hooked_pid\":%d,\"hooked_tid\":\"%s\","
                             "\"hooks_installed\":%d,\"stub_page\":\"0x%llx\",\"stub_data\":\"0x%llx\","
                             "\"sandbox_status\":\"%s\",\"sandbox_root\":\"%s\",\"sandbox_msg\":\"%s\",\"sandbox_dirs\":\"%s\","
                             "\"priv_ok\":%s,\"priv_diag\":\"%s\","
                             "\"quarantined\":%s,\"wd_diag\":\"%s\",\"last_error\":\"%s\",\"files\":[],\"sandbox_mounts\":",
                             ARABI_HUB_VERSION, ARABI_HUB_BUILD, (int)getpid(),
                             (int)g_afr_hooked_pid, g_afr_hooked_tid,
                             g_afr_hooks_installed, (unsigned long long)g_afr_stub_page,
                             (unsigned long long)g_afr_stub_data,
                             g_afr_sandbox_status, g_afr_sandbox_root, g_afr_sandbox_msg, g_afr_sandbox_dirs,
                             (g_priv_euid == 0 && g_priv_data_ok && g_priv_kern_ok) ? "true" : "false", g_priv_summary,
                             wd_quarantined ? "true" : "false", wd_diag, g_afr_last_error);
                    pthread_mutex_unlock(&g_afr_lock);
                    sb_append(&sb, tmp);
                    sb_append_json_escaped(&sb, sb_mnts_copy);
                    sb_append(&sb, ",\"trace_tail\":");
                    char trace_tail[1025];
                    afr_read_trace_tail(trace_tail, sizeof(trace_tail));
                    sb_append_json_escaped(&sb, trace_tail);
                    char prev_tail[1025];
                    afr_read_prev_trace_tail(prev_tail, sizeof(prev_tail));
                    sb_append(&sb, ",\"prev_trace_tail\":");
                    sb_append_json_escaped(&sb, prev_tail);
                    sb_append(&sb, "}}");
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                    send_all(sock, hdr, strlen(hdr));
                    if (sb.len > 0) send_all(sock, sb.data, sb.len);
                    free(sb.data);
                } else {
                    typedef struct {
                        uint64_t addr;
                        uint32_t size;
                        uint32_t count;
                    } gxt2_hit_t;
                    typedef struct {
                        uint64_t addr;
                        char snippet[48];
                    } text_hit_t;
                    typedef struct {
                        uint64_t addr;
                        uint64_t size;
                        int kve_type;
                    } seg_stat_t;
                    const size_t SCAN_CHUNK = 256U * 1024U;
                    const uint64_t MAX_SCAN_BYTES = 4096ULL * 1024ULL * 1024ULL;
                    const uint64_t MAX_SEG_BYTES = 4096ULL * 1024ULL * 1024ULL;
                    uint8_t *scan_buf = (uint8_t *)malloc(SCAN_CHUNK);
                    gxt2_hit_t *hits = (gxt2_hit_t *)calloc(5, sizeof(gxt2_hit_t));
                    text_hit_t *text_hits = (text_hit_t *)calloc(3, sizeof(text_hit_t));
                    seg_stat_t *top_segs = (seg_stat_t *)calloc(5, sizeof(seg_stat_t));
                    char *samples = (char *)calloc(5, 192);
                    int n_hits = 0;
                    int n_text_hits = 0;
                    int total_tables = 0;
                    int rw_segs_scanned = 0;
                    uint64_t bytes_scanned = 0;
                    int n_samples = 0;

                    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, game_pid};
                    size_t vmsz = 0;
                    if (scan_buf && hits && text_hits && top_segs && samples &&
                        sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
                        void *vmbuf = malloc(vmsz);
                        if (vmbuf) {
                            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                                /* Pass 1: record top 5 largest RW (non-EXEC) segments across all kve_type */
                                for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                                    struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                                    if (kve->kve_structsize <= 0) break;
                                    vp += kve->kve_structsize;
                                    int prot = kve->kve_protection;
                                    if ((prot & (KVME_PROT_READ | KVME_PROT_WRITE)) != (KVME_PROT_READ | KVME_PROT_WRITE))
                                        continue;
                                    if (prot & KVME_PROT_EXEC)
                                        continue;
                                    if (kve->kve_end <= kve->kve_start)
                                        continue;
                                    uint64_t seg_sz = kve->kve_end - kve->kve_start;
                                    if (seg_sz > top_segs[4].size) {
                                        top_segs[4].addr = kve->kve_start;
                                        top_segs[4].size = seg_sz;
                                        top_segs[4].kve_type = kve->kve_type;
                                        for (int j = 4; j > 0 && top_segs[j].size > top_segs[j - 1].size; j--) {
                                            seg_stat_t sw = top_segs[j - 1];
                                            top_segs[j - 1] = top_segs[j];
                                            top_segs[j] = sw;
                                        }
                                    }
                                }
                                /* Pass 2: scan all RW (non-EXEC) segments up to 4096 MB regardless of kve_type */
                                for (char *vp = (char *)vmbuf;
                                     vp < (char *)vmbuf + vmsz && n_hits < 5 && bytes_scanned < MAX_SCAN_BYTES;) {
                                    struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                                    if (kve->kve_structsize <= 0) break;
                                    vp += kve->kve_structsize;
                                    int prot = kve->kve_protection;
                                    if ((prot & (KVME_PROT_READ | KVME_PROT_WRITE)) != (KVME_PROT_READ | KVME_PROT_WRITE))
                                        continue;
                                    if (prot & KVME_PROT_EXEC)
                                        continue;
                                    if (kve->kve_end <= kve->kve_start)
                                        continue;
                                    uint64_t seg_sz = kve->kve_end - kve->kve_start;
                                    if (seg_sz < 16 || seg_sz > MAX_SEG_BYTES)
                                        continue;
                                    rw_segs_scanned++;
                                    for (uint64_t off = 0;
                                         off < seg_sz && n_hits < 5 && bytes_scanned < MAX_SCAN_BYTES;
                                         off += SCAN_CHUNK) {
                                        size_t to_rd = SCAN_CHUNK;
                                        if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                                        if (mdbg_copyout(game_pid, (intptr_t)(kve->kve_start + off), scan_buf, to_rd) != 0)
                                            break;
                                        bytes_scanned += to_rd;
                                        if (n_text_hits < 3 && to_rd >= 8) {
                                            for (size_t tb = 0; tb + 8 <= to_rd && n_text_hits < 3; tb++) {
                                                uint8_t c0 = scan_buf[tb];
                                                if ((c0 == 'D' && memcmp(scan_buf + tb, "DEAD EYE", 8) == 0) ||
                                                    (c0 == 'R' && memcmp(scan_buf + tb, "Red Dead", 8) == 0)) {
                                                    text_hits[n_text_hits].addr = kve->kve_start + off + tb;
                                                    size_t s_start = (tb >= 12) ? (tb - 12) : 0;
                                                    size_t s_len = (s_start + 40 <= to_rd) ? 40 : (to_rd - s_start);
                                                    for (size_t k = 0; k < s_len; k++) {
                                                        unsigned char ch = scan_buf[s_start + k];
                                                        text_hits[n_text_hits].snippet[k] = (ch >= 0x20 && ch <= 0x7e) ? (char)ch : '.';
                                                    }
                                                    text_hits[n_text_hits].snippet[s_len] = '\0';
                                                    n_text_hits++;
                                                    tb += 7;
                                                }
                                            }
                                        }
                                        for (size_t b = 0; b + 8 <= to_rd && n_hits < 5; b += 4) {
                                            uint32_t magic = 0;
                                            memcpy(&magic, scan_buf + b, 4);
                                            if (magic != 0x32545847U && magic != 0x47585432U) continue;
                                            uint32_t cnt = 0;
                                            memcpy(&cnt, scan_buf + b + 4, 4);
                                            if (cnt == 0 || cnt >= 500000U) continue;

                                            uint64_t va = kve->kve_start + off + b;
                                            uint64_t tail_va = va + 8ULL + (uint64_t)cnt * 8ULL;
                                            uint32_t tail[2] = {0, 0};
                                            if (mdbg_copyout(game_pid, (intptr_t)tail_va, tail, 8) != 0)
                                                continue;
                                            if (tail[0] != magic) continue;
                                            uint32_t tsz = tail[1];
                                            if (tsz < 16U + cnt * 8U || tsz > 128U * 1024U * 1024U)
                                                continue;

                                            total_tables++;
                                            if (n_hits < 5) {
                                                hits[n_hits].addr = va;
                                                hits[n_hits].size = tsz;
                                                hits[n_hits].count = cnt;
                                                n_hits++;
                                            }
                                            if (total_tables == 1 && n_samples == 0) {
                                                uint32_t probe_cnt = cnt < 24 ? cnt : 24;
                                                uint32_t *ents = (uint32_t *)malloc((size_t)probe_cnt * 8);
                                                char *sbuf = (char *)malloc(192);
                                                if (ents && sbuf &&
                                                    mdbg_copyout(game_pid, (intptr_t)(va + 8ULL), ents, (size_t)probe_cnt * 8) == 0) {
                                                    for (uint32_t ei = 0; ei < probe_cnt && n_samples < 5; ei++) {
                                                        uint32_t soff = ents[ei * 2 + 1];
                                                        if (soff >= tsz || soff < 16U + cnt * 8U) continue;
                                                        memset(sbuf, 0, 192);
                                                        size_t rd = (tsz - soff < 191) ? (size_t)(tsz - soff) : 191;
                                                        if (mdbg_copyout(game_pid, (intptr_t)(va + soff), sbuf, rd) != 0)
                                                            continue;
                                                        sbuf[191] = '\0';
                                                        size_t slen = strlen(sbuf);
                                                        if (slen < 3) continue;
                                                        int ok_ascii = 1;
                                                        for (size_t si = 0; si < slen; si++) {
                                                            unsigned char ch = (unsigned char)sbuf[si];
                                                            if (ch < 0x20 || ch > 0x7e) {
                                                                if (ch != '\n' && ch != '\r' && ch != '\t') {
                                                                    ok_ascii = 0;
                                                                    break;
                                                                }
                                                            }
                                                        }
                                                        if (ok_ascii) {
                                                            snprintf(samples + n_samples * 192, 192, "%s", sbuf);
                                                            n_samples++;
                                                        }
                                                    }
                                                }
                                                free(sbuf);
                                                free(ents);
                                            }
                                        }
                                    }
                                }
                            }
                            free(vmbuf);
                        }
                    }

                    StrBuf sb = {0};
                    char tmp[384];
                    snprintf(tmp, sizeof(tmp),
                             "{\"ok\":true,\"pid\":%d,\"title_id\":\"%s\",\"rw_segs_scanned\":%d,"
                             "\"bytes_scanned\":%llu,\"gxt2_tables_found\":%d,\"tables\":[",
                             (int)game_pid, game_tid, rw_segs_scanned,
                             (unsigned long long)bytes_scanned, total_tables);
                    sb_append(&sb, tmp);
                    for (int hi = 0; hi < n_hits; hi++) {
                        if (hi > 0) sb_append(&sb, ",");
                        snprintf(tmp, sizeof(tmp),
                                 "{\"addr\":\"0x%llx\",\"size\":%u,\"entries\":%u}",
                                 (unsigned long long)hits[hi].addr, hits[hi].size, hits[hi].count);
                        sb_append(&sb, tmp);
                    }
                    sb_append(&sb, "],\"sample_strings\":[");
                    for (int si = 0; si < n_samples; si++) {
                        if (si > 0) sb_append(&sb, ",");
                        sb_append_json_escaped(&sb, samples + si * 192);
                    }
                    sb_append(&sb, "],\"text_hits\":[");
                    for (int ti = 0; ti < n_text_hits; ti++) {
                        if (ti > 0) sb_append(&sb, ",");
                        snprintf(tmp, sizeof(tmp), "{\"addr\":\"0x%llx\",\"snippet\":",
                                 (unsigned long long)text_hits[ti].addr);
                        sb_append(&sb, tmp);
                        sb_append_json_escaped(&sb, text_hits[ti].snippet);
                        sb_append(&sb, "}");
                    }
                    sb_append(&sb, "],\"top_rw_segs\":[");
                    for (int si = 0; si < 5 && top_segs && top_segs[si].size > 0; si++) {
                        if (si > 0) sb_append(&sb, ",");
                        snprintf(tmp, sizeof(tmp),
                                 "{\"addr\":\"0x%llx\",\"size\":%llu,\"kve_type\":%d}",
                                 (unsigned long long)top_segs[si].addr,
                                 (unsigned long long)top_segs[si].size,
                                 top_segs[si].kve_type);
                        sb_append(&sb, tmp);
                    }
                    sb_append(&sb, "]}");
                    free(top_segs);
                    free(text_hits);
                    free(samples);
                    free(hits);
                    free(scan_buf);
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                    send_all(sock, hdr, strlen(hdr));
                    if (sb.len > 0) send_all(sock, sb.data, sb.len);
                    free(sb.data);
                }
            } else if (strcmp(cmd, "VISION_PROBE") == 0) {
                char req_tid[64] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));

                char game_tid[16] = "";
                pid_t game_pid = afr_find_game_pid(req_tid, game_tid, sizeof(game_tid));

                int game_videoout_loaded = 0;
                const char *game_vo_name = "";
                uint64_t addr_reg_buf = 0, addr_reg_buf2 = 0, addr_submit_flip = 0;
                int segs_scanned = 0;
                int reg_buf_hits = 0, reg_buf2_hits = 0, submit_flip_hits = 0;

                typedef struct {
                    uint64_t addr;
                    const char *sym;
                    int prot;
                } vprobe_hit_t;
                vprobe_hit_t *vhits = (vprobe_hit_t *)calloc(12, sizeof(vprobe_hit_t));
                int n_vhits = 0;

                if (game_pid > 0) {
                    uint32_t hv = 0;
                    const char *vo_cands[3] = {"libSceVideoOut.sprx", "libSceVideoOut.prx", "libSceVideoOut"};
                    for (int vi = 0; vi < 3; vi++) {
                        if (kernel_dynlib_handle(game_pid, vo_cands[vi], &hv) == 0 && hv != 0) {
                            game_videoout_loaded = 1;
                            game_vo_name = vo_cands[vi];
                            break;
                        }
                    }
                    if (hv != 0) {
                        intptr_t p1 = kernel_dynlib_dlsym(game_pid, hv, "sceVideoOutRegisterBuffers");
                        intptr_t p2 = kernel_dynlib_dlsym(game_pid, hv, "sceVideoOutRegisterBuffers2");
                        intptr_t p3 = kernel_dynlib_dlsym(game_pid, hv, "sceVideoOutSubmitFlip");
                        if (p1 > 0) addr_reg_buf = (uint64_t)p1;
                        if (p2 > 0) addr_reg_buf2 = (uint64_t)p2;
                        if (p3 > 0) addr_submit_flip = (uint64_t)p3;
                    }
                    if ((addr_reg_buf || addr_reg_buf2 || addr_submit_flip) && vhits) {
                        int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, game_pid};
                        size_t vmsz = 0;
                        if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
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
                                        segs_scanned++;
                                        for (uint64_t off = 0; off < seg_sz; off += CHUNK_BUF_SIZE) {
                                            size_t to_rd = CHUNK_BUF_SIZE;
                                            if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                                            if (mdbg_copyout(game_pid, (intptr_t)(kve->kve_start + off), io_buf, to_rd) != 0)
                                                break;
                                            for (size_t b = 0; b + 8 <= to_rd; b += 8) {
                                                uint64_t val = 0;
                                                memcpy(&val, io_buf + b, 8);
                                                const char *msym = NULL;
                                                if (addr_reg_buf && val == addr_reg_buf) {
                                                    msym = "sceVideoOutRegisterBuffers";
                                                    reg_buf_hits++;
                                                } else if (addr_reg_buf2 && val == addr_reg_buf2) {
                                                    msym = "sceVideoOutRegisterBuffers2";
                                                    reg_buf2_hits++;
                                                } else if (addr_submit_flip && val == addr_submit_flip) {
                                                    msym = "sceVideoOutSubmitFlip";
                                                    submit_flip_hits++;
                                                }
                                                if (msym && n_vhits < 12) {
                                                    vhits[n_vhits].addr = kve->kve_start + off + b;
                                                    vhits[n_vhits].sym = msym;
                                                    vhits[n_vhits].prot = prot;
                                                    n_vhits++;
                                                }
                                            }
                                        }
                                    }
                                }
                                free(vmbuf);
                            }
                        }
                    }
                }

                pid_t shellui_pid = vision_find_pid_by_comm("SceShellUI");
                int shellui_vo_loaded = 0, shellui_gl_loaded = 0;
                uint64_t shellui_flip_addr = 0, shellui_egl_swap_addr = 0;
                if (shellui_pid > 0) {
                    uint32_t h_svo = 0, h_sgl = 0;
                    if (kernel_dynlib_handle(shellui_pid, "libSceVideoOut.sprx", &h_svo) == 0 && h_svo != 0) {
                        shellui_vo_loaded = 1;
                        intptr_t pf = kernel_dynlib_dlsym(shellui_pid, h_svo, "sceVideoOutSubmitFlip");
                        if (pf > 0) shellui_flip_addr = (uint64_t)pf;
                    }
                    if (kernel_dynlib_handle(shellui_pid, "libSceGLSlimVSH.sprx", &h_sgl) == 0 && h_sgl != 0) {
                        shellui_gl_loaded = 1;
                        intptr_t pe = kernel_dynlib_dlsym(shellui_pid, h_sgl, "eglSwapBuffers");
                        if (pe > 0) shellui_egl_swap_addr = (uint64_t)pe;
                    }
                }

                StrBuf sb = {0};
                char tmp[640];
                snprintf(tmp, sizeof(tmp),
                         "{\"ok\":true,\"game\":{\"pid\":%d,\"title_id\":\"%s\","
                         "\"videoout_loaded\":%s,\"videoout_lib\":\"%s\","
                         "\"sceVideoOutRegisterBuffers\":\"0x%llx\","
                         "\"sceVideoOutRegisterBuffers2\":\"0x%llx\","
                         "\"sceVideoOutSubmitFlip\":\"0x%llx\","
                         "\"segs_scanned\":%d,"
                         "\"got_matches\":{\"sceVideoOutRegisterBuffers\":%d,\"sceVideoOutRegisterBuffers2\":%d,\"sceVideoOutSubmitFlip\":%d},"
                         "\"sample_hits\":[",
                         (int)game_pid, game_tid,
                         game_videoout_loaded ? "true" : "false", game_vo_name,
                         (unsigned long long)addr_reg_buf,
                         (unsigned long long)addr_reg_buf2,
                         (unsigned long long)addr_submit_flip,
                         segs_scanned,
                         reg_buf_hits, reg_buf2_hits, submit_flip_hits);
                sb_append(&sb, tmp);
                for (int hi = 0; hi < n_vhits; hi++) {
                    if (hi > 0) sb_append(&sb, ",");
                    snprintf(tmp, sizeof(tmp), "{\"addr\":\"0x%llx\",\"sym\":\"%s\",\"prot\":%d}",
                             (unsigned long long)vhits[hi].addr, vhits[hi].sym, vhits[hi].prot);
                    sb_append(&sb, tmp);
                }
                snprintf(tmp, sizeof(tmp),
                         "]},\"shellui\":{\"pid\":%d,\"libSceVideoOut_loaded\":%s,\"libSceGLSlimVSH_loaded\":%s,"
                         "\"sceVideoOutSubmitFlip\":\"0x%llx\",\"eglSwapBuffers\":\"0x%llx\"}}",
                         (int)shellui_pid,
                         shellui_vo_loaded ? "true" : "false",
                         shellui_gl_loaded ? "true" : "false",
                         (unsigned long long)shellui_flip_addr,
                         (unsigned long long)shellui_egl_swap_addr);
                sb_append(&sb, tmp);
                free(vhits);
                char hdr[128];
                snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                send_all(sock, hdr, strlen(hdr));
                if (sb.len > 0) send_all(sock, sb.data, sb.len);
                free(sb.data);
            } else if (strcmp(cmd, "VISION_SHOW") == 0) {
                char *vtxt = (char *)calloc(1, 2048);
                if (!vtxt) {
                    const char *err = "{\"ok\":false,\"error\":\"oom\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    json_get_str(line, "text", vtxt, 2048);
                    size_t tlen = strlen(vtxt);
                    if (tlen > 1800) tlen = 1800;

                    int udp_sent = -1;
                    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
                    if (ufd >= 0) {
                        struct sockaddr_in udst;
                        memset(&udst, 0, sizeof(udst));
                        udst.sin_family = AF_INET;
                        udst.sin_port = htons(9029);
                        udst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                        udp_sent = (int)sendto(ufd, vtxt, tlen, 0, (struct sockaddr *)&udst, sizeof(udst));
                        close(ufd);
                    }

                    int tcp_sent = -1;
                    char vreply[512] = "";
                    int tfd = socket(AF_INET, SOCK_STREAM, 0);
                    if (tfd >= 0) {
                        struct timeval tv = { 1, 0 };
                        setsockopt(tfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                        setsockopt(tfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                        struct sockaddr_in tdst;
                        memset(&tdst, 0, sizeof(tdst));
                        tdst.sin_family = AF_INET;
                        tdst.sin_port = htons(9028);
                        tdst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                        if (connect(tfd, (struct sockaddr *)&tdst, sizeof(tdst)) == 0) {
                            tcp_sent = (int)send(tfd, vtxt, tlen, 0);
                            send(tfd, "\n", 1, 0);
                            ssize_t rn = recv(tfd, vreply, sizeof(vreply) - 1, 0);
                            if (rn > 0) {
                                vreply[rn] = '\0';
                                while (rn > 0 && (vreply[rn - 1] == '\n' || vreply[rn - 1] == '\r')) vreply[--rn] = '\0';
                            }
                        }
                        close(tfd);
                    }

                    free(vtxt);
                    StrBuf sb = {0};
                    char hdr[160];
                    snprintf(hdr, sizeof(hdr),
                             "{\"ok\":true,\"udp_sent\":%d,\"tcp_sent\":%d,\"vision_status\":",
                             udp_sent, tcp_sent);
                    sb_append(&sb, hdr);
                    if (vreply[0] == '{') sb_append(&sb, vreply);
                    else sb_append(&sb, "null");
                    sb_append(&sb, "}\n");
                    send_all(sock, sb.data, sb.len);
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
                    afr_trace_reset();
                    int n = afr_install_hooks(gpid, found_tid, NULL, 0, 0, "manual", NULL, err, sizeof(err));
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
            } else if (strcmp(cmd, "DUMP_EBOOT_MEM") == 0) {
                char req_tid[64] = "", found_tid[16] = "", ready_err[192] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                pid_t gpid = afr_find_game_pid(req_tid, found_tid, sizeof(found_tid));
                if (gpid <= 0) {
                    const char *err = "{\"ok\":false,\"error\":\"no running game (PPSA/CUSA) found\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!synapse_is_proc_ready(gpid, ready_err, sizeof(ready_err))) {
                    char resp[256];
                    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n",
                             ready_err[0] ? ready_err : "game still booting, retry");
                    send_all(sock, resp, strlen(resp));
                } else {
                    uint64_t mapbase = 0, first_vaddr = 0;
                    int from_file = 0;
                    Elf64_Ehdr ehdr;
                    Elf64_Phdr phdrs[64];
                    char err_msg[768] = "";
                    if (synapse_find_eboot_layout(gpid, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, err_msg, sizeof(err_msg)) != 0) {
                        char resp[1024];
                        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n", err_msg);
                        send_all(sock, resp, strlen(resp));
                    } else {
                        size_t ph_bytes = (size_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
                        {
                            int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, gpid};
                            size_t vmsz = 0;
                            void *vmbuf = NULL;
                            if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
                                vmbuf = malloc(vmsz);
                                if (vmbuf && sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) != 0) {
                                    free(vmbuf);
                                    vmbuf = NULL;
                                }
                            }

                            char init_hdr[512];
                            size_t hdr_blob_len = sizeof(Elf64_Ehdr) + ph_bytes;
                            snprintf(init_hdr, sizeof(init_hdr),
                                     "{\"ok\":true,\"phase\":\"init\",\"title_id\":\"%s\",\"pid\":%d,"
                                     "\"mapbase\":\"0x%llx\",\"e_type\":%u,\"e_phoff\":%llu,"
                                     "\"e_phentsize\":%u,\"e_phnum\":%u,\"from_file\":%s,\"bin_len\":%zu}\n",
                                     found_tid, (int)gpid, (unsigned long long)mapbase,
                                     (unsigned)ehdr.e_type, (unsigned long long)ehdr.e_phoff,
                                     (unsigned)ehdr.e_phentsize, (unsigned)ehdr.e_phnum,
                                     from_file ? "true" : "false", hdr_blob_len);
                            int stream_err = 0;
                            if (send_all(sock, init_hdr, strlen(init_hdr)) != 0 ||
                                send_all(sock, &ehdr, sizeof(Elf64_Ehdr)) != 0 ||
                                send_all(sock, phdrs, ph_bytes) != 0) {
                                stream_err = 1;
                            }

                            uint64_t total_streamed = 0;
                            for (int i = 0; !stream_err && i < (int)ehdr.e_phnum; i++) {
                                uint64_t seg_va = mapbase + (phdrs[i].p_vaddr - first_vaddr);
                                int vm_prot = -1;
                                uint64_t vm_start = 0, vm_end = 0;
                                if (vmbuf) {
                                    for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                                        struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                                        if (kve->kve_structsize <= 0) break;
                                        vp += kve->kve_structsize;
                                        if (seg_va >= kve->kve_start && seg_va < kve->kve_end) {
                                            vm_prot = kve->kve_protection;
                                            vm_start = kve->kve_start;
                                            vm_end = kve->kve_end;
                                            break;
                                        }
                                    }
                                }

                                int readable = 1;
                                int seg_errno = 0;
                                uint64_t bytes_read = 0;
                                if ((phdrs[i].p_type == PT_LOAD || phdrs[i].p_type == 0x61000010u) && phdrs[i].p_filesz > 0) {
                                    if (vm_prot >= 0 && !(vm_prot & KVME_PROT_READ)) {
                                        readable = 0;
                                        seg_errno = EACCES;
                                    } else {
                                        uint64_t fsz = phdrs[i].p_filesz;
                                        for (uint64_t off = 0; off < fsz; off += CHUNK_BUF_SIZE) {
                                            size_t to_rd = CHUNK_BUF_SIZE;
                                            if (off + to_rd > fsz) to_rd = (size_t)(fsz - off);
                                            errno = 0;
                                            if (mdbg_copyout(gpid, (intptr_t)(seg_va + off), io_buf, to_rd) != 0) {
                                                seg_errno = errno ? errno : EFAULT;
                                                readable = 0;
                                                break;
                                            }
                                            char chdr[160];
                                            snprintf(chdr, sizeof(chdr),
                                                     "{\"phase\":\"chunk\",\"seg\":%d,\"offset\":%llu,\"bin_len\":%zu}\n",
                                                     i, (unsigned long long)off, to_rd);
                                            if (send_all(sock, chdr, strlen(chdr)) != 0 ||
                                                send_all(sock, io_buf, to_rd) != 0) {
                                                stream_err = 1;
                                                break;
                                            }
                                            bytes_read += to_rd;
                                            total_streamed += to_rd;
                                            last_rx = time(NULL);
                                        }
                                    }
                                } else {
                                    readable = (vm_prot >= 0 && (vm_prot & KVME_PROT_READ)) ? 1 : 0;
                                }

                                if (stream_err) break;
                                char sd[512];
                                snprintf(sd, sizeof(sd),
                                         "{\"phase\":\"seg_done\",\"seg\":%d,\"p_type\":%u,\"p_flags\":%u,"
                                         "\"p_offset\":%llu,\"p_vaddr\":\"0x%llx\",\"seg_va\":\"0x%llx\","
                                         "\"p_filesz\":%llu,\"p_memsz\":%llu,\"p_align\":%llu,"
                                         "\"vm_prot\":%d,\"vm_start\":\"0x%llx\",\"vm_end\":\"0x%llx\","
                                         "\"readable\":%s,\"errno\":%d,\"bytes_read\":%llu}\n",
                                         i, (unsigned)phdrs[i].p_type, (unsigned)phdrs[i].p_flags,
                                         (unsigned long long)phdrs[i].p_offset,
                                         (unsigned long long)phdrs[i].p_vaddr,
                                         (unsigned long long)seg_va,
                                         (unsigned long long)phdrs[i].p_filesz,
                                         (unsigned long long)phdrs[i].p_memsz,
                                         (unsigned long long)phdrs[i].p_align,
                                         vm_prot, (unsigned long long)vm_start, (unsigned long long)vm_end,
                                         readable ? "true" : "false", seg_errno,
                                         (unsigned long long)bytes_read);
                                if (send_all(sock, sd, strlen(sd)) != 0) {
                                    stream_err = 1;
                                    break;
                                }
                            }
                            if (vmbuf) free(vmbuf);
                            if (stream_err) break;
                            char done_line[128];
                            snprintf(done_line, sizeof(done_line),
                                     "{\"phase\":\"done\",\"ok\":true,\"total_bytes\":%llu}\n",
                                     (unsigned long long)total_streamed);
                            if (send_all(sock, done_line, strlen(done_line)) != 0) break;
                            last_rx = time(NULL);
                        }
                    }
                }
            } else if (strcmp(cmd, "XRAY_PROBE") == 0) {
                char req_tid[64] = "", found_tid[16] = "", ready_err[192] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                pid_t gpid = afr_find_game_pid(req_tid, found_tid, sizeof(found_tid));
                if (gpid <= 0 || !synapse_is_pid_alive(gpid)) {
                    const char *err = "{\"ok\":false,\"error\":\"no running game (PPSA/CUSA) found\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!synapse_is_proc_ready(gpid, ready_err, sizeof(ready_err))) {
                    char resp[256];
                    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n",
                             ready_err[0] ? ready_err : "game still booting, retry");
                    send_all(sock, resp, strlen(resp));
                } else {

                    const char *key_libs[11] = {
                        "libkernel.sprx", "libc.prx", "libSceLibcInternal.sprx",
                        "libSceFios2.sprx", "libSceAmpr.sprx", "libSceZlib.sprx",
                        "libSceFont.sprx", "libSceFontFt.sprx", "Il2CppUserAssemblies.prx",
                        "libkernel_web.sprx", "libkernel_sys.sprx"
                    };
                    uint32_t lib_handles[11] = {0};
                    uint64_t lib_bases[11] = {0};
                    for (int li = 0; li < 11; li++) {
                        if (!synapse_is_pid_alive(gpid)) break;
                        if (kernel_dynlib_handle(gpid, key_libs[li], &lib_handles[li]) == 0 && lib_handles[li] != 0) {
                            intptr_t mb = kernel_dynlib_mapbase_addr(gpid, lib_handles[li]);
                            if (mb > 0) lib_bases[li] = (uint64_t)mb;
                        }
                    }
                    uint32_t hk = lib_handles[0] ? lib_handles[0] : (lib_handles[9] ? lib_handles[9] : lib_handles[10]);
                    uint32_t hc = lib_handles[1] ? lib_handles[1] : lib_handles[2];

                    typedef struct {
                        const char *name;
                        uint64_t addr;
                        int got_count;
                    } XraySym;
                    XraySym syms[16] = {
                        {"open", 0, 0}, {"_open", 0, 0}, {"sceKernelOpen", 0, 0},
                        {"pread", 0, 0}, {"preadv", 0, 0}, {"sceKernelPread", 0, 0},
                        {"stat", 0, 0}, {"sceKernelStat", 0, 0}, {"fopen", 0, 0},
                        {"sceFiosFHOpenSync", 0, 0}, {"sceFiosFHReadSync", 0, 0}, {"sceFiosFHGetSize", 0, 0},
                        {"sceFontOpenFontMemory", 0, 0}, {"sceFontOpenFontFile", 0, 0},
                        {"sceZlibInflate", 0, 0}, {"libSceAmpr", 0, 0}
                    };
                    if (hk) {
                        const char *kn[8] = {"open", "_open", "sceKernelOpen", "pread", "preadv", "sceKernelPread", "stat", "sceKernelStat"};
                        for (int i = 0; i < 8; i++) {
                            intptr_t p = kernel_dynlib_dlsym(gpid, hk, kn[i]);
                            if (p > 0) syms[i].addr = (uint64_t)p;
                        }
                    }
                    if (hc) {
                        intptr_t p = kernel_dynlib_dlsym(gpid, hc, "fopen");
                        if (p > 0) syms[8].addr = (uint64_t)p;
                        if (syms[6].addr == 0) {
                            intptr_t ps = kernel_dynlib_dlsym(gpid, hc, "stat");
                            if (ps > 0) syms[6].addr = (uint64_t)ps;
                        }
                    }
                    if (lib_handles[3]) {
                        const char *fn[3] = {"sceFiosFHOpenSync", "sceFiosFHReadSync", "sceFiosFHGetSize"};
                        for (int i = 0; i < 3; i++) {
                            intptr_t p = kernel_dynlib_dlsym(gpid, lib_handles[3], fn[i]);
                            if (p > 0) syms[9 + i].addr = (uint64_t)p;
                        }
                    }
                    if (lib_handles[6]) {
                        intptr_t p1 = kernel_dynlib_dlsym(gpid, lib_handles[6], "sceFontOpenFontMemory");
                        intptr_t p2 = kernel_dynlib_dlsym(gpid, lib_handles[6], "sceFontOpenFontFile");
                        if (p1 > 0) syms[12].addr = (uint64_t)p1;
                        if (p2 > 0) syms[13].addr = (uint64_t)p2;
                    }
                    if (lib_handles[5]) {
                        intptr_t pz = kernel_dynlib_dlsym(gpid, lib_handles[5], "sceZlibInflate");
                        if (pz > 0) syms[14].addr = (uint64_t)pz;
                    }
                    uint64_t ampr_addrs[4] = {0};
                    int ampr_cnt = 0;
                    if (lib_handles[4]) {
                        const char *an[4] = {
                            "sceAmprAprCommandBufferSubmit", "sceAmprAprWait",
                            "sceAmprAprGetStatus", "sceAmprGnmSubmitCommandBuffers"
                        };
                        for (int i = 0; i < 4; i++) {
                            intptr_t pa = kernel_dynlib_dlsym(gpid, lib_handles[4], an[i]);
                            if (pa > 0) ampr_addrs[ampr_cnt++] = (uint64_t)pa;
                        }
                        if (ampr_cnt > 0) syms[15].addr = ampr_addrs[0];
                    }

                    char extra_prx[32][128];
                    int extra_prx_cnt = 0;
                    int has_scaleform = 0;
                    int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, gpid};
                    size_t vmsz = 0;
                    if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
                        void *vmbuf = malloc(vmsz);
                        if (vmbuf) {
                            if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                                for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz;) {
                                    struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                                    if (kve->kve_structsize <= 0) break;
                                    vp += kve->kve_structsize;
                                    if (kve->kve_path[0]) {
                                        if (strstr(kve->kve_path, "Scaleform") || strstr(kve->kve_path, "scaleform"))
                                            has_scaleform = 1;
                                        if ((strstr(kve->kve_path, ".prx") || strstr(kve->kve_path, ".sprx")) &&
                                            extra_prx_cnt < 32) {
                                            int dup = 0;
                                            for (int ei = 0; ei < extra_prx_cnt; ei++) {
                                                if (strcmp(extra_prx[ei], kve->kve_path) == 0) { dup = 1; break; }
                                            }
                                            if (!dup) snprintf(extra_prx[extra_prx_cnt++], 128, "%s", kve->kve_path);
                                        }
                                    }
                                    int prot = kve->kve_protection;
                                    if (!((prot & KVME_PROT_READ) && !(prot & KVME_PROT_EXEC))) continue;
                                    uint64_t seg_sz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                                    if (seg_sz == 0 || seg_sz > 16ULL * 1024 * 1024) continue;
                                    for (uint64_t off = 0; off < seg_sz; off += CHUNK_BUF_SIZE) {
                                        if (!synapse_is_pid_alive(gpid)) break;
                                        size_t to_rd = CHUNK_BUF_SIZE;
                                        if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                                        if (mdbg_copyout(gpid, (intptr_t)(kve->kve_start + off), io_buf, to_rd) != 0) break;
                                        for (size_t b = 0; b + 8 <= to_rd; b += 8) {
                                            uint64_t val = 0;
                                            memcpy(&val, io_buf + b, 8);
                                            if (val < 0x10000ULL) continue;
                                            for (int si = 0; si < 15; si++) {
                                                if (syms[si].addr && val == syms[si].addr) syms[si].got_count++;
                                            }
                                            for (int ai = 0; ai < ampr_cnt; ai++) {
                                                if (val == ampr_addrs[ai]) { syms[15].got_count++; break; }
                                            }
                                        }
                                    }
                                }
                            }
                            free(vmbuf);
                        }
                    }

                    const char *engine = "Unknown";
                    const char *strategy = "Dump eboot.bin (Gate 1) + inspect GOT I/O & custom engine parsers";
                    if (lib_handles[8] != 0) {
                        engine = "Unity IL2CPP";
                        strategy = "Il2CppUserAssemblies.prx detected: use Addressables/TextMeshPro + Gate 2 Clean-Arena runtime text/font hook";
                    } else if (has_scaleform) {
                        engine = "Scaleform";
                        strategy = "Scaleform GFx detected: target SWF/GFx glyph & DrawText hooks via Clean-Arena";
                    } else if (g_active_app0[0]) {
                        char chk[MAX_PATH_LEN];
                        snprintf(chk, sizeof(chk), "%s/Engine", g_active_app0);
                        struct stat st;
                        if (stat(chk, &st) == 0) {
                            engine = "Unreal";
                            strategy = "Unreal Engine detected: use .locres UTF-16LE + pakchunk99-ps5_p.pak or FIOS2/IoStore Clean-Arena hook";
                        } else {
                            DIR *ad = opendir(g_active_app0);
                            if (ad) {
                                struct dirent *ent;
                                while ((ent = readdir(ad)) != NULL) {
                                    if (strstr(ent->d_name, ".ipk")) { engine = "UbiArt"; strategy = "UbiArt (.ipk) detected: hook FIOS2/open + live UTF-8/shaper"; break; }
                                    if (strstr(ent->d_name, ".rpf")) { engine = "RAGE"; strategy = "RAGE (.rpf) detected: use GXT2/YLDB memory scan or Clean-Arena text hook"; break; }
                                    if (strstr(ent->d_name, "re_chunk")) { engine = "RE Engine"; strategy = "RE Engine detected: target .msg/.pak + Font/Zlib Clean-Arena"; break; }
                                    if (strstr(ent->d_name, ".pck")) { engine = "Godot"; strategy = "Godot (.pck) detected: use PCK/PO translation + live RTL shaping"; break; }
                                }
                                closedir(ad);
                            }
                        }
                    }

                    StrBuf sb = {0};
                    sb_append(&sb, "{\"ok\":true,\"title_id\":");
                    sb_append_json_escaped(&sb, found_tid);
                    char num[128];
                    snprintf(num, sizeof(num), ",\"pid\":%d,\"engine\":", (int)gpid);
                    sb_append(&sb, num);
                    sb_append_json_escaped(&sb, engine);
                    sb_append(&sb, ",\"recommended_strategy\":");
                    sb_append_json_escaped(&sb, strategy);
                    sb_append(&sb, ",\"libraries\":[");
                    for (int li = 0; li < 11; li++) {
                        if (li > 0) sb_append(&sb, ",");
                        sb_append(&sb, "{\"name\":");
                        sb_append_json_escaped(&sb, key_libs[li]);
                        snprintf(num, sizeof(num), ",\"loaded\":%s,\"handle\":%u,\"mapbase\":\"0x%llx\"}",
                                 lib_handles[li] ? "true" : "false", lib_handles[li],
                                 (unsigned long long)lib_bases[li]);
                        sb_append(&sb, num);
                    }
                    sb_append(&sb, "],\"module_paths\":[");
                    for (int ei = 0; ei < extra_prx_cnt; ei++) {
                        if (ei > 0) sb_append(&sb, ",");
                        sb_append_json_escaped(&sb, extra_prx[ei]);
                    }
                    sb_append(&sb, "],\"got_counts\":{");
                    for (int si = 0; si < 16; si++) {
                        if (si > 0) sb_append(&sb, ",");
                        sb_append_json_escaped(&sb, syms[si].name);
                        snprintf(num, sizeof(num), ":%d", syms[si].got_count);
                        sb_append(&sb, num);
                    }
                    sb_append(&sb, "}}");
                    char hdr[96];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                    send_all(sock, hdr, strlen(hdr));
                    if (sb.len > 0) send_all(sock, sb.data, sb.len);
                    free(sb.data);
                }
            } else if (strcmp(cmd, "SYNAPSE_WATCHDOG_CLEAR") == 0) {
                char req_tid[64] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                synapse_clear_disabled(req_tid);
                const char *ok_resp = "{\"ok\":true,\"cleared\":true}\n";
                send_all(sock, ok_resp, strlen(ok_resp));
            } else if (strcmp(cmd, "SYNAPSE_ARENA_TEST") == 0) {
                char req_tid[64] = "", found_tid[16] = "", ready_err[192] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                pid_t gpid = afr_find_game_pid(req_tid, found_tid, sizeof(found_tid));
                if (gpid <= 0) {
                    const char *err = "{\"ok\":false,\"error\":\"no running game (PPSA/CUSA) found\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!synapse_is_proc_ready(gpid, ready_err, sizeof(ready_err))) {
                    char resp[256];
                    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n",
                             ready_err[0] ? ready_err : "game still booting, retry");
                    send_all(sock, resp, strlen(resp));
                } else {
                    if (g_synapse_last_arena.pid != gpid) {
                        synapse_load_arena_state();
                    }
                    int reused_rx_prot = 0, reused_rw_prot = 0;
                    int have_rx = (g_synapse_last_arena.pid == gpid &&
                                   g_synapse_last_arena.arena_base != 0 &&
                                   synapse_query_arena_vmmap(gpid, g_synapse_last_arena.arena_base, SYNAPSE_ARENA_RX_SIZE, &reused_rx_prot) &&
                                   (reused_rx_prot & 5) == 5);
                    int have_rw = (g_synapse_last_arena.pid == gpid &&
                                   g_synapse_last_arena.arena_rw != 0 &&
                                   g_synapse_last_arena.arena_rw != g_synapse_last_arena.arena_base &&
                                   synapse_query_arena_vmmap(gpid, g_synapse_last_arena.arena_rw, sizeof(Rdr2HookState), &reused_rw_prot) &&
                                   (reused_rw_prot & 3) == 3 && !(reused_rw_prot & 4));
                    if (have_rx && have_rw) {
                        char resp[576];
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":true,\"reused\":true,\"title_id\":\"%s\",\"pid\":%d,\"pid_alive\":true,"
                                 "\"arena_base\":\"0x%llx\",\"arena_size\":%llu,\"arena_rw\":\"0x%llx\",\"arena_rw_size\":%llu,"
                                 "\"rx_prot\":\"0x%x\",\"rw_prot\":\"0x%x\","
                                 "\"arena_rx_ok\":true,\"probe_verified\":true}\n",
                                 found_tid, (int)gpid,
                                 (unsigned long long)g_synapse_last_arena.arena_base,
                                 (unsigned long long)g_synapse_last_arena.arena_size,
                                 (unsigned long long)g_synapse_last_arena.arena_rw,
                                 (unsigned long long)g_synapse_last_arena.arena_rw_size,
                                 (unsigned int)reused_rx_prot, (unsigned int)reused_rw_prot);
                        send_all(sock, resp, strlen(resp));
                    } else {
                    char wd_reason[128] = "";
                    if (synapse_is_disabled(found_tid, wd_reason, sizeof(wd_reason))) {
                        char resp[256];
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":false,\"disabled\":true,\"title_id\":\"%s\",\"error\":\"%s\"}\n",
                                 found_tid, wd_reason);
                        send_all(sock, resp, strlen(resp));
                    } else {
                        uint64_t mapbase = 0, first_vaddr = 0;
                        int from_file = 0;
                        Elf64_Ehdr ehdr;
                        Elf64_Phdr phdrs[64];
                        char err_msg[768] = "";
                        if (synapse_find_eboot_layout(gpid, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, err_msg, sizeof(err_msg)) != 0) {
                            char resp[1024];
                            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n", err_msg);
                            send_all(sock, resp, strlen(resp));
                        } else {
                            uint64_t code_va = 0, code_slack = 0, state_va = 0, state_slack = 0;
                            int code_needs_rx = 0;
                            synapse_scan_eboot_slacks(gpid, mapbase, &ehdr, phdrs, first_vaddr, from_file,
                                                      &code_va, &code_needs_rx, &code_slack, &state_va, &state_slack);

                            if (code_va == 0 || state_va == 0) {
                                int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, gpid};
                                size_t vmsz = 0;
                                if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
                                    void *vmbuf = malloc(vmsz);
                                    if (vmbuf) {
                                        if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                                            for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz && (code_va == 0 || state_va == 0);) {
                                                struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                                                if (kve->kve_structsize <= 0) break;
                                                vp += kve->kve_structsize;
                                                if ((kve->kve_start & (SYNAPSE_PAGE_SIZE - 1ULL)) != 0) continue;
                                                if (!(kve->kve_protection & KVME_PROT_READ)) continue;
                                                synapse_scan_elf_slacks(gpid, kve->kve_start, &code_va, &code_needs_rx, &code_slack, &state_va, &state_slack);
                                            }
                                        }
                                        free(vmbuf);
                                    }
                                }
                            }

                            uint32_t hk = 0;
                            const char *lk_cands[3] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
                            for (int li = 0; li < 3; li++) {
                                if (kernel_dynlib_handle(gpid, lk_cands[li], &hk) == 0 && hk != 0) break;
                            }
                            uint64_t mmap_addr = 0;
                            if (hk) {
                                intptr_t pm = kernel_dynlib_dlsym(gpid, hk, "mmap");
                                if (pm > 0) mmap_addr = (uint64_t)pm;
                            }

                            const char *hot_names[5] = {
                                "sceKernelUsleep", "clock_gettime", "sceKernelGetProcessTime", "open", "sceKernelOpen"
                            };
                            uint64_t hot_addrs[5] = {0};
                            if (hk) {
                                for (int hi = 0; hi < 5; hi++) {
                                    intptr_t p = kernel_dynlib_dlsym(gpid, hk, hot_names[hi]);
                                    if (p > 0) hot_addrs[hi] = (uint64_t)p;
                                }
                            }
                            uint64_t got_slot_va = 0, orig_func_va = 0;
                            const char *got_sym = "";
                            int best_prio = 99;
                            int mib_vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, gpid};
                            size_t vmsz = 0;
                            if (sysctl(mib_vm, 4, NULL, &vmsz, NULL, 0) == 0 && vmsz > 0) {
                                void *vmbuf = malloc(vmsz);
                                if (vmbuf) {
                                    if (sysctl(mib_vm, 4, vmbuf, &vmsz, NULL, 0) == 0) {
                                        for (char *vp = (char *)vmbuf; vp < (char *)vmbuf + vmsz && best_prio > 0;) {
                                            struct kinfo_vmentry *kve = (struct kinfo_vmentry *)vp;
                                            if (kve->kve_structsize <= 0) break;
                                            vp += kve->kve_structsize;
                                            int prot = kve->kve_protection;
                                            if (!((prot & KVME_PROT_READ) && !(prot & KVME_PROT_EXEC))) continue;
                                            uint64_t seg_sz = (kve->kve_end > kve->kve_start) ? (kve->kve_end - kve->kve_start) : 0;
                                            if (seg_sz == 0 || seg_sz > 16ULL * 1024 * 1024) continue;
                                            for (uint64_t off = 0; off < seg_sz && best_prio > 0; off += CHUNK_BUF_SIZE) {
                                                size_t to_rd = CHUNK_BUF_SIZE;
                                                if (off + to_rd > seg_sz) to_rd = (size_t)(seg_sz - off);
                                                if (mdbg_copyout(gpid, (intptr_t)(kve->kve_start + off), io_buf, to_rd) != 0) break;
                                                for (size_t b = 0; b + 8 <= to_rd; b += 8) {
                                                    uint64_t val = 0;
                                                    memcpy(&val, io_buf + b, 8);
                                                    for (int hi = 0; hi < 5 && hi < best_prio; hi++) {
                                                        if (hot_addrs[hi] && val == hot_addrs[hi]) {
                                                            best_prio = hi;
                                                            got_slot_va = kve->kve_start + off + b;
                                                            orig_func_va = val;
                                                            got_sym = hot_names[hi];
                                                            break;
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    free(vmbuf);
                                }
                            }

                            if (code_va == 0 || state_va == 0 || mmap_addr == 0 || got_slot_va == 0) {
                                char resp[384];
                                snprintf(resp, sizeof(resp),
                                         "{\"ok\":false,\"error\":\"missing prerequisite\",\"code_va\":\"0x%llx\","
                                         "\"state_va\":\"0x%llx\",\"mmap_addr\":\"0x%llx\",\"got_slot_va\":\"0x%llx\"}\n",
                                         (unsigned long long)code_va, (unsigned long long)state_va,
                                         (unsigned long long)mmap_addr, (unsigned long long)got_slot_va);
                                send_all(sock, resp, strlen(resp));
                            } else {
                                int state_rw_ok = synapse_verify_rw_state_va(gpid, &state_va, &state_slack);
                                if (!state_rw_ok) {
                                    char resp[384];
                                    snprintf(resp, sizeof(resp),
                                             "{\"ok\":false,\"error\":\"state_va outside RW vm_map\",\"state_va\":\"0x%llx\"}\n",
                                             (unsigned long long)state_va);
                                    send_all(sock, resp, strlen(resp));
                                } else {
                                int code_rx_ok = 1;
                                intptr_t rodata_pg = (intptr_t)(code_va & ~(SYNAPSE_PAGE_SIZE - 1ULL));
                                if (code_needs_rx) {
                                    if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0 &&
                                        kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0) {
                                        code_rx_ok = 0;
                                    }
                                }

                                SynapseState st_init;
                                memset(&st_init, 0, sizeof(st_init));
                                st_init.mmap_addr = mmap_addr;
                                st_init.orig_func = orig_func_va;

                                uint8_t boot[192];
                                memset(boot, 0xCC, sizeof(boot));
                                uint32_t init_arena_sz = have_rx ? (4U * 1024U * 1024U) : (1U * 1024U * 1024U);
                                size_t boot_len = synapse_build_bootstrapper(boot, state_va, init_arena_sz);

                                if (!code_rx_ok ||
                                    mdbg_copyin(gpid, &st_init, (intptr_t)state_va, sizeof(st_init)) != 0 ||
                                    mdbg_copyin(gpid, boot, (intptr_t)code_va, boot_len) != 0) {
                                    if (code_needs_rx && code_rx_ok && synapse_is_pid_alive(gpid)) {
                                        if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0) {
                                            kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
                                        }
                                    }
                                    const char *err = "{\"ok\":false,\"error\":\"failed writing split RX/RW bootstrapper\"}\n";
                                    send_all(sock, err, strlen(err));
                                } else {
                                    if (mdbg_copyin(gpid, &code_va, (intptr_t)got_slot_va, 8) != 0) {
                                        if (code_needs_rx && code_rx_ok && synapse_is_pid_alive(gpid)) {
                                            if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0) {
                                                kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
                                            }
                                        }
                                        const char *err = "{\"ok\":false,\"error\":\"mdbg_copyin GOT hook failed\"}\n";
                                        send_all(sock, err, strlen(err));
                                    } else {
                                        SynapseState st_cur;
                                        memset(&st_cur, 0, sizeof(st_cur));
                                        int pid_alive = 1;
                                        int waited_ms = 0;
                                        for (int iter = 0; iter < 300; iter++) {
                                            usleep(10000);
                                            waited_ms += 10;
                                            if (!synapse_is_pid_alive(gpid)) {
                                                pid_alive = 0;
                                                synapse_disable_title(found_tid, "Game process exited during SYNAPSE_ARENA_TEST poll");
                                                break;
                                            }
                                            if (mdbg_copyout(gpid, (intptr_t)state_va, &st_cur, sizeof(st_cur)) == 0 &&
                                                st_cur.state == 2) {
                                                break;
                                            }
                                        }

                                        /* Mandatory 100% GOT restoration on any path (success, timeout, or error) */
                                        int got_restored = 0;
                                        pid_alive = synapse_is_pid_alive(gpid);
                                        if (pid_alive && got_slot_va != 0 && orig_func_va != 0 &&
                                            mdbg_copyin(gpid, &orig_func_va, (intptr_t)got_slot_va, 8) == 0) {
                                            uint64_t check_got = 0;
                                            if (mdbg_copyout(gpid, (intptr_t)got_slot_va, &check_got, 8) == 0 &&
                                                check_got == orig_func_va) {
                                                got_restored = 1;
                                            }
                                        }

                                        /* Always restore .rodata page permission back to PROT_READ if promoted */
                                        if (code_needs_rx && code_rx_ok && synapse_is_pid_alive(gpid)) {
                                            if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0) {
                                                kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
                                            }
                                        }

                                        int arena_rx_ok = 0;
                                        int jit_fallback_checked = 0;
                                        int probe_verified = 0;
                                        int rx_prot_val = reused_rx_prot, rw_prot_val = 0;
                                        uint64_t final_rx_base = have_rx ? g_synapse_last_arena.arena_base : 0;
                                        uint64_t final_rx_size = have_rx ? g_synapse_last_arena.arena_size : 0;
                                        uint64_t final_rw_base = 0, final_rw_size = 0;
                                        pid_alive = synapse_is_pid_alive(gpid);
                                        int arena_vm_ok = (pid_alive && st_cur.state == 2 &&
                                                           synapse_is_arena_in_vmmap(gpid, st_cur.arena_base, SYNAPSE_ARENA_RX_SIZE));
                                        if (arena_vm_ok) {
                                            if (!have_rx) {
                                                /* First block becomes arena_rx (0x5) */
                                                final_rx_base = st_cur.arena_base;
                                                final_rx_size = st_cur.arena_size;
                                                if (kernel_set_vmem_protection(gpid, (intptr_t)final_rx_base,
                                                                               (size_t)SYNAPSE_ARENA_RX_SIZE, PROT_READ | PROT_EXEC) == 0 ||
                                                    kernel_mprotect(gpid, (intptr_t)final_rx_base,
                                                                    (size_t)SYNAPSE_ARENA_RX_SIZE, PROT_READ | PROT_EXEC) == 0) {
                                                    if (synapse_query_arena_vmmap(gpid, final_rx_base, SYNAPSE_ARENA_RX_SIZE, &rx_prot_val) &&
                                                        (rx_prot_val & 5) == 5) {
                                                        arena_rx_ok = 1;
                                                    }
                                                }
                                                /* Now allocate separate arena_rw (0x3) via second bootstrapper pass */
                                                if (arena_rx_ok && synapse_is_pid_alive(gpid)) {
                                                    boot_len = synapse_build_bootstrapper(boot, state_va, 4U * 1024U * 1024U);
                                                    if (code_needs_rx) {
                                                        kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_WRITE);
                                                    }
                                                    mdbg_copyin(gpid, boot, (intptr_t)code_va, boot_len);
                                                    SynapseState st_rw_init;
                                                    memset(&st_rw_init, 0, sizeof(st_rw_init));
                                                    st_rw_init.mmap_addr = mmap_addr;
                                                    st_rw_init.orig_func = orig_func_va;
                                                    if (code_needs_rx) {
                                                        kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ | PROT_EXEC);
                                                    }
                                                    if (mdbg_copyin(gpid, &st_rw_init, (intptr_t)state_va, sizeof(st_rw_init)) == 0 &&
                                                        mdbg_copyin(gpid, &code_va, (intptr_t)got_slot_va, 8) == 0) {
                                                        SynapseState st_rw_cur;
                                                        memset(&st_rw_cur, 0, sizeof(st_rw_cur));
                                                        for (int it2 = 0; it2 < 300; it2++) {
                                                            usleep(10000);
                                                            if (!synapse_is_pid_alive(gpid)) { pid_alive = 0; break; }
                                                            if (mdbg_copyout(gpid, (intptr_t)state_va, &st_rw_cur, sizeof(st_rw_cur)) == 0 &&
                                                                st_rw_cur.state == 2) {
                                                                break;
                                                            }
                                                        }
                                                        if (synapse_is_pid_alive(gpid)) {
                                                            mdbg_copyin(gpid, &orig_func_va, (intptr_t)got_slot_va, 8);
                                                        }
                                                        if (code_needs_rx && synapse_is_pid_alive(gpid)) {
                                                            if (kernel_set_vmem_protection(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ) != 0) {
                                                                kernel_mprotect(gpid, rodata_pg, (size_t)SYNAPSE_PAGE_SIZE, PROT_READ);
                                                            }
                                                        }
                                                        if (st_rw_cur.state == 2 &&
                                                            st_rw_cur.arena_base != final_rx_base &&
                                                            synapse_query_arena_vmmap(gpid, st_rw_cur.arena_base, sizeof(Rdr2HookState), &rw_prot_val) &&
                                                            (rw_prot_val & 3) == 3 && !(rw_prot_val & 4)) {
                                                            final_rw_base = st_rw_cur.arena_base;
                                                            final_rw_size = st_rw_cur.arena_size;
                                                        }
                                                    }
                                                }
                                            } else {
                                                /* Reused arena_rx (already 0x5); st_cur is our separate arena_rw (0x3) */
                                                arena_rx_ok = 1;
                                                if (st_cur.arena_base != final_rx_base &&
                                                    synapse_query_arena_vmmap(gpid, st_cur.arena_base, sizeof(Rdr2HookState), &rw_prot_val) &&
                                                    (rw_prot_val & 3) == 3 && !(rw_prot_val & 4)) {
                                                    final_rw_base = st_cur.arena_base;
                                                    final_rw_size = st_cur.arena_size;
                                                }
                                            }

                                            const uint8_t probe_fn[6] = {0xB8, 0x35, 0x4E, 0x59, 0x53, 0xC3}; /* mov eax, 'SYN5'; ret */
                                            uint8_t probe_rd[6] = {0};
                                            if (synapse_is_pid_alive(gpid) && final_rx_base != 0 &&
                                                mdbg_copyin(gpid, probe_fn, (intptr_t)final_rx_base, sizeof(probe_fn)) == 0 &&
                                                mdbg_copyout(gpid, (intptr_t)final_rx_base, probe_rd, sizeof(probe_rd)) == 0 &&
                                                memcmp(probe_fn, probe_rd, sizeof(probe_fn)) == 0) {
                                                probe_verified = 1;
                                            }
                                            pid_alive = synapse_is_pid_alive(gpid);
                                        }

                                        int all_ok = (pid_alive && st_cur.state == 2 &&
                                                      arena_vm_ok && got_restored && arena_rx_ok &&
                                                      final_rw_base != 0 && probe_verified);
                                        if (all_ok) {
                                            g_synapse_last_arena.pid = gpid;
                                            g_synapse_last_arena.arena_base = final_rx_base;
                                            g_synapse_last_arena.arena_size = final_rx_size;
                                            g_synapse_last_arena.arena_rw = final_rw_base;
                                            g_synapse_last_arena.arena_rw_size = final_rw_size;
                                            synapse_save_arena_state(gpid, final_rx_base, final_rx_size, final_rw_base, final_rw_size);
                                        }
                                        const char *arena_err = "";
                                        if (!all_ok) {
                                            if (!pid_alive) arena_err = "game process exited during GOT hook poll";
                                            else if (st_cur.state != 2) arena_err = "bootstrapper timeout (state != 2)";
                                            else if (!arena_vm_ok) arena_err = "invalid arena_base from mmap";
                                            else if (!got_restored) arena_err = "failed restoring original GOT slot";
                                            else if (!arena_rx_ok) arena_err = "failed setting RX on arena_base";
                                            else if (final_rw_base == 0) arena_err = "failed allocating separate RW arena_rw (0x3)";
                                            else if (!probe_verified) arena_err = "arena probe write/read verification failed";
                                            else arena_err = "synapse arena test failed";
                                        }
                                        char resp[1024];
                                        snprintf(resp, sizeof(resp),
                                                 "{\"ok\":%s,\"error\":\"%s\",\"title_id\":\"%s\",\"pid\":%d,\"pid_alive\":%s,"
                                                 "\"code_va\":\"0x%llx\",\"code_slack\":%llu,\"code_from_rodata\":%s,"
                                                 "\"state_va\":\"0x%llx\",\"state_slack\":%llu,"
                                                 "\"got_sym\":\"%s\",\"got_slot_va\":\"0x%llx\",\"got_restored\":%s,"
                                                 "\"state\":%llu,\"call_count\":%llu,\"waited_ms\":%d,"
                                                 "\"arena_base\":\"0x%llx\",\"arena_size\":%llu,"
                                                 "\"arena_rw\":\"0x%llx\",\"arena_rw_size\":%llu,"
                                                 "\"rx_prot\":\"0x%x\",\"rw_prot\":\"0x%x\","
                                                 "\"arena_rx_256k\":%s,\"jit_fallback_checked\":%s,\"probe_verified\":%s}\n",
                                                 all_ok ? "true" : "false", arena_err, found_tid, (int)gpid,
                                                 pid_alive ? "true" : "false",
                                                 (unsigned long long)code_va, (unsigned long long)code_slack,
                                                 code_needs_rx ? "true" : "false",
                                                 (unsigned long long)state_va, (unsigned long long)state_slack,
                                                 got_sym, (unsigned long long)got_slot_va,
                                                 got_restored ? "true" : "false",
                                                 (unsigned long long)st_cur.state,
                                                 (unsigned long long)st_cur.call_count, waited_ms,
                                                 (unsigned long long)final_rx_base,
                                                 (unsigned long long)final_rx_size,
                                                 (unsigned long long)final_rw_base,
                                                 (unsigned long long)final_rw_size,
                                                 (unsigned int)rx_prot_val, (unsigned int)rw_prot_val,
                                                 arena_rx_ok ? "true" : "false",
                                                 jit_fallback_checked ? "true" : "false",
                                                 probe_verified ? "true" : "false");
                                        send_all(sock, resp, strlen(resp));
                                    }
                                }
                                }
                            }
                        }
                    }
                    }
                }
            } else if (strcmp(cmd, "SYNAPSE_RDR2_HOOK") == 0) {
                char req_tid[64] = "", found_tid[16] = "", ready_err[192] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                uint64_t req_arena = json_get_u64_hex(line, "arena_base", 0);
                long long req_mode_ll = json_get_ll(line, "mode", ARABI_MODE_PURE_CAPTURE);
                uint32_t req_mode = (req_mode_ll >= 0 && req_mode_ll <= 2) ? (uint32_t)req_mode_ll : ARABI_MODE_PURE_CAPTURE;
                long long req_submode_ll = json_get_ll(line, "text_submode", 0);
                uint32_t req_submode = (req_submode_ll == 1) ? 1U : 0U;
                synapse_clear_disabled(NULL);

                pid_t gpid = afr_find_game_pid(req_tid, found_tid, sizeof(found_tid));
                if (gpid <= 0) {
                    const char *err = "{\"ok\":false,\"error\":\"no running game found\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (!synapse_is_proc_eboot_ready(gpid, ready_err, sizeof(ready_err))) {
                    char resp[256];
                    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n",
                             ready_err[0] ? ready_err : "game still booting, retry");
                    send_all(sock, resp, strlen(resp));
                } else if (RDR2_MENU_PIC_BLOB_LEN < 16 || RDR2_MENU_PIC_BLOB_LEN > SYNAPSE_ARENA_RX_SIZE) {
                    const char *err = "{\"ok\":false,\"error\":\"invalid RDR2_MENU_PIC_BLOB size\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    uint64_t mapbase = 0, first_vaddr = 0;
                    int from_file = 0;
                    Elf64_Ehdr ehdr;
                    Elf64_Phdr phdrs[64];
                    char err_msg[768] = "";
                    if (synapse_find_eboot_layout(gpid, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, err_msg, sizeof(err_msg)) != 0) {
                        char resp[1024];
                        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n", err_msg);
                        send_all(sock, resp, strlen(resp));
                    } else {
                        uint64_t arena_base = 0, arena_rw_reg = 0, rw_total_sz = 0;
                        if (req_arena != 0 && g_synapse_last_arena.pid == gpid && g_synapse_last_arena.arena_base == req_arena) {
                            arena_base = g_synapse_last_arena.arena_base;
                            arena_rw_reg = g_synapse_last_arena.arena_rw;
                            rw_total_sz = g_synapse_last_arena.arena_rw_size;
                        }
                        if ((arena_base == 0 || arena_rw_reg == 0) &&
                            synapse_ensure_arenas(gpid, found_tid, mapbase, &ehdr, phdrs, first_vaddr, from_file,
                                                  io_buf, &arena_base, &arena_rw_reg, &rw_total_sz,
                                                  err_msg, sizeof(err_msg)) != 0) {
                            char resp[1024];
                            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n",
                                     err_msg[0] ? err_msg : "arena allocation failed");
                            send_all(sock, resp, strlen(resp));
                        } else {
                            uint64_t oodle_fn_va = 0, oodle_str_va = 0;
                            uint8_t oodle_prol[16] = {0};
                            uint8_t oodle_prol_len = 0;
                            int oodle_fb = 0;
                            int oodle_found = (synapse_find_oodle_decode_some(
                                gpid, found_tid, mapbase, &ehdr, phdrs, first_vaddr,
                                io_buf, &oodle_fn_va, &oodle_str_va, oodle_prol, &oodle_prol_len, &oodle_fb) == 0);

                            uint64_t zlib_fn_va = 0, zlib_str_va = 0;
                            uint8_t zlib_prol[16] = {0};
                            uint8_t zlib_prol_len = 0;
                            int zlib_fb = 0;
                            int zlib_found = (synapse_find_zlib_inflate(
                                gpid, found_tid, mapbase, &ehdr, phdrs, first_vaddr,
                                io_buf, &zlib_fn_va, &zlib_str_va, zlib_prol, &zlib_prol_len, &zlib_fb) == 0);

                            /* Find .text tail slack for 7 x 16-byte relays (112 bytes aligned) */
                            uint64_t tramp_base = 0;
                            for (int pi = 0; pi < ehdr.e_phnum && pi < 64; pi++) {
                                if (phdrs[pi].p_type == PT_LOAD && (phdrs[pi].p_flags & PF_X)) {
                                    uint64_t seg_va = mapbase + (phdrs[pi].p_vaddr - first_vaddr);
                                    uint64_t text_end = seg_va + phdrs[pi].p_memsz;
                                    uint64_t page_end = (text_end + (SYNAPSE_PAGE_SIZE - 1ULL)) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
                                    uint64_t cand = (text_end + 15ULL) & ~15ULL;
                                    if (cand + 112ULL <= page_end) tramp_base = cand;
                                    break;
                                }
                            }

                            uint64_t arena_tramp_off = (RDR2_MENU_PIC_BLOB_LEN + 15ULL) & ~15ULL;
                            int arena_fit = (arena_tramp_off + 224ULL <= SYNAPSE_ARENA_RX_SIZE);

                            if ((!oodle_found && !zlib_found) || tramp_base == 0 || !arena_fit) {
                                char resp[448];
                                snprintf(resp, sizeof(resp),
                                         "{\"ok\":false,\"error\":\"Oodle/zlib/trampoline check failed\","
                                         "\"oodle_found\":%s,\"oodle_va\":\"0x%llx\",\"zlib_found\":%s,\"zlib_va\":\"0x%llx\","
                                         "\"tramp_va\":\"0x%llx\",\"arena_fit\":%s}\n",
                                         oodle_found ? "true" : "false", (unsigned long long)oodle_fn_va,
                                         zlib_found ? "true" : "false", (unsigned long long)zlib_fn_va,
                                         (unsigned long long)tramp_base, arena_fit ? "true" : "false");
                                send_all(sock, resp, strlen(resp));
                            } else {
                                uint64_t arena_rx = arena_base;
                                uint64_t arena_rw = arena_rw_reg;
                                uint64_t arena_tramp_5 = arena_rx + arena_tramp_off + (5ULL * 32ULL);
                                uint64_t arena_tramp_6 = arena_rx + arena_tramp_off + (6ULL * 32ULL);
                                uint64_t tramp_va_5 = tramp_base + (5ULL * 16ULL);
                                uint64_t tramp_va_6 = tramp_base + (6ULL * 16ULL);
                                uint64_t entry_va_5 = arena_rx + 0x30ULL;
                                uint64_t entry_va_6 = arena_rx + 0x38ULL;

                                Rdr2HookState *st_init = (Rdr2HookState *)calloc(1, sizeof(Rdr2HookState));
                                uint8_t *pic_buf = (uint8_t *)malloc(RDR2_MENU_PIC_BLOB_LEN);
                                int rw_ok = 0, rx_ok = 0, tramp_ok = 0, patched_cnt = 0;
                                int target_cnt = (oodle_found ? 1 : 0) + (zlib_found ? 1 : 0);
                                int arena_prot = 0, rw_prot = 0;
                                int sigstop_used = 0;

                                /* Atomic pause for patching: guaranteed SIGCONT on every exit path */
                                if (kill(gpid, SIGSTOP) == 0) sigstop_used = 1;

                                if (st_init && pic_buf) {
                                    if (rw_total_sz < sizeof(Rdr2HookState)) {
                                        static const uint64_t PROBE_SIZES[3] = {4ULL * 1024ULL * 1024ULL, 2ULL * 1024ULL * 1024ULL, 1ULL * 1024ULL * 1024ULL};
                                        for (int psi = 0; psi < 3; psi++) {
                                            if (synapse_query_arena_vmmap(gpid, arena_rw, PROBE_SIZES[psi], NULL)) {
                                                rw_total_sz = PROBE_SIZES[psi];
                                                break;
                                            }
                                        }
                                        if (rw_total_sz < sizeof(Rdr2HookState)) rw_total_sz = sizeof(Rdr2HookState);
                                    }

                                    st_init->mode = req_mode;
                                    st_init->text_submode = req_submode;
                                    st_init->arena_rw_base = arena_rw;
                                    st_init->arena_rw_size = rw_total_sz;
                                    st_init->orig_oodle_decompress = oodle_found ? arena_tramp_5 : 0ULL;
                                    st_init->orig_zlib_inflate = zlib_found ? arena_tramp_6 : 0ULL;
                                    st_init->oodle_hits = 0U;
                                    st_init->gate_hits = 0U;
                                    st_init->zlib_hits = 0U;
                                    st_init->zlib_gate_hits = 0U;
                                    st_init->oodle_raw_hits = 0U;
                                    st_init->text_hits = 0U;
                                    st_init->swap_done = 0U;
                                    st_init->swap_decoder = 0ULL;
                                    st_init->swap_stream_off = 0ULL;
                                    st_init->swap_total = 0ULL;
                                    st_init->swap_mode = 1U; /* Default: Identity Swap (isolation test) */

                                    /* Verify full 2 MB shadow_buf in actual KERN_PROC_VMMAP (16KB PS5 page aligned) */
                                    uint64_t sh_va = (arena_rw + sizeof(Rdr2HookState) + (SYNAPSE_PAGE_SIZE - 1ULL)) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
                                    uint64_t sh_sz = 2ULL * 1024ULL * 1024ULL;
                                    int sh_prot = 0;
                                    if (sh_va + sh_sz <= arena_rw + rw_total_sz &&
                                        synapse_query_arena_vmmap(gpid, sh_va, sh_sz, &sh_prot) &&
                                        (sh_prot & 3) == 3 && !(sh_prot & 4)) {
                                        st_init->shadow_buf_va = sh_va;
                                        st_init->shadow_buf_size = (uint32_t)sh_sz;

                                        /* Optional external font for swap_mode=2 loaded from PS5 disk (never embedded in ELF) */
                                        char ext_paths[2][160];
                                        snprintf(ext_paths[0], sizeof(ext_paths[0]), "/data/arabi/%s/font_lib_efigs_ar.gfx", found_tid);
                                        snprintf(ext_paths[1], sizeof(ext_paths[1]), "/data/arabi/font_lib_efigs_ar.gfx");
                                        uint64_t ar_va = (sh_va + sh_sz + (SYNAPSE_PAGE_SIZE - 1ULL)) & ~(SYNAPSE_PAGE_SIZE - 1ULL);
                                        for (int epi = 0; epi < 2; epi++) {
                                            struct stat fst;
                                            if (stat(ext_paths[epi], &fst) == 0 && fst.st_size > 16 && fst.st_size <= 1487443) {
                                                uint64_t fsz = (uint64_t)fst.st_size;
                                                int ar_prot = 0;
                                                if (ar_va + fsz <= arena_rw + rw_total_sz &&
                                                    synapse_query_arena_vmmap(gpid, ar_va, fsz, &ar_prot) &&
                                                    (ar_prot & 3) == 3 && !(ar_prot & 4)) {
                                                    uint8_t *fbuf = (uint8_t *)malloc((size_t)fsz);
                                                    if (fbuf) {
                                                        int ffd = open(ext_paths[epi], O_RDONLY);
                                                        if (ffd >= 0) {
                                                            ssize_t fr = read(ffd, fbuf, (size_t)fsz);
                                                            close(ffd);
                                                            if (fr == (ssize_t)fsz &&
                                                                synapse_mdbg_copyin_chunked(gpid, fbuf, ar_va, (size_t)fsz) == 0) {
                                                                st_init->font_gfx_va = ar_va;
                                                                st_init->font_gfx_size = (uint32_t)fsz;
                                                            }
                                                        }
                                                        free(fbuf);
                                                    }
                                                }
                                                break;
                                            }
                                        }
                                    }

                                    if (synapse_mdbg_copyin_chunked(gpid, st_init, arena_rw, sizeof(Rdr2HookState)) == 0) {
                                        rw_ok = 1;
                                    }

                                    memcpy(pic_buf, RDR2_MENU_PIC_BLOB, RDR2_MENU_PIC_BLOB_LEN);
                                    memcpy(pic_buf + 8, &arena_rw, sizeof(uint64_t));

                                    uint8_t arena_tramp_buf[224];
                                    memset(arena_tramp_buf, 0xCC, sizeof(arena_tramp_buf));
                                    if (oodle_found) {
                                        uint8_t *tp = arena_tramp_buf + (5 * 32);
                                        uint64_t resume_va = oodle_fn_va + (uint64_t)oodle_prol_len;
                                        memcpy(tp, oodle_prol, oodle_prol_len);
                                        tp[oodle_prol_len] = 0x48;
                                        tp[oodle_prol_len + 1] = 0xB8;
                                        memcpy(tp + oodle_prol_len + 2, &resume_va, 8);
                                        tp[oodle_prol_len + 10] = 0xFF;
                                        tp[oodle_prol_len + 11] = 0xE0;
                                    }
                                    if (zlib_found) {
                                        uint8_t *tp = arena_tramp_buf + (6 * 32);
                                        uint64_t resume_va = zlib_fn_va + (uint64_t)zlib_prol_len;
                                        memcpy(tp, zlib_prol, zlib_prol_len);
                                        tp[zlib_prol_len] = 0x48;
                                        tp[zlib_prol_len + 1] = 0xB8;
                                        memcpy(tp + zlib_prol_len + 2, &resume_va, 8);
                                        tp[zlib_prol_len + 10] = 0xFF;
                                        tp[zlib_prol_len + 11] = 0xE0;
                                    }

                                    if (rw_ok) {
                                        kernel_set_vmem_protection(gpid, (intptr_t)arena_rx, (size_t)SYNAPSE_ARENA_RX_SIZE, PROT_READ | PROT_WRITE);
                                        uint64_t arena_tramp_0 = arena_rx + arena_tramp_off;
                                        if (mdbg_copyin(gpid, pic_buf, (intptr_t)arena_rx, RDR2_MENU_PIC_BLOB_LEN) == 0 &&
                                            mdbg_copyin(gpid, arena_tramp_buf, (intptr_t)arena_tramp_0, sizeof(arena_tramp_buf)) == 0) {
                                            uint8_t chk[16] = {0};
                                            uint8_t tchk[224] = {0};
                                            if (mdbg_copyout(gpid, (intptr_t)arena_rx, chk, sizeof(chk)) == 0 &&
                                                memcmp(chk, pic_buf, sizeof(chk)) == 0 &&
                                                mdbg_copyout(gpid, (intptr_t)arena_tramp_0, tchk, sizeof(tchk)) == 0 &&
                                                memcmp(tchk, arena_tramp_buf, sizeof(tchk)) == 0) {
                                                if (kernel_set_vmem_protection(gpid, (intptr_t)arena_rx, (size_t)SYNAPSE_ARENA_RX_SIZE, PROT_READ | PROT_EXEC) == 0 ||
                                                    kernel_mprotect(gpid, (intptr_t)arena_rx, (size_t)SYNAPSE_ARENA_RX_SIZE, PROT_READ | PROT_EXEC) == 0) {
                                                    if (synapse_query_arena_vmmap(gpid, arena_rx, SYNAPSE_ARENA_RX_SIZE, &arena_prot) &&
                                                        (arena_prot & 5) == 5 &&
                                                        synapse_query_arena_vmmap(gpid, arena_rw, sizeof(Rdr2HookState), &rw_prot) &&
                                                        (rw_prot & 3) == 3 && !(rw_prot & 4)) {
                                                        rx_ok = 1;
                                                    }
                                                }
                                            }
                                        }
                                    }

                                    uint8_t orig_tramp_5[12] = {0}, orig_tramp_6[12] = {0};
                                    if (rx_ok) {
                                        tramp_ok = 1;
                                        if (oodle_found) {
                                            uint8_t tc[12] = {0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xE0};
                                            memcpy(tc + 2, &entry_va_5, 8);
                                            uint8_t tchk[12] = {0};
                                            if (mdbg_copyout(gpid, (intptr_t)tramp_va_5, orig_tramp_5, 12) != 0 ||
                                                mdbg_copyin(gpid, tc, (intptr_t)tramp_va_5, 12) != 0 ||
                                                mdbg_copyout(gpid, (intptr_t)tramp_va_5, tchk, 12) != 0 ||
                                                memcmp(tc, tchk, 12) != 0) tramp_ok = 0;
                                        }
                                        if (tramp_ok && zlib_found) {
                                            uint8_t tc[12] = {0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xE0};
                                            memcpy(tc + 2, &entry_va_6, 8);
                                            uint8_t tchk[12] = {0};
                                            if (mdbg_copyout(gpid, (intptr_t)tramp_va_6, orig_tramp_6, 12) != 0 ||
                                                mdbg_copyin(gpid, tc, (intptr_t)tramp_va_6, 12) != 0 ||
                                                mdbg_copyout(gpid, (intptr_t)tramp_va_6, tchk, 12) != 0 ||
                                                memcmp(tc, tchk, 12) != 0) tramp_ok = 0;
                                        }
                                    }

                                    if (tramp_ok) {
                                        memset(&g_rdr2_hook, 0, sizeof(g_rdr2_hook));
                                        g_rdr2_hook.pid = gpid;
                                        g_rdr2_hook.hook_cnt = 7;
                                        g_rdr2_hook.hook_mask = (oodle_found ? (1u << 5) : 0u) | (zlib_found ? (1u << 6) : 0u);
                                        g_rdr2_hook.arena_rx = arena_rx;
                                        g_rdr2_hook.arena_rw = arena_rw;

                                        struct {
                                            int en; int slot; uint64_t fn; uint64_t tr; uint64_t atr;
                                            const uint8_t *pr; uint8_t plen; const uint8_t *otr;
                                        } slots[2] = {
                                            {oodle_found, 5, oodle_fn_va, tramp_va_5, arena_tramp_5, oodle_prol, oodle_prol_len, orig_tramp_5},
                                            {zlib_found,  6, zlib_fn_va,  tramp_va_6, arena_tramp_6, zlib_prol,  zlib_prol_len,  orig_tramp_6}
                                        };
                                        for (int si = 0; si < 2; si++) {
                                            if (!slots[si].en) continue;
                                            int idx = slots[si].slot;
                                            g_rdr2_hook.arena_tramp_va[idx] = slots[si].atr;
                                            g_rdr2_hook.tramp_va[idx] = slots[si].tr;
                                            g_rdr2_hook.orig_get_text_va[idx] = slots[si].fn;
                                            memcpy(g_rdr2_hook.orig_prol[idx], slots[si].pr, slots[si].plen);
                                            g_rdr2_hook.orig_prol_len[idx] = slots[si].plen;
                                            memcpy(g_rdr2_hook.orig_tramp[idx], slots[si].otr, 12);

                                            uint8_t detour[16];
                                            memset(detour, 0x90, sizeof(detour));
                                            detour[0] = 0xE9;
                                            int32_t jmp_rel = (int32_t)((int64_t)slots[si].tr - (int64_t)(slots[si].fn + 5ULL));
                                            memcpy(detour + 1, &jmp_rel, 4);
                                            uint8_t det_chk[16] = {0};
                                            if (mdbg_copyin(gpid, detour, (intptr_t)slots[si].fn, slots[si].plen) == 0 &&
                                                mdbg_copyout(gpid, (intptr_t)slots[si].fn, det_chk, slots[si].plen) == 0 &&
                                                memcmp(detour, det_chk, slots[si].plen) == 0) {
                                                patched_cnt++;
                                            }
                                        }
                                        g_rdr2_hook.active = (target_cnt > 0 && patched_cnt == target_cnt);
                                    }
                                }

                                if (sigstop_used) {
                                    kill(gpid, SIGCONT);
                                }

                                free(st_init);
                                free(pic_buf);

                                int all_ok = (target_cnt > 0 && patched_cnt == target_cnt);
                                char resp[896];
                                snprintf(resp, sizeof(resp),
                                         "{\"ok\":%s,\"title_id\":\"%s\",\"pid\":%d,\"gate\":\"universal_decodesome_zlib_v2\","
                                         "\"arena_rx\":\"0x%llx\",\"arena_rw\":\"0x%llx\","
                                         "\"rw_ok\":%d,\"rx_ok\":%d,\"tramp_ok\":%d,\"patched_cnt\":%d,"
                                         "\"oodle_va\":\"0x%llx\",\"oodle_fb\":%d,\"zlib_va\":\"0x%llx\",\"zlib_fb\":%d,"
                                         "\"sigstop_used\":%s,\"mode\":%u,\"pic_bytes\":%zu,\"prologue_patched\":%s}\n",
                                         all_ok ? "true" : "false", found_tid, (int)gpid,
                                         (unsigned long long)arena_rx, (unsigned long long)arena_rw,
                                         rw_ok, rx_ok, tramp_ok, patched_cnt,
                                         (unsigned long long)oodle_fn_va, oodle_fb,
                                         (unsigned long long)zlib_fn_va, zlib_fb,
                                         sigstop_used ? "true" : "false",
                                         req_mode, RDR2_MENU_PIC_BLOB_LEN, all_ok ? "true" : "false");
                                send_all(sock, resp, strlen(resp));
                            }
                        }
                    }
                }
            } else if (strcmp(cmd, "SYNAPSE_RDR2_UNHOOK") == 0) {
                if (!g_rdr2_hook.active || !synapse_is_pid_alive(g_rdr2_hook.pid)) {
                    g_rdr2_hook.active = 0;
                    const char *err = "{\"ok\":false,\"error\":\"no active RDR2 hook\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    int cnt = (g_rdr2_hook.hook_cnt > 0 && g_rdr2_hook.hook_cnt <= 7) ? g_rdr2_hook.hook_cnt : 7;
                    uint32_t mask = g_rdr2_hook.hook_mask ? g_rdr2_hook.hook_mask : 0x7Fu;
                    int expected = 0, prol_restored = 0, tramp_restored = 0;
                    int stopped = (kill(g_rdr2_hook.pid, SIGSTOP) == 0);
                    for (int fi = 0; fi < cnt; fi++) {
                        if (!(mask & (1u << fi))) continue;
                        expected++;
                        size_t plen = (g_rdr2_hook.orig_prol_len[fi] >= 6 && g_rdr2_hook.orig_prol_len[fi] <= 16)
                                      ? (size_t)g_rdr2_hook.orig_prol_len[fi] : 6U;
                        uint8_t pr_rd[16] = {0};
                        if (mdbg_copyin(g_rdr2_hook.pid, g_rdr2_hook.orig_prol[fi], (intptr_t)g_rdr2_hook.orig_get_text_va[fi], plen) == 0 &&
                            mdbg_copyout(g_rdr2_hook.pid, (intptr_t)g_rdr2_hook.orig_get_text_va[fi], pr_rd, plen) == 0 &&
                            memcmp(pr_rd, g_rdr2_hook.orig_prol[fi], plen) == 0) {
                            prol_restored++;
                        }
                        uint8_t tr_rd[12] = {0};
                        if (mdbg_copyin(g_rdr2_hook.pid, g_rdr2_hook.orig_tramp[fi], (intptr_t)g_rdr2_hook.tramp_va[fi], 12) == 0 &&
                            mdbg_copyout(g_rdr2_hook.pid, (intptr_t)g_rdr2_hook.tramp_va[fi], tr_rd, 12) == 0 &&
                            memcmp(tr_rd, g_rdr2_hook.orig_tramp[fi], 12) == 0) {
                            tramp_restored++;
                        }
                    }
                    if (stopped) kill(g_rdr2_hook.pid, SIGCONT);
                    if (prol_restored == expected) g_rdr2_hook.active = 0;
                    char resp[256];
                    snprintf(resp, sizeof(resp),
                             "{\"ok\":%s,\"restored_prologues\":%d,\"restored_tramps\":%d}\n",
                             (prol_restored == expected && tramp_restored == expected) ? "true" : "false",
                             prol_restored, tramp_restored);
                    send_all(sock, resp, strlen(resp));
                }
            } else if (strcmp(cmd, "SYNAPSE_RDR2_RELOAD_FONT") == 0) {
                char found_tid[16] = "", ready_err[192] = "", err_msg[768] = "";
                pid_t gpid = g_rdr2_hook.pid > 0 ? g_rdr2_hook.pid : afr_find_game_pid("CUSA08519", found_tid, sizeof(found_tid));
                uint64_t mapbase = 0, first_vaddr = 0;
                int from_file = 0;
                Elf64_Ehdr ehdr;
                Elf64_Phdr phdrs[64];
                if (gpid <= 0 || !synapse_is_proc_ready(gpid, ready_err, sizeof(ready_err))) {
                    const char *err = "{\"ok\":false,\"error\":\"game pid not ready\"}\n";
                    send_all(sock, err, strlen(err));
                } else if (synapse_find_eboot_layout(gpid, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, err_msg, sizeof(err_msg)) != 0) {
                    const char *err = "{\"ok\":false,\"error\":\"eboot layout failed\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    uint64_t slide = (mapbase >= 0x400000ULL) ? (mapbase - 0x400000ULL) : 0;
                    uint64_t ptr = 0;
                    uint8_t f1 = 0, f2 = 0;
                    uint32_t h_before = 0, h_after = 0;
                    int did_zero = 0;
                    mdbg_copyout(gpid, (intptr_t)(0x78b7770ULL + slide), &ptr, sizeof(ptr));
                    mdbg_copyout(gpid, (intptr_t)(0x6e4690dULL + slide), &f1, sizeof(f1));
                    mdbg_copyout(gpid, (intptr_t)(0x6e3a0c0ULL + slide), &f2, sizeof(f2));
                    if (ptr > 0x10000ULL) {
                        mdbg_copyout(gpid, (intptr_t)(ptr + 8ULL), &h_before, sizeof(h_before));
                        uint32_t z = 0;
                        if (mdbg_copyin(gpid, &z, (intptr_t)(ptr + 8ULL), sizeof(z)) == 0) {
                            did_zero = 1;
                            mdbg_copyout(gpid, (intptr_t)(ptr + 8ULL), &h_after, sizeof(h_after));
                        }
                    }
                    char resp[384];
                    snprintf(resp, sizeof(resp),
                             "{\"ok\":true,\"pid\":%d,\"ptr\":\"0x%llx\",\"flag_6e4690d\":%u,\"flag_6e3a0c0\":%u,"
                             "\"hash_before\":\"0x%08x\",\"hash_after\":\"0x%08x\",\"zeroed\":%s}\n",
                             (int)gpid, (unsigned long long)ptr, (unsigned int)f1, (unsigned int)f2,
                             h_before, h_after, did_zero ? "true" : "false");
                    send_all(sock, resp, strlen(resp));
                }
            } else if (strcmp(cmd, "SYNAPSE_RDR2_DUMP_ORIG_FONT") == 0) {
                char req_tid[64] = "", found_tid[16] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                long long off_ll = json_get_ll(line, "offset", 0);
                long long len_ll = json_get_ll(line, "length", 0);
                pid_t gpid = afr_find_game_pid(req_tid, found_tid, sizeof(found_tid));
                if (gpid <= 0) {
                    const char *err = "{\"ok\":false,\"error\":\"no running game found\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    if (g_synapse_last_arena.pid != gpid) synapse_load_arena_state();
                    uint64_t arena_base = (g_synapse_last_arena.pid == gpid) ? g_synapse_last_arena.arena_base : 0;
                    uint64_t arena_rw = (g_synapse_last_arena.pid == gpid) ? g_synapse_last_arena.arena_rw : 0;
                    Rdr2HookState *st_rd = (Rdr2HookState *)malloc(sizeof(Rdr2HookState));
                    int has_captured = 0;
                    uint32_t total = 0;
                    uint64_t buf_va = 0;
                    uint64_t orig_va = 0;
                    if (arena_rw && st_rd && mdbg_copyout(gpid, (intptr_t)arena_rw, st_rd, sizeof(Rdr2HookState)) == 0 &&
                        st_rd->orig_font_captured && st_rd->orig_font_size > 0 &&
                        st_rd->orig_font_size <= st_rd->orig_font_buf_cap && st_rd->orig_font_buf_va) {
                        has_captured = 1;
                        total = st_rd->orig_font_size;
                        buf_va = st_rd->orig_font_buf_va;
                        orig_va = st_rd->orig_font_addr;
                    }
                    free(st_rd);

                    static pid_t s_ram_font_pid = -1;
                    static uint64_t s_ram_font_va = 0;
                    static uint32_t s_ram_font_size = 0;
                    int gfx_found = 0;
                    if (!has_captured) {
                        if (off_ll == 0 || s_ram_font_pid != gpid || s_ram_font_va == 0 || s_ram_font_size == 0) {
                            uint64_t found_va = 0;
                            uint32_t found_sz = 0;
                            ram_scan_scaleform_font(gpid, arena_base, arena_rw, &found_va, &found_sz, &gfx_found);
                            s_ram_font_pid = gpid;
                            s_ram_font_va = found_va;
                            s_ram_font_size = found_sz;
                        }
                        if (s_ram_font_va != 0 && s_ram_font_size > 0) {
                            has_captured = 1;
                            total = s_ram_font_size;
                            buf_va = s_ram_font_va;
                            orig_va = s_ram_font_va;
                        }
                    }

                    if (!has_captured) {
                        char err[160];
                        snprintf(err, sizeof(err),
                                 "{\"ok\":false,\"error\":\"orig_font not in RAM (gfx_found=%d)\"}\n", gfx_found);
                        send_all(sock, err, strlen(err));
                    } else {
                        uint32_t off = (off_ll > 0 && (uint64_t)off_ll < total) ? (uint32_t)off_ll : 0;
                        uint32_t want = (len_ll > 0) ? (uint32_t)len_ll : (total - off);
                        if (want > total - off) want = total - off;
                        uint8_t *raw = (want > 0) ? (uint8_t *)malloc(want) : NULL;
                        if (want > 0 && (!raw || mdbg_copyout(gpid, (intptr_t)(buf_va + off), raw, want) != 0)) {
                            free(raw);
                            const char *err = "{\"ok\":false,\"error\":\"mdbg_copyout orig_font failed\"}\n";
                            send_all(sock, err, strlen(err));
                        } else {
                            char hdr[256];
                            snprintf(hdr, sizeof(hdr),
                                     "{\"ok\":true,\"orig_font_size\":%u,\"orig_font_addr\":\"0x%llx\",\"offset\":%u,\"bin_len\":%u}\n",
                                     total, (unsigned long long)orig_va, off, want);
                            send_all(sock, hdr, strlen(hdr));
                            if (want > 0) send_all(sock, raw, want);
                            free(raw);
                        }
                    }
                }
            } else if (strcmp(cmd, "SYNAPSE_RDR2_LOG") == 0) {
                uint64_t arena_rw = g_rdr2_hook.arena_rw;
                pid_t gpid = g_rdr2_hook.pid;
                uint64_t req_arena = json_get_u64_hex(line, "arena_base", 0);
                long long new_mode_ll = json_get_ll(line, "mode", -1);
                if (gpid <= 0) {
                    char ftid[16] = "";
                    gpid = afr_find_game_pid("", ftid, sizeof(ftid));
                }
                if (new_mode_ll == 12 && gpid > 0 && synapse_is_pid_alive(gpid)) {
                    uint64_t mapbase = 0, first_vaddr = 0;
                    int from_file = 0;
                    Elf64_Ehdr ehdr;
                    Elf64_Phdr phdrs[64];
                    char err_msg[256] = "";
                    StrBuf sb = {0};
                    sb_append(&sb, "{\"ok\":true,\"mode\":12");
                    if (synapse_find_eboot_layout(gpid, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, err_msg, sizeof(err_msg)) == 0) {
                        uint64_t slide = (mapbase >= 0x400000ULL) ? (mapbase - 0x400000ULL) : 0;
                        uint64_t p_mgr = 0, p_ctx = 0, p_bag = 0, p_loader = 0;
                        mdbg_copyout(gpid, (intptr_t)(0x88b4fd8ULL + slide), &p_mgr, sizeof(p_mgr));
                        if (p_mgr > 0x10000ULL) mdbg_copyout(gpid, (intptr_t)(p_mgr + 8ULL), &p_ctx, sizeof(p_ctx));
                        if (p_ctx > 0x10000ULL) {
                            mdbg_copyout(gpid, (intptr_t)(p_ctx + 0x10ULL), &p_bag, sizeof(p_bag));
                            mdbg_copyout(gpid, (intptr_t)(p_ctx + 0x18ULL), &p_loader, sizeof(p_loader));
                        }
                        char tmp[256];
                        snprintf(tmp, sizeof(tmp), ",\"slide\":\"0x%llx\",\"p_mgr\":\"0x%llx\",\"p_ctx\":\"0x%llx\",\"p_bag\":\"0x%llx\",\"p_loader\":\"0x%llx\"",
                                 (unsigned long long)slide, (unsigned long long)p_mgr, (unsigned long long)p_ctx,
                                 (unsigned long long)p_bag, (unsigned long long)p_loader);
                        sb_append(&sb, tmp);

                        /* Read StateBag slots on p_bag, p_loader+0x10, and p_loader+0x30..+0xb0 */
                        uint64_t bags[3] = {p_bag, (p_loader > 0x10000ULL) ? (p_loader + 0x10ULL) : 0, (p_loader > 0x10000ULL) ? (p_loader + 0x30ULL) : 0};
                        uint64_t font_map_va = 0, font_lib_va = 0;
                        sb_append(&sb, ",\"states\":[");
                        int first_st = 1;
                        for (int bi = 0; bi < 3; bi++) {
                            if (bags[bi] <= 0x10000ULL || bags[bi] >= 0x800000000000ULL) continue;
                            uint64_t bag_q[16] = {0};
                            if (mdbg_copyout(gpid, (intptr_t)bags[bi], bag_q, sizeof(bag_q)) != 0) continue;
                            for (int si = 0; si < 16; si++) {
                                uint64_t stp = bag_q[si];
                                if (stp <= 0x10000ULL || stp >= 0x800000000000ULL) continue;
                                uint64_t st_hdr[4] = {0};
                                if (mdbg_copyout(gpid, (intptr_t)stp, st_hdr, sizeof(st_hdr)) != 0) continue;
                                uint32_t st_type = (uint32_t)(st_hdr[1] >> 32);
                                if (st_type == 0x15U && !font_map_va) font_map_va = stp;
                                if (st_type == 0x13U && !font_lib_va) font_lib_va = stp;
                                if (st_type > 0 && st_type <= 0x30) {
                                    snprintf(tmp, sizeof(tmp), "%s{\"bag\":%d,\"slot\":%d,\"va\":\"0x%llx\",\"vt\":\"0x%llx\",\"type\":\"0x%x\"",
                                             first_st ? "" : ",", bi, si, (unsigned long long)stp,
                                             (unsigned long long)st_hdr[0], (unsigned int)st_type);
                                    sb_append(&sb, tmp);
                                    if (st_type == 0xaU && st_hdr[0] > 0x10000ULL && st_hdr[0] < 0x800000000000ULL) {
                                        uint64_t vt_q[6] = {0};
                                        if (mdbg_copyout(gpid, (intptr_t)st_hdr[0], vt_q, sizeof(vt_q)) == 0) {
                                            snprintf(tmp, sizeof(tmp), ",\"vt_q\":[\"0x%llx\",\"0x%llx\",\"0x%llx\",\"0x%llx\",\"0x%llx\",\"0x%llx\"]",
                                                     (unsigned long long)vt_q[0], (unsigned long long)vt_q[1], (unsigned long long)vt_q[2],
                                                     (unsigned long long)vt_q[3], (unsigned long long)vt_q[4], (unsigned long long)vt_q[5]);
                                            sb_append(&sb, tmp);
                                        }
                                    }
                                    sb_append(&sb, "}");
                                    first_st = 0;
                                }
                            }
                        }
                        sb_append(&sb, "]");

                        /* Dump raw qwords of font_map_va & font_lib_va + follow GFxFontLib MovieDataDefs */
                        uint64_t fm_q[6] = {0}, fl_q[6] = {0};
                        if (font_map_va > 0x10000ULL) mdbg_copyout(gpid, (intptr_t)font_map_va, fm_q, sizeof(fm_q));
                        if (font_lib_va > 0x10000ULL) mdbg_copyout(gpid, (intptr_t)font_lib_va, fl_q, sizeof(fl_q));
                        snprintf(tmp, sizeof(tmp),
                                 ",\"fm_q\":[\"0x%llx\",\"0x%llx\",\"0x%llx\",\"0x%llx\"],"
                                 "\"fl_q\":[\"0x%llx\",\"0x%llx\",\"0x%llx\",\"0x%llx\"]",
                                 (unsigned long long)fm_q[0], (unsigned long long)fm_q[1], (unsigned long long)fm_q[2], (unsigned long long)fm_q[3],
                                 (unsigned long long)fl_q[0], (unsigned long long)fl_q[1], (unsigned long long)fl_q[2], (unsigned long long)fl_q[3]);
                        sb_append(&sb, tmp);

                        /* Read p_mgr + 0x28 (fwuiFontMgr array from 0x5495335) or fl_q[2] (GFxFontLibImpl) */
                        sb_append(&sb, ",\"font_lib_defs\":[");
                        if (fl_q[2] > 0x10000ULL && fl_q[2] < 0x800000000000ULL) {
                            uint64_t fl_impl[4] = {0};
                            if (mdbg_copyout(gpid, (intptr_t)fl_q[2], fl_impl, sizeof(fl_impl)) == 0 &&
                                fl_impl[0] > 0x10000ULL && fl_impl[0] < 0x800000000000ULL && fl_impl[1] > 0 && fl_impl[1] <= 32) {
                                uint64_t defs[32] = {0};
                                if (mdbg_copyout(gpid, (intptr_t)fl_impl[0], defs, (size_t)(fl_impl[1] * 8ULL)) == 0) {
                                    for (uint64_t di = 0; di < fl_impl[1]; di++) {
                                        /* In LoadTaskData, +0x70 is GString FileURL (check 0x54db255!) */
                                        uint64_t u_ptr = 0;
                                        char u_str[96] = "";
                                        if (defs[di] > 0x10000ULL && defs[di] < 0x800000000000ULL) {
                                            mdbg_copyout(gpid, (intptr_t)(defs[di] + 0x70ULL), &u_ptr, sizeof(u_ptr));
                                            uint64_t un = u_ptr & ~3ULL;
                                            if (un > 0x10000ULL && un < 0x800000000000ULL) {
                                                mdbg_copyout(gpid, (intptr_t)(un + 0x0CULL), u_str, sizeof(u_str) - 1);
                                            }
                                        }
                                        if (di > 0) sb_append(&sb, ",");
                                        sb_append(&sb, "{\"def\":\"0x");
                                        snprintf(tmp, sizeof(tmp), "%llx", (unsigned long long)defs[di]);
                                        sb_append(&sb, tmp);
                                        sb_append(&sb, "\",\"url\":");
                                        sb_append_json_escaped(&sb, u_str);
                                        sb_append(&sb, "}");
                                    }
                                }
                            }
                        }
                        sb_append(&sb, "]");

                        /* Read font_lib_efigs MovieDef via 0x88b4fc0 / 0x88b4f48 / 0x88b4f5c (from 0x5493d73) */
                        int32_t fl_idx = -1;
                        uint32_t fl_stride = 0;
                        uint64_t fl_base = 0, fl_entry = 0, fl_mdef = 0, fl_pdef = 0;
                        mdbg_copyout(gpid, (intptr_t)(0x88b4fc0ULL + slide), &fl_idx, sizeof(fl_idx));
                        mdbg_copyout(gpid, (intptr_t)(0x88b4f5cULL + slide), &fl_stride, sizeof(fl_stride));
                        mdbg_copyout(gpid, (intptr_t)(0x88b4f48ULL + slide), &fl_base, sizeof(fl_base));
                        if (fl_idx >= 0 && fl_idx < 1024 && fl_stride > 0 && fl_base > 0x10000ULL && fl_base < 0x800000000000ULL) {
                            mdbg_copyout(gpid, (intptr_t)(fl_base + (uint64_t)fl_idx * (uint64_t)fl_stride), &fl_entry, sizeof(fl_entry));
                            if (fl_entry > 0x10000ULL && fl_entry < 0x800000000000ULL) {
                                mdbg_copyout(gpid, (intptr_t)(fl_entry + 0x10ULL), &fl_mdef, sizeof(fl_mdef));
                            }
                        }
                        if (fl_mdef > 0x10000ULL && fl_mdef < 0x800000000000ULL) {
                            uint64_t holder = 0;
                            mdbg_copyout(gpid, (intptr_t)(fl_mdef + 0x38ULL), &holder, sizeof(holder));
                            if (holder > 0x10000ULL && holder < 0x800000000000ULL) {
                                mdbg_copyout(gpid, (intptr_t)(holder + 0x18ULL), &fl_pdef, sizeof(fl_pdef));
                            }
                        }
                        snprintf(tmp, sizeof(tmp), ",\"fl_idx\":%d,\"fl_stride\":%u,\"fl_base\":\"0x%llx\",\"fl_entry\":\"0x%llx\",\"fl_mdef\":\"0x%llx\",\"fl_pdef\":\"0x%llx\"",
                                 fl_idx, fl_stride, (unsigned long long)fl_base, (unsigned long long)fl_entry,
                                 (unsigned long long)fl_mdef, (unsigned long long)fl_pdef);
                        sb_append(&sb, tmp);
                        /* flm_q[0] (0x1579a01970) is GFxMovieDefImpl*! Follow +0x38 -> +0x18 (pDataDef) */
                        uint64_t real_mdef = 0, real_holder = 0, real_pdef = 0;
                        if (fl_mdef > 0x10000ULL && fl_mdef < 0x800000000000ULL) {
                            mdbg_copyout(gpid, (intptr_t)fl_mdef, &real_mdef, sizeof(real_mdef));
                        }
                        if (real_mdef > 0x10000ULL && real_mdef < 0x800000000000ULL) {
                            mdbg_copyout(gpid, (intptr_t)(real_mdef + 0x38ULL), &real_holder, sizeof(real_holder));
                        }
                        if (real_holder > 0x10000ULL && real_holder < 0x800000000000ULL) {
                            mdbg_copyout(gpid, (intptr_t)(real_holder + 0x18ULL), &real_pdef, sizeof(real_pdef));
                        }
                        snprintf(tmp, sizeof(tmp), ",\"real_mdef\":\"0x%llx\",\"real_holder\":\"0x%llx\",\"real_pdef\":\"0x%llx\"",
                                 (unsigned long long)real_mdef, (unsigned long long)real_holder, (unsigned long long)real_pdef);
                        sb_append(&sb, tmp);
                        /* Scan pq[8] (0x1579a66050) & real_pdef + 0x100..0x300 for font / $ strings */
                        sb_append(&sb, ",\"pdef_q\":[");
                        if (real_pdef > 0x10000ULL && real_pdef < 0x800000000000ULL) {
                            uint64_t pq[80] = {0};
                            if (mdbg_copyout(gpid, (intptr_t)real_pdef, pq, sizeof(pq)) == 0) {
                                for (int qi = 0; qi < 16; qi++) {
                                    snprintf(tmp, sizeof(tmp), "%s\"0x%llx\"", qi ? "," : "", (unsigned long long)pq[qi]);
                                    sb_append(&sb, tmp);
                                }
                                sb_append(&sb, "],\"gfx_fonts\":[");
                                int first_fe = 1;
                                /* Scan pq[8] (up to 256KB in 4KB pages) for NUL-terminated $name strings */
                                if (pq[8] > 0x10000ULL && pq[8] < 0x800000000000ULL) {
                                    uint8_t *pbuf = (uint8_t *)malloc(262144);
                                    if (pbuf) {
                                        size_t plen = 0;
                                        for (size_t off = 0; off < 262144; off += 4096) {
                                            if (mdbg_copyout(gpid, (intptr_t)(pq[8] + off), pbuf + off, 4096) != 0) {
                                                memset(pbuf + off, 0, 4096);
                                                break;
                                            }
                                            plen = off + 4096;
                                        }
                                        for (size_t i = 0; i + 4 < plen; i++) {
                                            if (pbuf[i] == '$' && ((pbuf[i + 1] >= 'A' && pbuf[i + 1] <= 'Z') || (pbuf[i + 1] >= 'a' && pbuf[i + 1] <= 'z'))) {
                                                size_t j = i + 1;
                                                while (j < plen && j - i < 40 && ((pbuf[j] >= 'A' && pbuf[j] <= 'Z') || (pbuf[j] >= 'a' && pbuf[j] <= 'z') || (pbuf[j] >= '0' && pbuf[j] <= '9') || pbuf[j] == '_')) j++;
                                                if (j - i >= 3 && j < plen && pbuf[j] == 0) {
                                                    char fnbuf[44];
                                                    memcpy(fnbuf, pbuf + i, j - i);
                                                    fnbuf[j - i] = '\0';
                                                    if (!first_fe) sb_append(&sb, ",");
                                                    sb_append_json_escaped(&sb, fnbuf);
                                                    first_fe = 0;
                                                }
                                            }
                                        }
                                        free(pbuf);
                                    }
                                }
                                /* Also check GHash tables at pq[32..79] */
                                for (int qi = 32; qi < 80; qi++) {
                                    uint64_t p = pq[qi];
                                    if (p <= 0x10000ULL || p >= 0x800000000000ULL) continue;
                                    uint64_t h2[2] = {0};
                                    if (mdbg_copyout(gpid, (intptr_t)p, h2, sizeof(h2)) != 0) continue;
                                    if (h2[0] > 0 && h2[0] <= 64 && h2[1] >= 1 && h2[1] <= 127 && ((h2[1] & (h2[1] + 1)) == 0)) {
                                        for (uint64_t ei = 0; ei <= h2[1]; ei++) {
                                            uint64_t ent[4] = {0};
                                            if (mdbg_copyout(gpid, (intptr_t)(p + 0x10ULL + ei * 24ULL), ent, 24) != 0) break;
                                            if (ent[0] == 0xfffffffffffffffeULL) continue;
                                            uint64_t cand = ent[2] & ~3ULL;
                                            if (cand > 0x10000ULL && cand < 0x800000000000ULL) {
                                                char sbuf[48] = "";
                                                mdbg_copyout(gpid, (intptr_t)(cand + 0x0CULL), sbuf, sizeof(sbuf) - 1);
                                                sbuf[sizeof(sbuf) - 1] = '\0';
                                                if (sbuf[0] >= 0x20 && sbuf[0] < 0x7f) {
                                                    if (!first_fe) sb_append(&sb, ",");
                                                    sb_append_json_escaped(&sb, sbuf);
                                                    first_fe = 0;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        sb_append(&sb, "]");
                    }
                    sb_append(&sb, "}\n");
                    if (sb.data) {
                        send_all(sock, sb.data, sb.len);
                        free(sb.data);
                    }
                    continue;
                }
                if (arena_rw == 0 && gpid > 0) {
                    if (g_synapse_last_arena.pid != gpid) synapse_load_arena_state();
                    if (g_synapse_last_arena.pid == gpid && g_synapse_last_arena.arena_rw != 0) {
                        arena_rw = g_synapse_last_arena.arena_rw;
                    }
                }
                if (req_arena != 0 && arena_rw == 0) arena_rw = req_arena + SYNAPSE_ARENA_RX_SIZE;
                if (gpid <= 0 || !synapse_is_pid_alive(gpid) || arena_rw == 0) {
                    const char *err = "{\"ok\":false,\"error\":\"no active RDR2 hook state\"}\n";
                    send_all(sock, err, strlen(err));
                } else {
                    uint64_t rf_ptr = 0;
                    uint8_t rf_f1 = 0, rf_f2 = 0;
                    uint32_t rf_before = 0, rf_after = 0;
                    int rf_done = 0;
                    if (new_mode_ll == 11) {
                        uint64_t mapbase = 0, first_vaddr = 0;
                        int from_file = 0;
                        Elf64_Ehdr ehdr;
                        Elf64_Phdr phdrs[64];
                        char err_msg[256] = "";
                        if (synapse_find_eboot_layout(gpid, &mapbase, &ehdr, phdrs, &first_vaddr, &from_file, err_msg, sizeof(err_msg)) == 0) {
                            uint64_t slide = (mapbase >= 0x400000ULL) ? (mapbase - 0x400000ULL) : 0;
                            mdbg_copyout(gpid, (intptr_t)(0x78b7770ULL + slide), &rf_ptr, sizeof(rf_ptr));
                            mdbg_copyout(gpid, (intptr_t)(0x6e4690dULL + slide), &rf_f1, sizeof(rf_f1));
                            mdbg_copyout(gpid, (intptr_t)(0x6e3a0c0ULL + slide), &rf_f2, sizeof(rf_f2));
                            if (rf_ptr > 0x10000ULL) {
                                mdbg_copyout(gpid, (intptr_t)(rf_ptr + 8ULL), &rf_before, sizeof(rf_before));
                                uint32_t z = 0;
                                if (mdbg_copyin(gpid, &z, (intptr_t)(rf_ptr + 8ULL), sizeof(z)) == 0) {
                                    rf_done = 1;
                                    mdbg_copyout(gpid, (intptr_t)(rf_ptr + 8ULL), &rf_after, sizeof(rf_after));
                                }
                            }
                        }
                    } else if (new_mode_ll >= 20 && new_mode_ll <= 22) {
                        uint32_t sm = (uint32_t)(new_mode_ll - 20);
                        mdbg_copyin(gpid, &sm, (intptr_t)(arena_rw + __builtin_offsetof(Rdr2HookState, swap_mode)), sizeof(sm));
                    } else if (new_mode_ll >= 0 && new_mode_ll <= 4) {
                        uint32_t nm = (uint32_t)new_mode_ll;
                        mdbg_copyin(gpid, &nm, (intptr_t)(arena_rw + __builtin_offsetof(Rdr2HookState, mode)), sizeof(nm));
                    }
                    Rdr2HookState *st_rd = (Rdr2HookState *)malloc(sizeof(Rdr2HookState));
                    if (!st_rd || mdbg_copyout(gpid, (intptr_t)arena_rw, st_rd, sizeof(Rdr2HookState)) != 0) {
                        free(st_rd);
                        const char *err = "{\"ok\":false,\"error\":\"mdbg_copyout Rdr2HookState failed\"}\n";
                        send_all(sock, err, strlen(err));
                    } else {
                        uint32_t cnt = st_rd->log_count;
                        if (cnt > RDR2_LOG_CAP) cnt = RDR2_LOG_CAP;
                        st_rd->last_gfx_url[sizeof(st_rd->last_gfx_url) - 1] = '\0';
                        StrBuf sb = {0};
                        char hdr[1536];
                        pid_t ah_pid = (g_ah_state == 6 && g_ah_done_pid > 0) ? g_ah_done_pid :
                                       ((g_rdr2_hook.active && g_rdr2_hook.pid > 0) ? g_rdr2_hook.pid : -1);
                        int ah_state = (ah_pid > 0) ? 6 : g_ah_state;
                        st_rd->last_open_url[sizeof(st_rd->last_open_url) - 1] = '\0';
                        snprintf(hdr, sizeof(hdr),
                                 "{\"ok\":true,\"auto_hooked_pid\":%d,\"auto_state\":\"%s\",\"auto_tries\":%d,"
                                 "\"oodle_hits\":%u,\"gate_hits\":%u,\"text_hits\":%u,\"swap_mode\":%u,\"swap_done\":%u,\"oodle_va\":\"0x%llx\","
                                 "\"zlib_hits\":%u,\"zlib_gate_hits\":%u,\"zlib_va\":\"0x%llx\","
                                 "\"font_step_mask\":\"0x%04x\",\"font_attempts\":%u,\"open_any_hits\":%u,\"mtime_hits\":%u,"
                                 "\"release_hits\":%u,\"fwd_open_hits\":%u,\"font_armed\":%u,"
                                 "\"capture_mode\":%u,\"orig_font_captured\":%u,\"orig_font_size\":%u,\"orig_font_addr\":\"0x%llx\","
                                 "\"last_hook_stage\":\"0x%x\",\"last_hook_arg\":\"0x%llx\",\"breadcrumb_idx\":%u,"
                                 "\"mode\":%u,\"call_count\":%llu,\"hit_count\":%u,\"font_hits\":%u,\"font_open_hits\":%u,"
                                 "\"font_read_hits\":%u,\"font_create_ok\":%u,\"font_create_fail\":%u,"
                                 "\"reload_done\":%s,\"ptr\":\"0x%llx\",\"flag_6e4690d\":%u,\"flag_6e3a0c0\":%u,"
                                 "\"hash_before\":\"0x%08x\",\"hash_after\":\"0x%08x\",\"last_open_url\":",
                                 (int)ah_pid, autohook_state_name(ah_state), g_ah_tries,
                                 st_rd->oodle_hits, st_rd->gate_hits, st_rd->text_hits, st_rd->swap_mode, st_rd->swap_done, (unsigned long long)g_rdr2_hook.orig_get_text_va[5],
                                 st_rd->zlib_hits, st_rd->zlib_gate_hits, (unsigned long long)g_rdr2_hook.orig_get_text_va[6],
                                 (unsigned int)st_rd->font_step_mask, st_rd->font_attempts, st_rd->open_any_hits, st_rd->mtime_hits,
                                 st_rd->release_hits, st_rd->fwd_open_hits, st_rd->font_armed,
                                 st_rd->capture_mode, st_rd->orig_font_captured, st_rd->orig_font_size,
                                 (unsigned long long)st_rd->orig_font_addr,
                                 (unsigned int)st_rd->last_hook_stage, (unsigned long long)st_rd->last_hook_arg,
                                 (unsigned int)st_rd->breadcrumb_idx,
                                 st_rd->mode, (unsigned long long)st_rd->call_count, st_rd->hit_count, st_rd->font_hits, st_rd->font_open_hits,
                                 st_rd->font_read_hits, st_rd->font_create_ok, st_rd->font_create_fail,
                                 rf_done ? "true" : "false", (unsigned long long)rf_ptr, (unsigned int)rf_f1, (unsigned int)rf_f2,
                                 rf_before, rf_after);
                        sb_append(&sb, hdr);
                        sb_append_json_escaped(&sb, st_rd->last_open_url);
                        sb_append(&sb, ",\"last_gfx_url\":");
                        sb_append_json_escaped(&sb, st_rd->last_gfx_url);
                        char hdr2[64];
                        snprintf(hdr2, sizeof(hdr2), ",\"log_count\":%u,\"entries\":[", cnt);
                        sb_append(&sb, hdr2);
                        for (uint32_t i = 0; i < RDR2_LOG_CAP; i++) {
                            if (i >= cnt && (i < RDR2_LOG_CAP - 8U || st_rd->logs[i].orig[0] == '\0')) continue;
                            st_rd->logs[i].orig[RDR2_LOG_STR_MAX - 1] = '\0';
                            char ebuf[96];
                            snprintf(ebuf, sizeof(ebuf), "%s{\"hash\":\"0x%08x\",\"seen\":%u,\"orig\":",
                                     (i > 0) ? "," : "", st_rd->logs[i].hash, st_rd->logs[i].seen_count);
                            sb_append(&sb, ebuf);
                            sb_append_json_escaped(&sb, st_rd->logs[i].orig);
                            sb_append(&sb, "}");
                        }
                        sb_append(&sb, "]}\n");
                        if (sb.data) {
                            send_all(sock, sb.data, sb.len);
                            free(sb.data);
                        }
                        free(st_rd);
                    }
                }
            }
        }

        pthread_mutex_lock(&g_sock_lock);
        g_active_sock = -1;
        pthread_mutex_unlock(&g_sock_lock);
        if (synth) sock = real_sock;
        if (sink[0] >= 0) { close(sink[0]); close(sink[1]); }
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
    /* Async-signal-safe shutdown (#128): flag only; main loop performs clean teardown. */
    g_shutdown_req = 1;
    g_bridge_running = 0;
    g_afr_running = 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, handle_shutdown_sig);
    signal(SIGINT, handle_shutdown_sig);

    /* Strict Singleton Gate (#118): eliminate previous arabi_hub instances first,
     * then acquire exclusive non-blocking flock (retry up to 2500ms). Never allow a
     * second bridge-only or second AFR watcher instance to run concurrently. */
    hub_terminate_previous_instances();
    int got_lock = 0;
    for (int li = 0; li < 25; li++) {
        if (hub_try_acquire_lock()) {
            got_lock = 1;
            break;
        }
        usleep(100000);
    }
    if (!got_lock) {
        fprintf(stderr, "[arabi_hub] another instance holds %s — exiting cleanly\n", ARABI_HUB_LOCK_FILE);
        _exit(0);
    }
    hub_write_pid_file();
    hub_priv_selfcheck();
    synapse_clear_disabled(NULL);

    /* Offline Auto-Chain (#125): if /data/arabi_hub_latest.elf is newer, valid, SHA-256 verified,
     * and tries < 2, hand off to elfldr (127.0.0.1:9021) cleanly before starting local services. */
    arabi_chain_try_boot_latest();

    hub_start_afr_watcher();
    /* Reset Auto-Chain tries immediately after local init succeeds (zero internet dependency). */
    arabi_chain_reset_tries();

    if (g_bridge_running) {
        pthread_t th;
        if (pthread_create(&th, NULL, bridge_thread_fn, NULL) == 0) {
            pthread_detach(th);
        }
    }

    int srv = -1;
    for (int bi = 0; bi < 6; bi++) {
        srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) break;
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = INADDR_ANY;
        sa.sin_port = htons(HTTP_PORT);

        if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(srv, 16) == 0) {
            g_http_srv_fd = srv;
            break;
        }
        int berr = errno;
        close(srv);
        srv = -1;
        if (berr != EADDRINUSE) break;
        usleep(100000);
    }
    if (srv < 0) {
        fprintf(stderr, "[arabi_hub] warn: HTTP port %d bind/listen failed after retries, continuing as sole singleton bridge\n",
                HTTP_PORT);
    }

    if (srv >= 0) {
        while (g_bridge_running && !g_shutdown_req) {
            struct pollfd hpfd;
            hpfd.fd = srv;
            hpfd.events = POLLIN;
            hpfd.revents = 0;
            int pr = poll(&hpfd, 1, 500);
            if (pr <= 0) continue;
            int cfd = accept(srv, NULL, NULL);
            if (cfd >= 0) {
                pthread_t hth;
                if (pthread_create(&hth, NULL, http_client_thread, (void *)(intptr_t)cfd) == 0) {
                    pthread_detach(hth);
                } else {
                    handle_http_client(cfd);
                }
            } else if (g_http_srv_fd < 0) {
                sleep(1);
            }
        }
        close(srv);
        g_http_srv_fd = -1;
    } else {
        while (g_bridge_running && !g_shutdown_req) {
            sleep(1);
        }
    }
    g_afr_running = 0;
    wake_active_socket();
    for (int wi = 0; wi < 20 && !g_afr_exited; wi++) usleep(50000);
    afr_cleanup_bridge_dir("hub_shutdown");
    hub_remove_pid_if_owner();
    hub_release_lock();
    return 0;
}
