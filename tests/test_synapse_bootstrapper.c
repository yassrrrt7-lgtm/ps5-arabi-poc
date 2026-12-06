#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

typedef struct __attribute__((packed)) {
    uint64_t state;
    uint64_t arena_base;
    uint64_t mmap_addr;
    uint64_t orig_func;
    uint64_t call_count;
    uint64_t arena_size;
    uint64_t reserved[2];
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

    /* mov esi, 0x02000000 (32 MB -> 8 MB -> 4 MB fallback) */
    out[p++] = 0xBE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x02;

    size_t retry_off = p;
    /* mov dword ptr [rsp], esi */
    out[p++] = 0x89; out[p++] = 0x34; out[p++] = 0x24;
    /* xor edi, edi */
    out[p++] = 0x31; out[p++] = 0xFF;
    /* mov edx, PROT_READ|PROT_WRITE */
    out[p++] = 0xBA; memcpy(out + p, &prot_rw, 4); p += 4;
    /* mov ecx, MAP_PRIVATE|MAP_ANON */
    out[p++] = 0xB9; memcpy(out + p, &map_flags, 4); p += 4;
    /* mov r8, -1 */
    out[p++] = 0x49; out[p++] = 0xC7; out[p++] = 0xC0;
    out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF; out[p++] = 0xFF;
    /* xor r9d, r9d */
    out[p++] = 0x45; out[p++] = 0x31; out[p++] = 0xC9;
    /* mov r11, [rsp + 8] */
    out[p++] = 0x4C; out[p++] = 0x8B; out[p++] = 0x5C; out[p++] = 0x24; out[p++] = 0x08;
    /* mov rax, [r11 + 0x10] */
    out[p++] = 0x49; out[p++] = 0x8B; out[p++] = 0x43; out[p++] = 0x10;
    /* call rax */
    out[p++] = 0xFF; out[p++] = 0xD0;
    /* mov esi, dword ptr [rsp] */
    out[p++] = 0x8B; out[p++] = 0x34; out[p++] = 0x24;
    /* cmp rax, -1 */
    out[p++] = 0x48; out[p++] = 0x83; out[p++] = 0xF8; out[p++] = 0xFF;
    /* jne got_arena */
    out[p++] = 0x75;
    size_t jne_got_arena_disp = p++;
    /* shr esi, 1 */
    out[p++] = 0xD1; out[p++] = 0xEE;
    /* cmp esi, 0x01000000 (16 MB -> skip to 8 MB) */
    out[p++] = 0x81; out[p++] = 0xFE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x01;
    /* jne +2 */
    out[p++] = 0x75; out[p++] = 0x02;
    /* shr esi, 1 */
    out[p++] = 0xD1; out[p++] = 0xEE;
    /* cmp esi, 0x00200000 (2 MB -> skip to 1 MB) */
    out[p++] = 0x81; out[p++] = 0xFE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x20; out[p++] = 0x00;
    /* jne check_min (+2) */
    out[p++] = 0x75; out[p++] = 0x02;
    /* shr esi, 1 */
    out[p++] = 0xD1; out[p++] = 0xEE;
    /* check_min: cmp esi, 0x00080000 (512 KB) */
    out[p++] = 0x81; out[p++] = 0xFE; out[p++] = 0x00; out[p++] = 0x00; out[p++] = 0x08; out[p++] = 0x00;
    /* jae retry_mmap */
    out[p++] = 0x73;
    {
        int disp = (int)retry_off - (int)(p + 1);
        out[p++] = (uint8_t)disp;
    }
    /* xor esi, esi */
    out[p++] = 0x31; out[p++] = 0xF6;

    /* got_arena: */
    out[jne_got_arena_disp] = (uint8_t)(p - (jne_got_arena_disp + 1));
    /* mov r11, [rsp + 8] */
    out[p++] = 0x4C; out[p++] = 0x8B; out[p++] = 0x5C; out[p++] = 0x24; out[p++] = 0x08;
    /* mov [r11 + 0x08], rax */
    out[p++] = 0x49; out[p++] = 0x89; out[p++] = 0x43; out[p++] = 0x08;
    /* mov [r11 + 0x28], rsi */
    out[p++] = 0x49; out[p++] = 0x89; out[p++] = 0x73; out[p++] = 0x28;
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
static size_t g_mmap_fail_above = 0;

static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, long off) {
    assert(addr == NULL);
    assert(len == 0x02000000ULL || len == 0x00800000ULL || len == 0x00400000ULL ||
           len == 0x00100000ULL || len == 0x00080000ULL);
    assert(prot == (PROT_READ | PROT_WRITE));
    assert(flags == (MAP_PRIVATE | MAP_ANON));
    assert(fd == -1);
    assert(off == 0);
    g_mmap_calls++;
    if (g_mmap_fail_above > 0 && len > g_mmap_fail_above) {
        return MAP_FAILED;
    }
    return (void *)0x200000000ULL;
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
    assert(len > 0 && len <= 192);

    FILE *fp = fopen("/tmp/synapse_boot.bin", "wb");
    assert(fp != NULL);
    fwrite(code, 1, len, fp);
    fclose(fp);

    typedef uint64_t (*fn_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    fn_t entry = (fn_t)code;

    uint64_t r1 = entry(11, 22, 33, 44, 55, 66);
    assert(r1 == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x200000000ULL);
    assert(st.arena_size == 0x02000000ULL);
    assert(st.call_count == 1);
    assert(g_mmap_calls == 1);
    assert(g_orig_calls == 1);

    uint64_t r2 = entry(11, 22, 33, 44, 55, 66);
    assert(r2 == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x200000000ULL);
    assert(st.arena_size == 0x02000000ULL);
    assert(st.call_count == 2);
    assert(g_mmap_calls == 1);
    assert(g_orig_calls == 2);

    /* Test 8 MB fallback when 32 MB fails */
    memset(&st, 0, sizeof(st));
    st.mmap_addr = (uint64_t)(uintptr_t)&mock_mmap;
    st.orig_func = (uint64_t)(uintptr_t)&mock_orig_fn;
    g_mmap_calls = 0;
    g_mmap_fail_above = 0x00800000ULL;
    assert(entry(11, 22, 33, 44, 55, 66) == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x200000000ULL);
    assert(st.arena_size == 0x00800000ULL);
    assert(g_mmap_calls == 2);

    /* Test 4 MB fallback when 32 MB and 8 MB fail */
    memset(&st, 0, sizeof(st));
    st.mmap_addr = (uint64_t)(uintptr_t)&mock_mmap;
    st.orig_func = (uint64_t)(uintptr_t)&mock_orig_fn;
    g_mmap_calls = 0;
    g_mmap_fail_above = 0x00400000ULL;
    assert(entry(11, 22, 33, 44, 55, 66) == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x200000000ULL);
    assert(st.arena_size == 0x00400000ULL);
    assert(g_mmap_calls == 3);

    /* Test 1 MB fallback when 32/8/4 MB fail */
    memset(&st, 0, sizeof(st));
    st.mmap_addr = (uint64_t)(uintptr_t)&mock_mmap;
    st.orig_func = (uint64_t)(uintptr_t)&mock_orig_fn;
    g_mmap_calls = 0;
    g_mmap_fail_above = 0x00100000ULL;
    assert(entry(11, 22, 33, 44, 55, 66) == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x200000000ULL);
    assert(st.arena_size == 0x00100000ULL);
    assert(g_mmap_calls == 4);

    /* Test 512 KB fallback when 32/8/4/1 MB fail */
    memset(&st, 0, sizeof(st));
    st.mmap_addr = (uint64_t)(uintptr_t)&mock_mmap;
    st.orig_func = (uint64_t)(uintptr_t)&mock_orig_fn;
    g_mmap_calls = 0;
    g_mmap_fail_above = 0x00080000ULL;
    assert(entry(11, 22, 33, 44, 55, 66) == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == 0x200000000ULL);
    assert(st.arena_size == 0x00080000ULL);
    assert(g_mmap_calls == 5);

    /* Test all fail -> arena_base == -1, arena_size == 0 */
    memset(&st, 0, sizeof(st));
    st.mmap_addr = (uint64_t)(uintptr_t)&mock_mmap;
    st.orig_func = (uint64_t)(uintptr_t)&mock_orig_fn;
    g_mmap_calls = 0;
    g_mmap_fail_above = 0x00040000ULL;
    assert(entry(11, 22, 33, 44, 55, 66) == 0xCAFEBABE12345678ULL);
    assert(st.state == 2);
    assert(st.arena_base == (uint64_t)-1);
    assert(st.arena_size == 0);
    assert(g_mmap_calls == 5);

    munmap(code, 4096);
    printf("PASS: test_synapse_bootstrapper (len=%zu bytes, state=%llu, arena=0x%llx, size=%llu, calls=%llu)\n",
           len, (unsigned long long)st.state, (unsigned long long)st.arena_base,
           (unsigned long long)st.arena_size, (unsigned long long)st.call_count);
    return 0;
}
