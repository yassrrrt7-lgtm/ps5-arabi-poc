/*
 * app0_overlay_probe.c — Safe Userland-Only unionfs Probe for PS5 FW 5.50
 *
 * SAFETY GUARANTEES:
 *  1. 100% Userland only — ZERO kernel code, ZERO kernel writes/reads.
 *  2. NEVER touches /mnt/sandbox/pfsmnt/.
 *  3. Performs at most ONE nmount("unionfs") call matching ShadowMountPlus
 *     options (copymode=transparent, noatime, fnodup, MNT_RDONLY if lower RO),
 *     verifies the target file, and immediately unmount()s ONLY our own
 *     unionfs layer before exiting.
 *  4. Writes identical output to stdout and /user/data/app0_overlay_probe.log.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define TARGET_TITLE_ID    "CUSA08519"
#define SANDBOX_ROOT       "/mnt/sandbox"
#define UPPER_DIR          "/user/data/arabi_afr/" TARGET_TITLE_ID
#define TEST_REL_PATH      "ps4/data/lang/american_rel.rpf"
#define EXPECTED_FILE_SIZE 12554933LL
#define NSFS_DEV_PATH      "/dev/nsfsctl"
#define LOG_PATH           "/user/data/app0_overlay_probe.log"
#define MAX_PATH_LEN       1024
#define MAX_UNMOUNT_TRIES  10

#define IOVEC_ENTRY(x)                                                        \
    {                                                                         \
        (void *)(uintptr_t)(x),                                               \
        ((const char *)(x) == NULL ? 0u : (size_t)(strlen((const char *)(x)) + 1u)) \
    }
#define IOVEC_SIZE(x) (sizeof(x) / sizeof(struct iovec))

typedef struct {
    char unused[45];
    char message[3075];
} probe_notify_req_t;

#ifdef __PROSPERO__
int sceKernelSendNotificationRequest(int device, probe_notify_req_t *req,
                                     size_t size, int blocking);
#else
static inline int sceKernelSendNotificationRequest(int device,
                                                   probe_notify_req_t *req,
                                                   size_t size,
                                                   int blocking) {
    (void)device;
    (void)req;
    (void)size;
    (void)blocking;
    return 0;
}
#endif

static FILE *g_log_fp = NULL;

static void probe_log(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    fflush(stdout);

    if (g_log_fp) {
        va_start(args, fmt);
        vfprintf(g_log_fp, fmt, args);
        va_end(args);
        fprintf(g_log_fp, "\n");
        fflush(g_log_fp);
    }
}

static void probe_notify(const char *fmt, ...) {
    probe_notify_req_t req;
    memset(&req, 0, sizeof(req));
    va_list args;
    va_start(args, fmt);
    vsnprintf(req.message, sizeof(req.message) - 1u, fmt, args);
    va_end(args);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void dump_statfs(const char *label, const struct statfs *sfs) {
    probe_log("[%s] f_fstypename  = \"%s\"", label, sfs->f_fstypename);
    probe_log("[%s] f_mntfromname = \"%s\"", label, sfs->f_mntfromname);
    probe_log("[%s] f_mntonname   = \"%s\"", label, sfs->f_mntonname);
    probe_log("[%s] f_flags       = 0x%llx (MNT_RDONLY=%d)",
              label,
              (unsigned long long)sfs->f_flags,
              (sfs->f_flags & MNT_RDONLY) != 0 ? 1 : 0);
    probe_log("[%s] f_type=0x%x f_owner=%lu f_bsize=%llu f_iosize=%llu",
              label,
              (unsigned int)sfs->f_type,
              (unsigned long)sfs->f_owner,
              (unsigned long long)sfs->f_bsize,
              (unsigned long long)sfs->f_iosize);
}

static void dump_stat(const char *label, const char *path) {
    struct stat st;
    errno = 0;
    if (stat(path, &st) != 0) {
        int e = errno;
        probe_log("[%s] stat(\"%s\") FAILED: errno=%d (%s)",
                  label, path, e, strerror(e));
        return;
    }
    probe_log("[%s] stat(\"%s\"): mode=0%o isdir=%d isreg=%d size=%lld "
              "uid=%lu gid=%lu dev=0x%llx ino=0x%llx",
              label,
              path,
              (unsigned int)st.st_mode,
              S_ISDIR(st.st_mode) ? 1 : 0,
              S_ISREG(st.st_mode) ? 1 : 0,
              (long long)st.st_size,
              (unsigned long)st.st_uid,
              (unsigned long)st.st_gid,
              (unsigned long long)st.st_dev,
              (unsigned long long)st.st_ino);
}

static bool matches_title_sandbox(const char *name, const char *title_id) {
    if (strcmp(name, "pfsmnt") == 0 || name[0] == '.')
        return false;
    size_t tlen = strlen(title_id);
    if (strncmp(name, title_id, tlen) != 0)
        return false;
    if (name[tlen] != '_')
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
        int e = errno;
        probe_log("[SANDBOX] opendir(\"%s\") FAILED: errno=%d (%s)",
                  SANDBOX_ROOT, e, strerror(e));
        return false;
    }

    int matches = 0;
    struct dirent *entry;
    for (;;) {
        errno = 0;
        entry = readdir(dir);
        if (!entry) {
            if (errno != 0) {
                int e = errno;
                probe_log("[SANDBOX] readdir FAILED: errno=%d (%s)",
                          e, strerror(e));
            }
            break;
        }
        /* Strictly skip pfsmnt and non-matching entries */
        if (!matches_title_sandbox(entry->d_name, title_id))
            continue;

        char candidate[MAX_PATH_LEN];
        int written = snprintf(candidate, sizeof(candidate), "%s/%s/app0",
                               SANDBOX_ROOT, entry->d_name);
        if (written <= 0 || (size_t)written >= sizeof(candidate))
            continue;

        struct stat st;
        if (stat(candidate, &st) != 0) {
            int e = errno;
            probe_log("[SANDBOX] candidate \"%s\" stat FAILED: errno=%d (%s)",
                      candidate, e, strerror(e));
            continue;
        }
        if (!S_ISDIR(st.st_mode)) {
            probe_log("[SANDBOX] candidate \"%s\" is not a directory", candidate);
            continue;
        }

        probe_log("[SANDBOX] MATCH[%d]: %s", matches, candidate);
        if (matches == 0) {
            strncpy(out_path, candidate, MAX_PATH_LEN - 1u);
            out_path[MAX_PATH_LEN - 1u] = '\0';
        }
        matches++;
    }
    closedir(dir);

    if (matches == 0) {
        probe_log("[SANDBOX] No active %s_*/app0 found (is %s running?)",
                  title_id, title_id);
        return false;
    }
    if (matches > 1) {
        probe_log("[SANDBOX] WARNING: %d matching sandboxes found; using first: %s",
                  matches, out_path);
    }
    return true;
}

static void check_nsfsctl(void) {
    struct stat st;
    errno = 0;
    if (stat(NSFS_DEV_PATH, &st) != 0) {
        int e = errno;
        probe_log("[NSFS] stat(\"%s\") FAILED: errno=%d (%s)",
                  NSFS_DEV_PATH, e, strerror(e));
        return;
    }
    probe_log("[NSFS] EXISTS: mode=0%o rdev=0x%llx",
              (unsigned int)st.st_mode, (unsigned long long)st.st_rdev);

    errno = 0;
    int fd = open(NSFS_DEV_PATH, O_RDWR);
    if (fd >= 0) {
        probe_log("[NSFS] open(O_RDWR) OK: fd=%d (closing without ioctl)", fd);
        close(fd);
        return;
    }
    int e_rw = errno;
    probe_log("[NSFS] open(O_RDWR) FAILED: errno=%d (%s)", e_rw, strerror(e_rw));

    errno = 0;
    fd = open(NSFS_DEV_PATH, O_RDONLY);
    if (fd >= 0) {
        probe_log("[NSFS] open(O_RDONLY) OK: fd=%d (closing without ioctl)", fd);
        close(fd);
    } else {
        int e_ro = errno;
        probe_log("[NSFS] open(O_RDONLY) FAILED: errno=%d (%s)",
                  e_ro, strerror(e_ro));
    }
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

int main(void) {
    g_log_fp = fopen(LOG_PATH, "w");

    probe_log("=== app0_overlay_probe (userland-only) ===");
    probe_log("[INFO] target=%s upper=%s test_file=%s expected_size=%lld",
              TARGET_TITLE_ID, UPPER_DIR, TEST_REL_PATH, EXPECTED_FILE_SIZE);
    probe_log("[INFO] pid=%ld uid=%lu euid=%lu gid=%lu egid=%lu",
              (long)getpid(),
              (unsigned long)getuid(),
              (unsigned long)geteuid(),
              (unsigned long)getgid(),
              (unsigned long)getegid());
    probe_log("[INFO] log_path=%s (open=%s)",
              LOG_PATH, g_log_fp ? "OK" : "FAILED");

    /* 1. Check upper directory and test file existence BEFORE touching app0 */
    dump_stat("UPPER_DIR", UPPER_DIR);
    char upper_test_file[MAX_PATH_LEN];
    snprintf(upper_test_file, sizeof(upper_test_file), "%s/%s",
             UPPER_DIR, TEST_REL_PATH);
    dump_stat("UPPER_FILE", upper_test_file);

    /* 2. Check /dev/nsfsctl existence and openability (no ioctls!) */
    check_nsfsctl();

    /* 3. Find active /mnt/sandbox/CUSA08519_<digits>/app0 (never touching pfsmnt) */
    char app0_path[MAX_PATH_LEN];
    if (!find_active_app0(TARGET_TITLE_ID, app0_path)) {
        probe_log("[RESULT] ABORTED: active sandbox app0 not found");
        probe_notify("app0_overlay_probe:\nNo active %s app0.\nLaunch game first!",
                     TARGET_TITLE_ID);
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    probe_log("[APP0] active_path = %s", app0_path);
    dump_stat("APP0_PRE_STAT", app0_path);

    /* 4. statfs() on app0 BEFORE mount */
    struct statfs pre_sfs;
    memset(&pre_sfs, 0, sizeof(pre_sfs));
    errno = 0;
    if (statfs(app0_path, &pre_sfs) != 0) {
        int e = errno;
        probe_log("[APP0_PRE_STATFS] statfs(\"%s\") FAILED: errno=%d (%s)",
                  app0_path, e, strerror(e));
        probe_notify("app0_overlay_probe:\nstatfs failed: %d (%s)",
                     e, strerror(e));
        if (g_log_fp) fclose(g_log_fp);
        return 2;
    }
    dump_statfs("APP0_PRE_STATFS", &pre_sfs);
    bool exact_mount = (strcmp(pre_sfs.f_mntonname, app0_path) == 0);
    bool mount_read_only = ((pre_sfs.f_flags & MNT_RDONLY) != 0);
    probe_log("[APP0_PRE_STATFS] exact_mntonname_match=%d mount_read_only=%d",
              exact_mount ? 1 : 0, mount_read_only ? 1 : 0);

    char app0_test_file[MAX_PATH_LEN];
    snprintf(app0_test_file, sizeof(app0_test_file), "%s/%s",
             app0_path, TEST_REL_PATH);
    dump_stat("APP0_FILE_PRE", app0_test_file);

    /* Skip if upper directory does not exist (avoid confusing ENOENT) */
    struct stat upper_st;
    if (stat(UPPER_DIR, &upper_st) != 0 || !S_ISDIR(upper_st.st_mode)) {
        probe_log("[NMOUNT] SKIPPED: upper dir missing or not a dir: %s",
                  UPPER_DIR);
        probe_log("[RESULT] INCONCLUSIVE (create %s first)", UPPER_DIR);
        probe_notify("app0_overlay_probe:\nUpper dir missing:\n%s", UPPER_DIR);
        if (g_log_fp) fclose(g_log_fp);
        return 3;
    }

    /* Safety: if our exact unionfs is already mounted, don't double-mount */
    if (is_our_unionfs_top(&pre_sfs, app0_path, UPPER_DIR)) {
        probe_log("[NMOUNT] SKIPPED: %s is already unionfs-mounted on %s",
                  UPPER_DIR, app0_path);
        probe_notify("app0_overlay_probe:\nAlready unionfs mounted!\nSee %s",
                     LOG_PATH);
        if (g_log_fp) fclose(g_log_fp);
        return 0;
    }

    /* 5. Single nmount("unionfs") with exact ShadowMountPlus options */
    struct iovec overlay_iov[] = {
        IOVEC_ENTRY("fstype"),   IOVEC_ENTRY("unionfs"),
        IOVEC_ENTRY("from"),     IOVEC_ENTRY(UPPER_DIR),
        IOVEC_ENTRY("fspath"),   IOVEC_ENTRY(app0_path),
        IOVEC_ENTRY("copymode"), IOVEC_ENTRY("transparent"),
        IOVEC_ENTRY("noatime"),  IOVEC_ENTRY(NULL),
        IOVEC_ENTRY("fnodup"),   IOVEC_ENTRY(NULL),
    };
    int overlay_flags = mount_read_only ? (int)MNT_RDONLY : 0;

    probe_log("[NMOUNT] calling nmount(unionfs, from=%s, fspath=%s, "
              "opts=copymode:transparent,noatime,fnodup, flags=0x%x) ...",
              UPPER_DIR, app0_path, (unsigned int)overlay_flags);

    errno = 0;
    int rc = nmount(overlay_iov, (unsigned int)IOVEC_SIZE(overlay_iov),
                    overlay_flags);
    int nm_errno = errno;
    if (rc != 0) {
        probe_log("[NMOUNT] FAILED: rc=%d errno=%d (%s)",
                  rc, nm_errno, strerror(nm_errno));
        probe_log("[RESULT] UNIONFS_REJECTED rc=%d errno=%d (%s) lower_fs=%s",
                  rc, nm_errno, strerror(nm_errno), pre_sfs.f_fstypename);
        probe_notify("app0_overlay_probe:\nunionfs FAILED!\nerrno=%d (%s)\nfs=%s",
                     nm_errno, strerror(nm_errno), pre_sfs.f_fstypename);
        if (g_log_fp) fclose(g_log_fp);
        return 0;
    }

    probe_log("[NMOUNT] SUCCESS: rc=0 !");

    /* 6. Post-mount statfs() and test file verification */
    struct statfs post_sfs;
    memset(&post_sfs, 0, sizeof(post_sfs));
    errno = 0;
    bool post_sfs_ok = (statfs(app0_path, &post_sfs) == 0);
    if (post_sfs_ok) {
        dump_statfs("APP0_POST_STATFS", &post_sfs);
    } else {
        int e = errno;
        probe_log("[APP0_POST_STATFS] FAILED: errno=%d (%s)", e, strerror(e));
    }

    struct stat file_st;
    memset(&file_st, 0, sizeof(file_st));
    errno = 0;
    bool file_found = false;
    bool size_match = false;
    if (stat(app0_test_file, &file_st) != 0) {
        int e = errno;
        probe_log("[APP0_FILE_POST] stat(\"%s\") FAILED: errno=%d (%s)",
                  app0_test_file, e, strerror(e));
    } else {
        file_found = true;
        size_match = ((long long)file_st.st_size == EXPECTED_FILE_SIZE);
        probe_log("[APP0_FILE_POST] stat(\"%s\"): mode=0%o isreg=%d size=%lld "
                  "expected=%lld match=%s dev=0x%llx ino=0x%llx",
                  app0_test_file,
                  (unsigned int)file_st.st_mode,
                  S_ISREG(file_st.st_mode) ? 1 : 0,
                  (long long)file_st.st_size,
                  EXPECTED_FILE_SIZE,
                  size_match ? "YES" : "NO",
                  (unsigned long long)file_st.st_dev,
                  (unsigned long long)file_st.st_ino);
    }

    /* 7. Immediately unmount ONLY our verified unionfs layer */
    if (!post_sfs_ok || !is_our_unionfs_top(&post_sfs, app0_path, UPPER_DIR)) {
        probe_log("[UNMOUNT] SKIPPED for safety: top mount did not match our "
                  "unionfs layer (fs=%s from=%s on=%s)",
                  post_sfs_ok ? post_sfs.f_fstypename : "?",
                  post_sfs_ok ? post_sfs.f_mntfromname : "?",
                  post_sfs_ok ? post_sfs.f_mntonname : "?");
        if (g_log_fp) fclose(g_log_fp);
        return 4;
    }

    int um_rc = -1;
    int um_errno = 0;
    for (int attempt = 1; attempt <= MAX_UNMOUNT_TRIES; ++attempt) {
        errno = 0;
        um_rc = unmount(app0_path, 0);
        um_errno = errno;
        if (um_rc == 0) {
            probe_log("[UNMOUNT] SUCCESS on attempt %d: %s restored",
                      attempt, app0_path);
            break;
        }
        probe_log("[UNMOUNT] attempt %d FAILED: rc=%d errno=%d (%s)",
                  attempt, um_rc, um_errno, strerror(um_errno));
        if (um_errno != EBUSY)
            break;
        usleep(100000);
    }

    /* 8. Confirm final state after unmount */
    struct statfs final_sfs;
    memset(&final_sfs, 0, sizeof(final_sfs));
    errno = 0;
    if (statfs(app0_path, &final_sfs) == 0) {
        dump_statfs("APP0_AFTER_UNMOUNT", &final_sfs);
    } else {
        int e = errno;
        probe_log("[APP0_AFTER_UNMOUNT] statfs FAILED: errno=%d (%s)",
                  e, strerror(e));
    }

    probe_log("[RESULT] UNIONFS_ACCEPTED file_found=%d size_match=%d "
              "unmount_rc=%d lower_fs=%s",
              file_found ? 1 : 0,
              size_match ? 1 : 0,
              um_rc,
              pre_sfs.f_fstypename);
    probe_notify("app0_overlay_probe:\nunionfs OK! size_match=%s\nunmount=%s\n%s",
                 size_match ? "YES" : "NO",
                 um_rc == 0 ? "OK" : "ERR",
                 LOG_PATH);

    if (g_log_fp) fclose(g_log_fp);
    return 0;
}
