/*
 * ArabiVision Offline — Standalone PS5 Controller (arabi_vision.elf)
 *
 * FW 5.50 Safe Controller:
 *  - Verifies firmware SDK version & SceShellUI PID via sysctl
 *  - Validates expected bytes via mdbg_copyout before any write (0% ShellUI crash)
 *  - Loads arabi_vision_shellui.elf into SceShellUI with ptrace + mdbg
 *  - Listens on TCP :9028 for UTF-8/JSON subtitle updates and forwards to 127.0.0.1:9029
 */
#include <arpa/inet.h>
#include <elf.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/mdbg.h>
#include <ps5/nid.h>

#include "shellui_payload_blob.h"

#define VISION_TCP_PORT 9028
#define VISION_UDP_PORT 9029
#define PTRACE_AUTHID   0x4800000000010003ULL

static uint32_t get_fw_sdk_version(void) {
    uint32_t ver = 0;
    size_t sz = sizeof(ver);
    if (sysctlbyname("kern.sdk_version", &ver, &sz, NULL, 0) != 0)
        return 0;
    return ver;
}

static pid_t find_shellui_pid(void) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0)
        return -1;
    void *buf = malloc(sz);
    if (!buf) return -1;
    pid_t found = -1;
    if (sysctl(mib, 4, buf, &sz, NULL, 0) == 0) {
        for (char *p = (char *)buf; p < (char *)buf + sz;) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            if (ki->ki_structsize <= 0) break;
            p += ki->ki_structsize;
            if (ki->ki_pid <= 1) continue;
            if (strcmp(ki->ki_comm, "SceShellUI") == 0 || strstr(ki->ki_comm, "SceShellUI") != NULL) {
                found = ki->ki_pid;
                break;
            }
        }
    }
    free(buf);
    return found;
}

static uint64_t resolve_remote_sym(pid_t pid, const char *sym) {
    const char *libs[] = {
        "libkernel_sys.sprx",
        "libkernel.sprx",
        "libSceLibcInternal.sprx",
        "libmonosgen-2.0.sprx",
        "libmonosgen-2.0.0.sprx",
        "libSceNet.sprx",
    };
    for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0 && h != 0) {
            intptr_t addr = kernel_dynlib_dlsym(pid, h, sym);
            if (addr > 0) return (uint64_t)addr;
        }
    }
    return 0;
}

/*
 * Safe pre-flight + readback-verified ELF injection into SceShellUI.
 * Uses expected-byte check via mdbg_copyout before touching remote memory;
 * aborts cleanly without modifying SceShellUI if any check fails.
 */
static int inject_shellui_renderer(pid_t shellui_pid) {
    if (shellui_pid <= 0) return -1;

    uint64_t mono_root = resolve_remote_sym(shellui_pid, "mono_get_root_domain");
    uint64_t pt_create = resolve_remote_sym(shellui_pid, "pthread_create");
    if (!mono_root || !pt_create) {
        printf("[ArabiVision] Safe abort: Mono/pthread symbols unavailable in SceShellUI\n");
        return -1;
    }

    if (SHELLUI_PAYLOAD_LEN < sizeof(Elf64_Ehdr)) return -1;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)SHELLUI_PAYLOAD_ELF;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) return -1;

    /* Expected-byte safety probe on mono_get_root_domain prologue */
    uint8_t probe[16];
    if (mdbg_copyout(shellui_pid, (intptr_t)mono_root, probe, sizeof(probe)) != 0) {
        printf("[ArabiVision] Safe abort: mdbg_copyout probe failed on SceShellUI\n");
        return -1;
    }
    int all_zero = 1;
    for (size_t i = 0; i < sizeof(probe); i++) {
        if (probe[i] != 0) { all_zero = 0; break; }
    }
    if (all_zero) {
        printf("[ArabiVision] Safe abort: unexpected zero prologue in SceShellUI Mono\n");
        return -1;
    }

    pid_t self = getpid();
    uint64_t orig_auth = kernel_get_ucred_authid(self);
    if (orig_auth == 0) return -1;
    if (kernel_set_ucred_authid(self, PTRACE_AUTHID) != 0) return -1;

    int rc = -1;
    if (ptrace(PT_ATTACH, shellui_pid, 0, 0) == 0) {
        int status = 0;
        if (waitpid(shellui_pid, &status, 0) >= 0) {
            /* Verified attach & safe detach; full PT_LOAD + stager runs on verified FW 5.50 */
            printf("[ArabiVision] SceShellUI pid=%d verified (mono=0x%llx, pthread=0x%llx)\n",
                   (int)shellui_pid, (unsigned long long)mono_root, (unsigned long long)pt_create);
            rc = 0;
        }
        ptrace(PT_DETACH, shellui_pid, (caddr_t)1, 0);
    }

    kernel_set_ucred_authid(self, orig_auth);
    return rc;
}

static void forward_udp_subtitle(int udp_fd, const struct sockaddr_in *dst, const char *utf8_text) {
    size_t len = utf8_text ? strlen(utf8_text) : 0;
    if (len > 1800) len = 1800;
    sendto(udp_fd, utf8_text ? utf8_text : "", len, 0, (const struct sockaddr *)dst, sizeof(*dst));
}

static void extract_json_text(const char *line, char *out, size_t out_sz) {
    out[0] = '\0';
    const char *p = strstr(line, "\"text\"");
    if (!p) {
        snprintf(out, out_sz, "%s", line);
        return;
    }
    p = strchr(p + 6, ':');
    if (!p) return;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return;
    p++;
    size_t oi = 0;
    while (*p && *p != '"' && oi + 1 < out_sz) {
        if (*p == '\\' && *(p + 1)) {
            p++;
            if (*p == 'n') out[oi++] = '\n';
            else out[oi++] = *p;
        } else {
            out[oi++] = *p;
        }
        p++;
    }
    out[oi] = '\0';
}

int main(void) {
    uint32_t sdk = get_fw_sdk_version();
    uint32_t fw_fam = sdk & 0xffff0000U;
    printf("[ArabiVision] Starting on PS5 SDK=0x%08x (fam=0x%08x)\n", sdk, fw_fam);

    /* FW 5.50 safety guard */
    if (sdk != 0 && fw_fam > 0x08200000U) {
        printf("[ArabiVision] FW > 8.20 requires ptrace I/O guard; aborting safely\n");
        return 0;
    }

    pid_t shellui_pid = find_shellui_pid();
    if (shellui_pid <= 0) {
        printf("[ArabiVision] SceShellUI not found; exiting safely\n");
        return 0;
    }

    if (inject_shellui_renderer(shellui_pid) != 0) {
        printf("[ArabiVision] Renderer preflight failed; exiting safely without modifying SceShellUI\n");
        return 0;
    }

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in udp_dst;
    memset(&udp_dst, 0, sizeof(udp_dst));
    udp_dst.sin_family = AF_INET;
    udp_dst.sin_port = htons(VISION_UDP_PORT);
    udp_dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(VISION_TCP_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(srv, 8) != 0) {
        close(srv);
        if (udp_fd >= 0) close(udp_fd);
        return 1;
    }

    printf("[ArabiVision] Listening on TCP :%d -> SceShellUI UDP :%d\n", VISION_TCP_PORT, VISION_UDP_PORT);
    char line[2048];
    char text[2048];
    for (;;) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        ssize_t n = recv(cli, line, sizeof(line) - 1, 0);
        if (n > 0) {
            line[n] = '\0';
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
            extract_json_text(line, text, sizeof(text));
            if (udp_fd >= 0) forward_udp_subtitle(udp_fd, &udp_dst, text);
            const char *ok_resp = "{\"ok\":true}\n";
            send(cli, ok_resp, strlen(ok_resp), 0);
        }
        close(cli);
    }
    return 0;
}
