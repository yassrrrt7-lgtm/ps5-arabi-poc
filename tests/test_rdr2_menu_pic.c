#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RDR2_HOST_TEST 1
#include "../ps5_hub/rdr2_menu_pic.c"

static uint64_t g_last_args[6];

static const char *mock_orig_get_text(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                      uint64_t rcx, uint64_t r8, uint64_t r9) {
    g_last_args[0] = rdi;
    g_last_args[1] = rsi;
    g_last_args[2] = rdx;
    g_last_args[3] = rcx;
    g_last_args[4] = r8;
    g_last_args[5] = r9;

    uint32_t h = (uint32_t)rdi;
    switch (h) {
        case 0x1001: return "STORY";
        case 0x1002: return "Settings";
        case 0x1003: return "controls";
        case 0x1004: return "Saving and Loading";
        case 0x1005: return "Social Club";
        case 0x1006: return "Unknown Menu Item";
        case 0x1007: return "";
        case 0x1008: return NULL;
        default: {
            static char dyn[32];
            snprintf(dyn, sizeof(dyn), "KEY_%04X", h & 0xFFFFu);
            return dyn;
        }
    }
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
    st.orig_get_text = (uint64_t)(uintptr_t)mock_orig_get_text;
    rdr2_set_state(&st);

    /* 1. Test all 32 entries via rdr2_translate_and_shape_str (case-insensitive) */
    char buf[256];
    const char *sample_cases[] = {
        "STORY", "online", "Settings", "CONTROLS", "Audio", "Display", "Camera",
        "General", "Language", "Resume", "Map", "Progress", "Player", "Help",
        "Quit", "Exit Game", "Graphics", "Subtitles", "Brightness", "New Game",
        "Load Game", "Play", "Social Club", "Accessibility", "Saving and Loading",
        "Continue", "Options", "Back", "Confirm", "Cancel", "Yes", "No"
    };
    size_t n_cases = sizeof(sample_cases) / sizeof(sample_cases[0]);
    for (size_t i = 0; i < n_cases; i++) {
        size_t n = rdr2_translate_and_shape_str(sample_cases[i], buf, sizeof(buf));
        assert(n > 0);
        assert(buf[n] == '\0');
        assert(has_pfb_utf8(buf));
    }
    assert(rdr2_translate_and_shape_str("NotInTable", buf, sizeof(buf)) == 0);

    /* 2. Test Post-Lookup hook: mode=0 (passthrough + logging + 6-arg forwarding) */
    st.mode = 0;
    const char *r0 = rdr2_hook_entry(0x1002, 0x22, 0x33, 0x44, 0x55, 0x66);
    assert(strcmp(r0, "Settings") == 0);
    assert(g_last_args[0] == 0x1002 && g_last_args[1] == 0x22 &&
           g_last_args[2] == 0x33 && g_last_args[3] == 0x44 &&
           g_last_args[4] == 0x55 && g_last_args[5] == 0x66);
    assert(st.log_count == 1);
    assert(st.logs[0].hash == 0x1002);
    assert(strcmp(st.logs[0].orig, "Settings") == 0);
    assert(st.logs[0].seen_count == 1);

    /* 3. Test mode=2 (Latin test "[AR] <orig>") */
    st.mode = 2;
    const char *r2 = rdr2_hook_entry(0x1002, 0, 0, 0, 0, 0);
    assert(strcmp(r2, "[AR] Settings") == 0);
    assert(st.logs[0].seen_count == 2);
    assert(st.log_count == 1);

    const char *r2_sl = rdr2_hook_entry(0x1004, 0, 0, 0, 0, 0);
    assert(strcmp(r2_sl, "[AR] Saving and Loading") == 0);

    /* 4. Test mode=1 (Arabic shaped + RTL) */
    st.mode = 1;
    const char *r1 = rdr2_hook_entry(0x1001, 0, 0, 0, 0, 0);
    assert(has_pfb_utf8(r1));
    const char *r1_unk = rdr2_hook_entry(0x1006, 0, 0, 0, 0, 0);
    assert(strcmp(r1_unk, "Unknown Menu Item") == 0);

    /* Empty / NULL orig must passthrough safely without logging */
    uint32_t prev_logs = st.log_count;
    assert(strcmp(rdr2_hook_entry(0x1007, 0, 0, 0, 0, 0), "") == 0);
    assert(rdr2_hook_entry(0x1008, 0, 0, 0, 0, 0) == NULL);
    assert(st.log_count == prev_logs);

    /* 5. Test 128-entry ring buffer wraparound */
    for (uint32_t i = 0; i < 150; i++) {
        rdr2_hook_entry(0x2000u + i, 0, 0, 0, 0, 0);
    }
    assert(st.log_count == RDR2_LOG_CAP);
    assert(st.log_write_idx >= 150);

    printf("PASS: test_rdr2_menu_pic (32/32 strings, mode 0/1/2, 6-arg forward, 128-entry ring buffer)\n");
    return 0;
}
