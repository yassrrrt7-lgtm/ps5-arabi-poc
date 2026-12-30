/*
 * arabi_overlay_hub.c — Unified Userland Payload for PS5 FW 5.50
 *
 * Combines:
 *  1. arabi_overlay (0ms synchronous SceShellCore hook via
 *     /system_tmp/arabi_overlay.sock + unionfs primary + nsfsctl fallback
 *     + kqueue NOTE_EXIT clean unmount). Zero blocking network I/O.
 *  2. arabi_hub build 137 cloud/Antigravity bridge running in a fully
 *     isolated background pthread (starts AFTER SceShellCore hooks install).
 *
 * Separate logs:
 *  - /user/data/arabi_overlay.log
 *  - /user/data/arabi_hub.log
 */

#include "arabi_overlay_defs.h"
#include "hub_bridge_137.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/mdbg.h>

/* ---- Constants ---- */
#define OVERLAY_ROOT              "/user/data/arabi_afr"
#define OVERLAY_ROOT_ALT          "/data/arabi_afr"
#define SANDBOX_ROOT              "/mnt/sandbox"
#define LOG_PATH                  "/user/data/arabi_overlay.log"
#define HUB_LOG_PATH              "/user/data/arabi_hub.log"
#define NSFS_CONTROL_DEVICE       "/dev/nsfsctl"
#define NSFS_IOCTL_CREATE_REDIR   0xC0406E00UL
#define NSFS_IOCTL_DELETE_REDIR   0xC0406E01UL
#define NSFS_REDIRECT_OVERLAY     1u
#define NSFS_REDIRECT_PLAIN       2u
#define NSFS_SCOPE_UNCONDITIONAL  0u
#define NSFS_BUDGET_BIGAPP        0
#define MAX_NSFS_REDIRECTS        256u
#define MAX_NSFS_DEPTH            64u
#define MAX_PATH_LEN              1024
#define MAX_TID_LEN               32
#define MAX_SESSIONS              4
#define MAX_PENDING_EXECS         16
#define BRIDGE_SIGNATURE_SIZE     64u
#define SCE_AUTHID_DEBUGGER       0x4800000000010003ULL
#define KINFO_PID_OFFSET          72
#define KINFO_TDNAME_OFFSET       447
#define ATTACH_MAX_ATTEMPTS       5u
#define ATTACH_RETRY_DELAY_US     200000u
#define UNMOUNT_MAX_ATTEMPTS      20
#define UNMOUNT_RETRY_DELAY_US    100000u

#define IOVEC_ENTRY(x)                                                        \
    {                                                                         \
        (void *)(uintptr_t)(x),                                               \
        ((const char *)(x) == NULL ? 0u                                       \
                                   : (size_t)(strlen((const char *)(x)) + 1u))\
    }
#define IOVEC_SIZE(x) (sizeof(x) / sizeof(struct iovec))

/* ---- SDK Imports & Structs ---- */
typedef struct {
    uint32_t app_id;
    uint64_t unknown1;
    char     title_id[14];
    char     unknown2[0x3c];
} app_info_t;

typedef struct {
    char unused[45];
    char message[3075];
} notify_req_t;

int sceKernelGetAppInfo(pid_t pid, app_info_t *info);
int sceKernelUsleep(unsigned int microseconds);
int sceKernelSendNotificationRequest(int device, notify_req_t *req,
                                     size_t size, int blocking);

/* ---- Wire Protocol ---- */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t operation;
    char     title_id[ARABI_REQ_TITLE_ID_SIZE];
} overlay_request_t;

typedef struct {
    int32_t status;
} overlay_response_t;

_Static_assert(sizeof(overlay_request_t) == ARABI_REQ_SIZE,
               "request size mismatch");
_Static_assert(sizeof(overlay_response_t) == ARABI_RESP_SIZE,
               "response size mismatch");
_Static_assert(sizeof(struct timeval) == ARABI_BRIDGE_TIMEVAL_SIZE,
               "timeval size mismatch");
_Static_assert(SOL_SOCKET == ARABI_BRIDGE_SOL_SOCKET, "SOL_SOCKET mismatch");
_Static_assert(SO_SNDTIMEO == ARABI_BRIDGE_SO_SNDTIMEO, "SO_SNDTIMEO mismatch");
_Static_assert(SO_RCVTIMEO == ARABI_BRIDGE_SO_RCVTIMEO, "SO_RCVTIMEO mismatch");
_Static_assert(sizeof(ARABI_OVERLAY_SOCKET_PATH) + 2 ==
                   ARABI_BRIDGE_SOCKADDR_SIZE,
               "sockaddr_un size mismatch");

/* ---- NSFS structs ---- */
typedef struct {
    const char *source;
    const char *destination;
    uint64_t    aux0;
    uint32_t    type;
    uint32_t    scope;
    int32_t     budget_id;
    uint32_t    reserved0;
    uint8_t     opaque[0x18];
} nsfs_redirect_desc_t;

typedef struct {
    uint64_t    reserved0;
    const char *destination;
    uint8_t     zero[0x30];
} nsfs_delete_redirect_t;

_Static_assert(sizeof(nsfs_redirect_desc_t) == 0x40,
               "unexpected nsfs_redirect_desc_t size");
_Static_assert(sizeof(nsfs_delete_redirect_t) == 0x40,
               "unexpected nsfs_delete_redirect_t size");

/* ---- ShellCore Bridge Symbols ---- */
extern const uint8_t arabi_bridge_blob_start[];
extern const uint8_t arabi_bridge_blob_end[];
extern const uint8_t arabi_bridge_launch_hook[];
extern const uint8_t arabi_bridge_sandbox_hook[];
extern const uint8_t arabi_bridge_sandbox_original[];
extern const uint8_t arabi_bridge_launch_trampoline[];
extern const uint8_t arabi_bridge_socket[];
extern const uint8_t arabi_bridge_setsockopt[];
extern const uint8_t arabi_bridge_connect[];
extern const uint8_t arabi_bridge_read[];
extern const uint8_t arabi_bridge_write[];
extern const uint8_t arabi_bridge_close[];

static const uint8_t k_expected_prologue[4] = {0x55, 0x48, 0x89, 0xe5};

typedef struct {
    const uint8_t *slot;
    const char    *name;
} bridge_import_t;

static const bridge_import_t k_bridge_imports[] = {
    {arabi_bridge_socket,     "socket"},
    {arabi_bridge_setsockopt, "setsockopt"},
    {arabi_bridge_connect,    "connect"},
    {arabi_bridge_read,       "read"},
    {arabi_bridge_write,      "write"},
    {arabi_bridge_close,      "close"},
};

/* ---- Verified FW 5.50 ShellCore Offsets (from drakmor/ShadowMountPlus) ---- */
typedef enum {
    KIT_RETAIL = 0,
    KIT_DEVKIT,
    KIT_TESTKIT,
} kit_type_t;

typedef struct {
    uint16_t    firmware;
    kit_type_t  kit;
    const char *name;
    uintptr_t   bridge_cave_offset;
    size_t      bridge_cave_size;
    uintptr_t   sandbox_call_target_offset;
    uintptr_t   launch_app_offset;
    uint8_t     launch_app_patch_size;
    uintptr_t   sandbox_call_offset;
    uint8_t     sandbox_call_patch_size;
} fw_profile_t;

static const fw_profile_t k_fw_profiles[] = {
    {
        .firmware                   = 0x0550u,
        .kit                        = KIT_RETAIL,
        .name                       = "5.50 Retail",
        .bridge_cave_offset         = 0x1490b70u,
        .bridge_cave_size           = 0x3490u,
        .sandbox_call_target_offset = 0x148aed0u,
        .launch_app_offset          = 0x4998f0u,
        .launch_app_patch_size      = 12u,
        .sandbox_call_offset        = 0x4d7ec6u,
        .sandbox_call_patch_size    = 5u,
    },
    {
        .firmware                   = 0x0550u,
        .kit                        = KIT_DEVKIT,
        .name                       = "5.50 Devkit",
        .bridge_cave_offset         = 0x1495b90u,
        .bridge_cave_size           = 0x2470u,
        .sandbox_call_target_offset = 0x148ff50u,
        .launch_app_offset          = 0x498920u,
        .launch_app_patch_size      = 12u,
        .sandbox_call_offset        = 0x4d6e76u,
        .sandbox_call_patch_size    = 5u,
    },
    {
        .firmware                   = 0x0550u,
        .kit                        = KIT_TESTKIT,
        .name                       = "5.50 Testkit",
        .bridge_cave_offset         = 0x14958b0u,
        .bridge_cave_size           = 0x2750u,
        .sandbox_call_target_offset = 0x148fc60u,
        .launch_app_offset          = 0x4985d0u,
        .launch_app_patch_size      = 12u,
        .sandbox_call_offset        = 0x4d6b46u,
        .sandbox_call_patch_size    = 5u,
    },
};

/* ---- Hook State ---- */
typedef struct {
    bool                installed;
    pid_t               pid;
    uintptr_t           image_base;
    uintptr_t           bridge_addr;
    size_t              bridge_size;
    uintptr_t           launch_target;
    uint8_t             launch_orig[ARABI_BRIDGE_MAX_PROLOGUE_SIZE];
    uint8_t             launch_orig_size;
    uintptr_t           sandbox_target;
    uint8_t             sandbox_orig[ARABI_BRIDGE_MAX_PROLOGUE_SIZE];
    uint8_t             sandbox_orig_size;
    const fw_profile_t *profile;
} hook_state_t;

/* ---- Overlay Sessions ---- */
typedef enum {
    OVERLAY_MODE_NONE = 0,
    OVERLAY_MODE_UNIONFS,
    OVERLAY_MODE_NSFS,
} overlay_mode_t;

typedef struct {
    bool           active;
    overlay_mode_t mode;
    pid_t          pid;
    char           title_id[MAX_TID_LEN];
    char           app0_path[MAX_PATH_LEN];
    char           upper_dir[MAX_PATH_LEN];
    dev_t          nsfs_dev;
    fsid_t         nsfs_fsid;
    size_t         redir_count;
    uint32_t       redir_offsets[MAX_NSFS_REDIRECTS];
    char          *redir_buf;
    size_t         redir_buf_len;
    size_t         redir_buf_cap;
} overlay_session_t;

typedef struct {
    bool     active;
    pid_t    pid;
    uint64_t deadline_us;
} pending_exec_t;

/* ---- Globals ---- */
static pthread_mutex_t       g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE                 *g_log_fp = NULL;

static pthread_mutex_t       g_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static char                  g_pending_tid[MAX_TID_LEN];
static bool                  g_pending_sandbox_handled = false;
static overlay_session_t     g_sessions[MAX_SESSIONS];

static hook_state_t          g_hooks;
static volatile sig_atomic_t g_stop = 0;
static int                   g_listen_fd = -1;
static int                   g_wake_pipe[2] = {-1, -1};

/* ---- Logging & Notifications ---- */
static uint64_t monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void ov_log(const char *fmt, ...) {
    pthread_mutex_lock(&g_log_mutex);
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    fflush(stdout);

    if (g_log_fp) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        fprintf(g_log_fp, "[%ld.%03ld] ", (long)ts.tv_sec,
                (long)(ts.tv_nsec / 1000000L));
        va_start(args, fmt);
        vfprintf(g_log_fp, fmt, args);
        va_end(args);
        fprintf(g_log_fp, "\n");
        fflush(g_log_fp);
    }
    pthread_mutex_unlock(&g_log_mutex);
}

static void ov_notify(const char *fmt, ...) {
    notify_req_t req;
    memset(&req, 0, sizeof(req));
    va_list args;
    va_start(args, fmt);
    vsnprintf(req.message, sizeof(req.message) - 1u, fmt, args);
    va_end(args);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

/* ---- Status Callback for hub137 AFR_PROBE ---- */
static void fill_overlay_status_for_hub(hub137_overlay_status_t *out,
                                        const char *req_tid) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    strlcpy(out->mode, "none", sizeof(out->mode));
    out->hooks_installed = g_hooks.installed ? 1 : 0;

    pthread_mutex_lock(&g_state_mutex);
    int active_cnt = 0;
    const overlay_session_t *pick = NULL;
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (!g_sessions[i].active) continue;
        active_cnt++;
        if (!pick || (req_tid && req_tid[0] &&
                      strcmp(g_sessions[i].title_id, req_tid) == 0)) {
            pick = &g_sessions[i];
        }
    }
    out->active_sessions = active_cnt;
    if (pick) {
        out->bound_pid = (int)pick->pid;
        strlcpy(out->bound_tid, pick->title_id, sizeof(out->bound_tid));
        strlcpy(out->mode,
                pick->mode == OVERLAY_MODE_UNIONFS ? "unionfs"
                : (pick->mode == OVERLAY_MODE_NSFS ? "nsfs" : "none"),
                sizeof(out->mode));
    }
    pthread_mutex_unlock(&g_state_mutex);
}

/* ---- Title ID & Directory Helpers ---- */
static bool is_supported_title_id(const char *tid) {
    if (!tid)
        return false;
    for (size_t i = 0; i < 4u; ++i) {
        if (tid[i] < 'A' || tid[i] > 'Z')
            return false;
    }
    for (size_t i = 4u; i < 9u; ++i) {
        if (tid[i] < '0' || tid[i] > '9')
            return false;
    }
    return tid[9] == '\0' && strncmp(tid, "NPXS", 4u) != 0;
}

static bool dir_exists_nonempty(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
        return false;
    DIR *dir = opendir(path);
    if (!dir)
        return false;
    bool has_entry = false;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;
        has_entry = true;
        break;
    }
    closedir(dir);
    return has_entry;
}

static bool matches_title_sandbox(const char *name, const char *title_id) {
    if (strcmp(name, "pfsmnt") == 0 || name[0] == '.')
        return false;
    size_t tlen = strlen(title_id);
    if (strncmp(name, title_id, tlen) != 0 || name[tlen] != '_')
        return false;
    const char *suffix = name + tlen + 1u;
    if (suffix[0] == '\0')
        return false;
    for (size_t i = 0; suffix[i] != '\0'; ++i) {
        if (!isdigit((unsigned char)suffix[i]))
            return false;
    }
    return true;
}

static bool find_active_app0(const char *title_id, char out_path[MAX_PATH_LEN]) {
    out_path[0] = '\0';
    DIR *dir = opendir(SANDBOX_ROOT);
    if (!dir) {
        ov_log("[SANDBOX] opendir(%s) failed: errno=%d (%s)",
               SANDBOX_ROOT, errno, strerror(errno));
        return false;
    }
    bool found = false;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!matches_title_sandbox(entry->d_name, title_id))
            continue;
        char candidate[MAX_PATH_LEN];
        int n = snprintf(candidate, sizeof(candidate), "%s/%s/app0",
                         SANDBOX_ROOT, entry->d_name);
        if (n <= 0 || (size_t)n >= sizeof(candidate))
            continue;
        struct stat st;
        if (stat(candidate, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        if (found) {
            closedir(dir);
            ov_log("[SANDBOX] multiple active sandboxes for %s; skipping",
                   title_id);
            return false;
        }
        strlcpy(out_path, candidate, MAX_PATH_LEN);
        found = true;
    }
    closedir(dir);
    return found;
}

static bool is_our_unionfs_top(const struct statfs *sfs,
                               const char *app0_path,
                               const char *upper_dir) {
    if (strcmp(sfs->f_fstypename, "unionfs") != 0)
        return false;
    if (strcmp(sfs->f_mntonname, app0_path) != 0)
        return false;
    const char *src = sfs->f_mntfromname;
    if (strncmp(src, "<above>:", 8) == 0)
        src += 8;
    return strcmp(src, upper_dir) == 0;
}

/* ---- Process Lookup & AppInfo ---- */
static pid_t find_pid_by_name(const char *name, bool exclude_self) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t buf_size = 0;
    if (sysctl(mib, 4, NULL, &buf_size, NULL, 0) != 0 || buf_size == 0)
        return -1;
    uint8_t *buf = malloc(buf_size);
    if (!buf)
        return -1;
    if (sysctl(mib, 4, buf, &buf_size, NULL, 0) != 0) {
        free(buf);
        return -1;
    }
    pid_t mypid = exclude_self ? getpid() : -1;
    pid_t found = 0;
    uint8_t *ptr = buf;
    uint8_t *end = buf + buf_size;
    while ((size_t)(end - ptr) >= sizeof(int)) {
        int ki_size = 0;
        memcpy(&ki_size, ptr, sizeof(ki_size));
        if (ki_size <= KINFO_TDNAME_OFFSET || (size_t)ki_size > (size_t)(end - ptr))
            break;
        pid_t ki_pid = 0;
        memcpy(&ki_pid, &ptr[KINFO_PID_OFFSET], sizeof(ki_pid));
        const char *ki_tdname = (const char *)&ptr[KINFO_TDNAME_OFFSET];
        size_t tdname_len = (size_t)ki_size - KINFO_TDNAME_OFFSET;
        ptr += ki_size;
        if ((!exclude_self || ki_pid != mypid) &&
            strnlen(ki_tdname, tdname_len) < tdname_len &&
            strcmp(ki_tdname, name) == 0) {
            found = ki_pid;
            break;
        }
    }
    free(buf);
    return found;
}

static bool resolve_pid_title_id(pid_t pid, char out_tid[MAX_TID_LEN]) {
    app_info_t info;
    memset(&info, 0, sizeof(info));
    if (sceKernelGetAppInfo(pid, &info) != 0)
        return false;
    size_t len = strnlen(info.title_id, sizeof(info.title_id));
    if (len == 0 || len >= MAX_TID_LEN)
        return false;
    memcpy(out_tid, info.title_id, len);
    out_tid[len] = '\0';
    return true;
}

/* ---- FW Profile Detection ---- */
static kit_type_t detect_kit(void) {
    struct stat st;
    if (stat("/system/priv/lib/libSceDeci5Dtracep.sprx", &st) == 0)
        return KIT_DEVKIT;
    if (stat("/system/priv/lib/libSceDeci5Ttyp.sprx", &st) == 0)
        return KIT_TESTKIT;
    return KIT_RETAIL;
}

static const fw_profile_t *select_fw_profile(void) {
    uint32_t raw_fw = kernel_get_fw_version();
    uint16_t fw = (uint16_t)((raw_fw >> 16) & 0xffffu);
    kit_type_t kit = detect_kit();
    for (size_t i = 0; i < sizeof(k_fw_profiles) / sizeof(k_fw_profiles[0]); ++i) {
        if (k_fw_profiles[i].firmware == fw && k_fw_profiles[i].kit == kit)
            return &k_fw_profiles[i];
    }
    ov_log("[HOOK] unsupported firmware/kit: raw_fw=0x%08x fw=0x%04x kit=%d",
           raw_fw, fw, (int)kit);
    return NULL;
}

/* ---- Remote Process Helpers (FW 5.50 mdbg + ptrace) ---- */
static int privileged_ptrace(int request, pid_t pid, void *addr, int data) {
    static const uint8_t k_priv_caps[16] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    };
    pid_t self = getpid();
    uint8_t saved_caps[16];
    uint64_t saved_authid = kernel_get_ucred_authid(self);
    if (!saved_authid || kernel_get_ucred_caps(self, saved_caps) != 0)
        return -1;
    bool chg_auth = (saved_authid != SCE_AUTHID_DEBUGGER);
    bool chg_caps = (memcmp(saved_caps, k_priv_caps, sizeof(saved_caps)) != 0);
    if ((chg_auth && kernel_set_ucred_authid(self, SCE_AUTHID_DEBUGGER) != 0) ||
        (chg_caps && kernel_set_ucred_caps(self, k_priv_caps) != 0)) {
        int e = errno;
        if (chg_auth) (void)kernel_set_ucred_authid(self, saved_authid);
        if (chg_caps) (void)kernel_set_ucred_caps(self, saved_caps);
        errno = e;
        return -1;
    }
    int rc = ptrace(request, pid, (caddr_t)addr, data);
    int saved_errno = errno;
    if (chg_auth) (void)kernel_set_ucred_authid(self, saved_authid);
    if (chg_caps) (void)kernel_set_ucred_caps(self, saved_caps);
    errno = saved_errno;
    return rc;
}

static bool remote_attach(pid_t pid) {
    for (unsigned a = 1; a <= ATTACH_MAX_ATTEMPTS; ++a) {
        errno = 0;
        if (privileged_ptrace(PT_ATTACH, pid, NULL, 0) == 0) {
            int status = 0;
            pid_t w;
            do {
                w = waitpid(pid, &status, 0);
            } while (w < 0 && errno == EINTR);
            if (w == pid && WIFSTOPPED(status))
                return true;
            int e = errno ? errno : EIO;
            (void)privileged_ptrace(PT_DETACH, pid, NULL, 0);
            errno = e;
            return false;
        }
        int e = errno ? errno : EIO;
        ov_log("[HOOK] PT_ATTACH pid=%ld attempt=%u/%u failed: errno=%d (%s)",
               (long)pid, a, ATTACH_MAX_ATTEMPTS, e, strerror(e));
        if (a == ATTACH_MAX_ATTEMPTS || e == ESRCH || e == EINVAL)
            return false;
        (void)sceKernelUsleep(ATTACH_RETRY_DELAY_US);
    }
    return false;
}

static bool remote_detach(pid_t pid) {
    return pid > 0 && privileged_ptrace(PT_DETACH, pid, NULL, 0) == 0;
}

static bool remote_read(pid_t pid, uintptr_t addr, void *buf, size_t size) {
    return buf && size > 0 && mdbg_copyout(pid, (intptr_t)addr, buf, size) == 0;
}

static bool remote_write(pid_t pid, uintptr_t addr, const void *buf, size_t size) {
    return buf && size > 0 && mdbg_copyin(pid, buf, (intptr_t)addr, size) == 0;
}

static bool verify_remote(pid_t pid, uintptr_t addr, const void *exp, size_t size) {
    uint8_t tmp[256];
    const uint8_t *p = (const uint8_t *)exp;
    while (size > 0) {
        size_t n = size < sizeof(tmp) ? size : sizeof(tmp);
        if (!remote_read(pid, addr, tmp, n) || memcmp(tmp, p, n) != 0)
            return false;
        addr += n;
        p += n;
        size -= n;
    }
    return true;
}

static bool range_is_zero(pid_t pid, uintptr_t addr, size_t size) {
    uint8_t tmp[256];
    while (size > 0) {
        size_t n = size < sizeof(tmp) ? size : sizeof(tmp);
        if (!remote_read(pid, addr, tmp, n))
            return false;
        for (size_t i = 0; i < n; ++i) {
            if (tmp[i] != 0)
                return false;
        }
        addr += n;
        size -= n;
    }
    return true;
}

/* ---- x86-64 Patch Builders ---- */
static void build_abs_jump(uint8_t out[ARABI_BRIDGE_ABS_JUMP_SIZE], uintptr_t dst) {
    out[0] = 0x48;
    out[1] = 0xb8;
    memcpy(out + 2, &dst, sizeof(dst));
    out[10] = 0xff;
    out[11] = 0xe0;
}

static bool build_rel_jump(uint8_t out[ARABI_BRIDGE_REL_JUMP_SIZE],
                           uintptr_t src, uintptr_t dst) {
    int64_t wide = (int64_t)dst - (int64_t)(src + ARABI_BRIDGE_REL_JUMP_SIZE);
    int32_t disp = (int32_t)wide;
    if ((int64_t)disp != wide)
        return false;
    out[0] = 0xe9;
    memcpy(out + 1, &disp, sizeof(disp));
    return true;
}

static bool build_rel_call(uint8_t out[ARABI_BRIDGE_REL_JUMP_SIZE],
                           uintptr_t src, uintptr_t dst) {
    if (!build_rel_jump(out, src, dst))
        return false;
    out[0] = 0xe8;
    return true;
}

static bool parse_abs_jump(const uint8_t *buf, size_t len, uintptr_t *dst_out) {
    if (len < ARABI_BRIDGE_ABS_JUMP_SIZE || buf[0] != 0x48 || buf[1] != 0xb8 ||
        buf[10] != 0xff || buf[11] != 0xe0)
        return false;
    for (size_t i = ARABI_BRIDGE_ABS_JUMP_SIZE; i < len; ++i) {
        if (buf[i] != 0x90)
            return false;
    }
    memcpy(dst_out, buf + 2, sizeof(*dst_out));
    return true;
}

static bool parse_rel_op(const uint8_t *buf, uint8_t op, uintptr_t src,
                         uintptr_t *dst_out) {
    if (buf[0] != op)
        return false;
    int32_t disp = 0;
    memcpy(&disp, buf + 1, sizeof(disp));
    *dst_out = src + ARABI_BRIDGE_REL_JUMP_SIZE + (intptr_t)disp;
    return true;
}

static bool bridge_offset_of(const uint8_t *sym, size_t need, size_t blob_size,
                             size_t *off_out) {
    uintptr_t start = (uintptr_t)arabi_bridge_blob_start;
    uintptr_t addr = (uintptr_t)sym;
    if (addr < start)
        return false;
    size_t off = (size_t)(addr - start);
    if (off > blob_size || need > blob_size - off)
        return false;
    *off_out = off;
    return true;
}

static bool set_bridge_ptr(uint8_t *bridge, size_t blob_size,
                           const uint8_t *sym, uintptr_t val) {
    size_t off = 0;
    if (!bridge_offset_of(sym, sizeof(val), blob_size, &off))
        return false;
    memcpy(bridge + off, &val, sizeof(val));
    return true;
}

static bool resolve_imports(pid_t pid, uint8_t *bridge, size_t blob_size) {
    uint32_t handle = UINT32_MAX;
    if (kernel_dynlib_handle(pid, "libkernel_sys.sprx", &handle) != 0) {
        ov_log("[HOOK] kernel_dynlib_handle(libkernel_sys.sprx) failed");
        return false;
    }
    for (size_t i = 0; i < sizeof(k_bridge_imports) / sizeof(k_bridge_imports[0]); ++i) {
        uintptr_t addr = (uintptr_t)kernel_dynlib_dlsym(
            pid, handle, k_bridge_imports[i].name);
        if (!addr) {
            ov_log("[HOOK] dlsym(%s) failed", k_bridge_imports[i].name);
            return false;
        }
        if (!set_bridge_ptr(bridge, blob_size, k_bridge_imports[i].slot, addr))
            return false;
    }
    return true;
}

/* ---- Stale Bridge Recovery (ONLY for our exact signature!) ---- */
static bool recover_own_stale_bridge(pid_t pid, const fw_profile_t *prof,
                                     uintptr_t base, uintptr_t bridge_addr,
                                     size_t blob_size) {
    uintptr_t launch_target = base + prof->launch_app_offset;
    uintptr_t sandbox_target = base + prof->sandbox_call_offset;
    uintptr_t sandbox_orig_dst = base + prof->sandbox_call_target_offset;
    size_t launch_hook_off =
        (size_t)(arabi_bridge_launch_hook - arabi_bridge_blob_start);
    size_t sandbox_hook_off =
        (size_t)(arabi_bridge_sandbox_hook - arabi_bridge_blob_start);

    uint8_t lbuf[ARABI_BRIDGE_MAX_PROLOGUE_SIZE] = {0};
    uint8_t sbuf[ARABI_BRIDGE_REL_JUMP_SIZE] = {0};
    if (!remote_read(pid, launch_target, lbuf, prof->launch_app_patch_size) ||
        !remote_read(pid, sandbox_target, sbuf, prof->sandbox_call_patch_size))
        return false;

    bool launch_stale = false;
    if (memcmp(lbuf, k_expected_prologue, sizeof(k_expected_prologue)) != 0) {
        uintptr_t dst = 0;
        if (!parse_abs_jump(lbuf, prof->launch_app_patch_size, &dst) ||
            dst != bridge_addr + launch_hook_off) {
            ov_log("[HOOK] launchApp already hooked by unknown module (0x%02x %02x %02x %02x)",
                   lbuf[0], lbuf[1], lbuf[2], lbuf[3]);
            return false;
        }
        launch_stale = true;
    }

    bool sandbox_stale = false;
    uintptr_t sdst = 0;
    if (!parse_rel_op(sbuf, 0xe8, sandbox_target, &sdst)) {
        ov_log("[HOOK] sandbox call site is not a rel32 call (0x%02x)", sbuf[0]);
        return false;
    }
    if (sdst != sandbox_orig_dst) {
        if (sdst != bridge_addr + sandbox_hook_off) {
            ov_log("[HOOK] sandbox call already hooked by unknown target 0x%lx",
                   (unsigned long)sdst);
            return false;
        }
        sandbox_stale = true;
    }

    if (!launch_stale && !sandbox_stale)
        return true;

    if (!verify_remote(pid, bridge_addr, arabi_bridge_blob_start,
                       BRIDGE_SIGNATURE_SIZE)) {
        ov_log("[HOOK] stale cave signature mismatch; refusing recovery");
        return false;
    }

    if (launch_stale) {
        size_t tramp_off =
            (size_t)(arabi_bridge_launch_trampoline - arabi_bridge_blob_start);
        uint8_t tramp[ARABI_BRIDGE_TRAMPOLINE_SIZE];
        uintptr_t ret_addr = 0;
        if (tramp_off + sizeof(tramp) > blob_size ||
            !remote_read(pid, bridge_addr + tramp_off, tramp, sizeof(tramp)) ||
            memcmp(tramp, k_expected_prologue, sizeof(k_expected_prologue)) != 0 ||
            !parse_rel_op(tramp + prof->launch_app_patch_size, 0xe9,
                          bridge_addr + tramp_off + prof->launch_app_patch_size,
                          &ret_addr) ||
            ret_addr != launch_target + prof->launch_app_patch_size) {
            ov_log("[HOOK] stale launch trampoline invalid");
            return false;
        }
        if (!remote_write(pid, launch_target, tramp, prof->launch_app_patch_size) ||
            !verify_remote(pid, launch_target, tramp, prof->launch_app_patch_size))
            return false;
    }

    if (sandbox_stale) {
        uint8_t orig_call[ARABI_BRIDGE_REL_JUMP_SIZE];
        if (!build_rel_call(orig_call, sandbox_target, sandbox_orig_dst) ||
            !remote_write(pid, sandbox_target, orig_call, sizeof(orig_call)) ||
            !verify_remote(pid, sandbox_target, orig_call, sizeof(orig_call)))
            return false;
    }

    ov_log("[HOOK] recovered stale arabi_overlay bridge cleanly");
    return true;
}

static bool install_shellcore_hooks(void) {
    const fw_profile_t *prof = select_fw_profile();
    if (!prof)
        return false;

    size_t blob_size = (size_t)(arabi_bridge_blob_end - arabi_bridge_blob_start);
    if (blob_size < BRIDGE_SIGNATURE_SIZE ||
        blob_size > ARABI_BRIDGE_MAX_BLOB_SIZE ||
        blob_size > prof->bridge_cave_size) {
        ov_log("[HOOK] invalid bridge size=0x%zx cave=0x%zx",
               blob_size, prof->bridge_cave_size);
        return false;
    }

    pid_t pid = find_pid_by_name("SceShellCore", true);
    if (pid <= 0)
        pid = find_pid_by_name("SceShellCore.elf", true);
    if (pid <= 0) {
        ov_log("[HOOK] SceShellCore PID not found");
        return false;
    }

    if (!remote_attach(pid)) {
        ov_log("[HOOK] failed to attach to SceShellCore pid=%ld", (long)pid);
        return false;
    }

    bool ok = false;
    bool patched_launch = false;
    bool patched_sandbox = false;
    hook_state_t st;
    memset(&st, 0, sizeof(st));
    st.pid = pid;
    st.profile = prof;

    uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    if (!base) {
        ov_log("[HOOK] failed to resolve SceShellCore mapbase");
        goto done;
    }
    st.image_base = base;
    st.bridge_addr = base + prof->bridge_cave_offset;
    st.bridge_size = blob_size;
    st.launch_target = base + prof->launch_app_offset;
    st.sandbox_target = base + prof->sandbox_call_offset;
    st.launch_orig_size = prof->launch_app_patch_size;
    st.sandbox_orig_size = prof->sandbox_call_patch_size;

    ov_log("[HOOK] SceShellCore pid=%ld fw=%s base=0x%lx cave=0x%lx+0x%zx",
           (long)pid, prof->name, (unsigned long)base,
           (unsigned long)st.bridge_addr, blob_size);

    if (!recover_own_stale_bridge(pid, prof, base, st.bridge_addr, blob_size))
        goto done;

    if (!remote_read(pid, st.launch_target, st.launch_orig, st.launch_orig_size) ||
        !remote_read(pid, st.sandbox_target, st.sandbox_orig, st.sandbox_orig_size)) {
        ov_log("[HOOK] failed reading target bytes");
        goto done;
    }
    if (memcmp(st.launch_orig, k_expected_prologue, sizeof(k_expected_prologue)) != 0) {
        ov_log("[HOOK] unexpected launchApp prologue");
        goto done;
    }
    uintptr_t decoded_dst = 0;
    uintptr_t expected_dst = base + prof->sandbox_call_target_offset;
    if (!parse_rel_op(st.sandbox_orig, 0xe8, st.sandbox_target, &decoded_dst) ||
        decoded_dst != expected_dst) {
        ov_log("[HOOK] unexpected sandbox call target: got=0x%lx exp=0x%lx",
               (unsigned long)decoded_dst, (unsigned long)expected_dst);
        goto done;
    }

    if (!range_is_zero(pid, st.bridge_addr, blob_size) &&
        !verify_remote(pid, st.bridge_addr, arabi_bridge_blob_start,
                       BRIDGE_SIGNATURE_SIZE)) {
        ov_log("[HOOK] bridge cave occupied by another module at 0x%lx",
               (unsigned long)st.bridge_addr);
        goto done;
    }

    uint8_t bridge[ARABI_BRIDGE_MAX_BLOB_SIZE] = {0};
    memcpy(bridge, arabi_bridge_blob_start, blob_size);

    size_t tramp_off = 0;
    if (!bridge_offset_of(arabi_bridge_launch_trampoline,
                          ARABI_BRIDGE_TRAMPOLINE_SIZE, blob_size, &tramp_off))
        goto done;
    memset(bridge + tramp_off, 0x90, ARABI_BRIDGE_TRAMPOLINE_SIZE);
    memcpy(bridge + tramp_off, st.launch_orig, st.launch_orig_size);
    if (!build_rel_jump(bridge + tramp_off + st.launch_orig_size,
                        st.bridge_addr + tramp_off + st.launch_orig_size,
                        st.launch_target + st.launch_orig_size))
        goto done;

    if (!set_bridge_ptr(bridge, blob_size, arabi_bridge_sandbox_original,
                        expected_dst))
        goto done;
    if (!resolve_imports(pid, bridge, blob_size))
        goto done;

    if (!remote_write(pid, st.bridge_addr, bridge, blob_size) ||
        !verify_remote(pid, st.bridge_addr, bridge, blob_size)) {
        ov_log("[HOOK] failed to write bridge cave");
        goto done;
    }

    uint8_t lpatch[ARABI_BRIDGE_MAX_PROLOGUE_SIZE];
    memset(lpatch, 0x90, sizeof(lpatch));
    uintptr_t lhook_addr =
        st.bridge_addr + (uintptr_t)(arabi_bridge_launch_hook - arabi_bridge_blob_start);
    build_abs_jump(lpatch, lhook_addr);
    patched_launch = true;
    if (!remote_write(pid, st.launch_target, lpatch, st.launch_orig_size) ||
        !verify_remote(pid, st.launch_target, lpatch, st.launch_orig_size)) {
        ov_log("[HOOK] failed to patch launchApp");
        goto done;
    }

    uint8_t spatch[ARABI_BRIDGE_REL_JUMP_SIZE];
    uintptr_t shook_addr =
        st.bridge_addr + (uintptr_t)(arabi_bridge_sandbox_hook - arabi_bridge_blob_start);
    if (!build_rel_call(spatch, st.sandbox_target, shook_addr))
        goto done;
    patched_sandbox = true;
    if (!remote_write(pid, st.sandbox_target, spatch, st.sandbox_orig_size) ||
        !verify_remote(pid, st.sandbox_target, spatch, st.sandbox_orig_size)) {
        ov_log("[HOOK] failed to patch sandbox call");
        goto done;
    }

    st.installed = true;
    g_hooks = st;
    ok = true;
    ov_log("[HOOK] SceShellCore hooks INSTALLED cleanly (launchApp + sandbox_ready)");

done:
    if (!ok) {
        if (patched_sandbox)
            (void)remote_write(pid, st.sandbox_target, st.sandbox_orig,
                               st.sandbox_orig_size);
        if (patched_launch)
            (void)remote_write(pid, st.launch_target, st.launch_orig,
                               st.launch_orig_size);
    }
    if (!remote_detach(pid))
        ov_log("[HOOK] WARNING: PT_DETACH failed for pid=%ld", (long)pid);
    return ok;
}

static void uninstall_shellcore_hooks(void) {
    if (!g_hooks.installed)
        return;
    pid_t pid = g_hooks.pid;
    if (!remote_attach(pid)) {
        ov_log("[HOOK] WARNING: attach failed during unhook (pid=%ld)", (long)pid);
        return;
    }
    bool r1 = remote_write(pid, g_hooks.launch_target, g_hooks.launch_orig,
                           g_hooks.launch_orig_size);
    bool r2 = remote_write(pid, g_hooks.sandbox_target, g_hooks.sandbox_orig,
                           g_hooks.sandbox_orig_size);
    (void)remote_detach(pid);
    ov_log("[HOOK] SceShellCore unhooked: launch=%d sandbox=%d", r1 ? 1 : 0, r2 ? 1 : 0);
    memset(&g_hooks, 0, sizeof(g_hooks));
}

/* ---- Double-launch Protection (ping existing socket) ---- */
static bool existing_daemon_alive(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, ARABI_OVERLAY_SOCKET_PATH, sizeof(addr.sun_path));
    addr.sun_len = (uint8_t)(2u + strlen(addr.sun_path) + 1u);

    bool alive = false;
    if (connect(fd, (struct sockaddr *)&addr, addr.sun_len) == 0) {
        overlay_request_t req;
        memset(&req, 0, sizeof(req));
        req.magic = ARABI_OVERLAY_PROTOCOL_MAGIC;
        req.version = ARABI_OVERLAY_PROTOCOL_VERSION;
        req.operation = ARABI_REQ_PING_VALUE;
        overlay_response_t resp = {.status = -1};
        if (write(fd, &req, sizeof(req)) == (ssize_t)sizeof(req) &&
            read(fd, &resp, sizeof(resp)) == (ssize_t)sizeof(resp) &&
            resp.status == 0) {
            alive = true;
        }
    }
    close(fd);
    return alive;
}

/* ---- NSFS Fallback Helpers ---- */
static bool nsfs_ns_alive(const overlay_session_t *s) {
    struct stat st;
    struct statfs fs;
    if (stat(s->app0_path, &st) == 0 && S_ISDIR(st.st_mode) &&
        statfs(s->app0_path, &fs) == 0 &&
        strcmp(fs.f_fstypename, "nsfs") == 0 &&
        strcmp(fs.f_mntonname, s->app0_path) == 0 &&
        st.st_dev == s->nsfs_dev &&
        memcmp(&fs.f_fsid, &s->nsfs_fsid, sizeof(s->nsfs_fsid)) == 0) {
        return true;
    }
    return false;
}

static bool nsfs_reserve_buf(overlay_session_t *s, size_t need) {
    if (need <= s->redir_buf_cap)
        return true;
    size_t cap = s->redir_buf_cap ? s->redir_buf_cap : 4096u;
    while (cap < need)
        cap *= 2u;
    char *p = realloc(s->redir_buf, cap);
    if (!p)
        return false;
    s->redir_buf = p;
    s->redir_buf_cap = cap;
    return true;
}

static bool nsfs_add_redirect(int fd, overlay_session_t *s,
                              const char *src, const char *dst, uint32_t type) {
    if (s->redir_count >= MAX_NSFS_REDIRECTS) {
        errno = E2BIG;
        return false;
    }
    size_t dlen = strlen(dst) + 1u;
    size_t off = s->redir_buf_len;
    if (!nsfs_reserve_buf(s, off + dlen))
        return false;
    nsfs_redirect_desc_t req;
    memset(&req, 0, sizeof(req));
    req.source = src;
    req.destination = dst;
    req.type = type;
    req.scope = NSFS_SCOPE_UNCONDITIONAL;
    req.budget_id = NSFS_BUDGET_BIGAPP;
    if (ioctl(fd, NSFS_IOCTL_CREATE_REDIR, &req) != 0)
        return false;
    memcpy(s->redir_buf + off, dst, dlen);
    s->redir_buf_len = off + dlen;
    s->redir_offsets[s->redir_count++] = (uint32_t)off;
    return true;
}

static bool nsfs_walk_create(int fd, overlay_session_t *s,
                             const char *src_dir, const char *dst_dir,
                             unsigned depth) {
    if (depth >= MAX_NSFS_DEPTH) {
        errno = ELOOP;
        return false;
    }
    DIR *dir = opendir(src_dir);
    if (!dir)
        return false;
    int err = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;
        char csrc[MAX_PATH_LEN];
        char cdst[MAX_PATH_LEN];
        int nw = snprintf(csrc, sizeof(csrc), "%s/%s", src_dir, entry->d_name);
        int dw = snprintf(cdst, sizeof(cdst), "%s/%s", dst_dir, entry->d_name);
        if (nw <= 0 || (size_t)nw >= sizeof(csrc) ||
            dw <= 0 || (size_t)dw >= sizeof(cdst)) {
            err = ENAMETOOLONG;
            break;
        }
        struct stat sst;
        if (lstat(csrc, &sst) != 0) {
            err = errno ? errno : EIO;
            break;
        }
        if (S_ISREG(sst.st_mode)) {
            if (!nsfs_add_redirect(fd, s, csrc, cdst, NSFS_REDIRECT_PLAIN)) {
                err = errno ? errno : EIO;
                break;
            }
            continue;
        }
        if (!S_ISDIR(sst.st_mode))
            continue;
        struct stat dst_st;
        if (stat(cdst, &dst_st) == 0) {
            if (!S_ISDIR(dst_st.st_mode)) {
                err = ENOTDIR;
                break;
            }
            if (!nsfs_walk_create(fd, s, csrc, cdst, depth + 1u)) {
                err = errno ? errno : EIO;
                break;
            }
        } else if (errno == ENOENT) {
            if (!nsfs_add_redirect(fd, s, csrc, cdst, NSFS_REDIRECT_OVERLAY)) {
                err = errno ? errno : EIO;
                break;
            }
        } else {
            err = errno ? errno : EIO;
            break;
        }
    }
    closedir(dir);
    if (err != 0) {
        errno = err;
        return false;
    }
    return true;
}

static void nsfs_delete_all(overlay_session_t *s, const char *reason) {
    if (s->redir_count == 0) {
        free(s->redir_buf);
        s->redir_buf = NULL;
        s->redir_buf_len = s->redir_buf_cap = 0;
        return;
    }
    if (!nsfs_ns_alive(s)) {
        ov_log("[NSFS] %s namespace gone; %zu redirect(s) released (%s)",
               s->title_id, s->redir_count, reason);
    } else {
        int fd = open(NSFS_CONTROL_DEVICE, O_RDWR);
        if (fd < 0) {
            ov_log("[NSFS] open(%s) failed during cleanup for %s: errno=%d (%s)",
                   NSFS_CONTROL_DEVICE, s->title_id, errno, strerror(errno));
        } else {
            size_t removed = 0;
            for (size_t i = s->redir_count; i > 0; --i) {
                nsfs_delete_redirect_t del;
                memset(&del, 0, sizeof(del));
                del.destination = s->redir_buf + s->redir_offsets[i - 1u];
                if (ioctl(fd, NSFS_IOCTL_DELETE_REDIR, &del) == 0)
                    removed++;
            }
            close(fd);
            ov_log("[NSFS] cleaned %zu/%zu redirect(s) for %s (%s)",
                   removed, s->redir_count, s->title_id, reason);
        }
    }
    s->redir_count = 0;
    free(s->redir_buf);
    s->redir_buf = NULL;
    s->redir_buf_len = s->redir_buf_cap = 0;
}

/* ---- Session Lifecycle (called under g_state_mutex) ---- */
static void release_session_locked(overlay_session_t *s, const char *reason) {
    if (!s->active)
        return;

    if (s->mode == OVERLAY_MODE_UNIONFS) {
        struct statfs fs;
        if (statfs(s->app0_path, &fs) != 0) {
            ov_log("[UNMOUNT] %s already gone (%s): errno=%d (%s)",
                   s->title_id, reason, errno, strerror(errno));
        } else if (!is_our_unionfs_top(&fs, s->app0_path, s->upper_dir)) {
            ov_log("[UNMOUNT] %s top mount changed (fs=%s from=%s); leaving untouched",
                   s->title_id, fs.f_fstypename, fs.f_mntfromname);
        } else {
            int rc = -1;
            int err = 0;
            for (int a = 1; a <= UNMOUNT_MAX_ATTEMPTS; ++a) {
                errno = 0;
                rc = unmount(s->app0_path, 0);
                err = errno;
                if (rc == 0) {
                    ov_log("[UNMOUNT] %s OK (attempt %d, %s): %s",
                           s->title_id, a, reason, s->app0_path);
                    break;
                }
                if (err != EBUSY)
                    break;
                (void)sceKernelUsleep(UNMOUNT_RETRY_DELAY_US);
            }
            if (rc != 0) {
                ov_log("[UNMOUNT] %s FAILED (%s): errno=%d (%s) path=%s",
                       s->title_id, reason, err, strerror(err), s->app0_path);
            }
        }
    } else if (s->mode == OVERLAY_MODE_NSFS) {
        nsfs_delete_all(s, reason);
    }

    free(s->redir_buf);
    memset(s, 0, sizeof(*s));
}

static overlay_session_t *alloc_session_locked(const char *tid,
                                               const char *app0_path) {
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (g_sessions[i].active &&
            strcmp(g_sessions[i].title_id, tid) == 0 &&
            strcmp(g_sessions[i].app0_path, app0_path) == 0) {
            return &g_sessions[i];
        }
    }
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (!g_sessions[i].active)
            return &g_sessions[i];
    }
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (g_sessions[i].pid <= 0) {
            release_session_locked(&g_sessions[i], "slot evicted");
            return &g_sessions[i];
        }
    }
    return NULL;
}

static void release_all_sessions(const char *reason) {
    pthread_mutex_lock(&g_state_mutex);
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (g_sessions[i].active)
            release_session_locked(&g_sessions[i], reason);
    }
    pthread_mutex_unlock(&g_state_mutex);
}

/* ---- Core Overlay Activation at SANDBOX_READY (0ms before eboot.bin) ---- */
static int activate_overlay_for_title(const char *tid) {
    if (!is_supported_title_id(tid))
        return 0;

    char upper_dir[MAX_PATH_LEN];
    snprintf(upper_dir, sizeof(upper_dir), "%s/%s", OVERLAY_ROOT, tid);
    if (!dir_exists_nonempty(upper_dir)) {
        snprintf(upper_dir, sizeof(upper_dir), "%s/%s", OVERLAY_ROOT_ALT, tid);
        if (!dir_exists_nonempty(upper_dir))
            return 0; /* Silent instant no-op for unlocalized games */
    }

    char app0_path[MAX_PATH_LEN];
    if (!find_active_app0(tid, app0_path)) {
        ov_log("[ACTIVATE] %s upper ready but no active app0 in %s",
               tid, SANDBOX_ROOT);
        return 0;
    }

    struct stat app0_st;
    struct statfs sfs;
    memset(&app0_st, 0, sizeof(app0_st));
    memset(&sfs, 0, sizeof(sfs));
    if (stat(app0_path, &app0_st) != 0 || statfs(app0_path, &sfs) != 0) {
        ov_log("[ACTIVATE] %s stat/statfs(%s) failed: errno=%d (%s)",
               tid, app0_path, errno, strerror(errno));
        return 0;
    }

    bool read_only = ((sfs.f_flags & MNT_RDONLY) != 0);
    ov_log("[ACTIVATE] %s app0=%s fs=%s from=%s flags=0x%llx ro=%d upper=%s",
           tid, app0_path, sfs.f_fstypename, sfs.f_mntfromname,
           (unsigned long long)sfs.f_flags, read_only ? 1 : 0, upper_dir);

    pthread_mutex_lock(&g_state_mutex);
    if (is_our_unionfs_top(&sfs, app0_path, upper_dir)) {
        pthread_mutex_unlock(&g_state_mutex);
        ov_log("[ACTIVATE] %s unionfs already active", tid);
        return 0;
    }

    overlay_session_t *s = alloc_session_locked(tid, app0_path);
    if (!s || s->active) {
        pthread_mutex_unlock(&g_state_mutex);
        return 0;
    }

    struct iovec iov[] = {
        IOVEC_ENTRY("fstype"),   IOVEC_ENTRY("unionfs"),
        IOVEC_ENTRY("from"),     IOVEC_ENTRY(upper_dir),
        IOVEC_ENTRY("fspath"),   IOVEC_ENTRY(app0_path),
        IOVEC_ENTRY("copymode"), IOVEC_ENTRY("transparent"),
        IOVEC_ENTRY("noatime"),  IOVEC_ENTRY(NULL),
        IOVEC_ENTRY("fnodup"),   IOVEC_ENTRY(NULL),
    };
    int flags = read_only ? (int)MNT_RDONLY : 0;
    errno = 0;
    int rc = nmount(iov, (unsigned int)IOVEC_SIZE(iov), flags);
    int nm_err = errno;
    if (rc == 0) {
        memset(s, 0, sizeof(*s));
        s->active = true;
        s->mode = OVERLAY_MODE_UNIONFS;
        strlcpy(s->title_id, tid, sizeof(s->title_id));
        strlcpy(s->app0_path, app0_path, sizeof(s->app0_path));
        strlcpy(s->upper_dir, upper_dir, sizeof(s->upper_dir));
        pthread_mutex_unlock(&g_state_mutex);

        ov_log("[ACTIVATE] %s UNIONFS OK: %s -> %s", tid, upper_dir, app0_path);
        ov_notify("Arabi Overlay: %s active", tid);
        return 0;
    }

    ov_log("[ACTIVATE] %s unionfs failed: errno=%d (%s) lower_fs=%s",
           tid, nm_err, strerror(nm_err), sfs.f_fstypename);

    if (strcmp(sfs.f_fstypename, "nsfs") != 0) {
        pthread_mutex_unlock(&g_state_mutex);
        ov_notify("Arabi Overlay ERR: %s\nunionfs errno=%d", tid, nm_err);
        return 0;
    }

    int nsfd = open(NSFS_CONTROL_DEVICE, O_RDWR);
    if (nsfd < 0) {
        int oe = errno;
        pthread_mutex_unlock(&g_state_mutex);
        ov_log("[ACTIVATE] %s nsfsctl open failed: errno=%d (%s)",
               tid, oe, strerror(oe));
        return 0;
    }

    memset(s, 0, sizeof(*s));
    s->active = true;
    s->mode = OVERLAY_MODE_NSFS;
    s->nsfs_dev = app0_st.st_dev;
    memcpy(&s->nsfs_fsid, &sfs.f_fsid, sizeof(s->nsfs_fsid));
    strlcpy(s->title_id, tid, sizeof(s->title_id));
    strlcpy(s->app0_path, app0_path, sizeof(s->app0_path));
    strlcpy(s->upper_dir, upper_dir, sizeof(s->upper_dir));

    bool ok = nsfs_walk_create(nsfd, s, upper_dir, app0_path, 0u);
    int nerr = errno;
    close(nsfd);

    if (!ok || s->redir_count == 0) {
        nsfs_delete_all(s, ok ? "empty" : "rollback");
        memset(s, 0, sizeof(*s));
        pthread_mutex_unlock(&g_state_mutex);
        if (!ok)
            ov_log("[ACTIVATE] %s NSFS fallback FAILED: errno=%d (%s)",
                   tid, nerr, strerror(nerr));
        return 0;
    }

    size_t count = s->redir_count;
    pthread_mutex_unlock(&g_state_mutex);
    ov_log("[ACTIVATE] %s NSFS fallback OK: %zu redirect(s)", tid, count);
    ov_notify("Arabi Overlay: %s active (NSFS)", tid);
    return 0;
}

/* ---- Local Unix Socket IPC Server Thread (0ms ShellCore bridge) ---- */
static bool read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return true;
}

static bool write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return true;
}

static void handle_client(int fd) {
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    overlay_request_t req;
    overlay_response_t resp = {.status = 0};
    if (!read_full(fd, &req, sizeof(req)))
        return;

    if (req.magic != ARABI_OVERLAY_PROTOCOL_MAGIC ||
        req.version != ARABI_OVERLAY_PROTOCOL_VERSION ||
        strnlen(req.title_id, sizeof(req.title_id)) == sizeof(req.title_id)) {
        resp.status = EPROTO;
        (void)write_full(fd, &resp, sizeof(resp));
        return;
    }

    switch (req.operation) {
    case ARABI_REQ_PING_VALUE:
        resp.status = 0;
        break;
    case ARABI_REQ_LAUNCH_VALUE:
        pthread_mutex_lock(&g_state_mutex);
        g_pending_tid[0] = '\0';
        g_pending_sandbox_handled = false;
        if (is_supported_title_id(req.title_id)) {
            strlcpy(g_pending_tid, req.title_id, sizeof(g_pending_tid));
            ov_log("[IPC] LAUNCH: %s", g_pending_tid);
        }
        pthread_mutex_unlock(&g_state_mutex);
        resp.status = 0;
        break;
    case ARABI_REQ_LAUNCH_FAILED_VALUE:
        ov_log("[IPC] LAUNCH_FAILED: %s", req.title_id);
        pthread_mutex_lock(&g_state_mutex);
        if (strcmp(g_pending_tid, req.title_id) == 0) {
            g_pending_tid[0] = '\0';
            g_pending_sandbox_handled = false;
        }
        for (int i = 0; i < MAX_SESSIONS; ++i) {
            if (g_sessions[i].active && g_sessions[i].pid <= 0 &&
                strcmp(g_sessions[i].title_id, req.title_id) == 0) {
                release_session_locked(&g_sessions[i], "launch failed");
            }
        }
        pthread_mutex_unlock(&g_state_mutex);
        resp.status = 0;
        break;
    case ARABI_REQ_SANDBOX_READY_VALUE: {
        char tid[MAX_TID_LEN] = {0};
        bool already = false;
        pthread_mutex_lock(&g_state_mutex);
        if (is_supported_title_id(req.title_id))
            strlcpy(tid, req.title_id, sizeof(tid));
        else if (is_supported_title_id(g_pending_tid))
            strlcpy(tid, g_pending_tid, sizeof(tid));
        if (tid[0] != '\0' && strcmp(tid, g_pending_tid) == 0) {
            already = g_pending_sandbox_handled;
            g_pending_sandbox_handled = true;
        }
        pthread_mutex_unlock(&g_state_mutex);
        if (tid[0] != '\0' && !already)
            resp.status = activate_overlay_for_title(tid);
        else
            resp.status = 0;
        break;
    }
    default:
        resp.status = ENOTSUP;
        break;
    }
    (void)write_full(fd, &resp, sizeof(resp));
}

static void *ipc_thread_main(void *arg) {
    (void)arg;
    while (!g_stop) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(g_listen_fd, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 250000};
        int ready = select(g_listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            if (g_stop) break;
            if (errno == EINTR) continue;
            ov_log("[IPC] select failed: errno=%d (%s)", errno, strerror(errno));
            break;
        }
        if (ready == 0 || !FD_ISSET(g_listen_fd, &rfds))
            continue;
        int cfd = accept(g_listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (g_stop) break;
            if (errno == EINTR) continue;
            ov_log("[IPC] accept failed: errno=%d (%s)", errno, strerror(errno));
            break;
        }
        handle_client(cfd);
        close(cfd);
    }
    return NULL;
}

/* ---- kqueue Lifecycle Thread (bind PID on EXEC, unmount on EXIT) ---- */
static void bind_pid_to_session(int kq, pid_t pid, const char *tid) {
    if (!is_supported_title_id(tid))
        return;
    bool bound = false;
    pthread_mutex_lock(&g_state_mutex);
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (g_sessions[i].active &&
            strcmp(g_sessions[i].title_id, tid) == 0 &&
            g_sessions[i].pid <= 0) {
            g_sessions[i].pid = pid;
            bound = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_state_mutex);

    if (bound) {
        struct kevent ev;
        EV_SET(&ev, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR,
               NOTE_EXIT, 0, NULL);
        if (kevent(kq, &ev, 1, NULL, 0, NULL) == 0) {
            ov_log("[LIFE] bound %s to pid=%ld (NOTE_EXIT armed)",
                   tid, (long)pid);
        } else {
            ov_log("[LIFE] failed to arm NOTE_EXIT for %s pid=%ld: errno=%d (%s)",
                   tid, (long)pid, errno, strerror(errno));
        }
    }
}

static void on_proc_exit(pid_t pid) {
    pthread_mutex_lock(&g_state_mutex);
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (g_sessions[i].active && g_sessions[i].pid == pid) {
            ov_log("[LIFE] %s exited (pid=%ld), cleaning overlay",
                   g_sessions[i].title_id, (long)pid);
            release_session_locked(&g_sessions[i], "game exit");
        }
    }
    pthread_mutex_unlock(&g_state_mutex);
}

static void *lifecycle_thread_main(void *arg) {
    (void)arg;
    pid_t syscore_pid = find_pid_by_name("SceSysCore.elf", false);
    if (syscore_pid <= 0) {
        ov_log("[LIFE] SceSysCore.elf not found — exit unmount watcher disabled");
        return NULL;
    }

    int kq = kqueue();
    if (kq < 0) {
        ov_log("[LIFE] kqueue failed: errno=%d (%s)", errno, strerror(errno));
        return NULL;
    }

    struct kevent kev[2];
    EV_SET(&kev[0], (uintptr_t)syscore_pid, EVFILT_PROC,
           EV_ADD | EV_ENABLE | EV_CLEAR, NOTE_FORK | NOTE_EXEC | NOTE_TRACK,
           0, NULL);
    EV_SET(&kev[1], (uintptr_t)g_wake_pipe[0], EVFILT_READ,
           EV_ADD | EV_ENABLE, 0, 0, NULL);
    if (kevent(kq, kev, 2, NULL, 0, NULL) != 0) {
        ov_log("[LIFE] kevent register failed: errno=%d (%s)", errno, strerror(errno));
        close(kq);
        return NULL;
    }
    ov_log("[LIFE] kqueue watching SceSysCore.elf pid=%ld", (long)syscore_pid);

    pending_exec_t pending[MAX_PENDING_EXECS];
    memset(pending, 0, sizeof(pending));

    while (!g_stop) {
        bool has_pending = false;
        for (int i = 0; i < MAX_PENDING_EXECS; ++i) {
            if (pending[i].active) { has_pending = true; break; }
        }
        struct timespec ts = {.tv_sec = has_pending ? 0 : 1,
                              .tv_nsec = has_pending ? 50000000L : 0};
        struct kevent events[16];
        int nev = kevent(kq, NULL, 0, events, 16, &ts);
        if (nev < 0) {
            if (errno == EINTR) continue;
            ov_log("[LIFE] kevent wait failed: errno=%d (%s)", errno, strerror(errno));
            break;
        }
        for (int i = 0; i < nev; ++i) {
            if (events[i].filter == EVFILT_READ &&
                (int)events[i].ident == g_wake_pipe[0]) {
                char tmp[32];
                while (read(g_wake_pipe[0], tmp, sizeof(tmp)) > 0) {}
                continue;
            }
            if (events[i].filter != EVFILT_PROC)
                continue;
            pid_t pid = (pid_t)events[i].ident;
            if ((events[i].fflags & NOTE_EXEC) != 0) {
                char tid[MAX_TID_LEN];
                if (resolve_pid_title_id(pid, tid)) {
                    bind_pid_to_session(kq, pid, tid);
                } else {
                    for (int p = 0; p < MAX_PENDING_EXECS; ++p) {
                        if (!pending[p].active) {
                            pending[p].active = true;
                            pending[p].pid = pid;
                            pending[p].deadline_us = monotonic_us() + 2000000ULL;
                            break;
                        }
                    }
                }
            }
            if ((events[i].fflags & NOTE_EXIT) != 0) {
                on_proc_exit(pid);
                for (int p = 0; p < MAX_PENDING_EXECS; ++p) {
                    if (pending[p].active && pending[p].pid == pid)
                        pending[p].active = false;
                }
            }
        }

        uint64_t now = monotonic_us();
        for (int p = 0; p < MAX_PENDING_EXECS; ++p) {
            if (!pending[p].active)
                continue;
            char tid[MAX_TID_LEN];
            if (resolve_pid_title_id(pending[p].pid, tid)) {
                bind_pid_to_session(kq, pending[p].pid, tid);
                pending[p].active = false;
            } else if (now >= pending[p].deadline_us ||
                       (kill(pending[p].pid, 0) != 0 && errno == ESRCH)) {
                pending[p].active = false;
            }
        }
    }

    close(kq);
    return NULL;
}

/* ---- Signal Handling & Main ---- */
static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t ignored = write(g_wake_pipe[1], &b, 1);
        (void)ignored;
    }
}

static int open_ipc_listener(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, ARABI_OVERLAY_SOCKET_PATH, sizeof(addr.sun_path));
    addr.sun_len = (uint8_t)(2u + strlen(addr.sun_path) + 1u);
    (void)unlink(ARABI_OVERLAY_SOCKET_PATH);
    if (bind(fd, (struct sockaddr *)&addr, addr.sun_len) != 0 ||
        listen(fd, 8) != 0) {
        int e = errno;
        close(fd);
        (void)unlink(ARABI_OVERLAY_SOCKET_PATH);
        errno = e;
        return -1;
    }
    return fd;
}

int main(void) {
    /* Process-wide SIGPIPE ignore so network disconnects never affect overlay */
    signal(SIGPIPE, SIG_IGN);
    g_log_fp = fopen(LOG_PATH, "w");

    ov_log("=== arabi_overlay_hub.elf starting (pid=%ld fw=0x%08x) ===",
           (long)getpid(), kernel_get_fw_version());
    ov_log("[CFG] overlay_root=%s hub_log=%s socket=%s",
           OVERLAY_ROOT, HUB_LOG_PATH, ARABI_OVERLAY_SOCKET_PATH);

    (void)mkdir(OVERLAY_ROOT, 0755);

    /* Double-launch protection: if socket responds to PING, exit safely */
    if (existing_daemon_alive()) {
        ov_log("[INIT] existing arabi_overlay daemon is already running; exiting safely");
        ov_notify("Arabi Overlay: already running");
        if (g_log_fp) fclose(g_log_fp);
        return 0;
    }

    if (pipe(g_wake_pipe) != 0) {
        ov_log("[INIT] pipe() failed: errno=%d (%s)", errno, strerror(errno));
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    g_listen_fd = open_ipc_listener();
    if (g_listen_fd < 0) {
        ov_log("[INIT] open_ipc_listener(%s) failed: errno=%d (%s)",
               ARABI_OVERLAY_SOCKET_PATH, errno, strerror(errno));
        ov_notify("Arabi Overlay ERR:\nsocket bind failed");
        close(g_wake_pipe[0]);
        close(g_wake_pipe[1]);
        if (g_log_fp) fclose(g_log_fp);
        return 2;
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    pthread_t ipc_thr, life_thr;
    if (pthread_create(&ipc_thr, NULL, ipc_thread_main, NULL) != 0) {
        ov_log("[INIT] pthread_create(ipc) failed");
        close(g_listen_fd);
        (void)unlink(ARABI_OVERLAY_SOCKET_PATH);
        close(g_wake_pipe[0]);
        close(g_wake_pipe[1]);
        if (g_log_fp) fclose(g_log_fp);
        return 3;
    }
    if (pthread_create(&life_thr, NULL, lifecycle_thread_main, NULL) != 0) {
        ov_log("[INIT] pthread_create(life) failed");
        g_stop = 1;
        pthread_join(ipc_thr, NULL);
        close(g_listen_fd);
        (void)unlink(ARABI_OVERLAY_SOCKET_PATH);
        close(g_wake_pipe[0]);
        close(g_wake_pipe[1]);
        if (g_log_fp) fclose(g_log_fp);
        return 4;
    }

    /* Install 0ms SceShellCore hooks FIRST (zero network dependency) */
    if (!install_shellcore_hooks()) {
        ov_log("[INIT] SceShellCore hook installation FAILED; shutting down");
        ov_notify("Arabi Overlay ERR:\nShellCore hook failed!\nSee log");
        on_signal(SIGTERM);
        pthread_join(ipc_thr, NULL);
        pthread_join(life_thr, NULL);
        close(g_listen_fd);
        (void)unlink(ARABI_OVERLAY_SOCKET_PATH);
        close(g_wake_pipe[0]);
        close(g_wake_pipe[1]);
        if (g_log_fp) fclose(g_log_fp);
        return 5;
    }

    /* Start isolated arabi_hub build 137 bridge pthread strictly AFTER hooks */
    hub137_set_log_path(HUB_LOG_PATH);
    hub137_set_overlay_status_cb(fill_overlay_status_for_hub);
    int hub_rc = hub137_start(&g_stop);
    if (hub_rc == 0) {
        ov_log("[INIT] arabi_hub 137 background bridge started (log=%s)", HUB_LOG_PATH);
        ov_notify("Arabi Overlay + Hub 137: active\nRoot: %s", OVERLAY_ROOT);
    } else {
        ov_log("[INIT] WARN: arabi_hub 137 bridge failed to start; overlay stays active!");
        ov_notify("Arabi Overlay: active (Hub ERR)\nRoot: %s", OVERLAY_ROOT);
    }

    ov_log("[INIT] arabi_overlay_hub.elf READY");

    while (!g_stop)
        (void)sceKernelUsleep(250000);

    ov_log("[EXIT] shutdown signal received; cleaning up");
    hub137_stop_and_join();
    uninstall_shellcore_hooks();
    pthread_join(ipc_thr, NULL);
    pthread_join(life_thr, NULL);
    release_all_sessions("shutdown");

    close(g_listen_fd);
    (void)unlink(ARABI_OVERLAY_SOCKET_PATH);
    close(g_wake_pipe[0]);
    close(g_wake_pipe[1]);
    ov_log("[EXIT] arabi_overlay_hub.elf stopped cleanly");
    if (g_log_fp) fclose(g_log_fp);
    return 0;
}
