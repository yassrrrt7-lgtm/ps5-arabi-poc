#include "sm_platform.h"

#include <pthread.h>
#include <strings.h>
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
#define ARABI_MAX_SUBMOUNTS      16u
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
  ARABI_MODE_UNIONFS_SUB,
  ARABI_MODE_UNIONFS_SHADOW,
  ARABI_MODE_NSFS,
} arabi_overlay_mode_t;

typedef struct {
  char mount_point[MAX_PATH];
  char upper_dir[MAX_PATH];
  bool unionfs_fsid_valid;
  fsid_t unionfs_fsid;
} arabi_submount_t;

typedef struct {
  bool active;
  arabi_overlay_mode_t mode;
  pid_t pid;
  char title_id[MAX_TITLE_ID];
  char mount_point[MAX_PATH];
  char upper_dir[MAX_PATH];
  bool unionfs_fsid_valid;
  fsid_t unionfs_fsid;
  /* Shadow patch0 state (ARABI_MODE_UNIONFS_SHADOW: 3-sibling nullfs .sh) */
  char afr_src[MAX_PATH];
  char a0_mount_point[MAX_PATH];
  bool a0_created_dir;
  bool a0_fsid_valid;
  fsid_t a0_fsid;
  char orig_patch_from[MAX_PATH];
  char p0_mount_point[MAX_PATH];
  bool p0_created_dir;
  bool p0_fsid_valid;
  fsid_t p0_fsid;
  char base_src[MAX_PATH];
  char b0_mount_point[MAX_PATH];
  bool b0_created_dir;
  bool b0_fsid_valid;
  fsid_t b0_fsid;
  bool sh_created_dir;
  size_t submount_count;
  arabi_submount_t submounts[ARABI_MAX_SUBMOUNTS];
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

static void arabi_ov_log_sync(void) {
  pthread_mutex_lock(&g_ov_log_mutex);
  if (g_ov_log_fp) {
    fflush(g_ov_log_fp);
    (void)fsync(fileno(g_ov_log_fp));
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

static bool arabi_is_exec_name(const char *name) {
  if (!name)
    return false;
  const char *dot = strrchr(name, '.');
  if (!dot)
    return false;
  return strcasecmp(dot, ".prx") == 0 ||
         strcasecmp(dot, ".sprx") == 0 ||
         strcasecmp(dot, ".self") == 0 ||
         strcasecmp(dot, ".bin") == 0 ||
         strcasecmp(dot, ".elf") == 0;
}

static bool arabi_skip_entry(const char *name, unsigned depth) {
  if (!name || name[0] == '.')
    return true; /* Skips ".", "..", ".probe", ".staging_*", hidden files */
  if (depth == 0 && (strcmp(name, "fakelib") == 0 ||
                     strcmp(name, "fakelib2") == 0))
    return true;
  return false;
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
  if (ioctl(fd, ARABI_NSFS_CREATE_REDIR, &req) != 0) {
    int e = errno;
    arabi_ov_log("[NSFS] ioctl CREATE failed: %s -> %s (type=%u) errno=%d (%s)",
                 src, dst, (unsigned)type, e, strerror(e));
    errno = e;
    return false;
  }
  memcpy(s->redir_buf + off, dst, dlen);
  s->redir_buf_len = off + dlen;
  s->redir_offsets[s->redir_count++] = (uint32_t)off;
  if (s->redir_count <= 16u) {
    arabi_ov_log("[NSFS] redir #%zu: %s -> %s (type=%u)",
                 s->redir_count, src, dst, (unsigned)type);
  }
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
    if (arabi_skip_entry(ent->d_name, depth))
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

static void arabi_unmount_one_unionfs(const char *title_id,
                                      const char *mount_point,
                                      const char *upper_dir,
                                      bool fsid_valid,
                                      const fsid_t *fsid,
                                      const char *reason) {
  int rc = -1;
  int err = 0;
  bool aborted = false;
  for (int a = 1; a <= ARABI_UNMOUNT_ATTEMPTS; ++a) {
    /* Re-verify top mount on every attempt so an EBUSY retry can never
     * unmount an underlying nullfs or a replacement mount. */
    struct statfs fs;
    memset(&fs, 0, sizeof(fs));
    if (statfs(mount_point, &fs) != 0) {
      arabi_ov_log("[UNMOUNT] %s target gone (attempt %d, %s): %s errno=%d (%s)",
                   title_id, a, reason, mount_point, errno, strerror(errno));
      aborted = true;
      break;
    }
    if (!arabi_is_our_unionfs_top(&fs, mount_point, upper_dir) ||
        (fsid_valid && memcmp(&fs.f_fsid, fsid, sizeof(*fsid)) != 0)) {
      arabi_ov_log("[UNMOUNT] %s top changed (attempt %d, fs=%s from=%s); leaving untouched",
                   title_id, a, fs.f_fstypename, fs.f_mntfromname);
      aborted = true;
      break;
    }
    errno = 0;
    rc = unmount(mount_point, 0);
    err = errno;
    if (rc == 0) {
      struct statfs after_fs;
      memset(&after_fs, 0, sizeof(after_fs));
      if (statfs(mount_point, &after_fs) == 0) {
        arabi_ov_log("[UNMOUNT] %s OK (attempt %d, %s): %s restored fs=%s from=%s",
                     title_id, a, reason, mount_point,
                     after_fs.f_fstypename, after_fs.f_mntfromname);
      } else {
        arabi_ov_log("[UNMOUNT] %s OK (attempt %d, %s): %s post-statfs errno=%d",
                     title_id, a, reason, mount_point, errno);
      }
      break;
    }
    if (err != EBUSY)
      break;
    (void)sceKernelUsleep(ARABI_UNMOUNT_DELAY_US);
  }
  if (!aborted && rc != 0) {
    arabi_ov_log("[UNMOUNT] %s FAILED (%s): errno=%d (%s) path=%s",
                 title_id, reason, err, strerror(err), mount_point);
  }
}

static void arabi_unmount_nullfs_tag(const char *title_id,
                                     const char *tag,
                                     const char *mount_point,
                                     const char *expected_src,
                                     bool fsid_valid,
                                     const fsid_t *fsid,
                                     const char *reason) {
  int rc = -1;
  int err = 0;
  bool aborted = false;
  for (int a = 1; a <= ARABI_UNMOUNT_ATTEMPTS; ++a) {
    struct statfs fs;
    memset(&fs, 0, sizeof(fs));
    if (statfs(mount_point, &fs) != 0) {
      arabi_ov_log("[UNMOUNT] %s %s gone (attempt %d, %s): %s errno=%d (%s)",
                   title_id, tag, a, reason, mount_point,
                   errno, strerror(errno));
      aborted = true;
      break;
    }
    if (strcmp(fs.f_fstypename, "nullfs") != 0 ||
        strcmp(fs.f_mntonname, mount_point) != 0 ||
        strcmp(fs.f_mntfromname, expected_src) != 0 ||
        (fsid_valid && memcmp(&fs.f_fsid, fsid, sizeof(*fsid)) != 0)) {
      arabi_ov_log("[UNMOUNT] %s %s top changed (attempt %d, fs=%s from=%s); leaving untouched",
                   title_id, tag, a, fs.f_fstypename, fs.f_mntfromname);
      aborted = true;
      break;
    }
    arabi_ov_log_sync();
    errno = 0;
    rc = unmount(mount_point, 0);
    err = errno;
    if (rc == 0) {
      struct statfs after_fs;
      memset(&after_fs, 0, sizeof(after_fs));
      if (statfs(mount_point, &after_fs) == 0) {
        arabi_ov_log("[UNMOUNT] %s %s OK (attempt %d, %s): %s restored fs=%s from=%s",
                     title_id, tag, a, reason, mount_point,
                     after_fs.f_fstypename, after_fs.f_mntfromname);
      } else {
        arabi_ov_log("[UNMOUNT] %s %s OK (attempt %d, %s): %s",
                     title_id, tag, a, reason, mount_point);
      }
      break;
    }
    if (err != EBUSY)
      break;
    (void)sceKernelUsleep(ARABI_UNMOUNT_DELAY_US);
  }
  if (!aborted && rc != 0) {
    arabi_ov_log("[UNMOUNT] %s %s FAILED (%s): errno=%d (%s) path=%s",
                 title_id, tag, reason, err, strerror(err), mount_point);
  }
}

static int try_unionfs_mount(const char *upper_dir, const char *mount_point,
                             bool read_only, int *errno_out);

static bool arabi_is_safe_sh_path(const char *path) {
  static const char prefix[] = ARABI_SANDBOX_ROOT "/";
  size_t plen = sizeof(prefix) - 1u;
  if (!path || strncmp(path, prefix, plen) != 0)
    return false;
  const char *rest = path + plen;
  if (strncmp(rest, "pfsmnt/", 7u) == 0 || strcmp(rest, "pfsmnt") == 0)
    return false;
  const char *slash = strchr(rest, '/');
  if (!slash || slash == rest)
    return false;
  return strcmp(slash, "/.sh") == 0 || strncmp(slash, "/.sh/", 5u) == 0;
}

static bool arabi_rm_sh_rf(const char *path, unsigned depth) {
  /* Hard safety guard: ONLY delete inside /mnt/sandbox/<sandbox_id>/.sh and
   * NEVER follow symlinks (lstat only), so .a0/.p0/app0/pfsmnt are untouchable. */
  if (!arabi_is_safe_sh_path(path))
    return false;
  if (depth >= ARABI_MAX_NSFS_DEPTH)
    return false;
  struct stat st;
  if (lstat(path, &st) != 0)
    return errno == ENOENT;
  if (!S_ISDIR(st.st_mode))
    return unlink(path) == 0 || errno == ENOENT;

  DIR *dir = opendir(path);
  if (!dir)
    return false;
  bool ok = true;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    char child[MAX_PATH];
    int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
    if (n <= 0 || (size_t)n >= sizeof(child)) {
      ok = false;
      continue;
    }
    if (!arabi_rm_sh_rf(child, depth + 1u))
      ok = false;
  }
  closedir(dir);
  if (rmdir(path) != 0 && errno != ENOENT)
    ok = false;
  return ok;
}

static void arabi_release_session_locked(arabi_session_t *s,
                                         const char *reason) {
  if (!s->active)
    return;
  if (s->mode == ARABI_MODE_UNIONFS) {
    arabi_unmount_one_unionfs(s->title_id, s->mount_point, s->upper_dir,
                              s->unionfs_fsid_valid, &s->unionfs_fsid, reason);
  } else if (s->mode == ARABI_MODE_UNIONFS_SUB) {
    /* Strict LIFO teardown for surgical PPSA sub-directory unionfs mounts. */
    for (size_t i = s->submount_count; i > 0; --i) {
      const arabi_submount_t *sm = &s->submounts[i - 1u];
      arabi_unmount_one_unionfs(s->title_id, sm->mount_point, sm->upper_dir,
                                sm->unionfs_fsid_valid, &sm->unionfs_fsid,
                                reason);
    }
  } else if (s->mode == ARABI_MODE_UNIONFS_SHADOW) {
    /* Strict LIFO teardown (NO MNT_FORCE, app0 patch0 unionfs untouched):
     * 1) Unmount top .sh nullfs from app0 (verified statfs + f_fsid).
     * 2) Remove /.sh completely (lstat only, symlinks unlinked only).
     * 3) Unmount .b0 + rmdir, then .a0 + rmdir, then .p0 + rmdir. */
    arabi_ov_log_sync();
    arabi_unmount_nullfs_tag(s->title_id, "app0-nullfs", s->mount_point,
                             s->upper_dir, s->unionfs_fsid_valid,
                             &s->unionfs_fsid, reason);
    if (s->upper_dir[0] != '\0' && s->sh_created_dir)
      (void)arabi_rm_sh_rf(s->upper_dir, 0u);
    if (s->b0_mount_point[0] != '\0') {
      arabi_unmount_nullfs_tag(s->title_id, ".b0", s->b0_mount_point,
                               s->base_src, s->b0_fsid_valid,
                               &s->b0_fsid, reason);
      if (s->b0_created_dir &&
          rmdir(s->b0_mount_point) != 0 && errno != ENOENT) {
        arabi_ov_log("[UNMOUNT] %s rmdir(%s) errno=%d (%s)",
                     s->title_id, s->b0_mount_point, errno, strerror(errno));
      }
    }
    if (s->a0_mount_point[0] != '\0') {
      arabi_unmount_nullfs_tag(s->title_id, ".a0", s->a0_mount_point,
                               s->afr_src, s->a0_fsid_valid,
                               &s->a0_fsid, reason);
      if (s->a0_created_dir &&
          rmdir(s->a0_mount_point) != 0 && errno != ENOENT) {
        arabi_ov_log("[UNMOUNT] %s rmdir(%s) errno=%d (%s)",
                     s->title_id, s->a0_mount_point, errno, strerror(errno));
      }
    }
    if (s->p0_mount_point[0] != '\0') {
      arabi_unmount_nullfs_tag(s->title_id, ".p0", s->p0_mount_point,
                               s->orig_patch_from, s->p0_fsid_valid,
                               &s->p0_fsid, reason);
      if (s->p0_created_dir &&
          rmdir(s->p0_mount_point) != 0 && errno != ENOENT) {
        arabi_ov_log("[UNMOUNT] %s rmdir(%s) errno=%d (%s)",
                     s->title_id, s->p0_mount_point, errno, strerror(errno));
      }
    }
    arabi_ov_log_sync();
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

static bool arabi_dir_contains_exec_rec(char path[MAX_PATH], size_t len,
                                        unsigned depth) {
  if (depth >= ARABI_MAX_NSFS_DEPTH)
    return true;
  DIR *dir = opendir(path);
  if (!dir)
    return false;
  bool found = false;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (arabi_skip_entry(ent->d_name, depth))
      continue;
    int added = snprintf(path + len, MAX_PATH - len, "/%s", ent->d_name);
    if (added <= 0 || (size_t)added >= MAX_PATH - len)
      continue;
    struct stat st;
    if (lstat(path, &st) == 0) {
      if (S_ISREG(st.st_mode) && arabi_is_exec_name(ent->d_name)) {
        found = true;
        path[len] = '\0';
        break;
      }
      if (S_ISDIR(st.st_mode) &&
          arabi_dir_contains_exec_rec(path, len + (size_t)added, depth + 1u)) {
        found = true;
        path[len] = '\0';
        break;
      }
    }
    path[len] = '\0';
  }
  closedir(dir);
  return found;
}

static bool arabi_dir_has_direct_exec(const char *dir_path) {
  DIR *dir = opendir(dir_path);
  if (!dir)
    return false;
  bool found = false;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (ent->d_name[0] == '.')
      continue;
    if (arabi_is_exec_name(ent->d_name)) {
      found = true;
      break;
    }
  }
  closedir(dir);
  return found;
}

static bool arabi_add_submount_unionfs(arabi_session_t *s,
                                       const char *upper_sub,
                                       const char *dst_sub) {
  if (s->submount_count >= ARABI_MAX_SUBMOUNTS) {
    arabi_ov_log("[ACTIVATE] %s submount limit reached (%u), skipping %s",
                 s->title_id, ARABI_MAX_SUBMOUNTS, dst_sub);
    return false;
  }
  if (arabi_dir_has_direct_exec(dst_sub)) {
    arabi_ov_log("[ACTIVATE] %s refusing unionfs on %s (contains executable module)",
                 s->title_id, dst_sub);
    return false;
  }
  struct statfs sub_fs;
  memset(&sub_fs, 0, sizeof(sub_fs));
  if (statfs(dst_sub, &sub_fs) != 0) {
    arabi_ov_log("[ACTIVATE] %s statfs(%s) failed: errno=%d (%s)",
                 s->title_id, dst_sub, errno, strerror(errno));
    return false;
  }
  if (strcmp(sub_fs.f_fstypename, "unionfs") == 0 ||
      strcmp(sub_fs.f_fstypename, "nsfs") == 0) {
    arabi_ov_log("[ACTIVATE] %s SAFE SKIP sub-unionfs on %s (fs=%s from=%s flags=0x%llx)",
                 s->title_id, dst_sub, sub_fs.f_fstypename,
                 sub_fs.f_mntfromname, (unsigned long long)sub_fs.f_flags);
    arabi_ov_log_sync();
    return false;
  }
  bool sub_ro = ((sub_fs.f_flags & MNT_RDONLY) != 0);
  arabi_ov_log("[ACTIVATE] %s trying sub-unionfs: %s -> %s (fs=%s flags=0x%llx ro=%d)",
               s->title_id, upper_sub, dst_sub, sub_fs.f_fstypename,
               (unsigned long long)sub_fs.f_flags, sub_ro ? 1 : 0);
  arabi_ov_log_sync();
  int nm_err = 0;
  if (try_unionfs_mount(upper_sub, dst_sub, sub_ro, &nm_err) != 0) {
    arabi_ov_log("[ACTIVATE] %s sub-unionfs failed: %s -> %s errno=%d (%s)",
                 s->title_id, upper_sub, dst_sub, nm_err, strerror(nm_err));
    return false;
  }
  arabi_submount_t *sm = &s->submounts[s->submount_count++];
  memset(sm, 0, sizeof(*sm));
  (void)strlcpy(sm->mount_point, dst_sub, sizeof(sm->mount_point));
  (void)strlcpy(sm->upper_dir, upper_sub, sizeof(sm->upper_dir));
  struct statfs post_fs;
  memset(&post_fs, 0, sizeof(post_fs));
  if (statfs(dst_sub, &post_fs) == 0 &&
      arabi_is_our_unionfs_top(&post_fs, dst_sub, upper_sub)) {
    sm->unionfs_fsid = post_fs.f_fsid;
    sm->unionfs_fsid_valid = true;
  }
  arabi_ov_log("[ACTIVATE] %s SUB-UNIONFS OK (#%zu): %s -> %s (ro=%d)",
               s->title_id, s->submount_count, upper_sub, dst_sub,
               sub_ro ? 1 : 0);
  return true;
}

/* Recursively mount unionfs only on the deepest safe non-root subdirectories
 * for PS5 (PPSA) non-nsfs titles so /app0 and /app0/Media/Modules stay on
 * original nullfs and rtld never sees altered mount flags. */
static void arabi_mount_ppsa_subdirs(arabi_session_t *s,
                                     char src_buf[MAX_PATH], size_t src_len,
                                     char dst_buf[MAX_PATH], size_t dst_len,
                                     unsigned depth) {
  if (depth >= ARABI_MAX_NSFS_DEPTH)
    return;
  DIR *dir = opendir(src_buf);
  if (!dir)
    return;

  bool needs_mount_here = false;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (arabi_skip_entry(ent->d_name, depth))
      continue;
    int s_add = snprintf(src_buf + src_len, MAX_PATH - src_len, "/%s",
                         ent->d_name);
    int d_add = snprintf(dst_buf + dst_len, MAX_PATH - dst_len, "/%s",
                         ent->d_name);
    if (s_add <= 0 || (size_t)s_add >= MAX_PATH - src_len ||
        d_add <= 0 || (size_t)d_add >= MAX_PATH - dst_len) {
      src_buf[src_len] = '\0';
      dst_buf[dst_len] = '\0';
      continue;
    }
    struct stat sst;
    if (lstat(src_buf, &sst) == 0) {
      if (S_ISREG(sst.st_mode)) {
        if (depth == 0) {
          arabi_ov_log("[ACTIVATE] %s skipping root-level file %s (refusing unionfs on PPSA app0 root)",
                       s->title_id, ent->d_name);
        } else if (arabi_is_exec_name(ent->d_name)) {
          arabi_ov_log("[ACTIVATE] %s skipping executable file %s inside overlay dir",
                       s->title_id, src_buf);
        } else {
          needs_mount_here = true;
        }
      } else if (S_ISDIR(sst.st_mode)) {
        struct stat dst_st;
        errno = 0;
        if (stat(dst_buf, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
          arabi_mount_ppsa_subdirs(s, src_buf, src_len + (size_t)s_add,
                                   dst_buf, dst_len + (size_t)d_add,
                                   depth + 1u);
        } else if (errno == ENOENT) {
          if (depth == 0) {
            arabi_ov_log("[ACTIVATE] %s skipping new root-level dir %s (refusing unionfs on PPSA app0 root)",
                         s->title_id, ent->d_name);
          } else {
            needs_mount_here = true;
          }
        }
      }
    }
    src_buf[src_len] = '\0';
    dst_buf[dst_len] = '\0';
  }
  closedir(dir);

  if (depth > 0 && needs_mount_here) {
    char check_buf[MAX_PATH];
    (void)strlcpy(check_buf, src_buf, sizeof(check_buf));
    if (arabi_dir_contains_exec_rec(check_buf, strlen(check_buf), depth)) {
      arabi_ov_log("[ACTIVATE] %s refusing sub-unionfs on %s (upper subtree contains executable)",
                   s->title_id, dst_buf);
      return;
    }
    (void)arabi_add_submount_unionfs(s, src_buf, dst_buf);
  }
}

static int try_nullfs_mount(const char *src_dir, const char *mount_point,
                            bool read_only, int *errno_out) {
  struct iovec iov[] = {
      IOVEC_ENTRY("fstype"), IOVEC_ENTRY("nullfs"),
      IOVEC_ENTRY("from"),   IOVEC_ENTRY(src_dir),
      IOVEC_ENTRY("fspath"), IOVEC_ENTRY(mount_point),
  };
  int flags = read_only ? (int)MNT_RDONLY : 0;
  errno = 0;
  int rc = nmount(iov, (unsigned int)IOVEC_SIZE(iov), flags);
  if (errno_out)
    *errno_out = errno;
  return rc;
}

static bool arabi_symlink_checked(const char *title_id,
                                  const char *target,
                                  const char *cdst,
                                  const char *real_target_abs) {
  if (symlink(target, cdst) == 0)
    return true;
  int se = errno;
  char parent[MAX_PATH];
  (void)strlcpy(parent, cdst, sizeof(parent));
  char *sl = strrchr(parent, '/');
  if (sl && sl != parent)
    *sl = '\0';
  struct stat pst, tst;
  int parent_ok = (stat(parent, &pst) == 0 && S_ISDIR(pst.st_mode)) ? 1 : 0;
  int target_ok = (real_target_abs && stat(real_target_abs, &tst) == 0) ? 1 : 0;
  arabi_ov_log("[SHADOW] %s symlink FAIL: target=%s cdst=%s errno=%d (%s) parent_ok=%d target_exists=%d",
               title_id, target, cdst, se, strerror(se), parent_ok, target_ok);
  arabi_ov_log_sync();
  return false;
}

static bool arabi_build_rel_sib_target(char target[MAX_PATH],
                                       unsigned depth,
                                       const char *sib_name,
                                       const char *crel) {
  size_t pos = 0;
  for (unsigned k = 0; k <= depth; ++k) {
    if (pos + 3u >= MAX_PATH)
      return false;
    memcpy(target + pos, "../", 3u);
    pos += 3u;
  }
  int tn = snprintf(target + pos, MAX_PATH - pos, "%s/%s", sib_name, crel);
  return tn > 0 && (size_t)tn < MAX_PATH - pos;
}

/* Zero-copy mirror of a sibling nullfs mount (.a0, .p0, or .b0) into /.sh.
 * For .a0/.p0 (link_missing_dirs=false): always creates REAL dirs (0755)
 * and relative symlinks for files.
 * For .b0 (link_missing_dirs=true): symlinks entire untouched subdirs via a
 * single relative symlink (../.b0/<dir>) and only recurses into dirs that
 * already exist in /.sh to add missing files. */
static bool arabi_shadow_link_sibling(const char *title_id,
                                      const char *sib_name,
                                      const char *src_dir,
                                      const char *sh_dir,
                                      const char *rel_prefix,
                                      unsigned depth,
                                      bool skip_hidden_root,
                                      bool skip_existing,
                                      bool link_missing_dirs,
                                      size_t *file_links_out,
                                      size_t *dir_links_out,
                                      size_t *skipped_out,
                                      bool *has_eboot_out,
                                      bool *has_prx_out) {
  if (depth >= ARABI_MAX_NSFS_DEPTH)
    return false;
  DIR *dir = opendir(src_dir);
  if (!dir) {
    arabi_ov_log("[SHADOW] %s opendir(%s) failed: errno=%d (%s)",
                 title_id, src_dir, errno, strerror(errno));
    arabi_ov_log_sync();
    return false;
  }
  bool ok = true;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (skip_hidden_root ? arabi_skip_entry(ent->d_name, depth)
                         : (strcmp(ent->d_name, ".") == 0 ||
                            strcmp(ent->d_name, "..") == 0))
      continue;
    char csrc[MAX_PATH];
    char cdst[MAX_PATH];
    char crel[MAX_PATH];
    int nw = snprintf(csrc, sizeof(csrc), "%s/%s", src_dir, ent->d_name);
    int dw = snprintf(cdst, sizeof(cdst), "%s/%s", sh_dir, ent->d_name);
    int rw = rel_prefix[0]
                 ? snprintf(crel, sizeof(crel), "%s/%s", rel_prefix, ent->d_name)
                 : snprintf(crel, sizeof(crel), "%s", ent->d_name);
    if (nw <= 0 || (size_t)nw >= sizeof(csrc) ||
        dw <= 0 || (size_t)dw >= sizeof(cdst) ||
        rw <= 0 || (size_t)rw >= sizeof(crel)) {
      ok = false;
      break;
    }
    struct stat sst;
    if (lstat(csrc, &sst) != 0) {
      ok = false;
      break;
    }
    if (S_ISDIR(sst.st_mode)) {
      if (link_missing_dirs) {
        struct stat dst_st;
        errno = 0;
        if (lstat(cdst, &dst_st) != 0) {
          if (errno != ENOENT) {
            arabi_ov_log("[SHADOW] %s lstat(%s) failed: errno=%d (%s)",
                         title_id, cdst, errno, strerror(errno));
            arabi_ov_log_sync();
            ok = false;
            break;
          }
          char target[MAX_PATH];
          if (!arabi_build_rel_sib_target(target, depth, sib_name, crel)) {
            arabi_ov_log("[SHADOW] %s symlink target overflow: %s",
                         title_id, crel);
            ok = false;
            break;
          }
          if (!arabi_symlink_checked(title_id, target, cdst, csrc)) {
            ok = false;
            break;
          }
          if (dir_links_out) (*dir_links_out)++;
          continue;
        }
        if (!S_ISDIR(dst_st.st_mode)) {
          if (skipped_out) (*skipped_out)++;
          continue;
        }
      } else {
        if (mkdir(cdst, 0755) != 0 && errno != EEXIST) {
          arabi_ov_log("[SHADOW] %s mkdir(%s) failed: errno=%d (%s)",
                       title_id, cdst, errno, strerror(errno));
          arabi_ov_log_sync();
          ok = false;
          break;
        }
      }
      if (!arabi_shadow_link_sibling(title_id, sib_name, csrc, cdst,
                                     crel, depth + 1u, skip_hidden_root,
                                     skip_existing, link_missing_dirs,
                                     file_links_out, dir_links_out, skipped_out,
                                     has_eboot_out, has_prx_out)) {
        ok = false;
        break;
      }
    } else if (S_ISREG(sst.st_mode) || S_ISLNK(sst.st_mode)) {
      if (has_eboot_out && strcasecmp(ent->d_name, "eboot.bin") == 0)
        *has_eboot_out = true;
      if (has_prx_out) {
        const char *dot = strrchr(ent->d_name, '.');
        if (dot && (strcasecmp(dot, ".prx") == 0 || strcasecmp(dot, ".sprx") == 0))
          *has_prx_out = true;
      }
      if (skip_existing) {
        struct stat dst_st;
        if (lstat(cdst, &dst_st) == 0) {
          if (skipped_out) (*skipped_out)++;
          continue;
        }
      } else {
        (void)unlink(cdst);
      }
      char target[MAX_PATH];
      if (!arabi_build_rel_sib_target(target, depth, sib_name, crel)) {
        arabi_ov_log("[SHADOW] %s symlink target overflow: %s", title_id, crel);
        ok = false;
        break;
      }
      if (!arabi_symlink_checked(title_id, target, cdst, csrc)) {
        ok = false;
        break;
      }
      if (file_links_out) (*file_links_out)++;
    }
  }
  closedir(dir);
  return ok;
}

static bool arabi_mount_sibling_ro(const char *title_id,
                                   const char *tag,
                                   const char *src_dir,
                                   const char *mnt_dir,
                                   bool *created_out,
                                   bool *fsid_valid_out,
                                   fsid_t *fsid_out) {
  *created_out = (mkdir(mnt_dir, 0755) == 0);
  if (!*created_out && errno != EEXIST) {
    arabi_ov_log("[SHADOW] %s mkdir(%s) failed: errno=%d (%s)",
                 title_id, mnt_dir, errno, strerror(errno));
    arabi_ov_log_sync();
    return false;
  }
  arabi_ov_log("[SHADOW] %s mounting %s nullfs: %s -> %s (ro=1)",
               title_id, tag, src_dir, mnt_dir);
  arabi_ov_log_sync();
  int err = 0;
  if (try_nullfs_mount(src_dir, mnt_dir, true, &err) != 0) {
    arabi_ov_log("[SHADOW] %s %s nullfs mount failed: errno=%d (%s)",
                 title_id, tag, err, strerror(err));
    if (*created_out)
      (void)rmdir(mnt_dir);
    *created_out = false;
    arabi_ov_log_sync();
    return false;
  }
  *fsid_valid_out = false;
  memset(fsid_out, 0, sizeof(*fsid_out));
  struct statfs sfs;
  memset(&sfs, 0, sizeof(sfs));
  if (statfs(mnt_dir, &sfs) == 0 &&
      strcmp(sfs.f_fstypename, "nullfs") == 0 &&
      strcmp(sfs.f_mntonname, mnt_dir) == 0) {
    *fsid_out = sfs.f_fsid;
    *fsid_valid_out = true;
  }
  return true;
}

static void arabi_cleanup_shadow_siblings(const char *title_id,
                                          const char *sh_path,
                                          bool sh_created,
                                          const char *b0_path,
                                          const char *base_src,
                                          bool b0_mounted,
                                          bool b0_created,
                                          bool b0_fsid_valid,
                                          const fsid_t *b0_fsid,
                                          const char *a0_path,
                                          const char *afr_src,
                                          bool a0_mounted,
                                          bool a0_created,
                                          bool a0_fsid_valid,
                                          const fsid_t *a0_fsid,
                                          const char *p0_path,
                                          const char *patch_src,
                                          bool p0_mounted,
                                          bool p0_created,
                                          bool p0_fsid_valid,
                                          const fsid_t *p0_fsid,
                                          const char *reason) {
  if (sh_created && sh_path && sh_path[0] != '\0')
    (void)arabi_rm_sh_rf(sh_path, 0u);
  if (b0_mounted) {
    arabi_unmount_nullfs_tag(title_id, ".b0", b0_path, base_src,
                             b0_fsid_valid, b0_fsid, reason);
    if (b0_created && rmdir(b0_path) != 0 && errno != ENOENT) {
      arabi_ov_log("[UNMOUNT] %s rmdir(%s) errno=%d (%s)",
                   title_id, b0_path, errno, strerror(errno));
    }
  }
  if (a0_mounted) {
    arabi_unmount_nullfs_tag(title_id, ".a0", a0_path, afr_src,
                             a0_fsid_valid, a0_fsid, reason);
    if (a0_created && rmdir(a0_path) != 0 && errno != ENOENT) {
      arabi_ov_log("[UNMOUNT] %s rmdir(%s) errno=%d (%s)",
                   title_id, a0_path, errno, strerror(errno));
    }
  }
  if (p0_mounted) {
    arabi_unmount_nullfs_tag(title_id, ".p0", p0_path, patch_src,
                             p0_fsid_valid, p0_fsid, reason);
    if (p0_created && rmdir(p0_path) != 0 && errno != ENOENT) {
      arabi_ov_log("[UNMOUNT] %s rmdir(%s) errno=%d (%s)",
                   title_id, p0_path, errno, strerror(errno));
    }
  }
  arabi_ov_log_sync();
}

static bool arabi_activate_shadow_patch0_locked(arabi_session_t *s,
                                                const char *title_id,
                                                const char *app0_path,
                                                const char *upper_dir,
                                                const struct statfs *orig_sfs) {
  const char *raw_from = orig_sfs->f_mntfromname;
  if (strncmp(raw_from, "<above>:", 8u) != 0)
    return false;
  const char *patch_src = raw_from + 8u;
  if (strncmp(patch_src, "/mnt/sandbox/pfsmnt/", 20u) != 0)
    return false;
  const char *patch_tag = strstr(patch_src, "-patch0");
  if (!patch_tag)
    return false;

  /* Derive base_app0 by replacing "-patch0" with "-app0". */
  char base_src[MAX_PATH];
  size_t prefix_len = (size_t)(patch_tag - patch_src);
  int bn = snprintf(base_src, sizeof(base_src), "%.*s-app0%s",
                    (int)prefix_len, patch_src, patch_tag + 7u);
  if (bn <= 0 || (size_t)bn >= sizeof(base_src))
    return false;

  size_t app0_len = strlen(app0_path);
  if (app0_len < 6u || strcmp(app0_path + app0_len - 5u, "/app0") != 0)
    return false;

  struct stat patch_st, base_st;
  if (stat(patch_src, &patch_st) != 0 || !S_ISDIR(patch_st.st_mode)) {
    arabi_ov_log("[SHADOW] %s patch0 source unavailable: %s errno=%d",
                 title_id, patch_src, errno);
    arabi_ov_log_sync();
    return false;
  }
  if (stat(base_src, &base_st) != 0 || !S_ISDIR(base_st.st_mode)) {
    arabi_ov_log("[SHADOW] %s base_app0 source unavailable: %s errno=%d (%s)",
                 title_id, base_src, errno, strerror(errno));
    arabi_ov_log_sync();
    return false;
  }

  char sandbox_root[MAX_PATH];
  char p0_path[MAX_PATH];
  char a0_path[MAX_PATH];
  char b0_path[MAX_PATH];
  char sh_path[MAX_PATH];
  int srn = snprintf(sandbox_root, sizeof(sandbox_root), "%.*s",
                     (int)(app0_len - 5u), app0_path);
  int pn = snprintf(p0_path, sizeof(p0_path), "%s/.p0", sandbox_root);
  int an = snprintf(a0_path, sizeof(a0_path), "%s/.a0", sandbox_root);
  int bpn = snprintf(b0_path, sizeof(b0_path), "%s/.b0", sandbox_root);
  int sn = snprintf(sh_path, sizeof(sh_path), "%s/.sh", sandbox_root);
  if (srn <= 0 || (size_t)srn >= sizeof(sandbox_root) ||
      pn <= 0 || (size_t)pn >= sizeof(p0_path) ||
      an <= 0 || (size_t)an >= sizeof(a0_path) ||
      bpn <= 0 || (size_t)bpn >= sizeof(b0_path) ||
      sn <= 0 || (size_t)sn >= sizeof(sh_path))
    return false;

  struct statfs sb_fs;
  memset(&sb_fs, 0, sizeof(sb_fs));
  if (statfs(sandbox_root, &sb_fs) == 0) {
    arabi_ov_log("[SHADOW] %s sandbox=%s fs=%s from=%s flags=0x%llx",
                 title_id, sandbox_root, sb_fs.f_fstypename,
                 sb_fs.f_mntfromname, (unsigned long long)sb_fs.f_flags);
  } else {
    arabi_ov_log("[SHADOW] %s statfs(%s) failed: errno=%d (%s)",
                 title_id, sandbox_root, errno, strerror(errno));
  }
  arabi_ov_log_sync();

  /* Step 1: Mount .p0, .a0, and .b0 as sibling read-only nullfs mounts. */
  bool p0_created = false, p0_fsid_valid = false;
  bool a0_created = false, a0_fsid_valid = false;
  bool b0_created = false, b0_fsid_valid = false;
  fsid_t p0_fsid, a0_fsid, b0_fsid;
  memset(&p0_fsid, 0, sizeof(p0_fsid));
  memset(&a0_fsid, 0, sizeof(a0_fsid));
  memset(&b0_fsid, 0, sizeof(b0_fsid));

  if (!arabi_mount_sibling_ro(title_id, ".p0", patch_src, p0_path,
                              &p0_created, &p0_fsid_valid, &p0_fsid)) {
    return false;
  }
  if (!arabi_mount_sibling_ro(title_id, ".a0", upper_dir, a0_path,
                              &a0_created, &a0_fsid_valid, &a0_fsid)) {
    arabi_cleanup_shadow_siblings(title_id, NULL, false,
                                  b0_path, base_src, false, false, false, &b0_fsid,
                                  a0_path, upper_dir, false, false, false, &a0_fsid,
                                  p0_path, patch_src, true, p0_created, p0_fsid_valid, &p0_fsid,
                                  "a0 mount fail");
    return false;
  }
  if (!arabi_mount_sibling_ro(title_id, ".b0", base_src, b0_path,
                              &b0_created, &b0_fsid_valid, &b0_fsid)) {
    arabi_cleanup_shadow_siblings(title_id, NULL, false,
                                  b0_path, base_src, false, false, false, &b0_fsid,
                                  a0_path, upper_dir, true, a0_created, a0_fsid_valid, &a0_fsid,
                                  p0_path, patch_src, true, p0_created, p0_fsid_valid, &p0_fsid,
                                  "b0 mount fail");
    return false;
  }

  /* Step 2: Rebuild /.sh with 3 layers: .a0 (real dirs + symlinks),
   * .p0 (real dirs + non-overridden symlinks), then .b0 (whole-dir symlinks
   * for untouched dirs + missing files inside touched dirs). */
  (void)arabi_rm_sh_rf(sh_path, 0u);
  bool sh_created = (mkdir(sh_path, 0755) == 0);
  if (!sh_created && errno != EEXIST) {
    arabi_ov_log("[SHADOW] %s mkdir(%s) failed: errno=%d (%s)",
                 title_id, sh_path, errno, strerror(errno));
    arabi_cleanup_shadow_siblings(title_id, NULL, false,
                                  b0_path, base_src, true, b0_created, b0_fsid_valid, &b0_fsid,
                                  a0_path, upper_dir, true, a0_created, a0_fsid_valid, &a0_fsid,
                                  p0_path, patch_src, true, p0_created, p0_fsid_valid, &p0_fsid,
                                  "sh mkdir fail");
    return false;
  }

  size_t afr_links = 0, patch_links = 0, base_dir_links = 0, base_file_links = 0;
  size_t patch_overridden = 0, base_overridden = 0;
  bool patch_has_eboot = false, patch_has_prx = false;
  bool built_ok =
      arabi_shadow_link_sibling(title_id, ".a0", a0_path, sh_path,
                                "", 0u, true, false, false,
                                &afr_links, NULL, NULL, NULL, NULL) &&
      arabi_shadow_link_sibling(title_id, ".p0", p0_path, sh_path,
                                "", 0u, false, true, false,
                                &patch_links, NULL, &patch_overridden,
                                &patch_has_eboot, &patch_has_prx) &&
      arabi_shadow_link_sibling(title_id, ".b0", b0_path, sh_path,
                                "", 0u, false, true, true,
                                &base_file_links, &base_dir_links,
                                &base_overridden, NULL, NULL);
  arabi_ov_log("[SHADOW] %s built=%d afr=%zu p0=%zu b0_dirs=%zu b0_files=%zu ov_p0=%zu ov_b0=%zu p0_eboot=%d p0_prx=%d",
               title_id, built_ok ? 1 : 0, afr_links, patch_links,
               base_dir_links, base_file_links,
               patch_overridden, base_overridden,
               patch_has_eboot ? 1 : 0, patch_has_prx ? 1 : 0);
  arabi_ov_log_sync();

  if (!built_ok || afr_links == 0) {
    arabi_cleanup_shadow_siblings(title_id, sh_path, sh_created,
                                  b0_path, base_src, true, b0_created, b0_fsid_valid, &b0_fsid,
                                  a0_path, upper_dir, true, a0_created, a0_fsid_valid, &a0_fsid,
                                  p0_path, patch_src, true, p0_created, p0_fsid_valid, &p0_fsid,
                                  "sh build fail");
    return false;
  }

  /* Step 3: Mount nullfs(/.sh) DIRECTLY over app0 (NO unmount(app0), NO nested unionfs). */
  arabi_ov_log("[SHADOW] %s mounting .sh nullfs over app0 (no unmount): %s -> %s (ro=1)",
               title_id, sh_path, app0_path);
  arabi_ov_log_sync();
  int nm_err = 0;
  if (try_nullfs_mount(sh_path, app0_path, true, &nm_err) != 0) {
    arabi_ov_log("[SHADOW] %s SAFE SKIP: nullfs(.sh -> app0) failed: errno=%d (%s)",
                 title_id, nm_err, strerror(nm_err));
    arabi_cleanup_shadow_siblings(title_id, sh_path, sh_created,
                                  b0_path, base_src, true, b0_created, b0_fsid_valid, &b0_fsid,
                                  a0_path, upper_dir, true, a0_created, a0_fsid_valid, &a0_fsid,
                                  p0_path, patch_src, true, p0_created, p0_fsid_valid, &p0_fsid,
                                  "app0 nullfs fail");
    return false;
  }

  /* Record full session state for strict LIFO teardown at NOTE_EXIT. */
  memset(s, 0, sizeof(*s));
  s->active = true;
  s->mode = ARABI_MODE_UNIONFS_SHADOW;
  (void)strlcpy(s->title_id, title_id, sizeof(s->title_id));
  (void)strlcpy(s->mount_point, app0_path, sizeof(s->mount_point));
  (void)strlcpy(s->upper_dir, sh_path, sizeof(s->upper_dir));
  (void)strlcpy(s->afr_src, upper_dir, sizeof(s->afr_src));
  (void)strlcpy(s->a0_mount_point, a0_path, sizeof(s->a0_mount_point));
  s->a0_created_dir = a0_created;
  s->a0_fsid = a0_fsid;
  s->a0_fsid_valid = a0_fsid_valid;
  (void)strlcpy(s->orig_patch_from, patch_src, sizeof(s->orig_patch_from));
  (void)strlcpy(s->p0_mount_point, p0_path, sizeof(s->p0_mount_point));
  s->p0_created_dir = p0_created;
  s->p0_fsid = p0_fsid;
  s->p0_fsid_valid = p0_fsid_valid;
  (void)strlcpy(s->base_src, base_src, sizeof(s->base_src));
  (void)strlcpy(s->b0_mount_point, b0_path, sizeof(s->b0_mount_point));
  s->b0_created_dir = b0_created;
  s->b0_fsid = b0_fsid;
  s->b0_fsid_valid = b0_fsid_valid;
  s->sh_created_dir = sh_created;

  struct statfs post_fs;
  memset(&post_fs, 0, sizeof(post_fs));
  if (statfs(app0_path, &post_fs) == 0 &&
      strcmp(post_fs.f_fstypename, "nullfs") == 0 &&
      strcmp(post_fs.f_mntonname, app0_path) == 0 &&
      strcmp(post_fs.f_mntfromname, sh_path) == 0) {
    s->unionfs_fsid = post_fs.f_fsid;
    s->unionfs_fsid_valid = true;
  }
  arabi_ov_log("[ACTIVATE] %s SHADOW NULLFS OK: %s -> %s (a0=%s p0=%s b0=%s flags=0x%llx)",
               title_id, sh_path, app0_path, a0_path, p0_path, b0_path,
               (unsigned long long)post_fs.f_flags);
  arabi_ov_log_sync();
  return true;
}

static bool arabi_activate_ppsa_nsfs_locked(arabi_session_t *s,
                                            const char *title_id,
                                            const char *app0_path,
                                            const char *upper_dir,
                                            const struct stat *app0_st,
                                            const struct statfs *sfs) {
  int nsfd = open(ARABI_NSFS_DEV, O_RDWR);
  if (nsfd < 0) {
    arabi_ov_log("[ACTIVATE] %s open(%s) failed: errno=%d (%s)",
                 title_id, ARABI_NSFS_DEV, errno, strerror(errno));
    return false;
  }
  memset(s, 0, sizeof(*s));
  s->active = true;
  s->mode = ARABI_MODE_NSFS;
  s->nsfs_dev = app0_st->st_dev;
  memcpy(&s->nsfs_fsid, &sfs->f_fsid, sizeof(s->nsfs_fsid));
  (void)strlcpy(s->title_id, title_id, sizeof(s->title_id));
  (void)strlcpy(s->mount_point, app0_path, sizeof(s->mount_point));
  (void)strlcpy(s->upper_dir, upper_dir, sizeof(s->upper_dir));
  bool ok = arabi_nsfs_walk(nsfd, s, upper_dir, app0_path, 0u);
  int nerr = errno;
  close(nsfd);
  if (!ok || s->redir_count == 0) {
    arabi_nsfs_cleanup(s, ok ? "empty" : "rollback");
    memset(s, 0, sizeof(*s));
    if (!ok)
      arabi_ov_log("[ACTIVATE] %s NSFS redirect failed: errno=%d (%s)",
                   title_id, nerr, strerror(nerr));
    return false;
  }
  arabi_ov_log("[ACTIVATE] %s NSFS OK (app0 untouched): %zu redirect(s)",
               title_id, s->redir_count);
  return true;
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
  bool is_ps5_title = (strncmp(title_id, "PPSA", 4u) == 0);
  arabi_ov_log("[ACTIVATE] %s app0=%s fs=%s from=%s flags=0x%llx ro=%d upper=%s",
               title_id, app0_path, sfs.f_fstypename, sfs.f_mntfromname,
               (unsigned long long)sfs.f_flags, read_only ? 1 : 0, upper_dir);
  arabi_ov_log_sync();

  pthread_mutex_lock(&g_ov_mutex);
  if (!is_ps5_title && arabi_is_our_unionfs_top(&sfs, app0_path, upper_dir)) {
    pthread_mutex_unlock(&g_ov_mutex);
    return;
  }

  arabi_session_t *s = arabi_alloc_session_locked(title_id, app0_path);
  if (!s || s->active) {
    pthread_mutex_unlock(&g_ov_mutex);
    return;
  }

  /* Universal Rule 1 (by filesystem type, for ALL CUSA and PPSA titles):
   * NEVER call nmount("unionfs") on top of nsfs. Use /dev/nsfsctl directly. */
  if (strcmp(sfs.f_fstypename, "nsfs") == 0) {
    bool ok = arabi_activate_ppsa_nsfs_locked(s, title_id, app0_path,
                                              upper_dir, &app0_st, &sfs);
    pthread_mutex_unlock(&g_ov_mutex);
    arabi_ov_log_sync();
    if (ok)
      arabi_ov_notify("Arabi Overlay: %s active (NSFS)", title_id);
    return;
  }

  /* Universal Rule 2 (by filesystem type, for ALL CUSA and PPSA titles):
   * NEVER stack unionfs on top of unionfs (instant FreeBSD kernel panic).
   * For patched PS4 games (app0 = unionfs <above>:/mnt/sandbox/pfsmnt/<TID>-patch0),
   * unify arabi_afr + patch0 inside /user/data/arabi_shadow/<TID> with relative
   * ../.p0/ symlinks and real dirs, swap patch0 cleanly, and restore on exit. */
  if (strcmp(sfs.f_fstypename, "unionfs") == 0) {
    if (!is_ps5_title &&
        strncmp(sfs.f_mntfromname, "<above>:/mnt/sandbox/pfsmnt/", 28u) == 0 &&
        strstr(sfs.f_mntfromname, "-patch0") != NULL) {
      bool ok = arabi_activate_shadow_patch0_locked(s, title_id, app0_path,
                                                    upper_dir, &sfs);
      pthread_mutex_unlock(&g_ov_mutex);
      arabi_ov_log_sync();
      if (ok)
        arabi_ov_notify("Arabi Overlay: %s active (PATCH+AFR)", title_id);
      else
        arabi_ov_notify("Arabi Overlay: %s skipped\n(shadow patch0 failed)",
                        title_id);
      return;
    }
    pthread_mutex_unlock(&g_ov_mutex);
    arabi_ov_log("[ACTIVATE] %s SAFE SKIP: app0 is already unionfs (from=%s flags=0x%llx); refusing nested unionfs",
                 title_id, sfs.f_mntfromname, (unsigned long long)sfs.f_flags);
    arabi_ov_log_sync();
    arabi_ov_notify("Arabi Overlay: %s skipped\n(app0 already unionfs)",
                    title_id);
    return;
  }

  /* Universal Rule 3: PS5 (PPSA) non-nsfs titles (dump/disc) -> surgical
   * subdirectory unionfs only so /app0 and .prx modules stay on native fs. */
  if (is_ps5_title) {
    memset(s, 0, sizeof(*s));
    s->active = true;
    s->mode = ARABI_MODE_UNIONFS_SUB;
    (void)strlcpy(s->title_id, title_id, sizeof(s->title_id));
    (void)strlcpy(s->mount_point, app0_path, sizeof(s->mount_point));
    (void)strlcpy(s->upper_dir, upper_dir, sizeof(s->upper_dir));

    char src_buf[MAX_PATH];
    char dst_buf[MAX_PATH];
    (void)strlcpy(src_buf, upper_dir, sizeof(src_buf));
    (void)strlcpy(dst_buf, app0_path, sizeof(dst_buf));
    arabi_mount_ppsa_subdirs(s, src_buf, strlen(src_buf),
                             dst_buf, strlen(dst_buf), 0u);
    size_t mounted = s->submount_count;
    if (mounted == 0) {
      memset(s, 0, sizeof(*s));
      pthread_mutex_unlock(&g_ov_mutex);
      arabi_ov_log("[ACTIVATE] %s PPSA surgical sub-unionfs mounted 0 dirs (app0 left untouched)",
                   title_id);
      arabi_ov_log_sync();
      return;
    }
    pthread_mutex_unlock(&g_ov_mutex);
    arabi_ov_log("[ACTIVATE] %s PPSA surgical sub-unionfs OK: %zu dir(s)",
                 title_id, mounted);
    arabi_ov_log_sync();
    arabi_ov_notify("Arabi Overlay: %s active", title_id);
    return;
  }

  /* PS4 (CUSA) non-nsfs, non-unionfs (e.g., nullfs): proven direct unionfs. */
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
    arabi_ov_log_sync();
    arabi_ov_notify("Arabi Overlay: %s active", title_id);
    return;
  }

  arabi_ov_log("[ACTIVATE] %s unionfs(app0) failed: errno=%d (%s) lower_fs=%s",
               title_id, nm_err, strerror(nm_err), sfs.f_fstypename);
  arabi_ov_log_sync();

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
      if (strcmp(sys_sfs.f_fstypename, "unionfs") == 0 ||
          strcmp(sys_sfs.f_fstypename, "nsfs") == 0) {
        arabi_ov_log("[ACTIVATE] %s SAFE SKIP mount.lnk fallback on %s (fs=%s from=%s flags=0x%llx)",
                     title_id, sys_ex, sys_sfs.f_fstypename,
                     sys_sfs.f_mntfromname,
                     (unsigned long long)sys_sfs.f_flags);
        arabi_ov_log_sync();
        pthread_mutex_unlock(&g_ov_mutex);
        return;
      }
      bool sys_ro = ((sys_sfs.f_flags & MNT_RDONLY) != 0);
      arabi_ov_log("[ACTIVATE] %s trying mount.lnk fallback on %s (fs=%s from=%s ro=%d)",
                   title_id, sys_ex, sys_sfs.f_fstypename,
                   sys_sfs.f_mntfromname, sys_ro ? 1 : 0);
      arabi_ov_log_sync();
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
                      : (pick->mode == ARABI_MODE_UNIONFS_SUB
                             ? "unionfs_sub"
                             : (pick->mode == ARABI_MODE_UNIONFS_SHADOW
                                    ? "unionfs_shadow"
                                    : (pick->mode == ARABI_MODE_NSFS
                                           ? "nsfs"
                                           : "none"))),
                  sizeof(out->mode));
  }
  pthread_mutex_unlock(&g_ov_mutex);
}
