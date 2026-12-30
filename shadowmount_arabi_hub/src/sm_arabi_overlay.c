#include "sm_platform.h"

#include <pthread.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include "sm_arabi_overlay.h"
#include "sm_gameinfo.h"
#include "sm_limits.h"

#define ARABI_OVERLAY_ROOT       "/user/data/arabi_afr"
#define ARABI_OVERLAY_ROOT_ALT   "/data/arabi_afr"
#define ARABI_SANDBOX_ROOT       "/mnt/sandbox"
#define ARABI_OVERLAY_LOG_PATH   "/user/data/arabi_overlay.log"
#define ARABI_NSFS_DEV           "/dev/nsfsctl"
#define ARABI_NSFS_CREATE_REDIR  0xC0406E00UL
#define ARABI_NSFS_DELETE_REDIR  0xC0406E01UL
#define ARABI_NSFS_REDIR_OVERLAY 1u
#define ARABI_NSFS_REDIR_PLAIN   2u
#define ARABI_NSFS_SCOPE_UNCOND  0u
#define ARABI_NSFS_BUDGET_BIGAPP 0
#define ARABI_MAX_NSFS_REDIRS    256u
#define ARABI_MAX_NSFS_DEPTH     64u
#define ARABI_MAX_SESSIONS       4
#define ARABI_UNMOUNT_ATTEMPTS   20
#define ARABI_UNMOUNT_DELAY_US   100000u

typedef struct {
  const char *source;
  const char *destination;
  uint64_t aux0;
  uint32_t type;
  uint32_t scope;
  int32_t budget_id;
  uint32_t reserved0;
  uint8_t opaque[0x18];
} arabi_nsfs_redirect_t;

typedef struct {
  uint64_t reserved0;
  const char *destination;
  uint8_t zero[0x30];
} arabi_nsfs_delete_t;

_Static_assert(sizeof(arabi_nsfs_redirect_t) == 0x40,
               "unexpected arabi_nsfs_redirect_t size");
_Static_assert(sizeof(arabi_nsfs_delete_t) == 0x40,
               "unexpected arabi_nsfs_delete_t size");

typedef enum {
  ARABI_MODE_NONE = 0,
  ARABI_MODE_UNIONFS,
  ARABI_MODE_NSFS,
} arabi_overlay_mode_t;

typedef struct {
  bool active;
  arabi_overlay_mode_t mode;
  pid_t pid;
  char title_id[MAX_TITLE_ID];
  char mount_point[MAX_PATH];
  char upper_dir[MAX_PATH];
  bool unionfs_fsid_valid;
  fsid_t unionfs_fsid;
  dev_t nsfs_dev;
  fsid_t nsfs_fsid;
  size_t redir_count;
  uint32_t redir_offsets[ARABI_MAX_NSFS_REDIRS];
  char *redir_buf;
  size_t redir_buf_len;
  size_t redir_buf_cap;
} arabi_session_t;

static pthread_mutex_t g_ov_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ov_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_ov_log_fp = NULL;
static arabi_session_t g_ov_sessions[ARABI_MAX_SESSIONS];

static void arabi_ov_log(const char *fmt, ...) {
  pthread_mutex_lock(&g_ov_log_mutex);
  if (!g_ov_log_fp)
    g_ov_log_fp = fopen(ARABI_OVERLAY_LOG_PATH, "a");
  if (g_ov_log_fp) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(g_ov_log_fp, "[%ld.%03ld] ", (long)ts.tv_sec,
            (long)(ts.tv_nsec / 1000000L));
    va_list args;
    va_start(args, fmt);
    vfprintf(g_ov_log_fp, fmt, args);
    va_end(args);
    fprintf(g_ov_log_fp, "\n");
    fflush(g_ov_log_fp);
  }
  pthread_mutex_unlock(&g_ov_log_mutex);
}

static void arabi_ov_notify(const char *fmt, ...) {
  notify_request_t req;
  memset(&req, 0, sizeof(req));
  va_list args;
  va_start(args, fmt);
  vsnprintf(req.message, sizeof(req.message) - 1u, fmt, args);
  va_end(args);
  (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static bool arabi_dir_exists_nonempty(const char *path) {
  struct stat st;
  if (!path || stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
    return false;
  DIR *dir = opendir(path);
  if (!dir)
    return false;
  bool found = false;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    found = true;
    break;
  }
  closedir(dir);
  return found;
}

static bool arabi_matches_sandbox(const char *name, const char *title_id) {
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

static bool arabi_find_active_app0(const char *title_id,
                                   char out_path[MAX_PATH]) {
  out_path[0] = '\0';
  DIR *dir = opendir(ARABI_SANDBOX_ROOT);
  if (!dir) {
    arabi_ov_log("[SANDBOX] opendir(%s) failed: errno=%d (%s)",
                 ARABI_SANDBOX_ROOT, errno, strerror(errno));
    return false;
  }
  bool found = false;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (!arabi_matches_sandbox(ent->d_name, title_id))
      continue;
    char candidate[MAX_PATH];
    int n = snprintf(candidate, sizeof(candidate), "%s/%s/app0",
                     ARABI_SANDBOX_ROOT, ent->d_name);
    if (n <= 0 || (size_t)n >= sizeof(candidate))
      continue;
    struct stat st;
    if (stat(candidate, &st) != 0 || !S_ISDIR(st.st_mode))
      continue;
    if (found) {
      closedir(dir);
      arabi_ov_log("[SANDBOX] multiple active sandboxes for %s; skipping",
                   title_id);
      return false;
    }
    (void)strlcpy(out_path, candidate, MAX_PATH);
    found = true;
  }
  closedir(dir);
  return found;
}

static bool arabi_is_our_unionfs_top(const struct statfs *sfs,
                                     const char *mount_point,
                                     const char *upper_dir) {
  if (strcmp(sfs->f_fstypename, "unionfs") != 0)
    return false;
  if (strcmp(sfs->f_mntonname, mount_point) != 0)
    return false;
  const char *src = sfs->f_mntfromname;
  if (strncmp(src, "<above>:", 8) == 0)
    src += 8;
  return strcmp(src, upper_dir) == 0;
}

static bool arabi_nsfs_alive(const arabi_session_t *s) {
  struct stat st;
  struct statfs fs;
  return stat(s->mount_point, &st) == 0 && S_ISDIR(st.st_mode) &&
         statfs(s->mount_point, &fs) == 0 &&
         strcmp(fs.f_fstypename, "nsfs") == 0 &&
         strcmp(fs.f_mntonname, s->mount_point) == 0 &&
         st.st_dev == s->nsfs_dev &&
         memcmp(&fs.f_fsid, &s->nsfs_fsid, sizeof(s->nsfs_fsid)) == 0;
}

static bool arabi_nsfs_reserve(arabi_session_t *s, size_t need) {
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

static bool arabi_nsfs_add(int fd, arabi_session_t *s, const char *src,
                           const char *dst, uint32_t type) {
  if (s->redir_count >= ARABI_MAX_NSFS_REDIRS) {
    errno = E2BIG;
    return false;
  }
  size_t dlen = strlen(dst) + 1u;
  size_t off = s->redir_buf_len;
  if (!arabi_nsfs_reserve(s, off + dlen))
    return false;
  arabi_nsfs_redirect_t req;
  memset(&req, 0, sizeof(req));
  req.source = src;
  req.destination = dst;
  req.type = type;
  req.scope = ARABI_NSFS_SCOPE_UNCOND;
  req.budget_id = ARABI_NSFS_BUDGET_BIGAPP;
  if (ioctl(fd, ARABI_NSFS_CREATE_REDIR, &req) != 0)
    return false;
  memcpy(s->redir_buf + off, dst, dlen);
  s->redir_buf_len = off + dlen;
  s->redir_offsets[s->redir_count++] = (uint32_t)off;
  return true;
}

static bool arabi_nsfs_walk(int fd, arabi_session_t *s, const char *src_dir,
                            const char *dst_dir, unsigned depth) {
  if (depth >= ARABI_MAX_NSFS_DEPTH) {
    errno = ELOOP;
    return false;
  }
  DIR *dir = opendir(src_dir);
  if (!dir)
    return false;
  int err = 0;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char csrc[MAX_PATH];
    char cdst[MAX_PATH];
    int nw = snprintf(csrc, sizeof(csrc), "%s/%s", src_dir, ent->d_name);
    int dw = snprintf(cdst, sizeof(cdst), "%s/%s", dst_dir, ent->d_name);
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
      if (!arabi_nsfs_add(fd, s, csrc, cdst, ARABI_NSFS_REDIR_PLAIN)) {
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
      if (!arabi_nsfs_walk(fd, s, csrc, cdst, depth + 1u)) {
        err = errno ? errno : EIO;
        break;
      }
    } else if (errno == ENOENT) {
      if (!arabi_nsfs_add(fd, s, csrc, cdst, ARABI_NSFS_REDIR_OVERLAY)) {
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

static void arabi_nsfs_cleanup(arabi_session_t *s, const char *reason) {
  if (s->redir_count > 0) {
    if (!arabi_nsfs_alive(s)) {
      arabi_ov_log("[NSFS] %s namespace gone; %zu redirect(s) released (%s)",
                   s->title_id, s->redir_count, reason);
    } else {
      int fd = open(ARABI_NSFS_DEV, O_RDWR);
      if (fd < 0) {
        arabi_ov_log("[NSFS] open(%s) failed for %s cleanup: errno=%d (%s)",
                     ARABI_NSFS_DEV, s->title_id, errno, strerror(errno));
      } else {
        size_t removed = 0;
        for (size_t i = s->redir_count; i > 0; --i) {
          arabi_nsfs_delete_t del;
          memset(&del, 0, sizeof(del));
          del.destination = s->redir_buf + s->redir_offsets[i - 1u];
          if (ioctl(fd, ARABI_NSFS_DELETE_REDIR, &del) == 0)
            removed++;
        }
        close(fd);
        arabi_ov_log("[NSFS] %s cleaned %zu/%zu redirect(s) (%s)",
                     s->title_id, removed, s->redir_count, reason);
      }
    }
  }
  s->redir_count = 0;
  free(s->redir_buf);
  s->redir_buf = NULL;
  s->redir_buf_len = 0;
  s->redir_buf_cap = 0;
}

static void arabi_release_session_locked(arabi_session_t *s,
                                         const char *reason) {
  if (!s->active)
    return;
  if (s->mode == ARABI_MODE_UNIONFS) {
    int rc = -1;
    int err = 0;
    bool aborted = false;
    for (int a = 1; a <= ARABI_UNMOUNT_ATTEMPTS; ++a) {
      /* Re-verify top mount on every attempt so an EBUSY retry can never
       * unmount an underlying nullfs or a replacement mount. */
      struct statfs fs;
      memset(&fs, 0, sizeof(fs));
      if (statfs(s->mount_point, &fs) != 0) {
        arabi_ov_log("[UNMOUNT] %s target gone (attempt %d, %s): %s errno=%d (%s)",
                     s->title_id, a, reason, s->mount_point, errno,
                     strerror(errno));
        aborted = true;
        break;
      }
      if (!arabi_is_our_unionfs_top(&fs, s->mount_point, s->upper_dir) ||
          (s->unionfs_fsid_valid &&
           memcmp(&fs.f_fsid, &s->unionfs_fsid, sizeof(s->unionfs_fsid)) != 0)) {
        arabi_ov_log("[UNMOUNT] %s top changed (attempt %d, fs=%s from=%s); leaving untouched",
                     s->title_id, a, fs.f_fstypename, fs.f_mntfromname);
        aborted = true;
        break;
      }
      errno = 0;
      rc = unmount(s->mount_point, 0);
      err = errno;
      if (rc == 0) {
        struct statfs after_fs;
        memset(&after_fs, 0, sizeof(after_fs));
        if (statfs(s->mount_point, &after_fs) == 0) {
          arabi_ov_log("[UNMOUNT] %s OK (attempt %d, %s): %s restored fs=%s from=%s",
                       s->title_id, a, reason, s->mount_point,
                       after_fs.f_fstypename, after_fs.f_mntfromname);
        } else {
          arabi_ov_log("[UNMOUNT] %s OK (attempt %d, %s): %s post-statfs errno=%d",
                       s->title_id, a, reason, s->mount_point, errno);
        }
        break;
      }
      if (err != EBUSY)
        break;
      (void)sceKernelUsleep(ARABI_UNMOUNT_DELAY_US);
    }
    if (!aborted && rc != 0) {
      arabi_ov_log("[UNMOUNT] %s FAILED (%s): errno=%d (%s) path=%s",
                   s->title_id, reason, err, strerror(err), s->mount_point);
    }
  } else if (s->mode == ARABI_MODE_NSFS) {
    arabi_nsfs_cleanup(s, reason);
  }
  free(s->redir_buf);
  memset(s, 0, sizeof(*s));
}

static arabi_session_t *arabi_alloc_session_locked(const char *tid,
                                                   const char *mount_point) {
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (g_ov_sessions[i].active &&
        strcmp(g_ov_sessions[i].title_id, tid) == 0 &&
        strcmp(g_ov_sessions[i].mount_point, mount_point) == 0) {
      return &g_ov_sessions[i];
    }
  }
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (!g_ov_sessions[i].active)
      return &g_ov_sessions[i];
  }
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (g_ov_sessions[i].pid <= 0) {
      arabi_release_session_locked(&g_ov_sessions[i], "slot evicted");
      return &g_ov_sessions[i];
    }
  }
  return NULL;
}

static int try_unionfs_mount(const char *upper_dir, const char *mount_point,
                             bool read_only, int *errno_out) {
  struct iovec iov[] = {
      IOVEC_ENTRY("fstype"),   IOVEC_ENTRY("unionfs"),
      IOVEC_ENTRY("from"),     IOVEC_ENTRY(upper_dir),
      IOVEC_ENTRY("fspath"),   IOVEC_ENTRY(mount_point),
      IOVEC_ENTRY("copymode"), IOVEC_ENTRY("transparent"),
      IOVEC_ENTRY("noatime"),  IOVEC_ENTRY(NULL),
      IOVEC_ENTRY("fnodup"),   IOVEC_ENTRY(NULL),
  };
  int flags = read_only ? (int)MNT_RDONLY : 0;
  errno = 0;
  int rc = nmount(iov, (unsigned int)IOVEC_SIZE(iov), flags);
  if (errno_out)
    *errno_out = errno;
  return rc;
}

void sm_arabi_overlay_on_sandbox_ready(const char *title_id) {
  if (!title_id || !is_supported_game_title_id(title_id))
    return;

  char upper_dir[MAX_PATH];
  snprintf(upper_dir, sizeof(upper_dir), "%s/%s", ARABI_OVERLAY_ROOT, title_id);
  if (!arabi_dir_exists_nonempty(upper_dir)) {
    snprintf(upper_dir, sizeof(upper_dir), "%s/%s",
             ARABI_OVERLAY_ROOT_ALT, title_id);
    if (!arabi_dir_exists_nonempty(upper_dir))
      return; /* Silent instant no-op when unlocalized */
  }

  char app0_path[MAX_PATH];
  if (!arabi_find_active_app0(title_id, app0_path)) {
    arabi_ov_log("[ACTIVATE] %s upper ready but no active app0", title_id);
    return;
  }

  struct stat app0_st;
  struct statfs sfs;
  memset(&app0_st, 0, sizeof(app0_st));
  memset(&sfs, 0, sizeof(sfs));
  if (stat(app0_path, &app0_st) != 0 || statfs(app0_path, &sfs) != 0) {
    arabi_ov_log("[ACTIVATE] %s stat/statfs(%s) failed: errno=%d (%s)",
                 title_id, app0_path, errno, strerror(errno));
    return;
  }

  bool read_only = ((sfs.f_flags & MNT_RDONLY) != 0);
  arabi_ov_log("[ACTIVATE] %s app0=%s fs=%s from=%s flags=0x%llx ro=%d upper=%s",
               title_id, app0_path, sfs.f_fstypename, sfs.f_mntfromname,
               (unsigned long long)sfs.f_flags, read_only ? 1 : 0, upper_dir);

  pthread_mutex_lock(&g_ov_mutex);
  if (arabi_is_our_unionfs_top(&sfs, app0_path, upper_dir)) {
    pthread_mutex_unlock(&g_ov_mutex);
    return;
  }

  arabi_session_t *s = arabi_alloc_session_locked(title_id, app0_path);
  if (!s || s->active) {
    pthread_mutex_unlock(&g_ov_mutex);
    return;
  }

  /* 1) Primary: unionfs directly over /mnt/sandbox/<TID>_<digits>/app0 */
  int nm_err = 0;
  if (try_unionfs_mount(upper_dir, app0_path, read_only, &nm_err) == 0) {
    memset(s, 0, sizeof(*s));
    s->active = true;
    s->mode = ARABI_MODE_UNIONFS;
    (void)strlcpy(s->title_id, title_id, sizeof(s->title_id));
    (void)strlcpy(s->mount_point, app0_path, sizeof(s->mount_point));
    (void)strlcpy(s->upper_dir, upper_dir, sizeof(s->upper_dir));
    struct statfs post_fs;
    memset(&post_fs, 0, sizeof(post_fs));
    if (statfs(app0_path, &post_fs) == 0 &&
        arabi_is_our_unionfs_top(&post_fs, app0_path, upper_dir)) {
      s->unionfs_fsid = post_fs.f_fsid;
      s->unionfs_fsid_valid = true;
    }
    pthread_mutex_unlock(&g_ov_mutex);

    arabi_ov_log("[ACTIVATE] %s UNIONFS OK: %s -> %s",
                 title_id, upper_dir, app0_path);
    arabi_ov_notify("Arabi Overlay: %s active", title_id);
    return;
  }

  arabi_ov_log("[ACTIVATE] %s unionfs(app0) failed: errno=%d (%s) lower_fs=%s",
               title_id, nm_err, strerror(nm_err), sfs.f_fstypename);

  /* 2) Fallback A: /dev/nsfsctl ONLY when app0 is "nsfs" */
  if (strcmp(sfs.f_fstypename, "nsfs") == 0) {
    int nsfd = open(ARABI_NSFS_DEV, O_RDWR);
    if (nsfd < 0) {
      int oe = errno;
      pthread_mutex_unlock(&g_ov_mutex);
      arabi_ov_log("[ACTIVATE] %s open(%s) failed: errno=%d (%s)",
                   title_id, ARABI_NSFS_DEV, oe, strerror(oe));
      return;
    }
    memset(s, 0, sizeof(*s));
    s->active = true;
    s->mode = ARABI_MODE_NSFS;
    s->nsfs_dev = app0_st.st_dev;
    memcpy(&s->nsfs_fsid, &sfs.f_fsid, sizeof(s->nsfs_fsid));
    (void)strlcpy(s->title_id, title_id, sizeof(s->title_id));
    (void)strlcpy(s->mount_point, app0_path, sizeof(s->mount_point));
    (void)strlcpy(s->upper_dir, upper_dir, sizeof(s->upper_dir));
    bool ok = arabi_nsfs_walk(nsfd, s, upper_dir, app0_path, 0u);
    int nerr = errno;
    close(nsfd);
    if (!ok || s->redir_count == 0) {
      arabi_nsfs_cleanup(s, ok ? "empty" : "rollback");
      memset(s, 0, sizeof(*s));
      pthread_mutex_unlock(&g_ov_mutex);
      if (!ok)
        arabi_ov_log("[ACTIVATE] %s NSFS fallback failed: errno=%d (%s)",
                     title_id, nerr, strerror(nerr));
      return;
    }
    size_t cnt = s->redir_count;
    pthread_mutex_unlock(&g_ov_mutex);
    arabi_ov_log("[ACTIVATE] %s NSFS OK: %zu redirect(s)", title_id, cnt);
    arabi_ov_notify("Arabi Overlay: %s active", title_id);
    return;
  }

  /* 3) Fallback B: managed dump (mount.lnk) -> try unionfs on /system_ex/app/<TID> */
  char lnk_path[MAX_PATH];
  struct stat lnk_st;
  snprintf(lnk_path, sizeof(lnk_path), "/user/app/%s/mount.lnk", title_id);
  if (stat(lnk_path, &lnk_st) == 0) {
    char sys_ex[MAX_PATH];
    struct statfs sys_sfs;
    snprintf(sys_ex, sizeof(sys_ex), "/system_ex/app/%s", title_id);
    memset(&sys_sfs, 0, sizeof(sys_sfs));
    if (statfs(sys_ex, &sys_sfs) == 0) {
      bool sys_ro = ((sys_sfs.f_flags & MNT_RDONLY) != 0);
      arabi_ov_log("[ACTIVATE] %s trying mount.lnk fallback on %s (fs=%s from=%s ro=%d)",
                   title_id, sys_ex, sys_sfs.f_fstypename,
                   sys_sfs.f_mntfromname, sys_ro ? 1 : 0);
      int sys_err = 0;
      if (try_unionfs_mount(upper_dir, sys_ex, sys_ro, &sys_err) == 0) {
        memset(s, 0, sizeof(*s));
        s->active = true;
        s->mode = ARABI_MODE_UNIONFS;
        (void)strlcpy(s->title_id, title_id, sizeof(s->title_id));
        (void)strlcpy(s->mount_point, sys_ex, sizeof(s->mount_point));
        (void)strlcpy(s->upper_dir, upper_dir, sizeof(s->upper_dir));
        struct statfs post_fs;
        memset(&post_fs, 0, sizeof(post_fs));
        if (statfs(sys_ex, &post_fs) == 0 &&
            arabi_is_our_unionfs_top(&post_fs, sys_ex, upper_dir)) {
          s->unionfs_fsid = post_fs.f_fsid;
          s->unionfs_fsid_valid = true;
        }
        pthread_mutex_unlock(&g_ov_mutex);
        arabi_ov_log("[ACTIVATE] %s UNIONFS (system_ex fallback) OK: %s -> %s",
                     title_id, upper_dir, sys_ex);
        arabi_ov_notify("Arabi Overlay: %s active", title_id);
        return;
      }
      arabi_ov_log("[ACTIVATE] %s unionfs(system_ex) failed: errno=%d (%s)",
                   title_id, sys_err, strerror(sys_err));
    }
  }

  pthread_mutex_unlock(&g_ov_mutex);
}

void sm_arabi_overlay_on_launch_failed(const char *title_id) {
  if (!title_id || !is_supported_game_title_id(title_id))
    return;
  pthread_mutex_lock(&g_ov_mutex);
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (g_ov_sessions[i].active && g_ov_sessions[i].pid <= 0 &&
        strcmp(g_ov_sessions[i].title_id, title_id) == 0) {
      arabi_ov_log("[LIFE] %s launch failed before exec, releasing overlay",
                   title_id);
      arabi_release_session_locked(&g_ov_sessions[i], "launch failed");
    }
  }
  pthread_mutex_unlock(&g_ov_mutex);
}

void sm_arabi_overlay_on_exec(pid_t pid, const char *title_id) {
  if (pid <= 0 || !title_id || !is_supported_game_title_id(title_id))
    return;
  pthread_mutex_lock(&g_ov_mutex);
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (g_ov_sessions[i].active &&
        strcmp(g_ov_sessions[i].title_id, title_id) == 0 &&
        g_ov_sessions[i].pid <= 0) {
      g_ov_sessions[i].pid = pid;
      arabi_ov_log("[LIFE] bound %s to pid=%ld (%s)",
                   title_id, (long)pid, g_ov_sessions[i].mount_point);
      break;
    }
  }
  pthread_mutex_unlock(&g_ov_mutex);
}

void sm_arabi_overlay_on_exit(pid_t pid) {
  if (pid <= 0)
    return;
  pthread_mutex_lock(&g_ov_mutex);
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (g_ov_sessions[i].active && g_ov_sessions[i].pid == pid) {
      arabi_ov_log("[LIFE] %s exited (pid=%ld), releasing overlay",
                   g_ov_sessions[i].title_id, (long)pid);
      arabi_release_session_locked(&g_ov_sessions[i], "game exit");
    }
  }
  pthread_mutex_unlock(&g_ov_mutex);
}

void sm_arabi_overlay_shutdown(void) {
  pthread_mutex_lock(&g_ov_mutex);
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (g_ov_sessions[i].active)
      arabi_release_session_locked(&g_ov_sessions[i], "shutdown");
  }
  pthread_mutex_unlock(&g_ov_mutex);

  pthread_mutex_lock(&g_ov_log_mutex);
  if (g_ov_log_fp) {
    fclose(g_ov_log_fp);
    g_ov_log_fp = NULL;
  }
  pthread_mutex_unlock(&g_ov_log_mutex);
}

void sm_arabi_overlay_get_status(sm_arabi_overlay_status_t *out,
                                 const char *req_tid) {
  if (!out)
    return;
  memset(out, 0, sizeof(*out));
  (void)strlcpy(out->mode, "none", sizeof(out->mode));

  pthread_mutex_lock(&g_ov_mutex);
  int count = 0;
  const arabi_session_t *pick = NULL;
  for (int i = 0; i < ARABI_MAX_SESSIONS; ++i) {
    if (!g_ov_sessions[i].active)
      continue;
    count++;
    if (!pick || (req_tid && req_tid[0] &&
                  strcmp(g_ov_sessions[i].title_id, req_tid) == 0)) {
      pick = &g_ov_sessions[i];
    }
  }
  out->active_sessions = count;
  if (pick) {
    out->bound_pid = (int)pick->pid;
    (void)strlcpy(out->bound_tid, pick->title_id, sizeof(out->bound_tid));
    (void)strlcpy(out->mode,
                  pick->mode == ARABI_MODE_UNIONFS
                      ? "unionfs"
                      : (pick->mode == ARABI_MODE_NSFS ? "nsfs" : "none"),
                  sizeof(out->mode));
  }
  pthread_mutex_unlock(&g_ov_mutex);
}
