/*
 * sm_arabi_hub137.c — Cloud / Antigravity Bridge (arabi_hub build 137)
 * integrated into ShadowMountPlus as an isolated background pthread.
 *
 * ZERO main(), ZERO signal handlers, ZERO ShellCore/AFR/mount hooks,
 * ZERO HTTP port conflict with ShadowMountPlus port 10101.
 * Logs strictly to /user/data/arabi_hub.log.
 */

#include "sm_platform.h"

#include <arpa/inet.h>
#include <bearssl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include "sm_arabi_hub137.h"
#include "sm_arabi_overlay.h"
#include "sm_arabi_self_update.h"
#include "sm_game_lifecycle.h"
#include "sm_runtime.h"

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

#define HUB_MAX_PATH        1024
#define HUB_CHUNK_BUF_SIZE  (1024 * 1024)
#define HUB_STREAM_CHUNK    (512 * 1024)
#define HUB_IO_TIMEOUT_MS   15000
#define HUB_LOG_PATH        "/user/data/arabi_hub.log"
#define HUB_OVERLAY_LOG     "/user/data/arabi_overlay.log"

static const char g_tunnel_host[128] = "141.147.135.41";
static const int g_tunnel_port = 47855;

static atomic_bool g_hub_stop = false;
static bool g_hub_started = false;
static pthread_t g_hub_thr;
static pthread_mutex_t g_hub_sock_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_hub_active_sock = -1;

static pthread_mutex_t g_hub_log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_hub_log_fp = NULL;

static int g_priv_uid = -1;
static int g_priv_euid = -1;
static int g_priv_data_ok = 0;
static int g_priv_pfsmnt_ok = 0;
static int g_priv_kern_ok = 0;
static char g_priv_summary[192] = "not_checked";

static char g_active_title[64] = "IDLE";
static char g_active_app0[HUB_MAX_PATH] = "";
static char g_active_patch0[HUB_MAX_PATH] = "";

static bool hub_should_stop(void) {
  return atomic_load_explicit(&g_hub_stop, memory_order_acquire);
}

static void hub_log(const char *fmt, ...) {
  pthread_mutex_lock(&g_hub_log_lock);
  if (!g_hub_log_fp)
    g_hub_log_fp = fopen(HUB_LOG_PATH, "w");
  if (g_hub_log_fp) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(g_hub_log_fp, "[%ld.%03ld] ", (long)ts.tv_sec,
            (long)(ts.tv_nsec / 1000000L));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_hub_log_fp, fmt, ap);
    va_end(ap);
    fprintf(g_hub_log_fp, "\n");
    fflush(g_hub_log_fp);
  }
  pthread_mutex_unlock(&g_hub_log_lock);
}

static void hub_wake_socket(void) {
  pthread_mutex_lock(&g_hub_sock_lock);
  if (g_hub_active_sock >= 0)
    (void)shutdown(g_hub_active_sock, SHUT_RDWR);
  pthread_mutex_unlock(&g_hub_sock_lock);
}

static uint64_t hub_mono_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void hub_sleep_ms(int total_ms) {
  int left = total_ms;
  while (left > 0 && !hub_should_stop()) {
    int step = (left > 100) ? 100 : left;
    usleep((useconds_t)step * 1000u);
    left -= step;
  }
}

static void hub_mkdir_p(const char *path) {
  char tmp[HUB_MAX_PATH];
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

static int hub_is_safe_name(const char *s) {
  if (!s || !s[0]) return 0;
  if (strstr(s, "..") != NULL) return 0;
  if (strchr(s, '/') != NULL || strchr(s, '\\') != NULL) return 0;
  return 1;
}

static int hub_is_safe_rel_path(const char *s) {
  if (!s || !s[0]) return 0;
  if (strstr(s, "..") != NULL) return 0;
  if (strchr(s, '\\') != NULL) return 0;
  return 1;
}

static int hub_is_blocked_path(const char *path) {
  if (!path || !path[0]) return 0;
  char low[HUB_MAX_PATH];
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

static int hub_pwrite_all(int fd, const void *buf, size_t len, off_t off) {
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

static int hub_resolve_target_root(const char *target, char *out, size_t sz) {
  if (!target || !target[0] || strcmp(target, "backport") == 0) {
    snprintf(out, sz, "/data/homebrew/backports");
    return 1;
  }
  if (strcmp(target, "kraken") == 0) {
    snprintf(out, sz, "/data/krakenmount/caches");
    return 1;
  }
  if (strcmp(target, "overlay") == 0) {
    snprintf(out, sz, "/data/arabi_overlay");
    return 1;
  }
  if (strcmp(target, "afr") == 0) {
    snprintf(out, sz, "/data/arabi_afr");
    return 1;
  }
  return 0;
}

static void hub_chmod_afr_parents(const char *root_dir, const char *tid,
                                  const char *parent_dir) {
  char tid_dir[HUB_MAX_PATH];
  char work[HUB_MAX_PATH];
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

static int hub_dir_writable(const char *dir_path) {
  struct stat st;
  if (!dir_path || !dir_path[0]) return 0;
  if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
  DIR *d = opendir(dir_path);
  if (!d) return 0;
  closedir(d);
  char test_path[HUB_MAX_PATH];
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
  int data_ok = hub_dir_writable("/data");
  int pfsmnt_ok = (stat("/mnt/sandbox/pfsmnt", &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
  mkdir("/data/arabi_afr", 0755);
  chmod("/data/arabi_afr", 0755);
  int afr_ok = hub_dir_writable("/data/arabi_afr");
  int kern_ok = 0;
  uint32_t self_hk = 0;
  if (kernel_dynlib_handle(getpid(), "libkernel_web.sprx", &self_hk) == 0 && self_hk != 0)
    kern_ok = 1;
  else if (kernel_dynlib_handle(getpid(), "libkernel.sprx", &self_hk) == 0 && self_hk != 0)
    kern_ok = 1;
  else {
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

static int hub_sha256_file(const char *path, char hex_out[65]) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  uint8_t *buf = malloc(65536);
  if (!buf) {
    close(fd);
    return -1;
  }
  br_sha256_context ctx;
  br_sha256_init(&ctx);
  ssize_t n;
  while ((n = read(fd, buf, 65536)) > 0)
    br_sha256_update(&ctx, buf, (size_t)n);
  free(buf);
  close(fd);
  if (n < 0) return -1;
  unsigned char digest[32];
  br_sha256_out(&ctx, digest);
  static const char hx[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    hex_out[i * 2] = hx[(digest[i] >> 4) & 0xF];
    hex_out[i * 2 + 1] = hx[digest[i] & 0xF];
  }
  hex_out[64] = '\0';
  return 0;
}

static int hub_eq_hex_ci(const char *a, const char *b) {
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

static void hub_set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int hub_wait_fd(int fd, short events, int timeout_ms) {
  struct pollfd pfd = {.fd = fd, .events = events, .revents = 0};
  int left = timeout_ms;
  while (!hub_should_stop()) {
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

static int hub_connect_timeout(int sock, const struct sockaddr *sa,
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
  while (!hub_should_stop() && left > 0) {
    int slice = (left > 250) ? 250 : left;
    struct pollfd pfd = {.fd = sock, .events = POLLOUT, .revents = 0};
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

static int hub_detect_patch0(const char *title_id, char *patch0_out, size_t psz) {
  if (!patch0_out || psz == 0) return 0;
  patch0_out[0] = '\0';
  if (!title_id || !title_id[0] || strcmp(title_id, "IDLE") == 0) return 0;
  char cand[HUB_MAX_PATH];
  int n = snprintf(cand, sizeof(cand), "/mnt/sandbox/pfsmnt/%s-patch0", title_id);
  if (n <= 0 || (size_t)n >= sizeof(cand)) return 0;
  struct stat st;
  if (stat(cand, &st) == 0 && S_ISDIR(st.st_mode)) {
    snprintf(patch0_out, psz, "%s", cand);
    return 1;
  }
  return 0;
}

/* Resolve a relative game file path: check -patch0 first, then fall back to
 * -app0. Never reads arabi_afr so Antigravity always sees clean originals. */
static int hub_resolve_active_file(const char *rel, char *out, size_t sz) {
  if (!rel || !rel[0] || !out || sz == 0) return 0;
  if (g_active_patch0[0]) {
    char cand[HUB_MAX_PATH];
    int n = snprintf(cand, sizeof(cand), "%s/%s", g_active_patch0, rel);
    struct stat st;
    if (n > 0 && (size_t)n < sizeof(cand) &&
        stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
      snprintf(out, sz, "%s", cand);
      return 1;
    }
  }
  if (g_active_app0[0]) {
    int n = snprintf(out, sz, "%s/%s", g_active_app0, rel);
    if (n > 0 && (size_t)n < sz) return 1;
  }
  out[0] = '\0';
  return 0;
}

static int hub_detect_game(char *title_out, size_t tsz,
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

static int hub_send_all(int fd, const void *buf, size_t len) {
  const unsigned char *p = (const unsigned char *)buf;
  while (len > 0 && !hub_should_stop()) {
    ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
    if (n > 0) {
      p += (size_t)n;
      len -= (size_t)n;
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (hub_wait_fd(fd, POLLOUT, HUB_IO_TIMEOUT_MS) <= 0) return -1;
    } else {
      return -1;
    }
  }
  return (len == 0) ? 0 : -1;
}

static int hub_recv_exact(int fd, void *buf, size_t len) {
  unsigned char *p = (unsigned char *)buf;
  while (len > 0 && !hub_should_stop()) {
    if (hub_wait_fd(fd, POLLIN, HUB_IO_TIMEOUT_MS) <= 0) return -1;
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

static int hub_recv_line(int fd, char *out, size_t max_len) {
  size_t pos = 0;
  while (pos + 1 < max_len && !hub_should_stop()) {
    if (hub_wait_fd(fd, POLLIN, HUB_IO_TIMEOUT_MS) <= 0) return -1;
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
  return hub_should_stop() ? -1 : (int)pos;
}

static int hub_json_str(const char *json, const char *key,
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

static long long hub_json_ll(const char *json, const char *key, long long def_val) {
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
  char *data;
  size_t len;
  size_t cap;
} hub_strbuf_t;

static void hub_sb_append(hub_strbuf_t *sb, const char *s) {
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

static void hub_sb_json_esc(hub_strbuf_t *sb, const char *s) {
  char tmp[8];
  hub_sb_append(sb, "\"");
  for (; *s; s++) {
    if (*s == '"' || *s == '\\') {
      tmp[0] = '\\'; tmp[1] = *s; tmp[2] = '\0';
      hub_sb_append(sb, tmp);
    } else if (*s == '\n') {
      hub_sb_append(sb, "\\n");
    } else if (*s == '\r') {
      hub_sb_append(sb, "\\r");
    } else if (*s == '\t') {
      hub_sb_append(sb, "\\t");
    } else if ((unsigned char)*s >= 0x20) {
      tmp[0] = *s; tmp[1] = '\0';
      hub_sb_append(sb, tmp);
    }
  }
  hub_sb_append(sb, "\"");
}

static void hub_walk_dir_json(const char *base, const char *rel,
                              hub_strbuf_t *sb, int *first) {
  char full[HUB_MAX_PATH];
  if (rel[0]) snprintf(full, sizeof(full), "%s/%s", base, rel);
  else snprintf(full, sizeof(full), "%s", base);
  DIR *d = opendir(full);
  if (!d) return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char nrel[HUB_MAX_PATH], nfull[HUB_MAX_PATH];
    if (rel[0]) snprintf(nrel, sizeof(nrel), "%s/%s", rel, ent->d_name);
    else snprintf(nrel, sizeof(nrel), "%s", ent->d_name);
    snprintf(nfull, sizeof(nfull), "%s/%s", base, nrel);
    struct stat st;
    if (stat(nfull, &st) != 0) continue;
    if (!(*first)) hub_sb_append(sb, ",");
    *first = 0;
    char num[64];
    hub_sb_append(sb, "{\"p\":");
    hub_sb_json_esc(sb, nrel);
    if (S_ISDIR(st.st_mode)) {
      hub_sb_append(sb, ",\"d\":true,\"s\":0}");
      hub_walk_dir_json(base, nrel, sb, first);
    } else {
      snprintf(num, sizeof(num), ",\"d\":false,\"s\":%lld}", (long long)st.st_size);
      hub_sb_append(sb, num);
    }
  }
  closedir(d);
}

/* Merge directory listing from -patch0 (priority) and -app0 without duplicates.
 * If patch_base is empty, falls through identically to hub_walk_dir_json(). */
static void hub_walk_merged_json(const char *patch_base, const char *app_base,
                                 const char *rel, hub_strbuf_t *sb,
                                 int *first) {
  if (!patch_base || !patch_base[0]) {
    hub_walk_dir_json(app_base, rel, sb, first);
    return;
  }
  char pdir[HUB_MAX_PATH], adir[HUB_MAX_PATH];
  if (rel[0]) {
    snprintf(pdir, sizeof(pdir), "%s/%s", patch_base, rel);
    snprintf(adir, sizeof(adir), "%s/%s", app_base, rel);
  } else {
    snprintf(pdir, sizeof(pdir), "%s", patch_base);
    snprintf(adir, sizeof(adir), "%s", app_base);
  }

  /* Pass 1: emit all entries from -patch0 first (highest priority). */
  DIR *dp = opendir(pdir);
  int patch_has_dir = (dp != NULL);
  if (dp) {
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
      if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
        continue;
      char nrel[HUB_MAX_PATH], pfull[HUB_MAX_PATH];
      if (rel[0]) snprintf(nrel, sizeof(nrel), "%s/%s", rel, ent->d_name);
      else snprintf(nrel, sizeof(nrel), "%s", ent->d_name);
      snprintf(pfull, sizeof(pfull), "%s/%s", patch_base, nrel);
      struct stat pst;
      if (stat(pfull, &pst) != 0) continue;
      if (!(*first)) hub_sb_append(sb, ",");
      *first = 0;
      char num[64];
      hub_sb_append(sb, "{\"p\":");
      hub_sb_json_esc(sb, nrel);
      if (S_ISDIR(pst.st_mode)) {
        hub_sb_append(sb, ",\"d\":true,\"s\":0}");
        hub_walk_merged_json(patch_base, app_base, nrel, sb, first);
      } else {
        snprintf(num, sizeof(num), ",\"d\":false,\"s\":%lld}", (long long)pst.st_size);
        hub_sb_append(sb, num);
      }
    }
    closedir(dp);
  }

  /* Pass 2: emit entries from -app0 that do NOT exist in -patch0. */
  DIR *da = opendir(adir);
  if (!da) return;
  struct dirent *ent;
  while ((ent = readdir(da)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char nrel[HUB_MAX_PATH], afull[HUB_MAX_PATH];
    if (rel[0]) snprintf(nrel, sizeof(nrel), "%s/%s", rel, ent->d_name);
    else snprintf(nrel, sizeof(nrel), "%s", ent->d_name);
    if (patch_has_dir) {
      char pcheck[HUB_MAX_PATH];
      struct stat pst;
      snprintf(pcheck, sizeof(pcheck), "%s/%s", patch_base, nrel);
      if (stat(pcheck, &pst) == 0) continue; /* shadowed by -patch0 */
    }
    snprintf(afull, sizeof(afull), "%s/%s", app_base, nrel);
    struct stat ast;
    if (stat(afull, &ast) != 0) continue;
    if (!(*first)) hub_sb_append(sb, ",");
    *first = 0;
    char num[64];
    hub_sb_append(sb, "{\"p\":");
    hub_sb_json_esc(sb, nrel);
    if (S_ISDIR(ast.st_mode)) {
      hub_sb_append(sb, ",\"d\":true,\"s\":0}");
      hub_walk_dir_json(app_base, nrel, sb, first);
    } else {
      snprintf(num, sizeof(num), ",\"d\":false,\"s\":%lld}", (long long)ast.st_size);
      hub_sb_append(sb, num);
    }
  }
  closedir(da);
}

static int hub_rm_rf(const char *dir_path, int remove_self) {
  DIR *d = opendir(dir_path);
  if (!d) return (errno == ENOENT) ? 0 : -1;
  struct dirent *ent;
  int rc = 0;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char full[HUB_MAX_PATH];
    snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
    struct stat st;
    if (lstat(full, &st) != 0) { rc = -1; continue; }
    if (S_ISDIR(st.st_mode)) {
      if (hub_rm_rf(full, 1) != 0) rc = -1;
    } else {
      if (unlink(full) != 0) rc = -1;
    }
  }
  closedir(d);
  if (remove_self && rmdir(dir_path) != 0) rc = -1;
  return rc;
}

static int hub_tx_ensure_parent(const char *path, int is_afr) {
  char tmp[HUB_MAX_PATH];
  snprintf(tmp, sizeof(tmp), "%s", path);
  char *slash = strrchr(tmp, '/');
  if (slash) {
    *slash = '\0';
    hub_mkdir_p(tmp);
    if (is_afr) chmod(tmp, 0755);
  }
  return 0;
}

static int hub_tx_commit(const char *stage_dir, const char *dest_dir,
                         const char *prev_dir, const char *rel_prefix,
                         int is_afr, int *committed_out) {
  DIR *d = opendir(stage_dir);
  if (!d) return -1;
  struct dirent *ent;
  int rc = 0;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char s_path[HUB_MAX_PATH], d_path[HUB_MAX_PATH];
    char p_path[HUB_MAX_PATH], rel[HUB_MAX_PATH];
    if (rel_prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, ent->d_name);
    else snprintf(rel, sizeof(rel), "%s", ent->d_name);
    snprintf(s_path, sizeof(s_path), "%s/%s", stage_dir, ent->d_name);
    snprintf(d_path, sizeof(d_path), "%s/%s", dest_dir, ent->d_name);
    snprintf(p_path, sizeof(p_path), "%s/%s", prev_dir, ent->d_name);
    if (hub_is_blocked_path(d_path) || hub_is_blocked_path(p_path)) {
      rc = -1;
      break;
    }
    struct stat st;
    if (lstat(s_path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      hub_mkdir_p(d_path);
      if (is_afr) chmod(d_path, 0755);
      if (hub_tx_commit(s_path, d_path, p_path, rel, is_afr, committed_out) != 0) {
        rc = -1;
        break;
      }
      rmdir(s_path);
    } else if (S_ISREG(st.st_mode)) {
      struct stat dst_st;
      if (lstat(d_path, &dst_st) == 0 && S_ISREG(dst_st.st_mode)) {
        hub_tx_ensure_parent(p_path, is_afr);
        if (rename(d_path, p_path) != 0) { rc = -1; break; }
      }
      hub_tx_ensure_parent(d_path, is_afr);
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

static int hub_tx_rollback(const char *prev_dir, const char *dest_dir,
                           int is_afr, int *restored_out) {
  DIR *d = opendir(prev_dir);
  if (!d) return -1;
  struct dirent *ent;
  int rc = 0;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char p_path[HUB_MAX_PATH], d_path[HUB_MAX_PATH];
    snprintf(p_path, sizeof(p_path), "%s/%s", prev_dir, ent->d_name);
    snprintf(d_path, sizeof(d_path), "%s/%s", dest_dir, ent->d_name);
    if (hub_is_blocked_path(d_path)) { rc = -1; break; }
    struct stat st;
    if (lstat(p_path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      hub_mkdir_p(d_path);
      if (hub_tx_rollback(p_path, d_path, is_afr, restored_out) != 0) {
        rc = -1;
        break;
      }
      rmdir(p_path);
    } else if (S_ISREG(st.st_mode)) {
      hub_tx_ensure_parent(d_path, is_afr);
      if (rename(p_path, d_path) != 0) { rc = -1; break; }
      if (is_afr) chmod(d_path, 0644);
      if (restored_out) (*restored_out)++;
    }
  }
  closedir(d);
  return rc;
}

static void hub_read_tail(const char *path, char *out, size_t out_sz) {
  if (!out || out_sz == 0) return;
  out[0] = '\0';
  int fd = open(path, O_RDONLY);
  if (fd < 0) return;
  struct stat st;
  off_t max_rd = (off_t)(out_sz - 1);
  if (fstat(fd, &st) == 0 && st.st_size > max_rd)
    (void)lseek(fd, st.st_size - max_rd, SEEK_SET);
  ssize_t rd = read(fd, out, (size_t)max_rd);
  if (rd > 0) out[rd] = '\0';
  close(fd);
}

/* ---- BearSSL Direct IPv4 HTTPS Client ---- */
typedef struct {
  const br_x509_class *vtable;
  br_x509_decoder_context dc;
  int first_cert_done;
} hub_x509_noverify_t;

static void hub_x509_start_chain(const br_x509_class **ctx, const char *name) {
  hub_x509_noverify_t *xc = (hub_x509_noverify_t *)ctx;
  (void)name;
  br_x509_decoder_init(&xc->dc, 0, 0);
  xc->first_cert_done = 0;
}
static void hub_x509_start_cert(const br_x509_class **ctx, uint32_t len) {
  (void)ctx;
  (void)len;
}
static void hub_x509_append(const br_x509_class **ctx,
                            const unsigned char *buf, size_t len) {
  hub_x509_noverify_t *xc = (hub_x509_noverify_t *)ctx;
  if (!xc->first_cert_done)
    br_x509_decoder_push(&xc->dc, buf, len);
}
static void hub_x509_end_cert(const br_x509_class **ctx) {
  hub_x509_noverify_t *xc = (hub_x509_noverify_t *)ctx;
  xc->first_cert_done = 1;
}
static unsigned hub_x509_end_chain(const br_x509_class **ctx) {
  hub_x509_noverify_t *xc = (hub_x509_noverify_t *)ctx;
  return br_x509_decoder_get_pkey(&xc->dc) ? 0U : BR_ERR_X509_EMPTY_CHAIN;
}
static const br_x509_pkey *hub_x509_get_pkey(const br_x509_class *const *ctx,
                                             unsigned *usages) {
  const hub_x509_noverify_t *xc = (const hub_x509_noverify_t *)ctx;
  if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
  return br_x509_decoder_get_pkey((br_x509_decoder_context *)&xc->dc);
}

static const br_x509_class g_hub_x509_vtable = {
    sizeof(hub_x509_noverify_t),
    hub_x509_start_chain,
    hub_x509_start_cert,
    hub_x509_append,
    hub_x509_end_cert,
    hub_x509_end_chain,
    hub_x509_get_pkey,
};

static void hub_fill_entropy(unsigned char out[32]) {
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
    static uint64_t s_ctr = 0x9e3779b97f4a7c15ULL;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t v = ((uint64_t)ts.tv_sec * 1000000003ULL) ^ (uint64_t)ts.tv_nsec ^
                 ((uint64_t)getpid() << 17) ^ (uint64_t)(uintptr_t)&ts ^ (++s_ctr);
    while (got < 32) {
      v ^= v << 13; v ^= v >> 7; v ^= v << 17;
      out[got++] = (unsigned char)(v & 0xFFU);
    }
  }
}

typedef struct {
  int sock;
  int io_timeout_ms;
  uint64_t deadline_ms;
  int last_errno;
  br_ssl_client_context *cc;
  br_x509_minimal_context *dummy_xc;
  hub_x509_noverify_t *noverify_xc;
  unsigned char *iobuf;
  br_sslio_context *ioc;
} hub_tls_t;

static int hub_br_wait_ms(const hub_tls_t *tc) {
  int w = (tc->io_timeout_ms > 0) ? tc->io_timeout_ms : 20000;
  if (tc->deadline_ms > 0) {
    uint64_t now = hub_mono_ms();
    if (now >= tc->deadline_ms) return 0;
    uint64_t rem = tc->deadline_ms - now;
    if (rem < (uint64_t)w) w = (int)rem;
    if (w <= 0) w = 1;
  }
  return w;
}

static int hub_br_read(void *ctx, unsigned char *buf, size_t len) {
  hub_tls_t *tc = (hub_tls_t *)ctx;
  while (!hub_should_stop()) {
    int wms = hub_br_wait_ms(tc);
    if (wms <= 0) { tc->last_errno = ETIMEDOUT; return -1; }
    int w = hub_wait_fd(tc->sock, POLLIN, wms);
    if (w <= 0) { tc->last_errno = (w == 0) ? ETIMEDOUT : errno; return -1; }
    ssize_t n = recv(tc->sock, buf, len, 0);
    if (n > 0) return (int)n;
    if (n == 0) { tc->last_errno = 0; return -1; }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
    tc->last_errno = errno;
    return -1;
  }
  return -1;
}

static int hub_br_write(void *ctx, const unsigned char *buf, size_t len) {
  hub_tls_t *tc = (hub_tls_t *)ctx;
  while (!hub_should_stop()) {
    int wms = hub_br_wait_ms(tc);
    if (wms <= 0) { tc->last_errno = ETIMEDOUT; return -1; }
    int w = hub_wait_fd(tc->sock, POLLOUT, wms);
    if (w <= 0) { tc->last_errno = (w == 0) ? ETIMEDOUT : errno; return -1; }
    ssize_t n = send(tc->sock, buf, len, MSG_NOSIGNAL);
    if (n > 0) return (int)n;
    if (n == 0) { tc->last_errno = EPIPE; return -1; }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
    tc->last_errno = errno;
    return -1;
  }
  return -1;
}

static void hub_parse_url(const char *url, char *host, size_t hsz,
                          int *port_io, char *path, size_t psz) {
  if (!url || !url[0]) return;
  const char *p = url;
  if (strncmp(p, "https://", 8) == 0) { p += 8; if (*port_io <= 0) *port_io = 443; }
  else if (strncmp(p, "http://", 7) == 0) { p += 7; if (*port_io <= 0) *port_io = 80; }
  const char *slash = strchr(p, '/');
  size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
  if (!host[0] && hlen > 0 && hlen < hsz) {
    const char *colon = memchr(p, ':', hlen);
    if (colon) {
      size_t oh = (size_t)(colon - p);
      if (oh < hsz) { memcpy(host, p, oh); host[oh] = '\0'; }
      int pp = atoi(colon + 1);
      if (pp > 0 && pp <= 65535) *port_io = pp;
    } else {
      memcpy(host, p, hlen);
      host[hlen] = '\0';
    }
  }
  if (!path[0]) snprintf(path, psz, "%s", slash ? slash : "/");
}

static int hub_http_read_hdrs(br_sslio_context *ioc, char *hdr, size_t cap,
                              int *status_out, long long *clen_out,
                              int *chunked_out) {
  size_t used = 0;
  *status_out = 0;
  *clen_out = -1;
  *chunked_out = 0;
  while (used + 1 < cap) {
    unsigned char ch = 0;
    if (br_sslio_read(ioc, &ch, 1) != 1) return -1;
    hdr[used++] = (char)ch;
    if (used >= 4 && hdr[used - 4] == '\r' && hdr[used - 3] == '\n' &&
        hdr[used - 2] == '\r' && hdr[used - 1] == '\n')
      break;
  }
  hdr[used] = '\0';
  if (used < 12 || strncmp(hdr, "HTTP/", 5) != 0) return -1;
  const char *sp = strchr(hdr, ' ');
  if (!sp) return -1;
  *status_out = atoi(sp + 1);
  const char *ln = strstr(hdr, "\r\n");
  while (ln && ln[2] != '\0') {
    ln += 2;
    if (ln[0] == '\r' && ln[1] == '\n') break;
    const char *eol = strstr(ln, "\r\n");
    size_t llen = eol ? (size_t)(eol - ln) : strlen(ln);
    if (llen > 15 && strncasecmp(ln, "Content-Length:", 15) == 0) {
      const char *v = ln + 15;
      while (*v == ' ' || *v == '\t') v++;
      *clen_out = atoll(v);
    } else if (llen > 18 && strncasecmp(ln, "Transfer-Encoding:", 18) == 0) {
      if (strstr(ln + 18, "chunked") || strstr(ln + 18, "CHUNKED"))
        *chunked_out = 1;
    }
    ln = eol;
  }
  return 0;
}

static int hub_br_line(br_sslio_context *ioc, char *line, size_t cap) {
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

static int hub_http_stream_to_fd(br_sslio_context *ioc, int fd,
                                 long long base_off, long long clen,
                                 int is_chunked, unsigned char *buf,
                                 size_t buf_sz, long long *got_out,
                                 char *err_out, size_t err_sz) {
  long long got = 0;
  if (is_chunked) {
    char sz_line[128];
    for (;;) {
      if (hub_br_line(ioc, sz_line, sizeof(sz_line)) <= 0) {
        snprintf(err_out, err_sz, "chunk size read failed");
        return -1;
      }
      unsigned long long c = strtoull(sz_line, NULL, 16);
      if (c == 0ULL) { (void)hub_br_line(ioc, sz_line, sizeof(sz_line)); break; }
      while (c > 0ULL) {
        size_t w = (c < (unsigned long long)buf_sz) ? (size_t)c : buf_sz;
        int n = br_sslio_read(ioc, buf, w);
        if (n <= 0) { snprintf(err_out, err_sz, "chunk data failed"); return -1; }
        if (hub_pwrite_all(fd, buf, (size_t)n, (off_t)(base_off + got)) != 0) {
          snprintf(err_out, err_sz, "pwrite errno=%d", errno);
          return -1;
        }
        got += n;
        c -= (unsigned long long)n;
      }
      if (hub_br_line(ioc, sz_line, sizeof(sz_line)) <= 0) {
        snprintf(err_out, err_sz, "chunk crlf failed");
        return -1;
      }
    }
  } else if (clen >= 0) {
    long long rem = clen;
    while (rem > 0) {
      size_t w = ((unsigned long long)rem < (unsigned long long)buf_sz) ? (size_t)rem : buf_sz;
      int n = br_sslio_read(ioc, buf, w);
      if (n <= 0) { snprintf(err_out, err_sz, "body short"); return -1; }
      if (hub_pwrite_all(fd, buf, (size_t)n, (off_t)(base_off + got)) != 0) {
        snprintf(err_out, err_sz, "pwrite errno=%d", errno);
        return -1;
      }
      got += n;
      rem -= n;
    }
  } else {
    for (;;) {
      int n = br_sslio_read(ioc, buf, buf_sz);
      if (n <= 0) break;
      if (hub_pwrite_all(fd, buf, (size_t)n, (off_t)(base_off + got)) != 0) {
        snprintf(err_out, err_sz, "pwrite errno=%d", errno);
        return -1;
      }
      got += n;
    }
  }
  *got_out = got;
  return 0;
}

static int hub_tls_open(hub_tls_t *tc, const char *ip_str, const char *sni,
                        int port, char *err_out, size_t err_sz) {
  memset(tc, 0, sizeof(*tc));
  tc->sock = -1;
  tc->io_timeout_ms = 20000;
  tc->cc = calloc(1, sizeof(*tc->cc));
  tc->dummy_xc = calloc(1, sizeof(*tc->dummy_xc));
  tc->noverify_xc = calloc(1, sizeof(*tc->noverify_xc));
  tc->iobuf = malloc(BR_SSL_BUFSIZE_BIDI);
  tc->ioc = calloc(1, sizeof(*tc->ioc));
  if (!tc->cc || !tc->dummy_xc || !tc->noverify_xc || !tc->iobuf || !tc->ioc) {
    snprintf(err_out, err_sz, "oom bearssl");
    return -1;
  }
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons((uint16_t)port);
  if (!inet_aton(ip_str, &sa.sin_addr)) {
    snprintf(err_out, err_sz, "invalid ipv4: %s", ip_str);
    return -1;
  }
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) { snprintf(err_out, err_sz, "socket errno=%d", errno); return -1; }
#ifdef TCP_NODELAY
  int nodelay = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#endif
  if (hub_connect_timeout(fd, (struct sockaddr *)&sa, sizeof(sa), 15000) != 0) {
    int e = errno;
    close(fd);
    snprintf(err_out, err_sz, "connect %s:%d errno=%d", ip_str, port, e);
    return -1;
  }
  tc->sock = fd;
  tc->noverify_xc->vtable = &g_hub_x509_vtable;
  br_ssl_client_init_full(tc->cc, tc->dummy_xc, NULL, 0);
  br_ssl_engine_set_x509(&tc->cc->eng, &tc->noverify_xc->vtable);
  br_ssl_engine_set_buffer(&tc->cc->eng, tc->iobuf, BR_SSL_BUFSIZE_BIDI, 1);
  unsigned char seed[32];
  hub_fill_entropy(seed);
  br_ssl_engine_inject_entropy(&tc->cc->eng, seed, sizeof(seed));
  if (!br_ssl_client_reset(tc->cc, sni, 0)) {
    snprintf(err_out, err_sz, "br_ssl_client_reset err=%d",
             br_ssl_engine_last_error(&tc->cc->eng));
    return -1;
  }
  br_sslio_init(tc->ioc, &tc->cc->eng, hub_br_read, tc, hub_br_write, tc);
  return 0;
}

static void hub_tls_close(hub_tls_t *tc) {
  if (tc->ioc && tc->sock >= 0 && tc->cc &&
      br_ssl_engine_last_error(&tc->cc->eng) == 0)
    (void)br_sslio_close(tc->ioc);
  if (tc->sock >= 0) close(tc->sock);
  free(tc->ioc);
  free(tc->iobuf);
  free(tc->noverify_xc);
  free(tc->dummy_xc);
  free(tc->cc);
  memset(tc, 0, sizeof(*tc));
  tc->sock = -1;
}

static void *hub_bridge_thread(void *arg) {
  (void)arg;
  unsigned char *io_buf = malloc(HUB_CHUNK_BUF_SIZE);
  if (!io_buf) {
    hub_log("[BRIDGE] OOM allocating io_buf");
    return NULL;
  }
  hub_log("[BRIDGE] started (build=%d tag=%s target=%s:%d)",
          ARABI_HUB_BUILD, ARABI_BUILD_TAG, g_tunnel_host, g_tunnel_port);

  while (!hub_should_stop()) {
    if (!hub_detect_game(g_active_title, sizeof(g_active_title),
                         g_active_app0, sizeof(g_active_app0))) {
      snprintf(g_active_title, sizeof(g_active_title), "IDLE");
      g_active_app0[0] = '\0';
      g_active_patch0[0] = '\0';
    } else {
      (void)hub_detect_patch0(g_active_title, g_active_patch0,
                              sizeof(g_active_patch0));
    }

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)g_tunnel_port);
    if (!inet_aton(g_tunnel_host, &sa.sin_addr)) {
      struct hostent *he = gethostbyname(g_tunnel_host);
      if (!he) { hub_sleep_ms(3000); continue; }
      memcpy(&sa.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) { hub_sleep_ms(3000); continue; }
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
    struct timeval tv = {.tv_sec = 25, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (hub_connect_timeout(sock, (struct sockaddr *)&sa, sizeof(sa), 8000) != 0) {
      close(sock);
      hub_sleep_ms(3000);
      continue;
    }
    hub_set_nonblock(sock);

    pthread_mutex_lock(&g_hub_sock_lock);
    g_hub_active_sock = sock;
    pthread_mutex_unlock(&g_hub_sock_lock);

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
    if (hub_send_all(sock, hello, strlen(hello)) != 0) {
      pthread_mutex_lock(&g_hub_sock_lock);
      g_hub_active_sock = -1;
      pthread_mutex_unlock(&g_hub_sock_lock);
      close(sock);
      hub_sleep_ms(3000);
      continue;
    }
    hub_log("[BRIDGE] connected to %s:%d (title=%s patch0=%s)",
            g_tunnel_host, g_tunnel_port, g_active_title,
            g_active_patch0[0] ? g_active_patch0 : "none");

    time_t last_rx = time(NULL);
    uint64_t last_idle_ms = 0;
    char line[4096];

    while (!hub_should_stop()) {
      struct pollfd pfd = {.fd = sock, .events = POLLIN, .revents = 0};
      int prc = poll(&pfd, 1, 200);
      if (prc < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (prc == 0) {
        uint64_t idle_int = (strcmp(g_active_title, "IDLE") == 0) ? 250ULL : 2000ULL;
        if (hub_mono_ms() - last_idle_ms < idle_int) continue;
        last_idle_ms = hub_mono_ms();
        char cur_t[64] = "", cur_a[HUB_MAX_PATH] = "";
        if (!hub_detect_game(cur_t, sizeof(cur_t), cur_a, sizeof(cur_a)))
          snprintf(cur_t, sizeof(cur_t), "IDLE");
        if (strcmp(cur_t, g_active_title) != 0) break;
        if ((long)(time(NULL) - last_rx) >= 25) break;
        continue;
      }
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
      if (hub_recv_line(sock, line, sizeof(line)) <= 0) break;
      last_rx = time(NULL);

      char cmd[48] = "";
      hub_json_str(line, "cmd", cmd, sizeof(cmd));

      if (strcmp(cmd, "PING") == 0) {
        char cur_t[64] = "", cur_a[HUB_MAX_PATH] = "";
        if (!hub_detect_game(cur_t, sizeof(cur_t), cur_a, sizeof(cur_a)))
          snprintf(cur_t, sizeof(cur_t), "IDLE");
        if (strcmp(cur_t, g_active_title) != 0) break;
        char pong[128];
        snprintf(pong, sizeof(pong),
                 "{\"ok\":true,\"version\":\"%s\",\"build\":%d}\n",
                 ARABI_HUB_VERSION, ARABI_HUB_BUILD);
        if (hub_send_all(sock, pong, strlen(pong)) != 0) break;

      } else if (strcmp(cmd, "TREE") == 0) {
        hub_strbuf_t sb = {0};
        hub_sb_append(&sb, "[");
        int first = 1;
        if (g_active_app0[0])
          hub_walk_merged_json(g_active_patch0, g_active_app0, "", &sb, &first);
        hub_sb_append(&sb, "]");
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
        hub_send_all(sock, hdr, strlen(hdr));
        if (sb.len > 0) hub_send_all(sock, sb.data, sb.len);
        free(sb.data);

      } else if (strcmp(cmd, "RANGE") == 0) {
        char rel[HUB_MAX_PATH] = "";
        hub_json_str(line, "path", rel, sizeof(rel));
        long long off = hub_json_ll(line, "offset", 0);
        long long rlen = hub_json_ll(line, "length", 0);
        if (rlen > HUB_CHUNK_BUF_SIZE) rlen = HUB_CHUNK_BUF_SIZE;
        ssize_t got = 0;
        if (g_active_app0[0] && hub_is_safe_rel_path(rel)) {
          char full[HUB_MAX_PATH];
          if (hub_resolve_active_file(rel, full, sizeof(full))) {
            int fd = open(full, O_RDONLY);
            if (fd >= 0 && rlen > 0) {
              got = pread(fd, io_buf, (size_t)rlen, (off_t)off);
              if (got < 0) got = 0;
              close(fd);
            }
          }
        }
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zd}\n", got);
        hub_send_all(sock, hdr, strlen(hdr));
        if (got > 0) hub_send_all(sock, io_buf, (size_t)got);

      } else if (strcmp(cmd, "STREAM_PULL") == 0) {
        char rel[HUB_MAX_PATH] = "";
        hub_json_str(line, "path", rel, sizeof(rel));
        long long off = hub_json_ll(line, "offset", 0);
        const char *p_rel = rel;
        while (*p_rel == '/') p_rel++;
        int fd = -1, open_ok = 0;
        struct stat st;
        if (g_active_app0[0] && p_rel[0] && !strstr(p_rel, "..") && off >= 0) {
          char full[HUB_MAX_PATH];
          if (hub_resolve_active_file(p_rel, full, sizeof(full))) {
            fd = open(full, O_RDONLY);
            if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                (off == 0 || lseek(fd, (off_t)off, SEEK_SET) == (off_t)off))
              open_ok = 1;
          }
        }
        if (!open_ok) {
          if (fd >= 0) close(fd);
          const char *err = "{\"ok\":false,\"error\":\"cannot open file\"}\n";
          if (hub_send_all(sock, err, strlen(err)) != 0) break;
          continue;
        }
        long long rem = (off < (long long)st.st_size) ? ((long long)st.st_size - off) : 0;
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"size\":%lld}\n", rem);
        if (hub_send_all(sock, hdr, strlen(hdr)) != 0) { close(fd); break; }
        long long sent = 0;
        int serr = 0;
        while (sent < rem) {
          size_t to_rd = HUB_STREAM_CHUNK;
          if ((long long)to_rd > rem - sent) to_rd = (size_t)(rem - sent);
          ssize_t n = read(fd, io_buf, to_rd);
          if (n <= 0 || hub_send_all(sock, io_buf, (size_t)n) != 0) { serr = 1; break; }
          sent += n;
        }
        close(fd);
        if (serr) break;
        last_rx = time(NULL);

      } else if (strcmp(cmd, "PUSH") == 0) {
        char tid[64] = "", rel[HUB_MAX_PATH] = "", tkind[32] = "", tx_id[64] = "";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        hub_json_str(line, "path", rel, sizeof(rel));
        hub_json_str(line, "target", tkind, sizeof(tkind));
        hub_json_str(line, "tx_id", tx_id, sizeof(tx_id));
        long long off = hub_json_ll(line, "offset", 0);
        long long blen = hub_json_ll(line, "bin_len", 0);
        long long is_final = hub_json_ll(line, "final", 0);
        if (blen < 0) blen = 0;
        if (blen > HUB_CHUNK_BUF_SIZE) blen = HUB_CHUNK_BUF_SIZE;
        const char *p_rel = rel;
        while (*p_rel == '/') p_rel++;
        char root_dir[128] = "", final_path[HUB_MAX_PATH] = "";
        char tmp_path[HUB_MAX_PATH] = "", parent_dir[HUB_MAX_PATH] = "";
        int tx_ok = (!tx_id[0] || hub_is_safe_name(tx_id));
        int valid = tx_ok && hub_is_safe_name(tid) && hub_is_safe_rel_path(p_rel) &&
                    off >= 0 && !hub_is_blocked_path(rel) &&
                    hub_resolve_target_root(tkind, root_dir, sizeof(root_dir));
        if (valid) {
          if (tx_id[0])
            snprintf(final_path, sizeof(final_path), "%s/%s/.staging_%s/%s",
                     root_dir, tid, tx_id, p_rel);
          else
            snprintf(final_path, sizeof(final_path), "%s/%s/%s",
                     root_dir, tid, p_rel);
          if (hub_is_blocked_path(final_path)) valid = 0;
          size_t rlen = strlen(root_dir);
          if (!valid || strncmp(final_path, root_dir, rlen) != 0 ||
              final_path[rlen] != '/') {
            valid = 0;
          } else {
            snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
            if (off == 0 || is_final) {
              snprintf(parent_dir, sizeof(parent_dir), "%s", final_path);
              char *slash = strrchr(parent_dir, '/');
              if (slash) { *slash = '\0'; hub_mkdir_p(parent_dir); }
              if (strcmp(tkind, "afr") == 0)
                hub_chmod_afr_parents(root_dir, tid, parent_dir);
            }
          }
        }
        if (blen > 0 && hub_recv_exact(sock, io_buf, (size_t)blen) != 0) break;
        int ok = 0, serr = 0;
        long long wsize = 0;
        char sha[65] = "";
        if (valid) {
          int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
          int fd = open(tmp_path, flags, 0666);
          if (fd >= 0) {
            if (blen == 0 || hub_pwrite_all(fd, io_buf, (size_t)blen, (off_t)off) == 0) {
              ok = 1;
              wsize = off + blen;
            } else serr = errno;
            close(fd);
          } else serr = errno;
          if (!ok) {
            unlink(tmp_path);
          } else if (is_final) {
            if (rename(tmp_path, final_path) != 0) {
              serr = errno; ok = 0; unlink(tmp_path);
            } else {
              struct stat st;
              if (stat(final_path, &st) == 0) {
                wsize = (long long)st.st_size;
                if (strcmp(tkind, "afr") == 0) chmod(final_path, 0644);
                if (hub_sha256_file(final_path, sha) != 0) sha[0] = '\0';
                hub_log("[PUSH] OK target=%s tid=%s path=%s size=%lld sha=%s",
                        tkind, tid, p_rel, wsize, sha);
              } else { serr = errno; ok = 0; }
            }
          }
        } else {
          serr = hub_is_blocked_path(rel) ? EACCES : EINVAL;
        }
        char resp[640];
        if (ok && sha[0])
          snprintf(resp, sizeof(resp),
                   "{\"ok\":true,\"written_size\":%lld,\"sha256\":\"%s\"}\n",
                   wsize, sha);
        else if (ok)
          snprintf(resp, sizeof(resp),
                   "{\"ok\":true,\"written_size\":%lld}\n", wsize);
        else
          snprintf(resp, sizeof(resp),
                   "{\"ok\":false,\"error\":\"write failed (errno=%d: %s)\"}\n",
                   serr, strerror(serr));
        hub_send_all(sock, resp, strlen(resp));

      } else if (strcmp(cmd, "COMMIT_TX") == 0) {
        char tid[64] = "", tkind[32] = "", tx_id[64] = "", root_dir[128] = "";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        hub_json_str(line, "target", tkind, sizeof(tkind));
        hub_json_str(line, "tx_id", tx_id, sizeof(tx_id));
        if (!hub_is_safe_name(tid) || !hub_is_safe_name(tx_id) ||
            !hub_resolve_target_root(tkind, root_dir, sizeof(root_dir))) {
          const char *e = "{\"ok\":false,\"error\":\"invalid COMMIT_TX args\"}\n";
          hub_send_all(sock, e, strlen(e));
        } else {
          char ddir[HUB_MAX_PATH], sdir[HUB_MAX_PATH], pdir[HUB_MAX_PATH];
          snprintf(ddir, sizeof(ddir), "%s/%s", root_dir, tid);
          snprintf(sdir, sizeof(sdir), "%s/%s/.staging_%s", root_dir, tid, tx_id);
          snprintf(pdir, sizeof(pdir), "%s/%s/.prev_%s", root_dir, tid, tx_id);
          int is_afr = (strcmp(tkind, "afr") == 0), committed = 0;
          if (hub_tx_commit(sdir, ddir, pdir, "", is_afr, &committed) == 0) {
            rmdir(sdir);
            char r[256];
            snprintf(r, sizeof(r), "{\"ok\":true,\"tx_id\":\"%s\",\"committed\":%d}\n",
                     tx_id, committed);
            hub_send_all(sock, r, strlen(r));
          } else {
            int dummy = 0;
            hub_tx_rollback(pdir, ddir, is_afr, &dummy);
            const char *e = "{\"ok\":false,\"error\":\"COMMIT_TX failed and rolled back\"}\n";
            hub_send_all(sock, e, strlen(e));
          }
        }

      } else if (strcmp(cmd, "ROLLBACK_TX") == 0) {
        char tid[64] = "", tkind[32] = "", tx_id[64] = "", root_dir[128] = "";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        hub_json_str(line, "target", tkind, sizeof(tkind));
        hub_json_str(line, "tx_id", tx_id, sizeof(tx_id));
        if (!hub_is_safe_name(tid) || !hub_is_safe_name(tx_id) ||
            !hub_resolve_target_root(tkind, root_dir, sizeof(root_dir))) {
          const char *e = "{\"ok\":false,\"error\":\"invalid ROLLBACK_TX args\"}\n";
          hub_send_all(sock, e, strlen(e));
        } else {
          char ddir[HUB_MAX_PATH], pdir[HUB_MAX_PATH];
          snprintf(ddir, sizeof(ddir), "%s/%s", root_dir, tid);
          snprintf(pdir, sizeof(pdir), "%s/%s/.prev_%s", root_dir, tid, tx_id);
          int is_afr = (strcmp(tkind, "afr") == 0), restored = 0;
          if (hub_tx_rollback(pdir, ddir, is_afr, &restored) == 0) {
            rmdir(pdir);
            char r[256];
            snprintf(r, sizeof(r), "{\"ok\":true,\"tx_id\":\"%s\",\"restored\":%d}\n",
                     tx_id, restored);
            hub_send_all(sock, r, strlen(r));
          } else {
            const char *e = "{\"ok\":false,\"error\":\"ROLLBACK_TX failed\"}\n";
            hub_send_all(sock, e, strlen(e));
          }
        }

      } else if (strcmp(cmd, "AFR_WATCHDOG_CLEAR") == 0) {
        const char *ok_r = "{\"ok\":true}\n";
        hub_send_all(sock, ok_r, strlen(ok_r));

      } else if (strcmp(cmd, "LIST_BACKPORT") == 0) {
        char tid[64] = "", tkind[32] = "", root_dir[128] = "";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        hub_json_str(line, "target", tkind, sizeof(tkind));
        if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);
        if (!hub_is_safe_name(tid) ||
            !hub_resolve_target_root(tkind, root_dir, sizeof(root_dir))) {
          const char *e = "{\"ok\":false,\"error\":\"invalid LIST_BACKPORT args\"}\n";
          hub_send_all(sock, e, strlen(e));
        } else {
          char base[HUB_MAX_PATH];
          snprintf(base, sizeof(base), "%s/%s", root_dir, tid);
          hub_strbuf_t sb = {0};
          hub_sb_append(&sb, "[");
          int first = 1;
          hub_walk_dir_json(base, "", &sb, &first);
          hub_sb_append(&sb, "]");
          char hdr[128];
          snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
          hub_send_all(sock, hdr, strlen(hdr));
          if (sb.len > 0) hub_send_all(sock, sb.data, sb.len);
          free(sb.data);
        }

      } else if (strcmp(cmd, "DELETE_BACKPORT") == 0) {
        char tid[64] = "", rel[HUB_MAX_PATH] = "", tkind[32] = "", root_dir[128] = "";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);
        hub_json_str(line, "rel_path", rel, sizeof(rel));
        if (!rel[0]) hub_json_str(line, "path", rel, sizeof(rel));
        hub_json_str(line, "target", tkind, sizeof(tkind));
        const char *p_rel = rel;
        while (*p_rel == '/') p_rel++;
        if (!hub_is_safe_name(tid) ||
            !hub_resolve_target_root(tkind, root_dir, sizeof(root_dir))) {
          const char *e = "{\"ok\":false,\"error\":\"invalid args\"}\n";
          hub_send_all(sock, e, strlen(e));
        } else if (!p_rel[0] || strcmp(p_rel, "*") == 0) {
          char base[HUB_MAX_PATH];
          snprintf(base, sizeof(base), "%s/%s", root_dir, tid);
          size_t rl = strlen(root_dir);
          int ok = (strncmp(base, root_dir, rl) == 0 && base[rl] == '/')
                       ? (hub_rm_rf(base, 0) == 0) : 0;
          const char *r = ok ? "{\"ok\":true}\n" : "{\"ok\":false,\"error\":\"delete failed\"}\n";
          hub_send_all(sock, r, strlen(r));
        } else if (!hub_is_safe_rel_path(p_rel) || hub_is_blocked_path(rel)) {
          const char *e = "{\"ok\":false,\"error\":\"unsafe or protected path\"}\n";
          hub_send_all(sock, e, strlen(e));
        } else {
          char target[HUB_MAX_PATH];
          snprintf(target, sizeof(target), "%s/%s/%s", root_dir, tid, p_rel);
          size_t rl = strlen(root_dir);
          int ok = 0;
          if (!hub_is_blocked_path(target) &&
              strncmp(target, root_dir, rl) == 0 && target[rl] == '/') {
            struct stat st;
            if (lstat(target, &st) == 0)
              ok = S_ISDIR(st.st_mode) ? (hub_rm_rf(target, 1) == 0) : (unlink(target) == 0);
            else if (errno == ENOENT)
              ok = 1;
          }
          const char *r = ok ? "{\"ok\":true}\n" : "{\"ok\":false,\"error\":\"delete failed\"}\n";
          hub_send_all(sock, r, strlen(r));
        }

      } else if (strcmp(cmd, "PKG_STAT") == 0) {
        char tid[64] = "";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);
        if (!hub_is_safe_name(tid)) {
          const char *e =
              "{\"ok\":false,\"error\":\"invalid title_id\","
              "\"app_exists\":false,\"app_size\":0,\"patch_exists\":false,\"patch_size\":0}\n";
          hub_send_all(sock, e, strlen(e));
        } else {
          char ap[HUB_MAX_PATH], pp[HUB_MAX_PATH];
          struct stat st;
          int aok = 0, pok = 0;
          long long asz = 0, psz = 0;
          snprintf(ap, sizeof(ap), "/user/app/%s/app.pkg", tid);
          if (stat(ap, &st) == 0 && S_ISREG(st.st_mode)) { aok = 1; asz = (long long)st.st_size; }
          snprintf(pp, sizeof(pp), "/user/patch/%s/patch.pkg", tid);
          if (stat(pp, &st) == 0 && S_ISREG(st.st_mode)) { pok = 1; psz = (long long)st.st_size; }
          char r[512];
          snprintf(r, sizeof(r),
                   "{\"ok\":true,\"title_id\":\"%s\",\"app_exists\":%s,\"app_size\":%lld,"
                   "\"patch_exists\":%s,\"patch_size\":%lld}\n",
                   tid, aok ? "true" : "false", asz, pok ? "true" : "false", psz);
          hub_send_all(sock, r, strlen(r));
        }

      } else if (strcmp(cmd, "PKG_RANGE") == 0) {
        char tid[64] = "", target[32] = "app";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        if (!tid[0]) snprintf(tid, sizeof(tid), "%s", g_active_title);
        hub_json_str(line, "target", target, sizeof(target));
        long long off = hub_json_ll(line, "offset", 0);
        long long rlen = hub_json_ll(line, "length", 0);
        if (rlen > HUB_CHUNK_BUF_SIZE) rlen = HUB_CHUNK_BUF_SIZE;
        ssize_t got = 0;
        int open_ok = 0;
        if (hub_is_safe_name(tid) && off >= 0) {
          char full[HUB_MAX_PATH];
          if (strcmp(target, "patch") == 0)
            snprintf(full, sizeof(full), "/user/patch/%s/patch.pkg", tid);
          else
            snprintf(full, sizeof(full), "/user/app/%s/app.pkg", tid);
          int fd = open(full, O_RDONLY);
          if (fd >= 0) {
            open_ok = 1;
            if (rlen > 0) {
              got = pread(fd, io_buf, (size_t)rlen, (off_t)off);
              if (got < 0) got = 0;
            }
            close(fd);
          }
        }
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "{\"ok\":%s,\"bin_len\":%zd}\n",
                 open_ok ? "true" : "false", got);
        hub_send_all(sock, hdr, strlen(hdr));
        if (got > 0) hub_send_all(sock, io_buf, (size_t)got);

      } else if (strcmp(cmd, "PUSH_PKG") == 0) {
        char fname[256] = "";
        hub_json_str(line, "filename", fname, sizeof(fname));
        if (!fname[0]) hub_json_str(line, "path", fname, sizeof(fname));
        long long off = hub_json_ll(line, "offset", 0);
        long long blen = hub_json_ll(line, "bin_len", 0);
        long long is_final = hub_json_ll(line, "final", 0);
        if (blen < 0) blen = 0;
        if (blen > HUB_CHUNK_BUF_SIZE) blen = HUB_CHUNK_BUF_SIZE;
        if (blen > 0 && hub_recv_exact(sock, io_buf, (size_t)blen) != 0) break;
        int ok = 0;
        char fpath[HUB_MAX_PATH] = "";
        if (hub_is_safe_name(fname) && off >= 0) {
          hub_mkdir_p("/data/pkg");
          size_t fl = strlen(fname);
          int has_pkg = (fl >= 4 && (strcmp(fname + fl - 4, ".pkg") == 0 ||
                                     strcmp(fname + fl - 4, ".PKG") == 0));
          snprintf(fpath, sizeof(fpath), "/data/pkg/%s%s", fname, has_pkg ? "" : ".pkg");
          char tpath[HUB_MAX_PATH];
          snprintf(tpath, sizeof(tpath), "%s.tmp", fpath);
          int fd = open(tpath, O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0), 0666);
          if (fd >= 0) {
            if (blen == 0 || hub_pwrite_all(fd, io_buf, (size_t)blen, (off_t)off) == 0)
              ok = 1;
            close(fd);
          }
          if (ok && is_final && rename(tpath, fpath) != 0) ok = 0;
        }
        char r[HUB_MAX_PATH + 64];
        if (ok) snprintf(r, sizeof(r), "{\"ok\":true,\"path\":\"%s\"}\n", fpath);
        else snprintf(r, sizeof(r), "{\"ok\":false,\"error\":\"invalid filename or write failed\"}\n");
        hub_send_all(sock, r, strlen(r));

      } else if (strcmp(cmd, "HTTP_PULL") == 0) {
        char *url = calloc(1, HUB_MAX_PATH), *ip = calloc(1, 64), *host = calloc(1, 256);
        char *rpath = calloc(1, HUB_MAX_PATH), *tok = calloc(1, 256), *tid = calloc(1, 64);
        char *rel = calloc(1, HUB_MAX_PATH), *tkind = calloc(1, 32), *esha = calloc(1, 96);
        char *root = calloc(1, 128), *fp = calloc(1, HUB_MAX_PATH), *tp = calloc(1, HUB_MAX_PATH);
        char *pd = calloc(1, HUB_MAX_PATH), *rh = calloc(1, 2048), *hb = calloc(1, 16384);
        char *em = calloc(1, 320), *resp = calloc(1, 768);
        unsigned char *hbuf = malloc(64 * 1024);
        hub_tls_t tc;
        memset(&tc, 0, sizeof(tc));
        tc.sock = -1;
        int fd = -1;
        if (!url || !ip || !host || !rpath || !tok || !tid || !rel || !tkind || !esha ||
            !root || !fp || !tp || !pd || !rh || !hb || !em || !resp || !hbuf) {
          const char *oom = "{\"ok\":false,\"error\":\"oom http_pull\"}\n";
          hub_send_all(sock, oom, strlen(oom));
        } else {
          hub_json_str(line, "url", url, HUB_MAX_PATH);
          hub_json_str(line, "resolved_ip", ip, 64);
          hub_json_str(line, "host", host, 256);
          hub_json_str(line, "http_path", rpath, HUB_MAX_PATH);
          hub_json_str(line, "token", tok, 256);
          hub_json_str(line, "title_id", tid, 64);
          hub_json_str(line, "path", rel, HUB_MAX_PATH);
          hub_json_str(line, "target", tkind, 32);
          hub_json_str(line, "expected_sha256", esha, 96);
          int port = (int)hub_json_ll(line, "port", 443);
          long long off = hub_json_ll(line, "offset", 0);
          long long rlen = hub_json_ll(line, "length", 16LL * 1024 * 1024);
          long long is_final = hub_json_ll(line, "final", 0);
          long long esz = hub_json_ll(line, "expected_size", 0);
          if (rlen <= 0 || rlen > 32LL * 1024 * 1024) rlen = 16LL * 1024 * 1024;
          hub_parse_url(url, host, 256, &port, rpath, HUB_MAX_PATH);
          const char *p_rel = rel;
          while (*p_rel == '/') p_rel++;
          int valid = ip[0] && host[0] && rpath[0] && port > 0 && port <= 65535 &&
                      hub_is_safe_name(tid) && hub_is_safe_rel_path(p_rel) &&
                      off >= 0 && !hub_is_blocked_path(rel) &&
                      hub_resolve_target_root(tkind, root, 128);
          int ok = 0, status = 0;
          long long got = 0, fsz = 0;
          char sha[65] = "";
          if (!valid) {
            snprintf(em, 320, "invalid HTTP_PULL args");
          } else if (hub_tls_open(&tc, ip, host, port, em, 320) == 0) {
            snprintf(fp, HUB_MAX_PATH, "%s/%s/%s", root, tid, p_rel);
            snprintf(tp, HUB_MAX_PATH, "%s.tmp", fp);
            if (off == 0 || is_final) {
              snprintf(pd, HUB_MAX_PATH, "%s", fp);
              char *sl = strrchr(pd, '/');
              if (sl) { *sl = '\0'; hub_mkdir_p(pd); }
              if (strcmp(tkind, "afr") == 0) hub_chmod_afr_parents(root, tid, pd);
            }
            long long endb = off + rlen - 1;
            if (esz > 0 && endb >= esz) endb = esz - 1;
            int rl = snprintf(rh, 2048,
                              "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: PS5-Arabi-Hub/%d\r\n"
                              "Range: bytes=%lld-%lld\r\nX-Arabi-Token: %s\r\nConnection: close\r\n\r\n",
                              rpath, host, ARABI_HUB_BUILD, off, endb, tok);
            long long clen = -1;
            int is_chk = 0;
            if (rl > 0 && rl < 2048 && br_sslio_write_all(tc.ioc, rh, (size_t)rl) == 0 &&
                br_sslio_flush(tc.ioc) == 0 &&
                hub_http_read_hdrs(tc.ioc, hb, 16384, &status, &clen, &is_chk) == 0 &&
                (status == 200 || status == 206)) {
              fd = open(tp, O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0), 0666);
              if (fd < 0) snprintf(em, 320, "open tmp errno=%d", errno);
              else if (hub_http_stream_to_fd(tc.ioc, fd, off, clen, is_chk,
                                             hbuf, 64 * 1024, &got, em, 320) == 0) {
                close(fd); fd = -1; fsz = off + got;
                if (!is_final) ok = 1;
                else {
                  struct stat st;
                  if (stat(tp, &st) != 0) snprintf(em, 320, "stat tmp errno=%d", errno);
                  else {
                    fsz = (long long)st.st_size;
                    if (esz > 0 && fsz != esz) snprintf(em, 320, "size mismatch");
                    else if (hub_sha256_file(tp, sha) != 0) snprintf(em, 320, "sha256 failed");
                    else if (esha[0] && !hub_eq_hex_ci(sha, esha)) snprintf(em, 320, "sha256 mismatch");
                    else if (rename(tp, fp) != 0) snprintf(em, 320, "rename errno=%d", errno);
                    else { if (strcmp(tkind, "afr") == 0) chmod(fp, 0644); ok = 1; }
                  }
                }
              }
            } else if (!em[0]) {
              snprintf(em, 320, "HTTP pull failed status=%d", status);
            }
          }
          if (ok && sha[0])
            snprintf(resp, 768,
                     "{\"ok\":true,\"status\":%d,\"received\":%lld,\"written_size\":%lld,\"sha256\":\"%s\"}\n",
                     status, got, fsz, sha);
          else if (ok)
            snprintf(resp, 768,
                     "{\"ok\":true,\"status\":%d,\"received\":%lld,\"written_size\":%lld}\n",
                     status, got, fsz);
          else
            snprintf(resp, 768, "{\"ok\":false,\"status\":%d,\"error\":\"%s\"}\n",
                     status, em[0] ? em : "http_pull failed");
          hub_send_all(sock, resp, strlen(resp));
          last_rx = time(NULL);
        }
        if (fd >= 0) close(fd);
        hub_tls_close(&tc);
        free(hbuf); free(resp); free(em); free(hb); free(rh); free(pd);
        free(tp); free(fp); free(root); free(esha); free(tkind); free(rel);
        free(tid); free(tok); free(rpath); free(host); free(ip); free(url);

      } else if (strcmp(cmd, "HTTP_PUT") == 0) {
        uint64_t t0 = hub_mono_ms();
        char *url = calloc(1, HUB_MAX_PATH), *ip = calloc(1, 64), *host = calloc(1, 256);
        char *rpath = calloc(1, HUB_MAX_PATH), *tok = calloc(1, 256), *tid = calloc(1, 64);
        char *rel = calloc(1, HUB_MAX_PATH), *tkind = calloc(1, 32), *root = calloc(1, 128);
        char *fp = calloc(1, HUB_MAX_PATH), *rh = calloc(1, 2048), *hb = calloc(1, 8192);
        char *em = calloc(1, 320), *resp = calloc(1, 768);
        unsigned char *pbuf = malloc(64 * 1024);
        hub_tls_t tc;
        memset(&tc, 0, sizeof(tc));
        tc.sock = -1;
        int fd = -1;
        if (!url || !ip || !host || !rpath || !tok || !tid || !rel || !tkind || !root ||
            !fp || !rh || !hb || !em || !resp || !pbuf) {
          const char *oom = "{\"ok\":false,\"phase\":\"init\",\"error\":\"oom http_put\"}\n";
          hub_send_all(sock, oom, strlen(oom));
        } else {
          hub_json_str(line, "url", url, HUB_MAX_PATH);
          hub_json_str(line, "resolved_ip", ip, 64);
          hub_json_str(line, "host", host, 256);
          hub_json_str(line, "http_path", rpath, HUB_MAX_PATH);
          hub_json_str(line, "token", tok, 256);
          hub_json_str(line, "title_id", tid, 64);
          hub_json_str(line, "path", rel, HUB_MAX_PATH);
          hub_json_str(line, "target", tkind, 32);
          int port = (int)hub_json_ll(line, "port", 443);
          long long off = hub_json_ll(line, "offset", 0);
          long long rlen = hub_json_ll(line, "length", 512LL * 1024);
          long long is_final = hub_json_ll(line, "final", 0);
          if (rlen <= 0 || rlen > 16LL * 1024 * 1024) rlen = 512LL * 1024;
          hub_parse_url(url, host, 256, &port, rpath, HUB_MAX_PATH);
          const char *p_rel = rel;
          while (*p_rel == '/') p_rel++;
          int ok = 0, status = 0, br_err = 0, serr = 0, pok = 0;
          long long fsz = 0;
          unsigned long long sent = 0;
          if (ip[0] && host[0] && rpath[0] && p_rel[0] && !strstr(p_rel, "..") && off >= 0) {
            if (!tkind[0] || strcmp(tkind, "app0") == 0) {
              if (hub_resolve_active_file(p_rel, fp, HUB_MAX_PATH)) pok = 1;
            } else if (hub_is_safe_name(tid) && hub_resolve_target_root(tkind, root, 128)) {
              snprintf(fp, HUB_MAX_PATH, "%s/%s/%s", root, tid, p_rel); pok = 1;
            }
          }
          if (pok) {
            fd = open(fp, O_RDONLY);
            struct stat st;
            if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
              fsz = (long long)st.st_size;
              long long avail = (off < fsz) ? (fsz - off) : 0;
              long long to_send = (avail < rlen) ? avail : rlen;
              if (hub_tls_open(&tc, ip, host, port, em, 320) == 0) {
                tc.deadline_ms = t0 + 40000ULL;
                int rl = snprintf(rh, 2048,
                                  "POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: PS5-Arabi-Hub/%d\r\n"
                                  "Content-Type: application/octet-stream\r\nContent-Length: %lld\r\n"
                                  "X-Arabi-Token: %s\r\nX-Arabi-Offset: %lld\r\nX-Arabi-Total: %lld\r\n"
                                  "X-Arabi-Final: %d\r\nConnection: close\r\n\r\n",
                                  rpath, host, ARABI_HUB_BUILD, to_send, tok, off, fsz, is_final ? 1 : 0);
                if (rl > 0 && rl < 2048 && br_sslio_write_all(tc.ioc, rh, (size_t)rl) == 0) {
                  long long rem = to_send;
                  int bok = 1;
                  while (rem > 0) {
                    size_t w = (rem > (long long)(64 * 1024)) ? (size_t)(64 * 1024) : (size_t)rem;
                    ssize_t n = pread(fd, pbuf, w, (off_t)(off + (long long)sent));
                    if (n <= 0 || br_sslio_write_all(tc.ioc, pbuf, (size_t)n) != 0) {
                      serr = (n <= 0) ? errno : tc.last_errno;
                      br_err = br_ssl_engine_last_error(&tc.cc->eng);
                      bok = 0; break;
                    }
                    sent += (unsigned long long)n;
                    rem -= (long long)n;
                  }
                  close(fd); fd = -1;
                  long long clen = -1; int is_chk = 0;
                  if (bok && br_sslio_flush(tc.ioc) == 0 &&
                      hub_http_read_hdrs(tc.ioc, hb, 8192, &status, &clen, &is_chk) == 0 &&
                      (status == 200 || status == 201 || status == 204))
                    ok = 1;
                }
              }
            } else { serr = errno; snprintf(em, 320, "cannot open source file"); }
          } else snprintf(em, 320, "invalid HTTP_PUT args");
          unsigned long long ems = (unsigned long long)(hub_mono_ms() - t0);
          if (ok) snprintf(resp, 768, "{\"ok\":true,\"status\":%d,\"sent\":%llu,\"size\":%lld,\"elapsed_ms\":%llu}\n",
                           status, sent, fsz, ems);
          else snprintf(resp, 768, "{\"ok\":false,\"status\":%d,\"br_err\":%d,\"errno\":%d,\"elapsed_ms\":%llu,\"error\":\"%s\"}\n",
                        status, br_err, serr, ems, em[0] ? em : "http_put failed");
          hub_send_all(sock, resp, strlen(resp));
          last_rx = time(NULL);
        }
        if (fd >= 0) close(fd);
        hub_tls_close(&tc);
        free(pbuf); free(resp); free(em); free(hb); free(rh); free(fp);
        free(root); free(tkind); free(rel); free(tid); free(tok);
        free(rpath); free(host); free(ip); free(url);

      } else if (strcmp(cmd, "RANGE_TARGET") == 0) {
        char tid[64] = "", rel[HUB_MAX_PATH] = "", tkind[32] = "", root[128] = "";
        hub_json_str(line, "title_id", tid, sizeof(tid));
        hub_json_str(line, "path", rel, sizeof(rel));
        hub_json_str(line, "target", tkind, sizeof(tkind));
        long long off = hub_json_ll(line, "offset", 0);
        long long rlen = hub_json_ll(line, "length", HUB_CHUNK_BUF_SIZE);
        if (rlen < 0) rlen = 0;
        if (rlen > HUB_CHUNK_BUF_SIZE) rlen = HUB_CHUNK_BUF_SIZE;
        const char *p_rel = rel;
        while (*p_rel == '/') p_rel++;
        if (!hub_is_safe_name(tid) || !hub_is_safe_rel_path(p_rel) || off < 0 ||
            !hub_resolve_target_root(tkind, root, sizeof(root))) {
          const char *e = "{\"ok\":false,\"error\":\"invalid args\"}\n";
          hub_send_all(sock, e, strlen(e));
        } else {
          char full[HUB_MAX_PATH];
          snprintf(full, sizeof(full), "%s/%s/%s", root, tid, p_rel);
          int tfd = open(full, O_RDONLY);
          struct stat tst;
          if (tfd < 0 || fstat(tfd, &tst) != 0 || !S_ISREG(tst.st_mode)) {
            if (tfd >= 0) close(tfd);
            const char *e = "{\"ok\":false,\"error\":\"cannot open file\"}\n";
            hub_send_all(sock, e, strlen(e));
          } else {
            long long fsz = (long long)tst.st_size;
            ssize_t got = (rlen > 0 && off < fsz) ? pread(tfd, io_buf, (size_t)rlen, (off_t)off) : 0;
            if (got < 0) got = 0;
            close(tfd);
            char hdr[160];
            snprintf(hdr, sizeof(hdr), "{\"ok\":true,\"size\":%lld,\"bin_len\":%zd}\n", fsz, got);
            hub_send_all(sock, hdr, strlen(hdr));
            if (got > 0) hub_send_all(sock, io_buf, (size_t)got);
          }
        }

      } else if (strcmp(cmd, "READ_OVERLAY_LOG") == 0) {
        int lfd = open(HUB_OVERLAY_LOG, O_RDONLY);
        if (lfd < 0) lfd = open("/data/arabi_overlay/status.log", O_RDONLY);
        if (lfd < 0) {
          const char *h = "{\"ok\":true,\"bin_len\":0}\n";
          hub_send_all(sock, h, strlen(h));
        } else {
          struct stat lst;
          long long fsz = (fstat(lfd, &lst) == 0) ? (long long)lst.st_size : 0;
          long long tr = (fsz > 4096) ? 4096 : fsz;
          long long off = (fsz > 4096) ? (fsz - 4096) : 0;
          ssize_t got = (tr > 0) ? pread(lfd, io_buf, (size_t)tr, (off_t)off) : 0;
          if (got < 0) got = 0;
          close(lfd);
          char h[128];
          snprintf(h, sizeof(h), "{\"ok\":true,\"bin_len\":%zd}\n", got);
          hub_send_all(sock, h, strlen(h));
          if (got > 0) hub_send_all(sock, io_buf, (size_t)got);
        }

      } else if (strcmp(cmd, "AFR_PROBE") == 0) {
        char req_tid[64] = "";
        hub_json_str(line, "title_id", req_tid, sizeof(req_tid));
        sm_arabi_overlay_status_t ost;
        sm_arabi_overlay_get_status(&ost, req_tid[0] ? req_tid : g_active_title);
        char tail[1025];
        hub_read_tail(HUB_OVERLAY_LOG, tail, sizeof(tail));
        hub_strbuf_t sb = {0};
        char tmp[1024];
        snprintf(tmp, sizeof(tmp),
                 "{\"ok\":true,\"pid\":%d,\"title_id\":\"%s\",\"hub_version\":\"%s\","
                 "\"hub_build\":%d,\"hub_pid\":%d,\"total_matches\":%d,\"matches\":[],"
                 "\"afr_status\":{\"hooked_pid\":%d,\"hooked_tid\":\"%s\","
                 "\"hooks_installed\":1,\"mode\":\"%s\",\"active_sessions\":%d,"
                 "\"stub_page\":\"0x0\",\"stub_data\":\"0x0\","
                 "\"sandbox_status\":\"overlay\",\"sandbox_root\":\"/user/data/arabi_afr\","
                 "\"sandbox_msg\":\"shadowmount_arabi_hub\",\"sandbox_dirs\":\"\","
                 "\"priv_ok\":%s,\"priv_diag\":\"%s\","
                 "\"quarantined\":false,\"wd_diag\":\"\",\"last_error\":\"\",\"files\":[],"
                 "\"trace_tail\":",
                 ost.bound_pid, g_active_title, ARABI_HUB_VERSION,
                 ARABI_HUB_BUILD, (int)getpid(), ost.active_sessions,
                 ost.bound_pid, ost.bound_tid, ost.mode, ost.active_sessions,
                 (g_priv_euid == 0 && g_priv_data_ok && g_priv_kern_ok) ? "true" : "false",
                 g_priv_summary);
        hub_sb_append(&sb, tmp);
        hub_sb_json_esc(&sb, tail);
        hub_sb_append(&sb, "}}");
        char h[128];
        snprintf(h, sizeof(h), "{\"ok\":true,\"bin_len\":%zu}\n", sb.len);
        hub_send_all(sock, h, strlen(h));
        if (sb.len > 0) hub_send_all(sock, sb.data, sb.len);
        free(sb.data);

      } else if (strcmp(cmd, "SELF_UPDATE") == 0) {
        long long off = hub_json_ll(line, "offset", 0);
        long long blen = hub_json_ll(line, "bin_len", 0);
        long long is_final = hub_json_ll(line, "final", 0);
        long long exp_size = hub_json_ll(line, "size", 0);
        char exp_sha[96] = "";
        hub_json_str(line, "sha256", exp_sha, sizeof(exp_sha));
        if (blen < 0) blen = 0;
        if (blen > HUB_CHUNK_BUF_SIZE) blen = HUB_CHUNK_BUF_SIZE;

        if (blen > 0 && hub_recv_exact(sock, io_buf, (size_t)blen) != 0)
          break;

        int ok = 0;
        long long written_size = 0;
        if (off >= 0) {
          int flags = O_WRONLY | O_CREAT | (off == 0 ? O_TRUNC : 0);
          int ufd = open(SM_ARABI_STAGING_ELF_PATH, flags, 0644);
          if (ufd >= 0) {
            if (blen == 0 ||
                hub_pwrite_all(ufd, io_buf, (size_t)blen, (off_t)off) == 0) {
              ok = 1;
              written_size = off + blen;
            }
            if (ok && is_final)
              (void)fsync(ufd);
            close(ufd);
          }
        }
        if (!ok) {
          (void)unlink(SM_ARABI_STAGING_ELF_PATH);
          const char *e = "{\"ok\":false,\"error\":\"write_failed\"}\n";
          hub_send_all(sock, e, strlen(e));
        } else if (!is_final) {
          char resp[160];
          snprintf(resp, sizeof(resp),
                   "{\"ok\":true,\"written_size\":%lld}\n", written_size);
          hub_send_all(sock, resp, strlen(resp));
        } else {
          long long verified_size = 0;
          char sha_hex[65] = "";
          const char *err_msg = "invalid_elf";
          if (sm_arabi_self_update_save_latest(SM_ARABI_STAGING_ELF_PATH,
                                               exp_sha, exp_size,
                                               &verified_size, sha_hex,
                                               &err_msg) != 0) {
            (void)unlink(SM_ARABI_STAGING_ELF_PATH);
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "{\"ok\":false,\"error\":\"%s\"}\n",
                     err_msg ? err_msg : "self_update_verify_failed");
            hub_send_all(sock, resp, strlen(resp));
          } else {
            sm_arabi_overlay_status_t ost;
            sm_arabi_overlay_get_status(&ost, NULL);
            bool game_busy = (ost.active_sessions > 0 || ost.bound_pid > 0 ||
                              sm_game_lifecycle_has_active_game());
            if (game_busy) {
              hub_log("[SELF_UPDATE] saved for next boot (size=%lld sha256=%s)",
                      verified_size, sha_hex);
              char resp[320];
              snprintf(resp, sizeof(resp),
                       "{\"ok\":true,\"written_size\":%lld,\"sha256\":\"%s\","
                       "\"reloading\":false,\"saved_for_next_boot\":true,"
                       "\"status\":\"saved_for_next_boot\"}\n",
                       verified_size, sha_hex);
              hub_send_all(sock, resp, strlen(resp));
            } else {
              hub_log("[SELF_UPDATE] verified (size=%lld sha256=%s); arming clean reload",
                      verified_size, sha_hex);
              sm_arabi_self_update_arm_reload(sha_hex);
              char resp[320];
              snprintf(resp, sizeof(resp),
                       "{\"ok\":true,\"written_size\":%lld,\"sha256\":\"%s\","
                       "\"reloading\":true,\"old_pid\":%d,"
                       "\"status\":\"reloading\"}\n",
                       verified_size, sha_hex, (int)getpid());
              (void)hub_send_all(sock, resp, strlen(resp));
              pthread_mutex_lock(&g_hub_sock_lock);
              g_hub_active_sock = -1;
              pthread_mutex_unlock(&g_hub_sock_lock);
              (void)shutdown(sock, SHUT_RDWR);
              close(sock);
              sock = -1;
              /* Trigger full clean shutdown in main(); elfldr handoff runs
               * only after ShellCore hooks, port 10101, and threads exit. */
              atomic_store_explicit(&g_hub_stop, true, memory_order_release);
              request_shutdown_stop("SELF_UPDATE reload");
              break;
            }
          }
        }

      } else {
        hub_log("[BRIDGE] ignored legacy/unsupported cmd=%s", cmd);
        const char *e =
            "{\"ok\":false,\"error\":\"unsupported in shadowmount_arabi_hub\"}\n";
        hub_send_all(sock, e, strlen(e));
      }
    }

    pthread_mutex_lock(&g_hub_sock_lock);
    g_hub_active_sock = -1;
    pthread_mutex_unlock(&g_hub_sock_lock);
    if (sock >= 0)
      close(sock);
    if (!hub_should_stop()) {
      hub_log("[BRIDGE] disconnected; reconnecting in 3s");
      hub_sleep_ms(3000);
    }
  }

  free(io_buf);
  hub_log("[BRIDGE] thread exited cleanly");
  return NULL;
}

bool sm_arabi_hub137_start(void) {
  if (g_hub_started)
    return true;
  atomic_store_explicit(&g_hub_stop, false, memory_order_release);
  hub_priv_selfcheck();
  if (pthread_create(&g_hub_thr, NULL, hub_bridge_thread, NULL) != 0) {
    hub_log("[BRIDGE] pthread_create failed: errno=%d (%s)",
            errno, strerror(errno));
    return false;
  }
  g_hub_started = true;
  return true;
}

void sm_arabi_hub137_stop(void) {
  if (!g_hub_started)
    return;
  atomic_store_explicit(&g_hub_stop, true, memory_order_release);
  hub_wake_socket();
  pthread_join(g_hub_thr, NULL);
  g_hub_started = false;
  pthread_mutex_lock(&g_hub_log_lock);
  if (g_hub_log_fp) {
    fclose(g_hub_log_fp);
    g_hub_log_fp = NULL;
  }
  pthread_mutex_unlock(&g_hub_log_lock);
}
