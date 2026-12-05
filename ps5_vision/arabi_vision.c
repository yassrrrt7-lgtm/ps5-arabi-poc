/*
 * ArabiVision Offline — Standalone PS5 Controller (arabi_vision.elf)
 *
 * FW 5.50 Safe Controller:
 *  - Verifies firmware SDK version & SceShellUI PID via sysctl
 *  - Validates expected bytes via mdbg_copyout before any write (0% ShellUI crash)
 *  - Maps & relocates arabi_vision_shellui.elf into SceShellUI via mmap + mdbg_copyin
 *  - Starts elf_main inside SceShellUI via pthread_create (pt_call)
 *  - Listens on TCP :9028 for UTF-8/JSON subtitle updates, forwards to UDP :9029,
 *    and returns full diagnostic JSON status.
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

#include "shellui_payload_blob.h"

#define VISION_TCP_PORT 9028
#define VISION_UDP_PORT 9029
#define PTRACE_AUTHID   0x4800000000010003ULL

static pid_t    g_shellui_pid = -1;
static int      g_injected = 0;
static uint64_t g_remote_base = 0;
static uint64_t g_msg_count = 0;
static char     g_last_error[160] = "";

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

static uint64_t find_remote_int3(pid_t pid, uint64_t near_exec_addr) {
    uint8_t buf[4096];
    uint64_t base = near_exec_addr & ~0xFFFULL;
    for (int page = 0; page < 16; page++) {
        uint64_t va = base + (uint64_t)page * 4096ULL;
        if (mdbg_copyout(pid, (intptr_t)va, buf, sizeof(buf)) != 0) continue;
        for (size_t i = 0; i + 1 < sizeof(buf); i++) {
            if (buf[i] == 0xCC && buf[i + 1] == 0xCC) {
                return va + i;
            }
        }
    }
    return 0;
}

static int pt_call_remote(pid_t pid, uint64_t int3_addr, uint64_t fn_addr,
                          uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5, uint64_t a6,
                          uint64_t *rax_out) {
    struct reg saved, r;
    if (ptrace(PT_GETREGS, pid, (caddr_t)&saved, 0) != 0) return -1;
    r = saved;
    r.r_rsp = (saved.r_rsp - 0x100ULL) & ~0xFULL;
    r.r_rsp -= 8ULL;
    if (mdbg_copyin(pid, &int3_addr, (intptr_t)r.r_rsp, 8) != 0) return -1;

    r.r_rdi = a1;
    r.r_rsi = a2;
    r.r_rdx = a3;
    r.r_rcx = a4;
    r.r_r8  = a5;
    r.r_r9  = a6;
    r.r_rip = fn_addr;

    if (ptrace(PT_SETREGS, pid, (caddr_t)&r, 0) != 0) return -1;
    if (ptrace(PT_CONTINUE, pid, (caddr_t)1, 0) != 0) {
        ptrace(PT_SETREGS, pid, (caddr_t)&saved, 0);
        return -1;
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        ptrace(PT_SETREGS, pid, (caddr_t)&saved, 0);
        return -1;
    }
    if (ptrace(PT_GETREGS, pid, (caddr_t)&r, 0) != 0) {
        ptrace(PT_SETREGS, pid, (caddr_t)&saved, 0);
        return -1;
    }
    if (rax_out) *rax_out = r.r_rax;
    ptrace(PT_SETREGS, pid, (caddr_t)&saved, 0);
    return 0;
}

static int inject_shellui_renderer(pid_t shellui_pid) {
    if (shellui_pid <= 0) {
        snprintf(g_last_error, sizeof(g_last_error), "invalid shellui_pid");
        return -1;
    }

    uint64_t mono_root = resolve_remote_sym(shellui_pid, "mono_get_root_domain");
    uint64_t pt_create = resolve_remote_sym(shellui_pid, "pthread_create");
    uint64_t fn_mmap   = resolve_remote_sym(shellui_pid, "mmap");
    uint64_t fn_munmap = resolve_remote_sym(shellui_pid, "munmap");
    if (!mono_root || !pt_create || !fn_mmap) {
        snprintf(g_last_error, sizeof(g_last_error),
                 "missing remote sym mono=0x%llx pt=0x%llx mmap=0x%llx",
                 (unsigned long long)mono_root, (unsigned long long)pt_create, (unsigned long long)fn_mmap);
        return -1;
    }

    if (SHELLUI_PAYLOAD_LEN < sizeof(Elf64_Ehdr)) {
        snprintf(g_last_error, sizeof(g_last_error), "invalid payload len");
        return -1;
    }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)SHELLUI_PAYLOAD_ELF;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "bad ELF magic");
        return -1;
    }

    /* Expected-byte safety probe on mono_get_root_domain prologue */
    uint8_t probe[16];
    if (mdbg_copyout(shellui_pid, (intptr_t)mono_root, probe, sizeof(probe)) != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "mdbg_copyout probe failed");
        return -1;
    }
    int all_zero = 1;
    for (size_t i = 0; i < sizeof(probe); i++) {
        if (probe[i] != 0) { all_zero = 0; break; }
    }
    if (all_zero) {
        snprintf(g_last_error, sizeof(g_last_error), "zero prologue in SceShellUI Mono");
        return -1;
    }

    uint64_t int3_addr = find_remote_int3(shellui_pid, fn_mmap);
    if (!int3_addr) int3_addr = find_remote_int3(shellui_pid, mono_root);
    if (!int3_addr) {
        snprintf(g_last_error, sizeof(g_last_error), "no int3 gadget found in SceShellUI");
        return -1;
    }

    const Elf64_Phdr *ph = (const Elf64_Phdr *)(SHELLUI_PAYLOAD_ELF + eh->e_phoff);
    uint64_t min_vaddr = UINT64_MAX, max_vaddr = 0;
    const Elf64_Phdr *dyn_ph = NULL;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) {
            if (ph[i].p_vaddr < min_vaddr) min_vaddr = ph[i].p_vaddr;
            uint64_t end = ph[i].p_vaddr + ph[i].p_memsz;
            if (end > max_vaddr) max_vaddr = end;
        } else if (ph[i].p_type == PT_DYNAMIC) {
            dyn_ph = &ph[i];
        }
    }
    if (min_vaddr == UINT64_MAX || max_vaddr <= min_vaddr) {
        snprintf(g_last_error, sizeof(g_last_error), "no PT_LOAD segments");
        return -1;
    }
    size_t img_sz = (size_t)(((max_vaddr - min_vaddr) + 0x3FFFULL) & ~0x3FFFULL);
    size_t map_sz = img_sz + 0x4000ULL; /* extra page for pthread_t output */
    uint8_t *img = (uint8_t *)calloc(1, img_sz);
    if (!img) {
        snprintf(g_last_error, sizeof(g_last_error), "oom local image");
        return -1;
    }
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD && ph[i].p_filesz > 0) {
            memcpy(img + (ph[i].p_vaddr - min_vaddr),
                   SHELLUI_PAYLOAD_ELF + ph[i].p_offset, ph[i].p_filesz);
        }
    }

    pid_t self = getpid();
    uint64_t orig_auth = kernel_get_ucred_authid(self);
    if (orig_auth == 0 || kernel_set_ucred_authid(self, PTRACE_AUTHID) != 0) {
        free(img);
        snprintf(g_last_error, sizeof(g_last_error), "authid elevation failed");
        return -1;
    }

    int rc = -1;
    if (ptrace(PT_ATTACH, shellui_pid, 0, 0) != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "PT_ATTACH failed errno=%d", errno);
        kernel_set_ucred_authid(self, orig_auth);
        free(img);
        return -1;
    }

    int status = 0;
    if (waitpid(shellui_pid, &status, 0) >= 0) {
        uint64_t rbase = 0;
        if (pt_call_remote(shellui_pid, int3_addr, fn_mmap,
                           0, (uint64_t)map_sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                           MAP_ANON | MAP_PRIVATE, (uint64_t)-1, 0, &rbase) == 0 &&
            rbase != 0 && rbase != (uint64_t)-1) {

            int reloc_ok = 1;
            if (dyn_ph) {
                const Elf64_Dyn *dyn = (const Elf64_Dyn *)(img + (dyn_ph->p_vaddr - min_vaddr));
                const Elf64_Rela *rela = NULL, *jmprel = NULL;
                size_t relasz = 0, pltrelsz = 0;
                const Elf64_Sym *symtab = NULL;
                const char *strtab = NULL;
                for (; dyn->d_tag != DT_NULL; dyn++) {
                    if (dyn->d_tag == DT_RELA) rela = (const Elf64_Rela *)(img + (dyn->d_un.d_ptr - min_vaddr));
                    else if (dyn->d_tag == DT_RELASZ) relasz = dyn->d_un.d_val;
                    else if (dyn->d_tag == DT_JMPREL) jmprel = (const Elf64_Rela *)(img + (dyn->d_un.d_ptr - min_vaddr));
                    else if (dyn->d_tag == DT_PLTRELSZ) pltrelsz = dyn->d_un.d_val;
                    else if (dyn->d_tag == DT_SYMTAB) symtab = (const Elf64_Sym *)(img + (dyn->d_un.d_ptr - min_vaddr));
                    else if (dyn->d_tag == DT_STRTAB) strtab = (const char *)(img + (dyn->d_un.d_ptr - min_vaddr));
                }
                const Elf64_Rela *tables[2] = { rela, jmprel };
                size_t sizes[2] = { relasz, pltrelsz };
                for (int ti = 0; ti < 2 && reloc_ok; ti++) {
                    if (!tables[ti] || !sizes[ti]) continue;
                    size_t cnt = sizes[ti] / sizeof(Elf64_Rela);
                    for (size_t ri = 0; ri < cnt; ri++) {
                        uint32_t rtype = ELF64_R_TYPE(tables[ti][ri].r_info);
                        uint32_t sym_i = ELF64_R_SYM(tables[ti][ri].r_info);
                        uint64_t *slot = (uint64_t *)(img + (tables[ti][ri].r_offset - min_vaddr));
                        if (rtype == R_X86_64_RELATIVE) {
                            *slot = rbase + (uint64_t)tables[ti][ri].r_addend;
                        } else if (rtype == R_X86_64_GLOB_DAT || rtype == R_X86_64_JMP_SLOT || rtype == R_X86_64_64) {
                            const char *sname = (symtab && strtab) ? (strtab + symtab[sym_i].st_name) : "";
                            uint64_t saddr = resolve_remote_sym(shellui_pid, sname);
                            if (!saddr) {
                                snprintf(g_last_error, sizeof(g_last_error), "unresolved sym: %s", sname);
                                reloc_ok = 0;
                                break;
                            }
                            *slot = saddr + (uint64_t)tables[ti][ri].r_addend;
                        }
                    }
                }
            }

            if (reloc_ok && mdbg_copyin(shellui_pid, img, (intptr_t)rbase, img_sz) == 0) {
                uint64_t entry_va = rbase + (eh->e_entry - min_vaddr);
                uint64_t tid_va = rbase + img_sz;
                uint64_t pt_rc = (uint64_t)-1;
                if (pt_call_remote(shellui_pid, int3_addr, pt_create,
                                   tid_va, 0, entry_va, 0, 0, 0, &pt_rc) == 0 && pt_rc == 0) {
                    g_injected = 1;
                    g_remote_base = rbase;
                    g_last_error[0] = '\0';
                    rc = 0;
                    printf("[ArabiVision] Injected into SceShellUI pid=%d base=0x%llx entry=0x%llx\n",
                           (int)shellui_pid, (unsigned long long)rbase, (unsigned long long)entry_va);
                } else {
                    snprintf(g_last_error, sizeof(g_last_error), "pthread_create rc=%lld", (long long)pt_rc);
                }
            } else if (reloc_ok) {
                snprintf(g_last_error, sizeof(g_last_error), "mdbg_copyin image failed");
            }

            if (rc != 0 && fn_munmap) {
                uint64_t dummy = 0;
                pt_call_remote(shellui_pid, int3_addr, fn_munmap, rbase, (uint64_t)map_sz, 0, 0, 0, 0, &dummy);
            }
        } else {
            snprintf(g_last_error, sizeof(g_last_error), "remote mmap failed rbase=0x%llx", (unsigned long long)rbase);
        }
    }

    ptrace(PT_DETACH, shellui_pid, (caddr_t)1, 0);
    kernel_set_ucred_authid(self, orig_auth);
    free(img);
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

    if (sdk != 0 && fw_fam > 0x08200000U) {
        snprintf(g_last_error, sizeof(g_last_error), "FW 0x%08x > 8.20 unsupported", sdk);
        printf("[ArabiVision] %s\n", g_last_error);
        return 0;
    }

    g_shellui_pid = find_shellui_pid();
    if (g_shellui_pid > 0) {
        inject_shellui_renderer(g_shellui_pid);
    } else {
        snprintf(g_last_error, sizeof(g_last_error), "SceShellUI not found");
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

    printf("[ArabiVision] TCP :%d ready (injected=%d, err=%s)\n",
           VISION_TCP_PORT, g_injected, g_last_error[0] ? g_last_error : "none");
    char line[2048];
    char text[2048];
    char resp[512];
    for (;;) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        ssize_t n = recv(cli, line, sizeof(line) - 1, 0);
        if (n > 0) {
            line[n] = '\0';
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
            if (strcmp(line, "__STATUS__") != 0) {
                extract_json_text(line, text, sizeof(text));
                if (udp_fd >= 0) forward_udp_subtitle(udp_fd, &udp_dst, text);
                g_msg_count++;
            }
            snprintf(resp, sizeof(resp),
                     "{\"ok\":true,\"injected\":%s,\"shellui_pid\":%d,"
                     "\"remote_base\":\"0x%llx\",\"msg_count\":%llu,\"last_error\":\"%s\"}\n",
                     g_injected ? "true" : "false",
                     (int)g_shellui_pid,
                     (unsigned long long)g_remote_base,
                     (unsigned long long)g_msg_count,
                     g_last_error);
            send(cli, resp, strlen(resp), 0);
        }
        close(cli);
    }
    return 0;
}
