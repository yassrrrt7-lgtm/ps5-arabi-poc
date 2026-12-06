#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../ps5_hub/arabi_shaper.c"

static void test_strip_bidi_and_basic_shaping(void) {
    /* "\u200Fمرحبا\u202C" -> shaped and reversed visual RTL */
    const char *in = "\xE2\x80\x8F\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7\xE2\x80\xAC";
    char out[256];
    size_t n = arabi_shape_utf8(in, strlen(in), out, sizeof(out), 0);
    assert(n > 0);
    /* No hidden BiDi controls remain */
    assert(strstr(out, "\xE2\x80\x8F") == NULL);
    assert(strstr(out, "\xE2\x80\xAC") == NULL);
    /* Expected visual order: ALEF_FIN(FE8E), BEH_MED(FE92), HAH_INI(FEA3), REH_FIN(FEAE), MEEM_INI(FEE3) */
    const char *expected = "\xEF\xBA\x8E\xEF\xBA\x92\xEF\xBA\xA3\xEF\xBA\xAE\xEF\xBB\xA3";
    assert(strcmp(out, expected) == 0);
    printf("[PASS] test_strip_bidi_and_basic_shaping\n");
}

static void test_lam_alef_ligature(void) {
    /* "سلام" -> SEEN_INI(FEB3), LAM_ALEF_FIN(FEFC), MEEM_ISO(FEE1) -> visual: MEEM_ISO, LAM_ALEF_FIN, SEEN_INI */
    const char *in = "\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85";
    char out[256];
    arabi_shape_utf8(in, strlen(in), out, sizeof(out), 0);
    const char *expected = "\xEF\xBB\xA1\xEF\xBB\xBC\xEF\xBA\xB3";
    assert(strcmp(out, expected) == 0);
    printf("[PASS] test_lam_alef_ligature\n");
}

static void test_tags_and_digits_preserved(void) {
    const char *in = "<color=red>\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 2026 {0} %s</color>";
    char out[512];
    arabi_shape_utf8(in, strlen(in), out, sizeof(out), 0);
    assert(strstr(out, "<color=red>") != NULL);
    assert(strstr(out, "</color>") != NULL);
    assert(strstr(out, "2026") != NULL);
    assert(strstr(out, "{0}") != NULL);
    assert(strstr(out, "%s") != NULL);
    printf("[PASS] test_tags_and_digits_preserved: %s\n", out);
}

static void test_wrap_and_newlines(void) {
    const char *in = "\xD9\x87\xD8\xB0\xD8\xA7 \xD9\x86\xD8\xB5 \xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A \xD8\xB7\xD9\x88\xD9\x8A\xD9\x84 \xD8\xAC\xD8\xAF\xD8\xA7\n\xD8\xB3\xD8\xB7\xD8\xB1 2";
    char out[512];
    arabi_shape_utf8(in, strlen(in), out, sizeof(out), 12);
    int nl_count = 0;
    for (size_t i = 0; out[i]; i++) {
        if (out[i] == '\n') nl_count++;
    }
    assert(nl_count >= 2);
    assert(strstr(out, "2") != NULL);
    printf("[PASS] test_wrap_and_newlines (newlines=%d)\n", nl_count);
}

static void test_pure_ltr(void) {
    const char *in = "Hello World 123 <br> %s";
    char out[256];
    arabi_shape_utf8(in, strlen(in), out, sizeof(out), 0);
    assert(strcmp(out, in) == 0);
    printf("[PASS] test_pure_ltr\n");
}

int main(void) {
    test_strip_bidi_and_basic_shaping();
    test_lam_alef_ligature();
    test_tags_and_digits_preserved();
    test_wrap_and_newlines();
    test_pure_ltr();
    printf("ALL ARABI_SHAPER TESTS PASSED (5/5)\n");
    return 0;
}
