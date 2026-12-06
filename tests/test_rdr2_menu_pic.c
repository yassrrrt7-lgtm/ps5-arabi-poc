#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RDR2_HOST_TEST 1
#include "../ps5_hub/rdr2_menu_pic.c"

static uint64_t g_last_args[6];
static GFxValueRaw g_last_copied_val;
static const char *g_last_set_text_str = NULL;

static uint64_t mock_orig_set_member(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                     uint64_t rcx, uint64_t r8, uint64_t r9) {
    g_last_args[0] = rdi;
    g_last_args[1] = rsi;
    g_last_args[2] = rdx;
    g_last_args[3] = rcx;
    g_last_args[4] = r8;
    g_last_args[5] = r9;
    if (rcx) {
        g_last_copied_val = *(const GFxValueRaw *)(uintptr_t)rcx;
    }
    return 1;
}

static uint64_t mock_orig_set_text(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                   uint64_t rcx, uint64_t r8, uint64_t r9) {
    (void)rdi; (void)rsi; (void)rcx; (void)r8; (void)r9;
    g_last_set_text_str = (const char *)(uintptr_t)rdx;
    return 1;
}

static int has_pfb_utf8(const char *s) {
    for (size_t k = 0; s[k] && s[k + 1] && s[k + 2]; k++) {
        if ((uint8_t)s[k] == 0xEF &&
            ((uint8_t)s[k + 1] == 0xBA || (uint8_t)s[k + 1] == 0xBB)) {
            return 1;
        }
    }
    return 0;
}

int main(void) {
    Rdr2HookState st;
    memset(&st, 0, sizeof(st));
    st.orig_get_text = (uint64_t)(uintptr_t)mock_orig_set_member;
    st.orig_get_text_1 = (uint64_t)(uintptr_t)mock_orig_set_text;
    rdr2_set_state(&st);

    /* 1. Test settings & menu entries via rdr2_translate_and_shape_str (case-insensitive) */
    char buf[256];
    const char *sample_cases[] = {
        "Controls", "Invert Look", "Vibration", "Targeting", "Third Person",
        "First Person", "Display", "Audio", "Camera", "General", "Map",
        "Help", "Progress", "Player", "Story", "Social Club", "Settings",
        "Back", "Select", "Restore All", "Restore Default"
    };
    size_t n_cases = sizeof(sample_cases) / sizeof(sample_cases[0]);
    for (size_t i = 0; i < n_cases; i++) {
        size_t n = rdr2_translate_and_shape_str(sample_cases[i], buf, sizeof(buf));
        assert(n > 0);
        assert(buf[n] == '\0');
        assert(has_pfb_utf8(buf));
    }
    assert(rdr2_translate_and_shape_str("NotInTable", buf, sizeof(buf)) == 0);

    /* 2. Test SetMember: mode=0 (passthrough + logging + 6-arg forwarding) */
    st.mode = 0;
    GFxValueRaw orig_val = {0x11223344ULL, 4u, 0u, (uint64_t)(uintptr_t)"Settings", 0x99ULL};
    assert(rdr2_hook_entry_0(0x11, 0x22, (uint64_t)(uintptr_t)"text", (uint64_t)(uintptr_t)&orig_val, 1, 0x66) == 1);
    assert(g_last_args[3] == (uint64_t)(uintptr_t)&orig_val);
    assert(st.log_count == 1);
    assert(strcmp(st.logs[0].orig, "Settings") == 0);

    /* 3. Test SetMember mode=2: original const GFxValue must NOT be modified; tmp must be unmanaged VT_String (4) */
    st.mode = 2;
    GFxValueRaw managed_val;
    const char *managed_str = "Invert Look";
    managed_val.pObjectInterface = 0xDEADBEEFULL;
    managed_val.Type = 0x44u; /* VT_StringManaged */
    managed_val._pad = 0;
    managed_val.Value = (uint64_t)(uintptr_t)&managed_str; /* GASStringNode* whose +0x00 is const char* */
    managed_val.DataAux = 0xCAFEBABEULL;

    assert(rdr2_hook_entry_0(0x11, 0x22, (uint64_t)(uintptr_t)"label", (uint64_t)(uintptr_t)&managed_val, 0, 0) == 1);
    /* Original struct untouched */
    assert(managed_val.pObjectInterface == 0xDEADBEEFULL);
    assert(managed_val.Type == 0x44u);
    assert(managed_val.Value == (uint64_t)(uintptr_t)&managed_str);
    /* Forwarded tmp struct is unmanaged VT_String=4 pointing to "[AR] Invert Look" */
    assert(g_last_args[3] != (uint64_t)(uintptr_t)&managed_val);
    assert(g_last_copied_val.pObjectInterface == 0);
    assert(g_last_copied_val.Type == 4u);
    assert(strcmp((const char *)(uintptr_t)g_last_copied_val.Value, "[AR] Invert Look") == 0);

    /* 4. Test SetText (rdr2_hook_entry_1) mode=2 & mode=1 & [AR] ignore */
    assert(rdr2_hook_entry_1(0x11, 0x22, (uint64_t)(uintptr_t)"Controls", 1, 0, 0) == 1);
    assert(strcmp(g_last_set_text_str, "[AR] Controls") == 0);

    uint32_t prev_logs = st.log_count;
    assert(rdr2_hook_entry_1(0x11, 0x22, (uint64_t)(uintptr_t)"[AR] Controls", 1, 0, 0) == 1);
    assert(strcmp(g_last_set_text_str, "[AR] Controls") == 0);
    assert(st.log_count == prev_logs);

    st.mode = 1;
    assert(rdr2_hook_entry_1(0x11, 0x22, (uint64_t)(uintptr_t)"Vibration", 0, 0, 0) == 1);
    assert(has_pfb_utf8(g_last_set_text_str));

    /* NULL / empty / NULL-node safety */
    GFxValueRaw null_val = {0, 4u, 0, 0, 0};
    assert(rdr2_hook_entry_0(0, 0, 0, (uint64_t)(uintptr_t)&null_val, 0, 0) == 1);
    assert(rdr2_hook_entry_1(0, 0, 0, 0, 0, 0) == 1);

    /* 5. Test 128-entry ring buffer wraparound */
    for (uint32_t i = 0; i < 150; i++) {
        char dyn[32];
        snprintf(dyn, sizeof(dyn), "MENU_%04u", i);
        rdr2_hook_entry_1(0, 0, (uint64_t)(uintptr_t)dyn, 0, 0, 0);
    }
    assert(st.log_count == RDR2_LOG_CAP);
    assert(st.log_write_idx >= 150);

    printf("PASS: test_rdr2_menu_pic (Scaleform SetMember+SetText, GFxValue stack-copy, mode 0/1/2, 128-entry ring)\n");
    return 0;
}
