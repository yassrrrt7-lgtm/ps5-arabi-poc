/*
 * sm_arabi_self_update.c — Self-Update & Offline Auto-Chain for
 * shadowmount_arabi_hub.elf (PS5 FW 5.50).
 *
 * Uses strictly isolated paths under /user/data/ and /system_tmp/ so it never
 * collides with legacy arabi_hub files.
 */

#include "sm_platform.h"

#include <arpa/inet.h>
#include <bearssl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "sm_arabi_self_update.h"

#ifndef SM_ARABI_SELF_REV
#define SM_ARABI_SELF_REV 1
#endif
#ifndef SM_ARABI_SELF_GIT
#define SM_ARABI_SELF_GIT "unknown"
#endif

#define SM_SELF_STR_H_(x) #x
#define SM_SELF_STR_(x)   SM_SELF_STR_H_(x)

static const char k_self_build_tag[] __attribute__((used, retain)) =
    "SM_ARABI_SELF_TAG:" SM_SELF_STR_(SM_ARABI_SELF_REV) ":" SM_ARABI_SELF_GIT ";";
static const char *volatile g_self_build_tag_ref __attribute__((used)) =
    k_self_build_tag;

#define SM_ARABI_MIN_ELF_SIZE    (64LL * 1024)
#define SM_ARABI_MAX_ELF_SIZE    (16LL * 1024 * 1024)
#define SM_ARABI_ELFLDR_PORT     9021
#define SM_ARABI_MAX_CHAIN_TRIES 2
#define SM_ARABI_TAG_NEEDLE      "SM_ARABI_SELF_TAG:"

static atomic_bool g_reload_pending = false;

int sm_arabi_self_update_rev(void) {
  return SM_ARABI_SELF_REV;
}

const char *sm_arabi_self_update_git(void) {
  return SM_ARABI_SELF_GIT;
}

const char *sm_arabi_self_update_tag(void) {
  return g_self_build_tag_ref;
}

static uint64_t self_mono_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int self_eq_hex_ci(const char *a, const char *b) {
  if (!a || !b)
    return 0;
  while (*a && *b) {
    unsigned char ca = (unsigned char)*a++;
    unsigned char cb = (unsigned char)*b++;
    if (ca >= 'A' && ca <= 'F') ca = (unsigned char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'F') cb = (unsigned char)(cb - 'A' + 'a');
    if (ca != cb)
      return 0;
  }
  return (*a == '\0' && *b == '\0');
}

static int self_pwrite_all(int fd, const void *buf, size_t len, off_t off) {
  const char *p = (const char *)buf;
  size_t left = len;
  off_t cur = off;
  while (left > 0) {
    ssize_t w = pwrite(fd, p, left, cur);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (w == 0)
      return -1;
    p += (size_t)w;
    left -= (size_t)w;
    cur += w;
  }
  return 0;
}

static int self_write_text_atomic(const char *path, const char *content,
                                  mode_t mode) {
  char tmp[1024];
  int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  if (n <= 0 || (size_t)n >= sizeof(tmp))
    return -1;
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0)
    return -1;
  size_t len = strlen(content);
  int ok = (len == 0 || self_pwrite_all(fd, content, len, 0) == 0);
  if (ok)
    (void)fsync(fd);
  close(fd);
  if (!ok) {
    (void)unlink(tmp);
    return -1;
  }
  (void)chmod(tmp, mode);
  if (rename(tmp, path) != 0) {
    (void)unlink(tmp);
    return -1;
  }
  return 0;
}

static int self_verify_elf_file(const char *path, long long *size_out) {
  if (size_out)
    *size_out = 0;
  if (!path)
    return -1;
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  struct stat st;
  unsigned char magic[4] = {0, 0, 0, 0};
  int ok = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size >= (off_t)SM_ARABI_MIN_ELF_SIZE &&
            st.st_size <= (off_t)SM_ARABI_MAX_ELF_SIZE &&
            read(fd, magic, 4) == 4 &&
            magic[0] == 0x7F && magic[1] == 'E' &&
            magic[2] == 'L' && magic[3] == 'F');
  close(fd);
  if (ok && size_out)
    *size_out = (long long)st.st_size;
  return ok ? 0 : -1;
}

static int self_sha256_file(const char *path, char hex_out[65]) {
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  unsigned char *buf = malloc(65536);
  if (!buf) {
    close(fd);
    return -1;
  }
  br_sha256_context ctx;
  br_sha256_init(&ctx);
  ssize_t nr;
  while ((nr = read(fd, buf, 65536)) > 0)
    br_sha256_update(&ctx, buf, (size_t)nr);
  free(buf);
  close(fd);
  if (nr < 0)
    return -1;
  unsigned char digest[32];
  br_sha256_out(&ctx, digest);
  static const char hx[] = "0123456789abcdef";
  for (int i = 0; i < 32; ++i) {
    hex_out[i * 2] = hx[(digest[i] >> 4) & 0xF];
    hex_out[i * 2 + 1] = hx[digest[i] & 0xF];
  }
  hex_out[64] = '\0';
  return 0;
}

static int self_scan_elf_tag(const char *path, int *rev_out,
                             char git_out[32]) {
  if (rev_out)
    *rev_out = 0;
  if (git_out)
    git_out[0] = '\0';
  const char *needle = SM_ARABI_TAG_NEEDLE;
  const size_t nlen = strlen(needle);
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  unsigned char *buf = malloc(65536 + 128);
  if (!buf) {
    close(fd);
    return -1;
  }
  size_t carry = 0;
  ssize_t nr;
  int found_rev = 0;
  char found_git[32] = "";
  while ((nr = read(fd, buf + carry, 65536)) > 0) {
    size_t total = carry + (size_t)nr;
    for (size_t i = 0; i + nlen < total; ++i) {
      if (buf[i] == 'S' && memcmp(buf + i, needle, nlen) == 0) {
        size_t j = i + nlen;
        int val = 0;
        int digits = 0;
        while (j < total && buf[j] >= '0' && buf[j] <= '9' && digits < 8) {
          val = val * 10 + (int)(buf[j] - '0');
          j++;
          digits++;
        }
        if (digits > 0 && val > 0) {
          found_rev = val;
          if (j < total && buf[j] == ':') {
            j++;
            size_t gi = 0;
            while (j < total && gi + 1 < sizeof(found_git) &&
                   buf[j] != ';' && buf[j] != '\0') {
              char c = (char)buf[j++];
              if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F') || c == '-' || c == '_') {
                found_git[gi++] = c;
              } else {
                break;
              }
            }
            found_git[gi] = '\0';
          }
          break;
        }
      }
    }
    if (found_rev > 0)
      break;
    carry = (total > 128) ? 128 : total;
    memmove(buf, buf + total - carry, carry);
  }
  free(buf);
  close(fd);
  if (found_rev > 0) {
    if (rev_out)
      *rev_out = found_rev;
    if (git_out)
      (void)strlcpy(git_out, found_git, 32);
    return 0;
  }
  return -1;
}

static void self_trim_eol(char *s) {
  size_t l = strlen(s);
  while (l > 0 && (s[l - 1] == '\r' || s[l - 1] == '\n' || s[l - 1] == ' '))
    s[--l] = '\0';
}

typedef struct {
  int rev;
  char git[32];
  long long size;
  char sha256[65];
} self_meta_t;

typedef struct {
  char sha256[65];
  int tries;
  char mode[16];
} self_lock_t;

static int self_read_meta(self_meta_t *out) {
  memset(out, 0, sizeof(*out));
  int fd = open(SM_ARABI_LATEST_META_PATH, O_RDONLY);
  if (fd < 0)
    return -1;
  char buf[512];
  memset(buf, 0, sizeof(buf));
  ssize_t nr = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (nr <= 0)
    return -1;
  char *p = buf;
  while (*p) {
    char *eol = strchr(p, '\n');
    if (eol)
      *eol = '\0';
    self_trim_eol(p);
    if (strncmp(p, "rev=", 4) == 0 || strncmp(p, "build=", 6) == 0) {
      out->rev = atoi(p + (p[0] == 'r' ? 4 : 6));
    } else if (strncmp(p, "git=", 4) == 0) {
      (void)strlcpy(out->git, p + 4, sizeof(out->git));
    } else if (strncmp(p, "size=", 5) == 0) {
      out->size = atoll(p + 5);
    } else if (strncmp(p, "sha256=", 7) == 0) {
      (void)strlcpy(out->sha256, p + 7, sizeof(out->sha256));
    }
    if (!eol)
      break;
    p = eol + 1;
  }
  return (out->size > 0 && strlen(out->sha256) == 64) ? 0 : -1;
}

static int self_read_lock(self_lock_t *out) {
  memset(out, 0, sizeof(*out));
  int fd = open(SM_ARABI_CHAIN_LOCK_PATH, O_RDONLY);
  if (fd < 0)
    return -1;
  char buf[256];
  memset(buf, 0, sizeof(buf));
  ssize_t nr = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (nr <= 0)
    return -1;
  char *p = buf;
  while (*p) {
    char *eol = strchr(p, '\n');
    if (eol)
      *eol = '\0';
    self_trim_eol(p);
    if (strncmp(p, "sha256=", 7) == 0) {
      (void)strlcpy(out->sha256, p + 7, sizeof(out->sha256));
    } else if (strncmp(p, "tries=", 6) == 0) {
      out->tries = atoi(p + 6);
    } else if (strncmp(p, "mode=", 5) == 0) {
      (void)strlcpy(out->mode, p + 5, sizeof(out->mode));
    }
    if (!eol)
      break;
    p = eol + 1;
  }
  if (out->tries < 0)
    out->tries = 0;
  return 0;
}

static int self_write_lock(const char *sha256_hex, int tries,
                           const char *mode) {
  char buf[256];
  snprintf(buf, sizeof(buf), "sha256=%s\ntries=%d\nmode=%s\n",
           sha256_hex ? sha256_hex : "", tries, mode ? mode : "chain");
  return self_write_text_atomic(SM_ARABI_CHAIN_LOCK_PATH, buf, 0644);
}

static int self_connect_timeout(int fd, const struct sockaddr *sa,
                                socklen_t slen, int timeout_ms) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  int rc = connect(fd, sa, slen);
  if (rc < 0 && errno != EINPROGRESS) {
    if (flags >= 0)
      (void)fcntl(fd, F_SETFL, flags);
    return -1;
  }
  if (rc != 0) {
    struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
    int prc = poll(&pfd, 1, timeout_ms);
    if (prc <= 0) {
      if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags);
      return -1;
    }
    int so_err = 0;
    socklen_t elen = sizeof(so_err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) != 0 ||
        so_err != 0) {
      if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags);
      return -1;
    }
  }
  if (flags >= 0)
    (void)fcntl(fd, F_SETFL, flags);
  return 0;
}

static int self_send_all_deadline(int fd, const unsigned char *buf, size_t len,
                                  uint64_t deadline_ms) {
  size_t sent = 0;
  while (sent < len) {
    uint64_t now = self_mono_ms();
    if (deadline_ms != 0 && now >= deadline_ms)
      return -1;
    int rem = deadline_ms != 0 ? (int)(deadline_ms - now) : 5000;
    if (rem <= 0)
      return -1;
    struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
    int prc = poll(&pfd, 1, rem);
    if (prc <= 0) {
      if (prc < 0 && errno == EINTR)
        continue;
      return -1;
    }
    ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
    if (n > 0) {
      sent += (size_t)n;
    } else if (n < 0 && (errno == EINTR || errno == EAGAIN ||
                         errno == EWOULDBLOCK)) {
      continue;
    } else {
      return -1;
    }
  }
  return 0;
}

static int self_stream_to_elfldr(const char *elf_path) {
  long long actual_size = 0;
  if (self_verify_elf_file(elf_path, &actual_size) != 0)
    return -1;
  unsigned char *buf = malloc(65536);
  if (!buf)
    return -1;

  int sent_ok = 0;
  int ldr = socket(AF_INET, SOCK_STREAM, 0);
  if (ldr >= 0) {
    struct timeval snd_tv = {.tv_sec = 5, .tv_usec = 0};
    (void)setsockopt(ldr, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
    struct sockaddr_in lsa;
    memset(&lsa, 0, sizeof(lsa));
    lsa.sin_family = AF_INET;
    lsa.sin_port = htons(SM_ARABI_ELFLDR_PORT);
    inet_pton(AF_INET, "127.0.0.1", &lsa.sin_addr);
    if (self_connect_timeout(ldr, (struct sockaddr *)&lsa, sizeof(lsa),
                             2000) == 0) {
      int efd = open(elf_path, O_RDONLY);
      if (efd >= 0) {
        uint64_t deadline = self_mono_ms() + 8000ULL;
        sent_ok = 1;
        ssize_t nr;
        long long total_sent = 0;
        while ((nr = read(efd, buf, 65536)) > 0) {
          if (self_send_all_deadline(ldr, buf, (size_t)nr, deadline) != 0) {
            sent_ok = 0;
            break;
          }
          total_sent += nr;
        }
        if (nr < 0 || total_sent != actual_size)
          sent_ok = 0;
        close(efd);
      }
    }
    close(ldr);
  }
  free(buf);
  return sent_ok ? 0 : -1;
}

void sm_arabi_self_update_try_boot_latest(void) {
  /* Keep k_self_build_tag alive across ThinLTO and gc-sections. */
  const char *my_tag = g_self_build_tag_ref;
  if (!my_tag || my_tag[0] == '\0')
    return;

  self_meta_t meta;
  if (self_read_meta(&meta) != 0)
    return;

  self_lock_t lock;
  bool has_lock = (self_read_lock(&lock) == 0);

  /* Anti-loop #1: this process was just spawned by a live SELF_UPDATE reload. */
  if (has_lock && strcmp(lock.mode, "reload") == 0 &&
      self_eq_hex_ci(lock.sha256, meta.sha256)) {
    (void)unlink(SM_ARABI_CHAIN_LOCK_PATH);
    return;
  }

  /* Anti-loop #2: never chain into an untagged, older, or identical build. */
  if (meta.rev <= 0)
    return;
  if (meta.rev < SM_ARABI_SELF_REV)
    return;
  if (meta.rev == SM_ARABI_SELF_REV &&
      (meta.git[0] == '\0' || strcmp(meta.git, SM_ARABI_SELF_GIT) == 0)) {
    if (has_lock && self_eq_hex_ci(lock.sha256, meta.sha256))
      (void)unlink(SM_ARABI_CHAIN_LOCK_PATH);
    return;
  }

  /* Anti-loop #3: bounded retry fuse per SHA-256 inside /system_tmp/. */
  int prev_tries = (has_lock && self_eq_hex_ci(lock.sha256, meta.sha256))
                       ? lock.tries
                       : 0;
  if (prev_tries >= SM_ARABI_MAX_CHAIN_TRIES)
    return;

  /* Verify ELF header, exact size, and SHA-256 before handing off. */
  long long actual_size = 0;
  char got_sha[65];
  if (meta.size < SM_ARABI_MIN_ELF_SIZE || meta.size > SM_ARABI_MAX_ELF_SIZE ||
      self_verify_elf_file(SM_ARABI_LATEST_ELF_PATH, &actual_size) != 0 ||
      actual_size != meta.size ||
      self_sha256_file(SM_ARABI_LATEST_ELF_PATH, got_sha) != 0 ||
      !self_eq_hex_ci(got_sha, meta.sha256)) {
    return;
  }

  (void)self_write_lock(meta.sha256, prev_tries + 1, "chain");

  if (self_stream_to_elfldr(SM_ARABI_LATEST_ELF_PATH) == 0)
    _exit(0);
}

int sm_arabi_self_update_save_latest(const char *staging_path,
                                     const char *expected_sha256,
                                     long long expected_size,
                                     long long *verified_size_out,
                                     char sha_out[65],
                                     const char **err_out) {
  if (verified_size_out)
    *verified_size_out = 0;
  if (sha_out)
    sha_out[0] = '\0';
  if (err_out)
    *err_out = "invalid_elf";

  const char *my_tag = g_self_build_tag_ref;
  if (!my_tag || my_tag[0] == '\0')
    return -1;

  long long fsize = 0;
  if (self_verify_elf_file(staging_path, &fsize) != 0) {
    if (err_out)
      *err_out = "invalid_elf_header_or_size";
    return -1;
  }
  if (expected_size > 0 && fsize != expected_size) {
    if (err_out)
      *err_out = "size_mismatch";
    return -1;
  }

  char got_sha[65];
  if (self_sha256_file(staging_path, got_sha) != 0) {
    if (err_out)
      *err_out = "sha256_compute_failed";
    return -1;
  }
  if (expected_sha256 && expected_sha256[0] != '\0') {
    if (strlen(expected_sha256) != 64 ||
        !self_eq_hex_ci(got_sha, expected_sha256)) {
      if (err_out)
        *err_out = "sha256_mismatch";
      return -1;
    }
  }

  int parsed_rev = 0;
  char parsed_git[32] = "";
  (void)self_scan_elf_tag(staging_path, &parsed_rev, parsed_git);

  /* Atomic install to /user/data/shadowmount_arabi_hub.latest.elf (0755). */
  if (chmod(staging_path, 0755) != 0 ||
      rename(staging_path, SM_ARABI_LATEST_ELF_PATH) != 0) {
    if (err_out)
      *err_out = "atomic_rename_failed";
    return -1;
  }
  (void)chmod(SM_ARABI_LATEST_ELF_PATH, 0755);

  char meta[512];
  snprintf(meta, sizeof(meta),
           "rev=%d\ngit=%s\nsize=%lld\nsha256=%s\n",
           parsed_rev, parsed_git, fsize, got_sha);
  if (self_write_text_atomic(SM_ARABI_LATEST_META_PATH, meta, 0644) != 0) {
    if (err_out)
      *err_out = "meta_write_failed";
    return -1;
  }

  if (verified_size_out)
    *verified_size_out = fsize;
  if (sha_out)
    (void)strlcpy(sha_out, got_sha, 65);
  if (err_out)
    *err_out = "";
  return 0;
}

void sm_arabi_self_update_arm_reload(const char *sha256_hex) {
  (void)self_write_lock(sha256_hex, 1, "reload");
  atomic_store_explicit(&g_reload_pending, true, memory_order_release);
}

void sm_arabi_self_update_exec_pending(void) {
  if (!atomic_exchange_explicit(&g_reload_pending, false, memory_order_acq_rel))
    return;
  if (self_stream_to_elfldr(SM_ARABI_LATEST_ELF_PATH) != 0)
    (void)unlink(SM_ARABI_CHAIN_LOCK_PATH);
}
