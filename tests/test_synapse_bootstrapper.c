#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
    uint64_t state;
    uint64_t arena_base;
    uint64_t mmap_addr;
    uint64_t orig_func;
    uint64_t call_count;
} SynapseState;

static size_t synapse_build_bootstrapper(uint8_t *out, uint64_t state_va) {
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

    /* xor edi, edi */
    out[p++] = 0x31; out[p++] = 0xFF;
    /* mov esi, 0x02000000 (32 MB) */
    out[p++] = 0xBE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x02;
    /* mov edx, PROT_READ|PROT_WRITE */
    out[p++] = 0xBA; memcpy(out + p, &prot_rw, 4); p += 4;
    /* mov ecx, MAP_PRIVATE|MAP_ANON */
    out[p++] = 0xB9; memcpy(out + p, &map_flags, 4); p += 4;
    /* mov r8, -1 */
    out[p++] = 0x49; out[p++] = 0xC7; out[p++] = 0xC0;
    out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF;
    /* xor r9d, r9d */
    out[p++] = 0x45; out[p++] = 0x31; out[p++] = 0xC9;
    /* mov rax, [r11 + 0x10] */
    out[p++] = 0x49; out[p++] = 0x8B; out[p++] = 0x43; out[p++] = 0x10;
    /* call rax */
    out[p++] = 0xFF; out[p++] = 0xD0;
    /* mov r11, [rsp + 8] */
    out[p++] = 0x4C; out[p++] = 0x8B; out[p++] = 0x5C; out[p++] = 0x24; out[p++] = 0x08;
    /* mov [r11 + 0x08], rax */
    out[p++] = 0x49; out[p++] = 0x89; out[p++] = 0x43; out[p++] = 0x08;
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

static int g_mmap_calls = 0;
static int g_orig_calls = 0;

static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, long off) {
    assert(addr == NULL);
    assert(len == 0x02000000ULL);
    assert(prot == (PROT_READ | PROT_WRITE));
    assert(flags == (MAP_PRIVATE | MAP_ANON));
    assert(fd == -1);
    assert(off == 0);
    g_mmap_calls++;
    return (void *)0x7f00dead0000ULL;
}

static uint64_t mock_orig_fn(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    assert(a == 11 && b == 22 && c == 33 && d == 44 && e == 55 && f == 66);
    g_orig_calls++;
    return 0xCAFEBABE12345678ULL;
}

int main(void) {
    SynapseState st;
    memset(&st, 0, sizeof(st));
    st.mmap_addr = (uint64_t)(uintptr_t)&mock_mmap;
    st.orig_func = (uint64_t)(uintptr_t)&mock_orig_fn;

    void *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(code != MAP_FAILED);
    size_t len = synapse_build_bootstrapper((uint8_t *)code, (uint64_t)(uintptr_t)&st);
    assert(len > 0 && len <= 160);

    FILE *fp = fopen("/tmp/synapse_boot.bin", "wb");
    assert(fp != NULL);
    fwrite(code, 1, len, fp);
    fclose(fp);

    typedef uint64_t (*fn_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    fn_t entry = (fn_t)code;

    uint64_t r1 = entry(11, 22, 33, 44, 55, 66);
    assert(r1 == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x7f00dead0000ULL);
    assert(st.call_count == 1);
    assert(g_mmap_calls == 1);
    assert(g_orig_calls == 1);

    uint64_t r2 = entry(11, 22, 33, 44, 55, 66);
    assert(r2 == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x7f00dead0000ULL);
    assert(st.call_count == 2);
    assert(g_mmap_calls == 1);
    assert(g_orig_calls == 2);

    munmap(code, 4096);
    printf("PASS: test_synapse_bootstrapper (len=%zu bytes, state=%llu, arena=0x%llx, calls=%llu)\n",
           len, (unsigned long long)st.state, (unsigned long long)st.arena_base,
           (unsigned long long)st.call_count);
    return 0;
}
