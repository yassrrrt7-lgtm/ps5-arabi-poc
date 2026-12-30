/*
 * hub_bridge_137.c — Cloud / Antigravity Bridge extracted from arabi_hub build 137
 *
 * Strictly isolated from SceShellCore and game memory/mounts:
 *  - ZERO main(), ZERO signal handlers, ZERO ShellCore/AFR/SYNAPSE hooks.
 *  - ZERO Auto-Chain elfldr takeover, ZERO PID/lockfile collision, ZERO HTTP 8080.
 *  - Exact outbound TCP protocol, hello handshake, reconnect loop, and commands
 *    matching backups/hub_137/arabi_hub.c so the cloud server needs zero edits.
 *  - Separate flushed log at /user/data/arabi_hub.log.
 */

#include "hub_bridge_137.h"

#include <arpa/inet.h>
#include <bearssl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

#ifndef ARABI_HUB_VERSION
#define ARABI_HUB_VERSION "v8.1-afr"
#endif
#ifndef ARABI_HUB_BUILD
#define ARABI_HUB_BUILD 137
#endif

#define ARABI_STR_HELPER_(x) #x
#define ARABI_STR_(x) ARABI_STR_HELPER_(x)
static const char ARABI_BUILD_TAG[] __attribute__((used)) =
    "ARABI_HUB_BUILD_TAG:" ARABI_STR_(ARABI_HUB_BUILD) ";";

#define MAX_PATH_LEN        1024
#define CHUNK_BUF_SIZE      (1024 * 1024)
#define STREAM_CHUNK_SIZE   (512 * 1024)
#define IO_TIMEOUT_MS       15000
#define DEFAULT_HUB_LOG     "/user/data/arabi_hub.log"
#define OVERLAY_LOG_PATH    "/user/data/arabi_overlay.log"

static const char g_tunnel_host[128] = "141.147.135.41";
static const int  g_tunnel_port = 47855;

static volatile sig_atomic_t *g_stop_ptr = NULL;
static volatile int           g_started = 0;
static pthread_t              g_thr;
static pthread_mutex_t        g_sock_lock = PTHREAD_MUTEX_INITIALIZER;
static int                    g_active_sock = -1;

static pthread_mutex_t        g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static char                   g_log_path[MAX_PATH_LEN] = DEFAULT_HUB_LOG;
static FILE                  *g_log_fp = NULL;

static hub137_status_cb_t     g_status_cb = NULL;

/* Privilege self-check cached at bridge start (read-only probes + mkdir afr) */
static int g_priv_uid = -1;
static int g_priv_euid = -1;
static int g_priv_data_ok = 0;
static int g_priv_pfsmnt_ok = 0;
static int g_priv_kern_ok = 0;
static char g_priv_summary[192] = "not_checked";

static char g_active_title[64] = "IDLE";
static char g_active_app0[MAX_PATH_LEN] = "";

static int should_stop(void) {
    return (g_stop_ptr != NULL && *g_stop_ptr != 0);
}

static void hub_log(const char *fmt, ...) {
    pthread_mutex_lock(&g_log_lock);
    if (!g_log_fp) {
        g_log_fp = fopen(g_log_path, "w");
    }
    if (g_log_fp) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        fprintf(g_log_fp, "[%ld.%03ld] ", (long)ts.tv_sec,
                (long)(ts.tv_nsec / 1000000L));
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_log_fp, fmt, ap);
        va_end(ap);
        fprintf(g_log_fp, "\n");
        fflush(g_log_fp);
    }
    pthread_mutex_unlock(&g_log_lock);
}

static void wake_active_socket(void) {
    pthread_mutex_lock(&g_sock_lock);
    if (g_active_sock >= 0) {
        (void)shutdown(g_active_sock, SHUT_RDWR);
    }
    pthread_mutex_unlock(&g_sock_lock);
}

static uint64_t arabi_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void sleep_interruptible_ms(int total_ms) {
    int left = total_ms;
    while (left > 0 && !should_stop()) {
        int step = (left > 100) ? 100 : left;
        usleep((useconds_t)step * 1000u);
        left -= step;
    }
}

/* ---- Filesystem & Safety Helpers (verbatim from hub_137) ---- */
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
    if (strstr(low, "/user/system/") != NULL || strcmp(low, "/user/system") == 0)
        return 1;
    if (strstr(low, "/savedata") != NULL)
        return 1;
    return 0;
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

static void chmod_afr_parents(const char *root_dir, const char *tid,
                              const char *parent_dir) {
    char tid_dir[MAX_PATH_LEN];
    char work[MAX_PATH_LEN];
    chmod(root_dir, 0755);
    snprintf(tid_dir, sizeof(tid_dir), "%s/%s", root_dir, tid);
    chmod(tid_dir, 0755);
    snprintf(work, sizeof(work), "%s", parent_dir);
    size_t tlen = strlen(tid_dir);
    if (strlen(work) > tlen) {
        for (char *p = work + tlen; *p; p++) {
            if (*p == '/') {
                *p = '\0';
                chmod(work, 0755);
                *p = '/';
            }
        }
    }
    chmod(work, 0755);
}

static int hub_dir_writable_probe(const char *dir_path) {
    struct stat st;
    if (!dir_path || !dir_path[0]) return 0;
    if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    closedir(d);
    char test_path[MAX_PATH_LEN];
    snprintf(test_path, sizeof(test_path), "%s/.arabi_wtest_%d",
             dir_path, (int)getpid());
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

    g_priv_uid = uid;
    g_priv_euid = euid;
    g_priv_data_ok = data_ok;
    g_priv_pfsmnt_ok = pfsmnt_ok;
    g_priv_kern_ok = kern_ok;
    snprintf(g_priv_summary, sizeof(g_priv_summary),
             "uid=%d euid=%d data=%d pfsmnt=%d afr=%d kern=%d",
             uid, euid, data_ok, pfsmnt_ok, afr_ok, kern_ok);
    hub_log("[PRIV] %s", g_priv_summary);
}

/* ---- SHA-256 via BearSSL ---- */
static int sha256_file(const char *path, char hex_out[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) {
        close(fd);
        return -1;
    }
    br_sha256_context ctx;
    br_sha256_init(&ctx);
    ssize_t n;
    while ((n = read(fd, buf, 65536)) > 0) {
        br_sha256_update(&ctx, buf, (size_t)n);
    }
    free(buf);
    close(fd);
    if (n < 0) return -1;
    unsigned char digest[32];
    br_sha256_out(&ctx, digest);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex_out[i * 2]     = hx[(digest[i] >> 4) & 0xF];
        hex_out[i * 2 + 1] = hx[digest[i] & 0xF];
    }
    hex_out[64] = '\0';
    return 0;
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

/* ---- Socket / JSON / Dir Helpers (verbatim from hub_137) ---- */
static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static int wait_fd(int fd, short events, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = events;
    pfd.revents = 0;
    int left = timeout_ms;
    while (!should_stop()) {
        int slice = (left > 250) ? 250 : left;
        if (slice <= 0) return 0;
        int rc = poll(&pfd, 1, slice);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) {
            left -= slice;
            continue;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
        if ((events & POLLOUT) && (pfd.revents & POLLHUP)) return -1;
        return 1;
    }
    return -1;
}

static int connect_with_timeout(int sock, const struct sockaddr *sa,
                                socklen_t salen, int timeout_ms) {
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) return -1;
    if (fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) return -1;

    int rc = connect(sock, sa, salen);
    if (rc == 0) {
        (void)fcntl(sock, F_SETFL, flags);
        return 0;
    }
    if (errno != EINPROGRESS) {
        (void)fcntl(sock, F_SETFL, flags);
        return -1;
    }

    int left = timeout_ms;
    while (!should_stop() && left > 0) {
        int slice = (left > 250) ? 250 : left;
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        rc = poll(&pfd, 1, slice);
        if (rc < 0) {
            if (errno == EINTR) continue;
            (void)fcntl(sock, F_SETFL, flags);
            return -1;
        }
        if (rc == 0) {
            left -= slice;
            continue;
        }
        int so_err = 0;
        socklen_t err_len = sizeof(so_err);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &err_len) != 0 ||
            so_err != 0) {
            (void)fcntl(sock, F_SETFL, flags);
            return -1;
        }
        (void)fcntl(sock, F_SETFL, flags);
        return 0;
    }
    (void)fcntl(sock, F_SETFL, flags);
    return -1;
}

static int detect_running_game(char *title_out, size_t tsz,
                               char *app0_out, size_t asz) {
    DIR *d = opendir("/mnt/sandbox/pfsmnt");
    if (!d) return 0;
    struct dirent *ent;
    int found = 0;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        size_t len = strlen(ent->d_name);
        if (len > 5 && strcmp(ent->d_name + len - 5, "-app0") == 0) {
            if (strncmp(ent->d_name, "PPSA", 4) == 0 ||
                strncmp(ent->d_name, "CUSA", 4) == 0) {
                size_t tid_len = len - 5;
                if (tid_len >= tsz) tid_len = tsz - 1;
                memcpy(title_out, ent->d_name, tid_len);
                title_out[tid_len] = '\0';
                snprintf(app0_out, asz, "/mnt/sandbox/pfsmnt/%s", ent->d_name);
                found = 1;
                if (strncmp(ent->d_name, "PPSA", 4) == 0) break;
            }
        }
    }
    closedir(d);
    return found;
}

static int send_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0 && !should_stop()) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) {
            p += (size_t)n;
            len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (wait_fd(fd, POLLOUT, IO_TIMEOUT_MS) <= 0) return -1;
        } else {
            return -1;
        }
    }
    return (len == 0) ? 0 : -1;
}

static int recv_exact(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    while (len > 0 && !should_stop()) {
        if (wait_fd(fd, POLLIN, IO_TIMEOUT_MS) <= 0) return -1;
        ssize_t n = recv(fd, p, len, 0);
        if (n > 0) {
            p += (size_t)n;
            len -= (size_t)n;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            return -1;
        }
    }
    return (len == 0) ? 0 : -1;
}

static int recv_line(int fd, char *out, size_t max_len) {
    size_t pos = 0;
    while (pos + 1 < max_len && !should_stop()) {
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
    return should_stop() ? -1 : (int)pos;
}

static int json_get_str(const char *json, const char *key,
                        char *out, size_t out_sz) {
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

typedef struct {
    char  *data;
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

static void walk_dir_json(const char *base, const char *rel,
                          StrBuf *sb, int *first) {
    char full[MAX_PATH_LEN];
    if (rel[0]) snprintf(full, sizeof(full), "%s/%s", base, rel);
    else snprintf(full, sizeof(full), "%s", base);

    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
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
            snprintf(num, sizeof(num), ",\"d\":false,\"s\":%lld}",
                     (long long)st.st_size);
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
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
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

static int tx_commit_tree(const char *stage_dir, const char *dest_dir,
                          const char *prev_dir, const char *rel_prefix,
                          int is_afr, int *committed_out) {
    DIR *d = opendir(stage_dir);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char s_path[MAX_PATH_LEN], d_path[MAX_PATH_LEN];
        char p_path[MAX_PATH_LEN], rel[MAX_PATH_LEN];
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

static int tx_rollback_tree(const char *prev_dir, const char *dest_dir,
                            int is_afr, int *restored_out) {
    DIR *d = opendir(prev_dir);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char p_path[MAX_PATH_LEN], d_path[MAX_PATH_LEN];
        snprintf(p_path, sizeof(p_path), "%s/%s", prev_dir, ent->d_name);
        snprintf(d_path, sizeof(d_path), "%s/%s", dest_dir, ent->d_name);
        if (is_blocked_protected_path(d_path)) { rc = -1; break; }
        struct stat st;
        if (lstat(p_path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            mkdir_p(d_path);
            if (tx_rollback_tree(p_path, d_path, is_afr, restored_out) != 0) {
                rc = -1;
                break;
            }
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

static void read_file_tail(const char *path, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    off_t max_rd = (off_t)(out_sz - 1);
    if (fstat(fd, &st) == 0 && st.st_size > max_rd) {
        (void)lseek(fd, st.st_size - max_rd, SEEK_SET);
    }
    ssize_t rd = read(fd, out, (size_t)max_rd);
    if (rd > 0) out[rd] = '\0';
    close(fd);
}

/* ---- BearSSL Direct IPv4 HTTPS Client (verbatim from hub_137) ---- */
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
static void arabi_x509_append(const br_x509_class **ctx,
                              const unsigned char *buf, size_t len) {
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
static const br_x509_pkey *arabi_x509_get_pkey(const br_x509_class *const *ctx,
                                               unsigned *usages) {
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
    while (!should_stop()) {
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
    return -1;
}

static int arabi_br_sock_write(void *ctx, const unsigned char *buf, size_t len) {
    ArabiTlsConn *tc = (ArabiTlsConn *)ctx;
    while (!should_stop()) {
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
    return -1;
}

static int arabi_tcp_connect_ipv4(const char *ip_str, int port, int timeout_ms,
                                  char *err_out, size_t err_sz) {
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
    struct timeval tv = {.tv_sec = 20, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect_with_timeout(fd, (struct sockaddr *)&sa, sizeof(sa), timeout_ms) != 0) {
        int e = errno;
        close(fd);
        if (err_out) snprintf(err_out, err_sz, "ipv4 connect %s:%d failed errno=%d",
                              ip_str, port, e);
        return -1;
    }
    return fd;
}

static void arabi_parse_url_fallback(const char *url, char *host, size_t hsz,
                                     int *port_io, char *path, size_t psz) {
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

static int arabi_http_read_headers(br_sslio_context *ioc, char *hdr_buf,
                                   size_t hdr_cap, int *status_out,
                                   long long *content_len_out, int *chunked_out) {
    size_t used = 0;
    *status_out = 0;
    *content_len_out = -1;
    *chunked_out = 0;
    while (used + 1 < hdr_cap) {
        unsigned char ch = 0;
        if (br_sslio_read(ioc, &ch, 1) != 1) return -1;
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
    br_sslio_context *ioc, int fd, long long base_off, long long content_len,
    int is_chunked, unsigned char *buf, size_t buf_sz,
    long long *got_out, char *err_out, size_t err_sz) {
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

static int arabi_tls_open(ArabiTlsConn *tc, const char *ip_str,
                          const char *sni_host, int port,
                          char *err_out, size_t err_sz) {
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
        if (err_out) snprintf(err_out, err_sz, "br_ssl_client_reset err=%d",
                              br_ssl_engine_last_error(&tc->cc->eng));
        return -1;
    }
    br_sslio_init(tc->ioc, &tc->cc->eng, arabi_br_sock_read, tc,
                  arabi_br_sock_write, tc);
    return 0;
}

static void arabi_tls_close(ArabiTlsConn *tc) {
    if (tc->ioc && tc->sock >= 0 && tc->cc &&
        br_ssl_engine_last_error(&tc->cc->eng) == 0) {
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

/* ---- Bridge Thread (Exact hub_137 Protocol & Reconnect Loop) ---- */
static void *bridge_thread_fn(void *arg) {
    (void)arg;
    unsigned char *io_buf = malloc(CHUNK_BUF_SIZE);
    if (!io_buf) {
        hub_log("[BRIDGE] OOM allocating io_buf (%d bytes)", CHUNK_BUF_SIZE);
        return NULL;
    }

    hub_log("[BRIDGE] started (build=%d tag=%s target=%s:%d)",
            ARABI_HUB_BUILD, ARABI_BUILD_TAG, g_tunnel_host, g_tunnel_port);

    while (!should_stop()) {
        if (!detect_running_game(g_active_title, sizeof(g_active_title),
                                 g_active_app0, sizeof(g_active_app0))) {
            snprintf(g_active_title, sizeof(g_active_title), "IDLE");
            g_active_app0[0] = '\0';
        }

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)g_tunnel_port);

        if (!inet_aton(g_tunnel_host, &sa.sin_addr)) {
            struct hostent *he = gethostbyname(g_tunnel_host);
            if (!he) {
                hub_log("[BRIDGE] DNS lookup failed for %s; retrying in 3s",
                        g_tunnel_host);
                sleep_interruptible_ms(3000);
                continue;
            }
            memcpy(&sa.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
        }

        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            hub_log("[BRIDGE] socket() failed: errno=%d (%s)", errno, strerror(errno));
            sleep_interruptible_ms(3000);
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
        struct timeval rcv_tv = {.tv_sec = 25, .tv_usec = 0};
        struct timeval snd_tv = {.tv_sec = 25, .tv_usec = 0};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

        if (connect_with_timeout(sock, (struct sockaddr *)&sa, sizeof(sa), 8000) != 0) {
            close(sock);
            sleep_interruptible_ms(3000);
            continue;
        }
        set_nonblock(sock);

        pthread_mutex_lock(&g_sock_lock);
        g_active_sock = sock;
        pthread_mutex_unlock(&g_sock_lock);

        char hello[512];
        snprintf(hello, sizeof(hello),
                 "{\"title_id\":\"%s\",\"ip\":\"ps5\",\"version\":\"%s\",\"build\":%d,\"hub_pid\":%d,"
                 "\"priv_ok\":%s,\"uid\":%d,\"euid\":%d,\"data_ok\":%s,\"pfsmnt_ok\":%s,\"kern_ok\":%s}\n",
                 g_active_title, ARABI_HUB_VERSION, ARABI_HUB_BUILD, (int)getpid(),
                 (g_priv_euid == 0 && g_priv_data_ok && g_priv_kern_ok) ? "true" : "false",
                 g_priv_uid, g_priv_euid,
                 g_priv_data_ok ? "true" : "false",
                 g_priv_pfsmnt_ok ? "true" : "false",
                 g_priv_kern_ok ? "true" : "false");

        if (send_all(sock, hello, strlen(hello)) != 0) {
            pthread_mutex_lock(&g_sock_lock);
            g_active_sock = -1;
            pthread_mutex_unlock(&g_sock_lock);
            close(sock);
            sleep_interruptible_ms(3000);
            continue;
        }
        hub_log("[BRIDGE] connected to %s:%d (title=%s)",
                g_tunnel_host, g_tunnel_port, g_active_title);

        time_t last_rx = time(NULL);
        uint64_t last_idle_ms = 0;
        char line[4096];

        while (!should_stop()) {
            struct pollfd pfd;
            pfd.fd = sock;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int prc = poll(&pfd, 1, 200);
            if (prc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (prc == 0) {
                uint64_t idle_int_ms = (strcmp(g_active_title, "IDLE") == 0) ? 250ULL : 2000ULL;
                if (arabi_mono_ms() - last_idle_ms < idle_int_ms) continue;
                last_idle_ms = arabi_mono_ms();
                char cur_title[64] = "", cur_app0[MAX_PATH_LEN] = "";
                if (!detect_running_game(cur_title, sizeof(cur_title),
                                         cur_app0, sizeof(cur_app0))) {
                    snprintf(cur_title, sizeof(cur_title), "IDLE");
                }
                if (strcmp(cur_title, g_active_title) != 0) {
                    hub_log("[BRIDGE] active game changed %s -> %s; reconnecting",
                            g_active_title, cur_title);
                    break;
                }
                if ((long)(time(NULL) - last_rx) >= 25) {
                    hub_log("[BRIDGE] heartbeat timeout; reconnecting");
                    break;
                }
                continue;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
                break;
            if (recv_line(sock, line, sizeof(line)) <= 0)
                break;
            last_rx = time(NULL);

            char cmd[48] = "";
            json_get_str(line, "cmd", cmd, sizeof(cmd));

            if (strcmp(cmd, "PING") == 0) {
                char cur_title[64] = "", cur_app0[MAX_PATH_LEN] = "";
                if (!detect_running_game(cur_title, sizeof(cur_title),
                                         cur_app0, sizeof(cur_app0))) {
                    snprintf(cur_title, sizeof(cur_title), "IDLE");
                }
                if (strcmp(cur_title, g_active_title) != 0)
                    break;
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
                if (g_active_app0[0] && is_safe_rel_path(rel)) {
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
                    if ((long long)to_read > remaining - sent_total)
                        to_read = (size_t)(remaining - sent_total);
                    ssize_t n = read(fd, io_buf, to_read);
                    if (n <= 0 || send_all(sock, io_buf, (size_t)n) != 0) {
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
                        snprintf(final_path, sizeof(final_path), "%s/%s/.staging_%s/%s",
                                 root_dir, tid, tx_id, p_rel);
                    } else {
                        snprintf(final_path, sizeof(final_path), "%s/%s/%s",
                                 root_dir, tid, p_rel);
                    }
                    if (is_blocked_protected_path(final_path)) {
                        valid = 0;
                    }
                    size_t rlen = strlen(root_dir);
                    if (!valid || strncmp(final_path, root_dir, rlen) != 0 ||
                        final_path[rlen] != '/') {
                        valid = 0;
                    } else {
                        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
                        if (off == 0 || is_final) {
                            snprintf(parent_dir, sizeof(parent_dir), "%s", final_path);
                            char *slash = strrchr(parent_dir, '/');
                            if (slash) { *slash = '\0'; mkdir_p(parent_dir); }
                            if (strcmp(target_kind, "afr") == 0)
                                chmod_afr_parents(root_dir, tid, parent_dir);
                        }
                    }
                }

                if (blen > 0 && recv_exact(sock, io_buf, (size_t)blen) != 0)
                    break;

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
                                if (strcmp(target_kind, "afr") == 0)
                                    chmod(final_path, 0644);
                                if (sha256_file(final_path, sha_hex) != 0)
                                    sha_hex[0] = '\0';
                                hub_log("[PUSH] OK target=%s tid=%s path=%s size=%lld sha=%s",
                                        target_kind, tid, p_rel, written_size, sha_hex);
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
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":true,\"written_size\":%lld,\"sha256\":\"%s\"}\n",
                                 written_size, sha_hex);
                    } else {
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":true,\"written_size\":%lld}\n", written_size);
                    }
                } else {
                    snprintf(resp, sizeof(resp),
                             "{\"ok\":false,\"error\":\"write failed (errno=%d: %s)\"}\n",
                             saved_errno, strerror(saved_errno));
                }
                send_all(sock, resp, strlen(resp));

            } else if (strcmp(cmd, "COMMIT_TX") == 0) {
                char tid[64] = "", target_kind[32] = "", tx_id[64] = "";
                json_get_str(line, "title_id", tid, sizeof(tid));
                json_get_str(line, "target", target_kind, sizeof(target_kind));
                json_get_str(line, "tx_id", tx_id, sizeof(tx_id));
                char root_dir[128] = "";
                if (!is_safe_name(tid) || !is_safe_name(tx_id) ||
                    !resolve_target_root(target_kind, root_dir, sizeof(root_dir))) {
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
                        char resp[256];
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":true,\"tx_id\":\"%s\",\"committed\":%d}\n",
                                 tx_id, committed);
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
                if (!is_safe_name(tid) || !is_safe_name(tx_id) ||
                    !resolve_target_root(target_kind, root_dir, sizeof(root_dir))) {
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
                        snprintf(resp, sizeof(resp),
                                 "{\"ok\":true,\"tx_id\":\"%s\",\"restored\":%d}\n",
                                 tx_id, restored);
                        send_all(sock, resp, strlen(resp));
                    } else {
                        const char *err = "{\"ok\":false,\"error\":\"ROLLBACK_TX failed\"}\n";
                        send_all(sock, err, strlen(err));
                    }
                }

            } else if (strcmp(cmd, "AFR_WATCHDOG_CLEAR") == 0) {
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
                    int ok = (strncmp(base, root_dir, rlen) == 0 && base[rlen] == '/')
                                 ? (rm_rf_contents(base, 0) == 0) : 0;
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
                    const char *err =
                        "{\"ok\":false,\"error\":\"invalid title_id\","
                        "\"app_exists\":false,\"app_size\":0,"
                        "\"patch_exists\":false,\"patch_size\":0}\n";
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
                             "{\"ok\":true,\"title_id\":\"%s\",\"app_exists\":%s,\"app_size\":%lld,"
                             "\"patch_exists\":%s,\"patch_size\":%lld}\n",
                             tid, app_ok ? "true" : "false", app_sz,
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
                    if (strcmp(target, "patch") == 0)
                        snprintf(full, sizeof(full), "/user/patch/%s/patch.pkg", tid);
                    else
                        snprintf(full, sizeof(full), "/user/app/%s/app.pkg", tid);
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
                snprintf(hdr, sizeof(hdr), "{\"ok\":%s,\"bin_len\":%zd}\n",
                         open_ok ? "true" : "false", got);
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
                    int has_pkg = (flen >= 4 &&
                                   (strcmp(fname + flen - 4, ".pkg") == 0 ||
                                    strcmp(fname + flen - 4, ".PKG") == 0));
                    snprintf(final_path, sizeof(final_path), "/data/pkg/%s%s",
                             fname, has_pkg ? "" : ".pkg");
                    char tmp_path[MAX_PATH_LEN];
                    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
                    int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
                    int fd = open(tmp_path, flags, 0666);
                    if (fd >= 0) {
                        if (blen == 0 || pwrite_all(fd, io_buf, (size_t)blen, (off_t)off) == 0)
                            ok = 1;
                        close(fd);
                    }
                    if (ok && is_final && rename(tmp_path, final_path) != 0)
                        ok = 0;
                }
                char resp[MAX_PATH_LEN + 64];
                if (ok) snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\"}\n", final_path);
                else snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"invalid filename or write failed\"}\n");
                send_all(sock, resp, strlen(resp));

            } else if (strcmp(cmd, "HTTP_PULL") == 0) {
                char *url = calloc(1, MAX_PATH_LEN);
                char *resolved_ip = calloc(1, 64);
                char *host = calloc(1, 256);
                char *req_path = calloc(1, MAX_PATH_LEN);
                char *token = calloc(1, 256);
                char *tid = calloc(1, 64);
                char *rel = calloc(1, MAX_PATH_LEN);
                char *target_kind = calloc(1, 32);
                char *exp_sha = calloc(1, 96);
                char *root_dir = calloc(1, 128);
                char *final_path = calloc(1, MAX_PATH_LEN);
                char *tmp_path = calloc(1, MAX_PATH_LEN);
                char *parent_dir = calloc(1, MAX_PATH_LEN);
                char *req_hdr = calloc(1, 2048);
                char *hdr_buf = calloc(1, 16384);
                char *err_msg = calloc(1, 320);
                char *resp = calloc(1, 768);
                unsigned char *hbuf = malloc(64 * 1024);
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
                    if (req_len <= 0 || req_len > 32LL * 1024 * 1024)
                        req_len = 16LL * 1024 * 1024;
                    arabi_parse_url_fallback(url, host, 256, &port, req_path, MAX_PATH_LEN);

                    const char *p_rel = rel;
                    while (*p_rel == '/') p_rel++;
                    int valid = resolved_ip[0] && host[0] && req_path[0] &&
                                port > 0 && port <= 65535 &&
                                is_safe_name(tid) && is_safe_rel_path(p_rel) &&
                                off >= 0 && !is_blocked_protected_path(rel) &&
                                resolve_target_root(target_kind, root_dir, 128);
                    int ok = 0, http_status = 0;
                    long long got_total = 0, file_size = 0;
                    char sha_hex[65] = "";

                    if (!valid) {
                        snprintf(err_msg, 320, "invalid HTTP_PULL args");
                    } else if (arabi_tls_open(&tc, resolved_ip, host, port, err_msg, 320) == 0) {
                        snprintf(final_path, MAX_PATH_LEN, "%s/%s/%s", root_dir, tid, p_rel);
                        snprintf(tmp_path, MAX_PATH_LEN, "%s.tmp", final_path);
                        if (off == 0 || is_final) {
                            snprintf(parent_dir, MAX_PATH_LEN, "%s", final_path);
                            char *slash = strrchr(parent_dir, '/');
                            if (slash) { *slash = '\0'; mkdir_p(parent_dir); }
                            if (strcmp(target_kind, "afr") == 0)
                                chmod_afr_parents(root_dir, tid, parent_dir);
                        }
                        long long end_byte = off + req_len - 1;
                        if (exp_size > 0 && end_byte >= exp_size) end_byte = exp_size - 1;
                        int rlen = snprintf(req_hdr, 2048,
                                            "GET %s HTTP/1.1\r\nHost: %s\r\n"
                                            "User-Agent: PS5-Arabi-Hub/%d\r\n"
                                            "Range: bytes=%lld-%lld\r\n"
                                            "X-Arabi-Token: %s\r\n"
                                            "Connection: close\r\n\r\n",
                                            req_path, host, ARABI_HUB_BUILD, off, end_byte, token);
                        if (rlen <= 0 || rlen >= 2048 ||
                            br_sslio_write_all(tc.ioc, req_hdr, (size_t)rlen) != 0 ||
                            br_sslio_flush(tc.ioc) != 0) {
                            snprintf(err_msg, 320, "bearssl write req failed");
                        } else {
                            long long clen = -1;
                            int is_chunked = 0;
                            if (arabi_http_read_headers(tc.ioc, hdr_buf, 16384,
                                                        &http_status, &clen, &is_chunked) != 0) {
                                snprintf(err_msg, 320, "bearssl read hdr failed");
                            } else if (http_status != 200 && http_status != 206) {
                                snprintf(err_msg, 320, "HTTP status=%d", http_status);
                            } else {
                                int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
                                fd = open(tmp_path, flags, 0666);
                                if (fd < 0) {
                                    snprintf(err_msg, 320, "open tmp failed errno=%d", errno);
                                } else if (arabi_http_stream_body_to_fd(tc.ioc, fd, off, clen,
                                                                          is_chunked, hbuf, 64 * 1024,
                                                                          &got_total, err_msg, 320) == 0) {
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
                                                snprintf(err_msg, 320, "size mismatch got=%lld exp=%lld",
                                                         file_size, exp_size);
                                            } else if (sha256_file(tmp_path, sha_hex) != 0) {
                                                snprintf(err_msg, 320, "sha256_file failed");
                                            } else if (exp_sha[0] && !eq_hex_ci(sha_hex, exp_sha)) {
                                                snprintf(err_msg, 320, "sha256 mismatch got=%s", sha_hex);
                                            } else if (rename(tmp_path, final_path) != 0) {
                                                snprintf(err_msg, 320, "rename failed errno=%d", errno);
                                            } else {
                                                if (strcmp(target_kind, "afr") == 0)
                                                    chmod(final_path, 0644);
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
                                     "{\"ok\":true,\"status\":%d,\"received\":%lld,"
                                     "\"written_size\":%lld,\"sha256\":\"%s\"}\n",
                                     http_status, got_total, file_size, sha_hex);
                        } else {
                            snprintf(resp, 768,
                                     "{\"ok\":true,\"status\":%d,\"received\":%lld,"
                                     "\"written_size\":%lld}\n",
                                     http_status, got_total, file_size);
                        }
                    } else {
                        snprintf(resp, 768,
                                 "{\"ok\":false,\"status\":%d,\"error\":\"%s\"}\n",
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
                char *url = calloc(1, MAX_PATH_LEN);
                char *resolved_ip = calloc(1, 64);
                char *host = calloc(1, 256);
                char *req_path = calloc(1, MAX_PATH_LEN);
                char *token = calloc(1, 256);
                char *tid = calloc(1, 64);
                char *rel = calloc(1, MAX_PATH_LEN);
                char *target_kind = calloc(1, 32);
                char *root_dir = calloc(1, 128);
                char *full_path = calloc(1, MAX_PATH_LEN);
                char *req_hdr = calloc(1, 2048);
                char *hdr_buf = calloc(1, 8192);
                char *err_msg = calloc(1, 320);
                char *resp = calloc(1, 768);
                unsigned char *pbuf = malloc(64 * 1024);
                ArabiTlsConn tc;
                memset(&tc, 0, sizeof(tc));
                tc.sock = -1;
                int fd = -1;

                if (!url || !resolved_ip || !host || !req_path || !token || !tid || !rel ||
                    !target_kind || !root_dir || !full_path || !req_hdr || !hdr_buf ||
                    !err_msg || !resp || !pbuf) {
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
                    if (req_len <= 0 || req_len > 16LL * 1024 * 1024)
                        req_len = 512LL * 1024;
                    arabi_parse_url_fallback(url, host, 256, &port, req_path, MAX_PATH_LEN);

                    const char *p_rel = rel;
                    while (*p_rel == '/') p_rel++;
                    const char *phase = "init";
                    int ok = 0, http_status = 0, br_err = 0, saved_errno = 0;
                    long long fsize = 0;
                    unsigned long long sent_len = 0;
                    int path_ok = 0;

                    if (!resolved_ip[0] || !host[0] || !req_path[0] ||
                        !p_rel[0] || strstr(p_rel, "..") != NULL || off < 0) {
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
                                tc.io_timeout_ms = 20000;
                                tc.deadline_ms = t_start_ms + 40000ULL;
                                phase = "write_hdr";
                                int rlen = snprintf(req_hdr, 2048,
                                                    "POST %s HTTP/1.1\r\nHost: %s\r\n"
                                                    "User-Agent: PS5-Arabi-Hub/%d\r\n"
                                                    "Content-Type: application/octet-stream\r\n"
                                                    "Content-Length: %lld\r\n"
                                                    "X-Arabi-Token: %s\r\n"
                                                    "X-Arabi-Offset: %lld\r\n"
                                                    "X-Arabi-Total: %lld\r\n"
                                                    "X-Arabi-Final: %d\r\n"
                                                    "Connection: close\r\n\r\n",
                                                    req_path, host, ARABI_HUB_BUILD, to_send,
                                                    token, off, fsize, is_final ? 1 : 0);
                                if (rlen <= 0 || rlen >= 2048 ||
                                    br_sslio_write_all(tc.ioc, req_hdr, (size_t)rlen) != 0) {
                                    saved_errno = tc.last_errno;
                                    br_err = tc.cc ? br_ssl_engine_last_error(&tc.cc->eng) : -1;
                                    snprintf(err_msg, 320, "bearssl write_hdr failed");
                                } else {
                                    phase = "write_body";
                                    int body_ok = 1;
                                    long long rem = to_send;
                                    while (rem > 0) {
                                        size_t want = (rem > (long long)(64 * 1024)) ? (size_t)(64 * 1024) : (size_t)rem;
                                        ssize_t n = pread(fd, pbuf, want, (off_t)(off + (long long)sent_len));
                                        if (n <= 0 || br_sslio_write_all(tc.ioc, pbuf, (size_t)n) != 0) {
                                            saved_errno = (n <= 0) ? errno : tc.last_errno;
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
                                    if (body_ok && br_sslio_flush(tc.ioc) == 0) {
                                        phase = "read_hdr";
                                        long long clen = -1;
                                        int is_chunked = 0;
                                        if (arabi_http_read_headers(tc.ioc, hdr_buf, 8192,
                                                                    &http_status, &clen, &is_chunked) == 0 &&
                                            (http_status == 200 || http_status == 201 || http_status == 204)) {
                                            ok = 1;
                                        } else {
                                            snprintf(err_msg, 320, "HTTP status=%d", http_status);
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
                                 "{\"ok\":false,\"status\":%d,\"phase\":\"%s\",\"bytes_sent\":%llu,"
                                 "\"br_err\":%d,\"errno\":%d,\"elapsed_ms\":%llu,\"error\":\"%s\"}\n",
                                 http_status, phase, sent_len, br_err, saved_errno,
                                 elapsed_ms, err_msg[0] ? err_msg : "http_put failed");
                    }
                    send_all(sock, resp, strlen(resp));
                    last_rx = time(NULL);
                }
                if (fd >= 0) close(fd);
                arabi_tls_close(&tc);
                free(pbuf); free(resp); free(err_msg); free(hdr_buf); free(req_hdr);
                free(full_path); free(root_dir); free(target_kind); free(rel); free(tid);
                free(token); free(req_path); free(host); free(resolved_ip); free(url);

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
                        ssize_t got = (req_len > 0 && off < fsz)
                                          ? pread(tfd, io_buf, (size_t)req_len, (off_t)off) : 0;
                        if (got < 0) got = 0;
                        close(tfd);
                        char hdr[160];
                        snprintf(hdr, sizeof(hdr),
                                 "{\"ok\":true,\"size\":%lld,\"bin_len\":%zd}\n", fsz, got);
                        send_all(sock, hdr, strlen(hdr));
                        if (got > 0) send_all(sock, io_buf, (size_t)got);
                    }
                }

            } else if (strcmp(cmd, "READ_OVERLAY_LOG") == 0) {
                int lfd = open(OVERLAY_LOG_PATH, O_RDONLY);
                if (lfd < 0) lfd = open("/data/arabi_overlay/status.log", O_RDONLY);
                if (lfd < 0) {
                    const char *hdr = "{\"ok\":true,\"bin_len\":0}\n";
                    send_all(sock, hdr, strlen(hdr));
                } else {
                    struct stat lst;
                    long long fsz = (fstat(lfd, &lst) == 0) ? (long long)lst.st_size : 0;
                    long long to_read = (fsz > 4096) ? 4096 : fsz;
                    long long off = (fsz > 4096) ? (fsz - 4096) : 0;
                    ssize_t got = (to_read > 0)
                                      ? pread(lfd, io_buf, (size_t)to_read, (off_t)off) : 0;
                    if (got < 0) got = 0;
                    close(lfd);
                    char hdr[128];
                    snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zd}\n", got);
                    send_all(sock, hdr, strlen(hdr));
                    if (got > 0) send_all(sock, io_buf, (size_t)got);
                }

            } else if (strcmp(cmd, "AFR_PROBE") == 0) {
                char req_tid[64] = "";
                json_get_str(line, "title_id", req_tid, sizeof(req_tid));
                hub137_overlay_status_t ost;
                memset(&ost, 0, sizeof(ost));
                snprintf(ost.mode, sizeof(ost.mode), "none");
                if (g_status_cb) {
                    g_status_cb(&ost, req_tid[0] ? req_tid : g_active_title);
                }
                char trace_tail[1025];
                read_file_tail(OVERLAY_LOG_PATH, trace_tail, sizeof(trace_tail));

                StrBuf sb = {0};
                char tmp[1024];
                snprintf(tmp, sizeof(tmp),
                         "{\"ok\":true,\"pid\":%d,\"title_id\":\"%s\",\"hub_version\":\"%s\","
                         "\"hub_build\":%d,\"hub_pid\":%d,\"total_matches\":%d,\"matches\":[],"
                         "\"afr_status\":{\"hooked_pid\":%d,\"hooked_tid\":\"%s\","
                         "\"hooks_installed\":%d,\"mode\":\"%s\",\"active_sessions\":%d,"
                         "\"stub_page\":\"0x0\",\"stub_data\":\"0x0\","
                         "\"sandbox_status\":\"overlay\",\"sandbox_root\":\"/user/data/arabi_afr\","
                         "\"sandbox_msg\":\"arabi_overlay_hub\",\"sandbox_dirs\":\"\","
                         "\"priv_ok\":%s,\"priv_diag\":\"%s\","
                         "\"quarantined\":false,\"wd_diag\":\"\",\"last_error\":\"\",\"files\":[],"
                         "\"trace_tail\":",
                         ost.bound_pid, g_active_title, ARABI_HUB_VERSION,
                         ARABI_HUB_BUILD, (int)getpid(), ost.active_sessions,
                         ost.bound_pid, ost.bound_tid,
                         ost.hooks_installed, ost.mode, ost.active_sessions,
                         (g_priv_euid == 0 && g_priv_data_ok && g_priv_kern_ok) ? "true" : "false",
                         g_priv_summary);
                sb_append(&sb, tmp);
                sb_append_json_escaped(&sb, trace_tail);
                sb_append(&sb, "}}");
                char hdr[128];
                snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
                send_all(sock, hdr, strlen(hdr));
                if (sb.len > 0) send_all(sock, sb.data, sb.len);
                free(sb.data);

            } else {
                hub_log("[BRIDGE] ignored legacy/unsupported cmd=%s", cmd);
                const char *err =
                    "{\"ok\":false,\"error\":\"unsupported in arabi_overlay_hub unified build\"}\n";
                send_all(sock, err, strlen(err));
            }
        }

        pthread_mutex_lock(&g_sock_lock);
        g_active_sock = -1;
        pthread_mutex_unlock(&g_sock_lock);
        close(sock);
        if (!should_stop()) {
            hub_log("[BRIDGE] disconnected; reconnecting in 3s");
            sleep_interruptible_ms(3000);
        }
    }

    free(io_buf);
    hub_log("[BRIDGE] thread exited cleanly");
    return NULL;
}

void hub137_set_log_path(const char *path) {
    if (!path || !path[0]) return;
    pthread_mutex_lock(&g_log_lock);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    strlcpy(g_log_path, path, sizeof(g_log_path));
    pthread_mutex_unlock(&g_log_lock);
}

void hub137_set_overlay_status_cb(hub137_status_cb_t cb) {
    g_status_cb = cb;
}

int hub137_start(volatile sig_atomic_t *stop_flag) {
    if (g_started) return 0;
    g_stop_ptr = stop_flag;
    hub_priv_selfcheck();
    if (pthread_create(&g_thr, NULL, bridge_thread_fn, NULL) != 0) {
        hub_log("[BRIDGE] pthread_create failed: errno=%d (%s)", errno, strerror(errno));
        return -1;
    }
    g_started = 1;
    return 0;
}

void hub137_stop_and_join(void) {
    if (!g_started) return;
    wake_active_socket();
    pthread_join(g_thr, NULL);
    g_started = 0;
    pthread_mutex_lock(&g_log_lock);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    pthread_mutex_unlock(&g_log_lock);
}
