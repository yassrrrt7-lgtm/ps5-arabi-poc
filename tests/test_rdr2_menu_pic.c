#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RDR2_HOST_TEST 1
#include "../ps5_hub/rdr2_menu_pic.c"

static uint64_t g_last_args[6];
static const char *g_last_str = NULL;
static uint64_t g_last_len = 0;

static uint64_t mock_orig_styled_set_text(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                          uint64_t rcx, uint64_t r8, uint64_t r9) {
    g_last_args[0] = rdi;
    g_last_args[1] = rsi;
    g_last_args[2] = rdx;
    g_last_args[3] = rcx;
    g_last_args[4] = r8;
    g_last_args[5] = r9;
    g_last_str = (const char *)(uintptr_t)rsi;
    g_last_len = rdx;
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
    st.orig_get_text = (uint64_t)(uintptr_t)mock_orig_styled_set_text;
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

    /* 2. Test GFxStyledText::SetText: mode=0 (passthrough + logging + len=-1) */
    st.mode = 0;
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)"Settings", (uint64_t)-1, 1, 0x55, 0x66) == 1);
    assert(strcmp(g_last_str, "Settings") == 0);
    assert(g_last_len == (uint64_t)-1);
    assert(st.log_count == 1);
    assert(strcmp(st.logs[0].orig, "Settings") == 0);

    /* 3. Test mode=2 with explicit len: must update rdx (len) to new string length! */
    st.mode = 2;
    const char *non_nul_slice = "Invert LookXYZ";
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)non_nul_slice, 11, 1, 0, 0) == 1);
    assert(strcmp(g_last_str, "[AR] Invert Look") == 0);
    assert(g_last_len == strlen("[AR] Invert Look"));

    /* 4. Test HTML tag skip ('<') & [AR] skip (no double prefix, no logging) */
    uint32_t prev_logs = st.log_count;
    const char *html_str = "<font size='18'>Settings</font>";
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)html_str, (uint64_t)-1, 1, 0, 0) == 1);
    assert(strcmp(g_last_str, html_str) == 0);
    assert(st.log_count == prev_logs);

    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)"[AR] Controls", 13, 1, 0, 0) == 1);
    assert(strcmp(g_last_str, "[AR] Controls") == 0);
    assert(st.log_count == prev_logs);

    /* 5. Test mode=1 (Arabic shaped + RTL + updated len) */
    st.mode = 1;
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)"Vibration", (uint64_t)-1, 0, 0, 0) == 1);
    assert(has_pfb_utf8(g_last_str));
    assert(g_last_len == strlen(g_last_str));

    /* NULL / len==0 safety */
    assert(rdr2_hook_entry_0(0, 0, 0, 0, 0, 0) == 1);
    assert(rdr2_hook_entry_0(0, (uint64_t)(uintptr_t)"Controls", 0, 0, 0, 0) == 1);

    /* 6. Test 128-entry ring buffer wraparound */
    for (uint32_t i = 0; i < 150; i++) {
        char dyn[32];
        snprintf(dyn, sizeof(dyn), "MENU_%04u", i);
        rdr2_hook_entry_0(0, (uint64_t)(uintptr_t)dyn, (uint64_t)-1, 0, 0, 0);
    }
    assert(st.log_count == RDR2_LOG_CAP);
    assert(st.log_write_idx >= 150);

    printf("PASS: test_rdr2_menu_pic (GFxStyledText::SetText, len-update, HTML/AR skip, mode 0/1/2, 128-entry ring)\n");
    return 0;
}
