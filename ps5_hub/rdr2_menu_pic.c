/*
 * ARABI-SYNAPSE v3.6 — RDR2 (CUSA08519) Freestanding PIC Scaleform Hook
 * Zero libc / zero malloc / zero GOT-PLT dependencies.
 *
 * Target functions (both share 6-byte prologue 55 48 89 E5 41 57):
 *   +0x00: 0x55cd7c0 — GFxValue::ObjectInterface::SetMember(this, pdata, name, val, isdobj)
 *   +0x10: 0x55cf030 — GFxValue::ObjectInterface::SetText(this, pdata, putf8str, isHTML)
 *   st->orig_get_text / _1 point to 18-byte Trampolines inside arena_rx.
 *
 * Flat PIC binary layout (when compiled with -DRDR2_PIC_FLAT):
 *   +0x00: jmp rdr2_hook_entry_0 (5 bytes) + 3 bytes NOP
 *   +0x08: uint64_t state_va     (patched by arabi_hub.c to arena_rw before copyin)
 *   +0x10: jmp rdr2_hook_entry_1 (5 bytes) + 3 bytes NOP
 *   +0x18: jmp rdr2_hook_entry_2 (5 bytes) + 3 bytes NOP (unused/passthrough)
 *
 * Host test mode (default / -DRDR2_HOST_TEST):
 *   Uses rdr2_set_state(Rdr2HookState *st).
 */
#include <stdint.h>
#include <stddef.h>
#include "arabi_shaper.c"
#include "rdr2_hook_types.h"

typedef struct {
    char en[24];
    char ar_utf8[40];
} Rdr2MenuStrEntry;

static const Rdr2MenuStrEntry RDR2_MENU_STR_TABLE[] = {
    {"Story",              "\xD8\xA7\xD9\x84\xD9\x82\xD8\xB5\xD8\xA9"}, /* القصة */
    {"Online",             "\xD8\xA7\xD9\x84\xD8\xA3\xD9\x88\xD9\x86\xD9\x84\xD8\xA7\xD9\x8A\xD9\x86"}, /* الأونلاين */
    {"Settings",           "\xD8\xA7\xD9\x84\xD8\xA5\xD8\xB9\xD8\xAF\xD8\xA7\xD8\xAF\xD8\xA7\xD8\xAA"}, /* الإعدادات */
    {"Controls",           "\xD8\xA7\xD9\x84\xD8\xAA\xD8\xAD\xD9\x83\xD9\x85"}, /* التحكم */
    {"Audio",              "\xD8\xA7\xD9\x84\xD8\xB5\xD9\x88\xD8\xAA"}, /* الصوت */
    {"Display",            "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xB6"}, /* العرض */
    {"Camera",             "\xD8\xA7\xD9\x84\xD9\x83\xD8\xA7\xD9\x85\xD9\x8A\xD8\xB1\xD8\xA7"}, /* الكاميرا */
    {"General",            "\xD8\xB9\xD8\xA7\xD9\x85"}, /* عام */
    {"Language",           "\xD8\xA7\xD9\x84\xD9\x84\xD8\xBA\xD8\xA9"}, /* اللغة */
    {"Resume",             "\xD8\xA7\xD8\xB3\xD8\xAA\xD8\xA6\xD9\x86\xD8\xA7\xD9\x81"}, /* استئناف */
    {"Map",                "\xD8\xA7\xD9\x84\xD8\xAE\xD8\xB1\xD9\x8A\xD8\xB7\xD8\xA9"}, /* الخريطة */
    {"Progress",           "\xD8\xA7\xD9\x84\xD8\xAA\xD9\x82\xD8\xAF\xD9\x85"}, /* التقدم */
    {"Player",             "\xD8\xA7\xD9\x84\xD9\x84\xD8\xA7\xD8\xB9\xD8\xA8"}, /* اللاعب */
    {"Help",               "\xD9\x85\xD8\xB3\xD8\xA7\xD8\xB9\xD8\xAF\xD8\xA9"}, /* مساعدة */
    {"Quit",               "\xD8\xAE\xD8\xB1\xD9\x88\xD8\xAC"}, /* خروج */
    {"Exit Game",          "\xD8\xA5\xD9\x86\xD9\x87\xD8\xA7\xD8\xA1 \xD8\xA7\xD9\x84\xD9\x84\xD8\xB9\xD8\xA8\xD8\xA9"}, /* إنهاء اللعبة */
    {"Graphics",           "\xD8\xA7\xD9\x84\xD8\xB1\xD8\xB3\xD9\x88\xD9\x85\xD8\xA7\xD8\xAA"}, /* الرسومات */
    {"Subtitles",          "\xD8\xA7\xD9\x84\xD8\xAA\xD8\xB1\xD8\xAC\xD9\x85\xD8\xA9"}, /* الترجمة */
    {"Brightness",         "\xD8\xA7\xD9\x84\xD8\xB3\xD8\xB7\xD9\x88\xD8\xB9"}, /* السطوع */
    {"New Game",           "\xD9\x84\xD8\xB9\xD8\xA8\xD8\xA9 \xD8\xAC\xD8\xAF\xD9\x8A\xD8\xAF\xD8\xA9"}, /* لعبة جديدة */
    {"Load Game",          "\xD8\xAA\xD8\xAD\xD9\x85\xD9\x8A\xD9\x84 \xD9\x84\xD8\xB9\xD8\xA8\xD8\xA9"}, /* تحميل لعبة */
    {"Play",               "\xD9\x84\xD8\xB9\xD8\xA8"}, /* لعب */
    {"Social Club",        "\xD8\xA7\xD9\x84\xD9\x86\xD8\xA7\xD8\xAF\xD9\x8A \xD8\xA7\xD9\x84\xD8\xA7\xD8\xAC\xD8\xAA\xD9\x85\xD8\xA7\xD8\xB9\xD9\x8A"}, /* النادي الاجتماعي */
    {"Accessibility",      "\xD8\xA5\xD9\x85\xD9\x83\xD8\xA7\xD9\x86\xD9\x8A\xD8\xA9 \xD8\xA7\xD9\x84\xD9\x88\xD8\xB5\xD9\x88\xD9\x84"}, /* إمكانية الوصول */
    {"Saving and Loading", "\xD8\xA7\xD9\x84\xD8\xAD\xD9\x81\xD8\xB8 \xD9\x88\xD8\xA7\xD9\x84\xD8\xAA\xD8\xAD\xD9\x85\xD9\x8A\xD9\x84"}, /* الحفظ والتحميل */
    {"Continue",           "\xD9\x85\xD8\xAA\xD8\xA7\xD8\xA8\xD8\xB9\xD8\xA9"}, /* متابعة */
    {"Options",            "\xD8\xAE\xD9\x8A\xD8\xA7\xD8\xB1\xD8\xA7\xD8\xAA"}, /* خيارات */
    {"Back",               "\xD8\xB1\xD8\xAC\xD9\x88\xD8\xB9"}, /* رجوع */
    {"Confirm",            "\xD8\xAA\xD8\xA3\xD9\x83\xD9\x8A\xD8\xAF"}, /* تأكيد */
    {"Cancel",             "\xD8\xA5\xD9\x84\xD8\xBA\xD8\xA7\xD8\xA1"}, /* إلغاء */
    {"Yes",                "\xD9\x86\xD8\xB9\xD9\x85"}, /* نعم */
    {"No",                 "\xD9\x84\xD8\xA7"}, /* لا */
    {"Select",             "\xD8\xAA\xD8\xAD\xD8\xAF\xD9\x8A\xD8\xAF"}, /* تحديد */
    {"Restore Default",    "\xD8\xA7\xD8\xB3\xD8\xAA\xD8\xB9\xD8\xA7\xD8\xAF\xD8\xA9 \xD8\xA7\xD9\x84\xD8\xA7\xD9\x81\xD8\xAA\xD8\xB1\xD8\xA7\xD8\xB6\xD9\x8A"}, /* استعادة الافتراضي */
    {"Restore All",        "\xD8\xA7\xD8\xB3\xD8\xAA\xD8\xB9\xD8\xA7\xD8\xAF\xD8\xA9 \xD8\xA7\xD9\x84\xD9\x83\xD9\x84"}, /* استعادة الكل */
    {"Profile Settings",   "\xD8\xA5\xD8\xB9\xD8\xAF\xD8\xA7\xD8\xAF\xD8\xA7\xD8\xAA \xD8\xA7\xD9\x84\xD9\x85\xD9\x84\xD9\x81"}, /* إعدادات الملف */
    {"View Controls",      "\xD8\xB9\xD8\xB1\xD8\xB6 \xD8\xA7\xD9\x84\xD8\xAA\xD8\xAD\xD9\x83\xD9\x85"}, /* عرض التحكم */
    {"Cheats",             "\xD8\xA7\xD9\x84\xD8\xBA\xD8\xB4"}, /* الغش */
    {"Enter Cheat",        "\xD8\xA5\xD8\xAF\xD8\xAE\xD8\xA7\xD9\x84 \xD8\xB4\xD9\x81\xD8\xB1\xD8\xA9"}, /* إدخال شفرة */
    {"Skip",               "\xD8\xAA\xD8\xAE\xD8\xB7\xD9\x8A"}, /* تخطي */
    {"Move",               "\xD8\xAA\xD8\xAD\xD8\xB1\xD9\x8A\xD9\x83"}, /* تحريك */
    {"Save Game",          "\xD8\xAD\xD9\x81\xD8\xB8 \xD8\xA7\xD9\x84\xD9\x84\xD8\xB9\xD8\xA8\xD8\xA9"}, /* حفظ اللعبة */
    {"Pause Menu",         "\xD9\x82\xD8\xA7\xD8\xA6\xD9\x85\xD8\xA9 \xD8\xA7\xD9\x84\xD8\xA5\xD9\x8A\xD9\x82\xD8\xA7\xD9\x81"}, /* قائمة الإيقاف */
    {"Keyboard & Mouse",   "\xD9\x84\xD9\x88\xD8\xAD\xD8\xA9 \xD8\xA7\xD9\x84\xD9\x85\xD9\x81\xD8\xA7\xD8\xAA\xD9\x8A\xD8\xAD \xD9\x88\xD8\xA7\xD9\x84\xD9\x81\xD8\xA3\xD8\xB1\xD8\xA9"}, /* لوحة المفاتيح والفأرة */
    {"Gamepad",            "\xD9\x8A\xD8\xAF \xD8\xA7\xD9\x84\xD8\xAA\xD8\xAD\xD9\x83\xD9\x85"}, /* يد التحكم */
    {"First Person",       "\xD9\x85\xD9\x86\xD8\xB8\xD9\x88\xD8\xB1 \xD8\xA7\xD9\x84\xD8\xB4\xD8\xAE\xD8\xB5 \xD8\xA7\xD9\x84\xD8\xA3\xD9\x88\xD9\x84"}, /* منظور الشخص الأول */
    {"Third Person",       "\xD9\x85\xD9\x86\xD8\xB8\xD9\x88\xD8\xB1 \xD8\xA7\xD9\x84\xD8\xB4\xD8\xAE\xD8\xB5 \xD8\xA7\xD9\x84\xD8\xAB\xD8\xA7\xD9\x84\xD8\xAB"}, /* منظور الشخص الثالث */
    {"HUD",                "\xD9\x88\xD8\xA7\xD8\xAC\xD9\x87\xD8\xA9 \xD8\xA7\xD9\x84\xD9\x84\xD8\xB9\xD8\xA8"}, /* واجهة اللعب */
    {"Radar",              "\xD8\xA7\xD9\x84\xD8\xB1\xD8\xA7\xD8\xAF\xD8\xA7\xD8\xB1"}, /* الرادار */
    {"Notifications",      "\xD8\xA7\xD9\x84\xD8\xA5\xD8\xB4\xD8\xB9\xD8\xA7\xD8\xB1\xD8\xA7\xD8\xAA"}, /* الإشعارات */
    {"Invert Look",        "\xD8\xB9\xD9\x83\xD8\xB3 \xD8\xA7\xD9\x84\xD9\x86\xD8\xB8\xD8\xB1"}, /* عكس النظر */
    {"Vibration",          "\xD8\xA7\xD9\x84\xD8\xA7\xD9\x87\xD8\xAA\xD8\xB2\xD8\xA7\xD8\xB2"}, /* الاهتزاز */
    {"Targeting",          "\xD8\xA7\xD9\x84\xD8\xAA\xD8\xB5\xD9\x88\xD9\x8A\xD8\xA8"} /* التصويب */
};

static size_t pic_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static char pic_tolower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int pic_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        char ca = pic_tolower(*a);
        char cb = pic_tolower(*b);
        if (ca != cb) return (int)(uint8_t)ca - (int)(uint8_t)cb;
        a++;
        b++;
    }
    return (int)(uint8_t)pic_tolower(*a) - (int)(uint8_t)pic_tolower(*b);
}

#ifdef RDR2_PIC_FLAT
__attribute__((section(".text.entry"), naked))
void _start(void) {
    __asm__ volatile(
        "jmp rdr2_hook_entry_0\n\t"
        "nop\n\t"
        "nop\n\t"
        "nop\n\t"
        ".globl rdr2_state_va_slot\n\t"
        "rdr2_state_va_slot:\n\t"
        ".quad 0\n\t"
        "jmp rdr2_hook_entry_1\n\t"
        "nop\n\t"
        "nop\n\t"
        "nop\n\t"
        "jmp rdr2_hook_entry_2\n\t"
        "nop\n\t"
        "nop\n\t"
        "nop\n\t"
    );
}

static inline Rdr2HookState *rdr2_get_state(void) {
    uint64_t val;
    __asm__ volatile("mov rdr2_state_va_slot(%%rip), %0" : "=r"(val));
    return (Rdr2HookState *)(uintptr_t)val;
}
#else
static Rdr2HookState *g_host_rdr2_state = NULL;
void rdr2_set_state(Rdr2HookState *st) { g_host_rdr2_state = st; }
static inline Rdr2HookState *rdr2_get_state(void) { return g_host_rdr2_state; }
#endif

static void rdr2_log_record(Rdr2HookState *st, uint32_t hash, const char *orig) {
    if (__atomic_test_and_set(&st->log_lock, __ATOMIC_ACQUIRE)) return;

    uint32_t n = st->log_count;
    if (n > RDR2_LOG_CAP) n = RDR2_LOG_CAP;
    for (uint32_t i = 0; i < n; i++) {
        if (st->logs[i].hash == hash) {
            __atomic_fetch_add(&st->logs[i].seen_count, 1, __ATOMIC_RELAXED);
            __atomic_clear(&st->log_lock, __ATOMIC_RELEASE);
            return;
        }
    }

    uint32_t widx = __atomic_fetch_add(&st->log_write_idx, 1, __ATOMIC_RELAXED);
    uint32_t idx = widx % RDR2_LOG_CAP;
    st->logs[idx].hash = hash;
    st->logs[idx].seen_count = 1;
    size_t k = 0;
    while (k + 1 < RDR2_LOG_STR_MAX && orig[k]) {
        st->logs[idx].orig[k] = orig[k];
        k++;
    }
    st->logs[idx].orig[k] = '\0';
    if (st->log_count < RDR2_LOG_CAP) st->log_count++;

    __atomic_clear(&st->log_lock, __ATOMIC_RELEASE);
}

static const Rdr2MenuStrEntry *rdr2_match_orig(const char *orig) {
    size_t count = sizeof(RDR2_MENU_STR_TABLE) / sizeof(RDR2_MENU_STR_TABLE[0]);
    for (size_t i = 0; i < count; i++) {
        if (pic_strcasecmp(orig, RDR2_MENU_STR_TABLE[i].en) == 0) {
            return &RDR2_MENU_STR_TABLE[i];
        }
    }
    return NULL;
}

typedef struct {
    uint64_t pObjectInterface; /* +0x00 */
    uint32_t Type;             /* +0x08 (4 = VT_String, 0x44 = VT_StringManaged) */
    uint32_t _pad;             /* +0x0C */
    uint64_t Value;            /* +0x10 (const char* or GASStringNode*) */
    uint64_t DataAux;          /* +0x18 */
} GFxValueRaw;

typedef uint64_t (*rdr2_gfx_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static int pic_has_ar_prefix(const char *s) {
    return (s[0] == '[' && s[1] == 'A' && s[2] == 'R' && s[3] == ']' && s[4] == ' ');
}

static uint32_t pic_joaat(const char *s) {
    if (!s) return 0;
    uint32_t h = 0;
    for (size_t i = 0; i < 128 && s[i]; i++) {
        uint8_t c = (uint8_t)pic_tolower(s[i]);
        h += c;
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

static const char *rdr2_post_lookup(Rdr2HookState *st, uint32_t hash, const char *orig) {
    if (!orig || orig[0] == '\0' || pic_has_ar_prefix(orig)) return orig;

    rdr2_log_record(st, hash, orig);

    if (st->mode == 0) return orig;

    const Rdr2MenuStrEntry *m = rdr2_match_orig(orig);
    if (!m) return orig;

    __atomic_fetch_add(&st->hit_count, 1, __ATOMIC_RELAXED);

    uint32_t slot = __atomic_fetch_add(&st->out_slot, 1, __ATOMIC_RELAXED) % RDR2_OUT_SLOTS;
    char *dst = st->out_tls[slot];

    if (st->mode == 2) {
        const char prefix[5] = {'[', 'A', 'R', ']', ' '};
        size_t pos = 0;
        for (size_t i = 0; i < 5 && pos + 1 < RDR2_OUT_SLOT_SZ; i++) dst[pos++] = prefix[i];
        for (size_t i = 0; orig[i] && pos + 1 < RDR2_OUT_SLOT_SZ; i++) dst[pos++] = orig[i];
        dst[pos] = '\0';
        return dst;
    }

    size_t written = arabi_shape_utf8(m->ar_utf8, pic_strlen(m->ar_utf8), dst, RDR2_OUT_SLOT_SZ, 0);
    if (written == 0) return orig;
    return dst;
}

/* +0x00: 0x55cd7c0 — GFxValue::ObjectInterface::SetMember(this, pdata, name, val, isdobj) */
uint64_t rdr2_hook_entry_0(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_get_text) return 0;
    __atomic_fetch_add(&st->call_count, 1, __ATOMIC_RELAXED);

    const GFxValueRaw *val = (const GFxValueRaw *)(uintptr_t)rcx;
    if (val) {
        uint32_t t = val->Type;
        if ((t & 0x8Fu) == 4u && val->Value != 0) {
            const char *orig = NULL;
            if ((t & 0x40u) == 0u) {
                orig = (const char *)(uintptr_t)val->Value;
            } else {
                const char *const *node = (const char *const *)(uintptr_t)val->Value;
                orig = *node;
            }
            if (orig && orig[0] != '\0') {
                const char *out = rdr2_post_lookup(st, pic_joaat(orig), orig);
                if (out && out != orig) {
                    /* Mandatory safety: never mutate const GFxValue* in-place; pass unmanaged VT_String copy */
                    GFxValueRaw tmp = *val;
                    tmp.pObjectInterface = 0;
                    tmp.Type = 4u;
                    tmp.Value = (uint64_t)(uintptr_t)out;
                    return ((rdr2_gfx_fn_t)(uintptr_t)st->orig_get_text)(
                        rdi, rsi, rdx, (uint64_t)(uintptr_t)&tmp, r8, r9);
                }
            }
        }
    }
    return ((rdr2_gfx_fn_t)(uintptr_t)st->orig_get_text)(rdi, rsi, rdx, rcx, r8, r9);
}

/* +0x10: 0x55cf030 — GFxValue::ObjectInterface::SetText(this, pdata, putf8str, isHTML) */
uint64_t rdr2_hook_entry_1(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_get_text_1) return 0;
    __atomic_fetch_add(&st->call_count, 1, __ATOMIC_RELAXED);

    const char *orig = (const char *)(uintptr_t)rdx;
    if (orig && orig[0] != '\0') {
        const char *out = rdr2_post_lookup(st, pic_joaat(orig), orig);
        if (out && out != orig) {
            rdx = (uint64_t)(uintptr_t)out;
        }
    }
    return ((rdr2_gfx_fn_t)(uintptr_t)st->orig_get_text_1)(rdi, rsi, rdx, rcx, r8, r9);
}

uint64_t rdr2_hook_entry_2(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_get_text_2) return 0;
    return ((rdr2_gfx_fn_t)(uintptr_t)st->orig_get_text_2)(rdi, rsi, rdx, rcx, r8, r9);
}

uint64_t rdr2_hook_entry(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                         uint64_t rcx, uint64_t r8, uint64_t r9) {
    return rdr2_hook_entry_0(rdi, rsi, rdx, rcx, r8, r9);
}

/* Kept for compatibility with unit tests */
size_t rdr2_translate_and_shape_str(const char *orig, char *out_buf, size_t out_cap) {
    if (!orig || !out_buf || out_cap == 0) return 0;
    const Rdr2MenuStrEntry *m = rdr2_match_orig(orig);
    if (!m) return 0;
    return arabi_shape_utf8(m->ar_utf8, pic_strlen(m->ar_utf8), out_buf, out_cap, 0);
}
