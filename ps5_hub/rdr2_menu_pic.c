/*
 * ARABI-SYNAPSE v4.0 — RDR2 (CUSA08519) Freestanding PIC Triple Hook
 * Zero libc / zero malloc / zero GOT-PLT dependencies.
 *
 * Target functions:
 *   +0x00: 0x561cf90 — GFxStyledText::SetText(this, putf8Str, len, ...)   [prol: 55 48 89 E5 41 57]
 *   +0x10: 0x21b6b70 — CText::Get(uint32_t hash in rdi) for footer buttons [prol: 55 48 89 E5 53 50]
 *   +0x18: 0x54d7bb0 — GFxLoaderImpl::CreateMovie_LoadState (font_lib)     [prol: 55 48 89 E5 41 57]
 */
#include <stdint.h>
#include <stddef.h>
#include "arabi_shaper.c"
#include "rdr2_hook_types.h"

typedef struct {
    char en[64];
    char ar_utf8[96];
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
    {"Exit",               "\xD8\xAE\xD8\xB1\xD9\x88\xD8\xAC"}, /* خروج */
    {"Graphics",           "\xD8\xA7\xD9\x84\xD8\xB1\xD8\xB3\xD9\x88\xD9\x85\xD8\xA7\xD8\xAA"}, /* الرسومات */
    {"Subtitles",          "\xD8\xA7\xD9\x84\xD8\xAA\xD8\xB1\xD8\xAC\xD9\x85\xD8\xA9"}, /* الترجمة */
    {"Brightness",         "\xD8\xA7\xD9\x84\xD8\xB3\xD8\xB7\xD9\x88\xD8\xB9"}, /* السطوع */
    {"New Game",           "\xD9\x84\xD8\xB9\xD8\xA8\xD8\xA9 \xD8\xAC\xD8\xAF\xD9\x8A\xD8\xAF\xD8\xA9"}, /* لعبة جديدة */
    {"Load Game",          "\xD8\xAA\xD8\xAD\xD9\x85\xD9\x8A\xD9\x84 \xD9\x84\xD8\xB9\xD8\xA8\xD8\xA9"}, /* تحميل لعبة */
    {"Play",               "\xD9\x84\xD8\xB9\xD8\xA8"}, /* لعب */
    {"Social Club",        "\xD8\xB3\xD9\x88\xD8\xB4\xD9\x8A\xD8\xA7\xD9\x84 \xD9\x83\xD9\x84\xD9\x88\xD8\xA8"}, /* سوشيال كلوب */
    {"Accessibility",      "\xD8\xA5\xD9\x85\xD9\x83\xD8\xA7\xD9\x86\xD9\x8A\xD8\xA9 \xD8\xA7\xD9\x84\xD9\x88\xD8\xB5\xD9\x88\xD9\x84"}, /* إمكانية الوصول */
    {"Saving and Loading", "\xD8\xA7\xD9\x84\xD8\xAD\xD9\x81\xD8\xB8 \xD9\x88\xD8\xA7\xD9\x84\xD8\xAA\xD8\xAD\xD9\x85\xD9\x8A\xD9\x84"}, /* الحفظ والتحميل */
    {"Continue",           "\xD9\x85\xD8\xAA\xD8\xA7\xD8\xA8\xD8\xB9\xD8\xA9"}, /* متابعة */
    {"Options",            "\xD8\xAE\xD9\x8A\xD8\xA7\xD8\xB1\xD8\xA7\xD8\xAA"}, /* خيارات */
    {"Back",               "\xD8\xB1\xD8\xAC\xD9\x88\xD8\xB9"}, /* رجوع */
    {"Confirm",            "\xD8\xAA\xD8\xA3\xD9\x83\xD9\x8A\xD8\xAF"}, /* تأكيد */
    {"Cancel",             "\xD8\xA5\xD9\x84\xD8\xBA\xD8\xA7\xD8\xA1"}, /* إلغاء */
    {"Yes",                "\xD9\x86\xD8\xB9\xD9\x85"}, /* نعم */
    {"No",                 "\xD9\x84\xD8\xA7"}, /* لا */
    {"Select",             "\xD8\xA7\xD8\xAE\xD8\xAA\xD9\x8A\xD8\xA7\xD8\xB1"}, /* اختيار */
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
    {"First Person",       "\xD8\xA7\xD9\x84\xD8\xB4\xD8\xAE\xD8\xB5 \xD8\xA7\xD9\x84\xD8\xA3\xD9\x88\xD9\x84"}, /* الشخص الأول */
    {"Third Person",       "\xD8\xA7\xD9\x84\xD8\xB4\xD8\xAE\xD8\xB5 \xD8\xA7\xD9\x84\xD8\xAB\xD8\xA7\xD9\x84\xD8\xAB"}, /* الشخص الثالث */
    {"HUD",                "\xD9\x88\xD8\xA7\xD8\xAC\xD9\x87\xD8\xA9 \xD8\xA7\xD9\x84\xD9\x84\xD8\xB9\xD8\xA8"}, /* واجهة اللعب */
    {"Radar",              "\xD8\xA7\xD9\x84\xD8\xB1\xD8\xA7\xD8\xAF\xD8\xA7\xD8\xB1"}, /* الرادار */
    {"Notifications",      "\xD8\xA7\xD9\x84\xD8\xA5\xD8\xB4\xD8\xB9\xD8\xA7\xD8\xB1\xD8\xA7\xD8\xAA"}, /* الإشعارات */
    {"Invert Look",        "\xD8\xB9\xD9\x83\xD8\xB3 \xD8\xA7\xD9\x84\xD9\x83\xD8\xA7\xD9\x85\xD9\x8A\xD8\xB1\xD8\xA7"}, /* عكس الكاميرا */
    {"Vibration",          "\xD8\xA7\xD9\x84\xD8\xA7\xD9\x87\xD8\xAA\xD8\xB2\xD8\xA7\xD8\xB2"}, /* الاهتزاز */
    {"Targeting",          "\xD8\xA7\xD9\x84\xD8\xAA\xD8\xB5\xD9\x88\xD9\x8A\xD8\xA8"}, /* التصويب */
    {"On",                 "\xD8\xAA\xD8\xB4\xD8\xBA\xD9\x8A\xD9\x84"}, /* تشغيل */
    {"Off",                "\xD8\xA5\xD9\x8A\xD9\x82\xD8\xA7\xD9\x81"}, /* إيقاف */
    {"Normal",             "\xD8\xB9\xD8\xA7\xD8\xAF\xD9\x8A"}, /* عادي */
    {"Standard",           "\xD9\x82\xD9\x8A\xD8\xA7\xD8\xB3\xD9\x8A"}, /* قياسي */
    {"Look Sensitivity",   "\xD8\xAD\xD8\xB3\xD8\xA7\xD8\xB3\xD9\x8A\xD8\xA9 \xD8\xA7\xD9\x84\xD9\x86\xD8\xB8\xD8\xB1"}, /* حساسية النظر */
    {"Aim Sensitivity",    "\xD8\xAD\xD8\xB3\xD8\xA7\xD8\xB3\xD9\x8A\xD8\xA9 \xD8\xA7\xD9\x84\xD8\xAA\xD8\xB5\xD9\x88\xD9\x8A\xD8\xA8"}, /* حساسية التصويب */
    {"Aim/Look Acceleration", "\xD8\xAA\xD8\xB3\xD8\xA7\xD8\xB1\xD8\xB9 \xD8\xA7\xD9\x84\xD8\xAA\xD8\xB5\xD9\x88\xD9\x8A\xD8\xA8 \xD9\x88\xD8\xA7\xD9\x84\xD9\x86\xD8\xB8\xD8\xB1"}, /* تسارع التصويب والنظر */
    {"Aim/Look Dead Zone", "\xD9\x86\xD8\xB7\xD8\xA7\xD9\x82 \xD8\xA7\xD9\x84\xD8\xB9\xD8\xB5\xD8\xA7 \xD8\xA7\xD9\x84\xD9\x85\xD9\x8A\xD8\xAA"}, /* نطاق العصا الميت */
    {"Lock-On Mode (On-Foot)", "\xD9\x88\xD8\xB6\xD8\xB9 \xD8\xA7\xD9\x84\xD8\xAA\xD8\xAB\xD8\xA8\xD9\x8A\xD8\xAA (\xD8\xB3\xD9\x8A\xD8\xB1\xD8\xA7\xD9\x8B)"}, /* وضع التثبيت (سيراً) */
    {"Aim Assist Strength (On-Foot)", "\xD9\x82\xD9\x88\xD8\xA9 \xD9\x85\xD8\xB3\xD8\xA7\xD8\xB9\xD8\xAF \xD8\xA7\xD9\x84\xD8\xAA\xD8\xB5\xD9\x88\xD9\x8A\xD8\xA8 (\xD8\xB3\xD9\x8A\xD8\xB1\xD8\xA7\xD9\x8B)"}, /* قوة مساعد التصويب (سيراً) */
    {"Lock-On Mode (Mount/Vehicle)", "\xD9\x88\xD8\xB6\xD8\xB9 \xD8\xA7\xD9\x84\xD8\xAA\xD8\xAB\xD8\xA8\xD9\x8A\xD8\xAA (\xD8\xA7\xD9\x84\xD9\x85\xD8\xB7\xD9\x8A\xD8\xA9)"}, /* وضع التثبيت (المطية) */
    {"Aim Assist Strength (Mount/Vehicle)", "\xD9\x82\xD9\x88\xD8\xA9 \xD9\x85\xD8\xB3\xD8\xA7\xD8\xB9\xD8\xAF \xD8\xA7\xD9\x84\xD8\xAA\xD8\xB5\xD9\x88\xD9\x8A\xD8\xA8 (\xD8\xA7\xD9\x84\xD9\x85\xD8\xB7\xD9\x8A\xD8\xA9)"}, /* قوة مساعد التصويب (المطية) */
    {"Third Person Controls", "\xD8\xAA\xD8\xAD\xD9\x83\xD9\x85 \xD8\xA7\xD9\x84\xD8\xB4\xD8\xAE\xD8\xB5 \xD8\xA7\xD9\x84\xD8\xAB\xD8\xA7\xD9\x84\xD8\xAB"}, /* تحكم الشخص الثالث */
    {"First Person Controls", "\xD8\xAA\xD8\xAD\xD9\x83\xD9\x85 \xD8\xA7\xD9\x84\xD8\xB4\xD8\xAE\xD8\xB5 \xD8\xA7\xD9\x84\xD8\xA3\xD9\x88\xD9\x84"}, /* تحكم الشخص الأول */
    {"Horse Control (Third Person)", "\xD8\xAA\xD8\xAD\xD9\x83\xD9\x85 \xD8\xA7\xD9\x84\xD8\xAD\xD8\xB5\xD8\xA7\xD9\x86"}, /* تحكم الحصان */
    {"Camera Relative",    "\xD8\xAD\xD8\xB3\xD8\xA8 \xD8\xA7\xD9\x84\xD9\x83\xD8\xA7\xD9\x85\xD9\x8A\xD8\xB1\xD8\xA7"}, /* حسب الكاميرا */
    {"Running Mode (On-Foot Only)", "\xD9\x88\xD8\xB6\xD8\xB9 \xD8\xA7\xD9\x84\xD8\xB1\xD9\x83\xD8\xB6"}, /* وضع الركض */
    {"Hold to Run",        "\xD8\xA7\xD9\x84\xD8\xB6\xD8\xBA\xD8\xB7 \xD8\xA7\xD9\x84\xD9\x85\xD8\xB3\xD8\xAA\xD9\x85\xD8\xB1 \xD9\x84\xD9\x84\xD8\xB1\xD9\x83\xD8\xB6"}, /* الضغط المستمر للركض */
    {"Tap Assist",         "\xD9\x85\xD8\xB3\xD8\xA7\xD8\xB9\xD8\xAF \xD8\xA7\xD9\x84\xD9\x86\xD9\x82\xD8\xB1"}, /* مساعد النقر */
    {"Tap to Hold Delay",  "\xD8\xAA\xD8\xA3\xD8\xAE\xD9\x8A\xD8\xB1 \xD8\xA7\xD9\x84\xD9\x86\xD9\x82\xD8\xB1"}, /* تأخير النقر */
    {"Loading",            "\xD8\xAC\xD8\xA7\xD8\xB1\xD9\x8A \xD8\xA7\xD9\x84\xD8\xAA\xD8\xAD\xD9\x85\xD9\x8A\xD9\x84"}, /* جاري التحميل */
    {"Alert",              "\xD8\xAA\xD9\x86\xD8\xA8\xD9\x8A\xD9\x87"}, /* تنبيه */
    {"FEED",               "\xD8\xA7\xD9\x84\xD8\xA3\xD8\xAE\xD8\xA8\xD8\xA7\xD8\xB1"}, /* الأخبار */
    {"PHOTOS",             "\xD8\xA7\xD9\x84\xD8\xB5\xD9\x88\xD8\xB1"}, /* الصور */
    {"Arthur",             "\xD8\xA2\xD8\xB1\xD8\xAB\xD8\xB1"}, /* آرثر */
    {"Horse",              "\xD8\xA7\xD9\x84\xD8\xAD\xD8\xB5\xD8\xA7\xD9\x86"}, /* الحصان */
    {"Invert the Y-axis of the main camera and aiming control", "\xD8\xB9\xD9\x83\xD8\xB3 \xD8\xA7\xD9\x84\xD9\x85\xD8\xAD\xD9\x88\xD8\xB1 \xD8\xA7\xD9\x84\xD8\xB1\xD8\xA3\xD8\xB3\xD9\x8A \xD9\x84\xD9\x84\xD9\x83\xD8\xA7\xD9\x85\xD9\x8A\xD8\xB1\xD8\xA7 \xD9\x88\xD8\xA7\xD9\x84\xD8\xAA\xD8\xB5\xD9\x88\xD9\x8A\xD8\xA8"} /* عكس المحور الرأسي للكاميرا والتصويب */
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

static int pic_ends_with_ci(const char *s, const char *sfx) {
    if (!s || !sfx) return 0;
    size_t sl = pic_strlen(s);
    size_t xl = pic_strlen(sfx);
    if (sl < xl) return 0;
    return pic_strcasecmp(s + (sl - xl), sfx) == 0;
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
        "jmp rdr2_hook_entry_3\n\t"
        "nop\n\t"
        "nop\n\t"
        "nop\n\t"
        "jmp rdr2_hook_entry_4\n\t"
        "nop\n\t"
        "nop\n\t"
        "nop\n\t"
        "jmp rdr2_hook_entry_5\n\t"
        "nop\n\t"
        "nop\n\t"
        "nop\n\t"
        "jmp rdr2_hook_entry_6\n\t"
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

static inline void pic_blackbox_mark(Rdr2HookState *st, uint32_t stage, uint64_t arg) {
    if (!st) return;
    __atomic_store_n(&st->last_hook_stage, stage, __ATOMIC_RELAXED);
    __atomic_store_n(&st->last_hook_arg, arg, __ATOMIC_RELAXED);
    uint32_t idx = __atomic_fetch_add(&st->breadcrumb_idx, 1, __ATOMIC_RELAXED) % ARABI_BREADCRUMB_CAP;
    st->breadcrumb_ring[idx].stage = stage;
    st->breadcrumb_ring[idx].arg = arg;
}

static const char *rdr2_post_lookup(Rdr2HookState *st, uint32_t hash, const char *orig) {
    if (!orig || orig[0] == '\0' || orig[0] == '<' || pic_has_ar_prefix(orig)) return orig;

    if (st->mode != ARABI_MODE_LIVE_INJECTION || st->capture_mode) return orig;

    rdr2_log_record(st, hash, orig);

    const Rdr2MenuStrEntry *m = rdr2_match_orig(orig);
    if (!m) return orig;

    __atomic_fetch_add(&st->hit_count, 1, __ATOMIC_RELAXED);

    uint32_t slot = __atomic_fetch_add(&st->out_slot, 1, __ATOMIC_RELAXED) % RDR2_OUT_SLOTS;
    char *dst = st->out_tls[slot];

    if (st->text_submode == 1) {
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

/* +0x00: 0x561cf90 — GFxStyledText::SetText(this, const char* putf8Str, size_t len, ...) */
uint64_t rdr2_hook_entry_0(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_get_text) return 0;
    pic_blackbox_mark(st, ARABI_STAGE_ENTRY0_ENTER, rsi);
    __atomic_fetch_add(&st->call_count, 1, __ATOMIC_RELAXED);

    if (st->mode != ARABI_MODE_LIVE_INJECTION || st->capture_mode) {
        if (st->mode == ARABI_MODE_PASSTHROUGH && rsi && rdx != 0) {
            /* Mode 1 (Passthrough): optionally log without ever modifying rsi/rdx */
        }
        uint64_t ret = ((rdr2_gfx_fn_t)(uintptr_t)st->orig_get_text)(rdi, rsi, rdx, rcx, r8, r9);
        pic_blackbox_mark(st, ARABI_STAGE_ENTRY0_EXIT, ret);
        return ret;
    }

    const char *orig_ptr = (const char *)(uintptr_t)rsi;
    if (orig_ptr && rdx != 0) {
        char local_buf[RDR2_OUT_SLOT_SZ];
        size_t max_copy = (rdx == (uint64_t)-1) ? (RDR2_OUT_SLOT_SZ - 1) : (size_t)rdx;
        if (max_copy > RDR2_OUT_SLOT_SZ - 1) max_copy = RDR2_OUT_SLOT_SZ - 1;
        size_t n = 0;
        while (n < max_copy && orig_ptr[n] != '\0') {
            local_buf[n] = orig_ptr[n];
            n++;
        }
        local_buf[n] = '\0';

        /* Only translate if the entire input fit in local_buf (or was NUL-terminated within rdx) */
        int complete = (rdx == (uint64_t)-1) ? (orig_ptr[n] == '\0') : (n == (size_t)rdx || orig_ptr[n] == '\0');
        if (n > 0 && complete) {
            const char *out = rdr2_post_lookup(st, pic_joaat(local_buf), local_buf);
            if (out && out != local_buf) {
                rsi = (uint64_t)(uintptr_t)out;
                rdx = (uint64_t)pic_strlen(out);
            }
        }
    }
    uint64_t ret = ((rdr2_gfx_fn_t)(uintptr_t)st->orig_get_text)(rdi, rsi, rdx, rcx, r8, r9);
    pic_blackbox_mark(st, ARABI_STAGE_ENTRY0_EXIT, ret);
    return ret;
}

static int pic_strstr_ci(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (needle[j] && hay[i + j] && pic_tolower(hay[i + j]) == pic_tolower(needle[j])) {
            j++;
        }
        if (needle[j] == '\0') return 1;
    }
    return 0;
}

/* ===== Minimal GFile + GFxFileOpener implementation in PIC ===== */
static inline void pic_step(Rdr2HookState *st, uint32_t bit) {
    if (st) __atomic_fetch_or(&st->font_step_mask, bit, __ATOMIC_RELAXED);
}
static int64_t pic_gfile_ret0(void *self) { (void)self; return 0; }
/* GFile vt[0]/vt[1] (Itanium complete + deleting dtors): NEVER free, just re-arm the refcount. */
static int64_t pic_gfile_dtor(Rdr2MemGFile *f) {
    Rdr2HookState *st = rdr2_get_state();
    if (st) {
        __atomic_fetch_add(&st->release_hits, 1, __ATOMIC_RELAXED);
        pic_step(st, RDR2_STEP_RELEASE);
    }
    if (f) { f->ref = 0x100000; f->pos = 0; }
    return 0;
}
static int64_t pic_gfile_ret1(void *self) { (void)self; return 1; }
static const char *pic_gfile_get_path(Rdr2MemGFile *f) { pic_step(rdr2_get_state(), RDR2_STEP_GETPATH); return f ? f->path : ""; }
static int64_t pic_gfile_tell(Rdr2MemGFile *f) { pic_step(rdr2_get_state(), RDR2_STEP_TELL); return f ? (int64_t)f->pos : 0; }
static int64_t pic_gfile_len(Rdr2MemGFile *f) { pic_step(rdr2_get_state(), RDR2_STEP_LEN); return f ? (int64_t)f->size : 0; }

static int32_t pic_gfile_read(Rdr2MemGFile *f, uint8_t *dst, int32_t num_bytes) {
    if (!f || !dst || num_bytes <= 0 || !f->data) return 0;
    Rdr2HookState *st = rdr2_get_state();
    if (st) { __atomic_fetch_add(&st->font_read_hits, 1, __ATOMIC_RELAXED); pic_step(st, RDR2_STEP_READ); }
    if (f->pos >= f->size) return 0;
    uint64_t avail = f->size - f->pos;
    uint64_t n = ((uint64_t)num_bytes < avail) ? (uint64_t)num_bytes : avail;
    const uint8_t *src = (const uint8_t *)(uintptr_t)f->data + f->pos;
    for (uint64_t i = 0; i < n; i++) dst[i] = src[i];
    f->pos += n;
    return (int32_t)n;
}

static int32_t pic_gfile_skip(Rdr2MemGFile *f, int32_t num_bytes) {
    pic_step(rdr2_get_state(), RDR2_STEP_SKIP);
    if (!f || num_bytes <= 0) return 0;
    if (f->pos >= f->size) return 0;
    uint64_t avail = f->size - f->pos;
    uint64_t n = ((uint64_t)num_bytes < avail) ? (uint64_t)num_bytes : avail;
    f->pos += n;
    return (int32_t)n;
}

static int64_t pic_gfile_avail(Rdr2MemGFile *f) {
    if (!f || f->pos >= f->size) return 0;
    return (int64_t)(f->size - f->pos);
}

static int64_t pic_gfile_seek64(Rdr2MemGFile *f, int64_t offset, int32_t origin) {
    pic_step(rdr2_get_state(), RDR2_STEP_SEEK);
    if (!f) return -1;
    int64_t target = 0;
    if (origin == 0) target = offset;
    else if (origin == 1) target = (int64_t)f->pos + offset;
    else if (origin == 2) target = (int64_t)f->size + offset;
    else return -1;
    if (target < 0) target = 0;
    if ((uint64_t)target > f->size) target = (int64_t)f->size;
    f->pos = (uint64_t)target;
    return target;
}

static int32_t pic_gfile_seek32(Rdr2MemGFile *f, int32_t offset, int32_t origin) {
    return (int32_t)pic_gfile_seek64(f, (int64_t)offset, origin);
}

static Rdr2MemGFile *pic_alloc_mem_gfile(Rdr2HookState *st) {
    if (!st || !st->font_gfx_va || st->font_gfx_size == 0) return NULL;
    uint32_t idx = __atomic_fetch_add(&st->gfile_next, 1, __ATOMIC_RELAXED) & 3U;
    Rdr2MemGFile *gf = (idx == 0) ? &st->mem_gfile : &st->mem_gfiles[idx];
    gf->vtable = (uint64_t)(uintptr_t)st->gfile_vtable;
    gf->ref = 0x100000;
    gf->data = st->font_gfx_va;
    gf->size = (uint64_t)st->font_gfx_size;
    gf->pos = 0;
    if (gf->path[0] == '\0') {
        const char *p = "font_lib_efigs.gfx";
        for (size_t i = 0; i < 19; i++) gf->path[i] = p[i];
    }
    __atomic_fetch_add(&st->font_open_hits, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&st->font_serve_pending, 0, __ATOMIC_RELAXED);
    pic_step(st, RDR2_STEP_OPEN_SERVED);
    return gf;
}

/* Serve our GFile when the URL names font_lib_efigs, OR (URL-agnostic) when the hook is armed and no
 * file was served yet during this CreateMovie_LoadState call: the URL the loader hands to the opener
 * is the *built* URL (after GFxURLBuilder), which need not contain the original file name. */
static int pic_parse_mem_url(const char *purl, uint64_t *addr_out, uint32_t *size_out) {
    if (!purl) return 0;
    const char *pfx = "memory:$";
    for (size_t i = 0; pfx[i]; i++) {
        if (purl[i] != pfx[i]) return 0;
    }
    const char *p = purl + 8;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint64_t addr = 0;
    int any_hex = 0;
    while (*p && *p != ',') {
        char c = *p++;
        uint8_t d;
        if (c >= '0' && c <= '9') d = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint8_t)(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = (uint8_t)(10 + c - 'A');
        else return 0;
        addr = (addr << 4) | d;
        any_hex = 1;
    }
    if (!any_hex || *p != ',') return 0;
    p++;
    uint64_t sz = 0;
    int any_dec = 0;
    while (*p && *p != ',' && *p != ':') {
        char c = *p++;
        if (c < '0' || c > '9') return 0;
        sz = sz * 10ULL + (uint64_t)(c - '0');
        any_dec = 1;
    }
    if (!any_dec || sz == 0 || sz > 0x7fffffffULL) return 0;
    *addr_out = addr;
    *size_out = (uint32_t)sz;
    return 1;
}

static int pic_copy_font_buf(Rdr2HookState *st, uint64_t addr, uint32_t sz, uint32_t min_sz) {
    if (!st || !st->orig_font_buf_va || st->orig_font_buf_cap == 0) return 0;
    pic_blackbox_mark(st, ARABI_STAGE_CAPTURE_START, addr);
    if (addr < 0x10000ULL || addr >= 0x800000000000ULL ||
        sz < min_sz || sz > 2500000U || sz > st->orig_font_buf_cap) {
        pic_blackbox_mark(st, ARABI_STAGE_CAPTURE_BOUNDS_FAIL, (uint64_t)sz);
        return 0;
    }
    if (st->arena_rw_size > 0) {
        if (st->orig_font_buf_va < st->arena_rw_base ||
            st->orig_font_buf_va + (uint64_t)sz < st->orig_font_buf_va ||
            (st->orig_font_buf_va - st->arena_rw_base) + (uint64_t)sz > st->arena_rw_size) {
            pic_blackbox_mark(st, ARABI_STAGE_CAPTURE_BOUNDS_FAIL, (uint64_t)sz);
            return 0;
        }
    }
    const uint8_t *src = (const uint8_t *)(uintptr_t)addr;
    uint8_t *dst = (uint8_t *)(uintptr_t)st->orig_font_buf_va;
    uint32_t i = 0;
    if ((((uintptr_t)src | (uintptr_t)dst) & 7ULL) == 0) {
        const uint64_t *s64 = (const uint64_t *)src;
        uint64_t *d64 = (uint64_t *)dst;
        uint32_t n64 = sz >> 3;
        for (uint32_t j = 0; j < n64; j++) d64[j] = s64[j];
        i = n64 << 3;
    }
    for (; i < sz; i++) dst[i] = src[i];
    st->orig_font_addr = addr;
    st->orig_font_size = sz;
    __atomic_store_n(&st->orig_font_captured, 1, __ATOMIC_RELEASE);
    pic_blackbox_mark(st, ARABI_STAGE_CAPTURE_OK, (uint64_t)sz);
    return 1;
}

static void pic_fmt_open_log(char *dst, size_t cap, const uint8_t *hdr, uint32_t sz, const char *purl) {
    if (!dst || cap == 0) return;
    static const char hex[] = "0123456789abcdef";
    size_t pos = 0;
    if (pos + 1 < cap) dst[pos++] = '[';
    for (int i = 0; i < 4 && pos + 2 < cap; i++) {
        uint8_t b = hdr[i];
        dst[pos++] = hex[(b >> 4) & 0xF];
        dst[pos++] = hex[b & 0xF];
    }
    if (pos + 1 < cap) dst[pos++] = '|';
    char tmp[16];
    size_t n = 0;
    uint32_t v = sz;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    if (pos + 1 < cap) dst[pos++] = ']';
    if (pos + 1 < cap) dst[pos++] = ' ';
    for (size_t k = 0; purl && purl[k] && pos + 1 < cap; k++) dst[pos++] = purl[k];
    dst[pos] = '\0';
}

static void pic_capture_orig_font(Rdr2HookState *st, const char *purl) {
    if (!st || !purl || !st->orig_font_buf_va || st->orig_font_buf_cap == 0) return;
    if (__atomic_load_n(&st->orig_font_captured, __ATOMIC_ACQUIRE)) return;
    if (!pic_strstr_ci(purl, "font_lib_efigs")) return;
    uint64_t addr = 0;
    uint32_t sz = 0;
    if (!pic_parse_mem_url(purl, &addr, &sz)) return;
    (void)pic_copy_font_buf(st, addr, sz, 1000U);
}

static void pic_fmt_mem_url(char *dst, size_t cap, uint64_t va, uint32_t size) {
    const char *pfx = "memory:$";
    const char *sfx = ",0:font_lib_efigs.gfx";
    size_t pos = 0;
    for (size_t i = 0; pfx[i] && pos + 1 < cap; i++) dst[pos++] = pfx[i];
    char tmp[24];
    size_t n = 0;
    uint64_t v = va;
    do {
        uint8_t d = (uint8_t)(v & 0xFULL);
        tmp[n++] = (d < 10) ? (char)('0' + d) : (char)('a' + (d - 10));
        v >>= 4;
    } while (v && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    if (pos + 1 < cap) dst[pos++] = ',';
    n = 0;
    uint32_t sz = size;
    do {
        tmp[n++] = (char)('0' + (sz % 10U));
        sz /= 10U;
    } while (sz && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    for (size_t i = 0; sfx[i] && pos + 1 < cap; i++) dst[pos++] = sfx[i];
    dst[pos] = '\0';
}

static int pic_should_serve(Rdr2HookState *st, const char *purl) {
    if (purl && pic_strstr_ci(purl, "font_lib_efigs")) return 1;
    if (__atomic_load_n(&st->font_armed, __ATOMIC_RELAXED) &&
        __atomic_exchange_n(&st->font_serve_pending, 0, __ATOMIC_RELAXED)) return 1;
    return 0;
}

static void pic_note_open(Rdr2HookState *st, const char *purl) {
    __atomic_fetch_add(&st->open_any_hits, 1, __ATOMIC_RELAXED);
    pic_step(st, RDR2_STEP_OPEN_ANY);
    if (__atomic_load_n(&st->font_armed, __ATOMIC_RELAXED) && purl) {
        size_t k = 0;
        while (k + 1 < sizeof(st->last_open_url) && purl[k]) { st->last_open_url[k] = purl[k]; k++; }
        st->last_open_url[k] = '\0';
    }
}

typedef int64_t (*opener_mtime_fn_t)(void *, const char *);
typedef void *(*opener_open_fn_t)(void *, const char *, int32_t, int32_t);
typedef void *(*opener_open_ex_fn_t)(void *, const char *, void *, int32_t, int32_t);
typedef uint64_t (*opener_slot5_fn_t)(void *, uint64_t, uint64_t, uint64_t);

static int64_t pic_opener_get_modify_time(void *opener, const char *purl) {
    (void)opener;
    Rdr2HookState *st = rdr2_get_state();
    if (st) {
        pic_blackbox_mark(st, ARABI_STAGE_OPENER_MTIME, (uint64_t)(uintptr_t)purl);
        __atomic_fetch_add(&st->mtime_hits, 1, __ATOMIC_RELAXED);
        pic_step(st, RDR2_STEP_MTIME);
    }
    /* Unique per failed attempt so a cached failed MovieDef entry is never re-hit; stable once ok. */
    if (st && st->mode != ARABI_MODE_PASSTHROUGH &&
        ((purl && pic_strstr_ci(purl, "font_lib_efigs")) || __atomic_load_n(&st->font_armed, __ATOMIC_RELAXED))) {
        int is_cap = (st->mode == ARABI_MODE_PURE_CAPTURE || st->capture_mode);
        if (!is_cap || !__atomic_load_n(&st->orig_font_captured, __ATOMIC_ACQUIRE)) {
            return (int64_t)(0x10001 + st->font_create_fail);
        }
    }
    if (st && st->orig_opener_va) {
        uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
        if (vt && vt[3]) {
            return ((opener_mtime_fn_t)(uintptr_t)vt[3])((void *)(uintptr_t)st->orig_opener_va, purl);
        }
    }
    return -1;
}

static void *pic_opener_open_file(void *opener, const char *purl, int32_t flags, int32_t mode) {
    (void)opener;
    Rdr2HookState *st = rdr2_get_state();
    if (!st) return NULL;
    pic_blackbox_mark(st, ARABI_STAGE_OPENER_OPEN, (uint64_t)(uintptr_t)purl);
    pic_note_open(st, purl);
    if (st->mode != ARABI_MODE_PASSTHROUGH && pic_should_serve(st, purl)) {
        if (st->mode == ARABI_MODE_PURE_CAPTURE || st->capture_mode) {
            pic_capture_orig_font(st, purl);
            if (st->orig_opener_va) {
                uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
                if (vt && vt[2]) {
                    __atomic_fetch_add(&st->fwd_open_hits, 1, __ATOMIC_RELAXED);
                    pic_step(st, RDR2_STEP_FWD_OPEN);
                    pic_blackbox_mark(st, ARABI_STAGE_OPENER_FWD, st->orig_opener_va);
                    return ((opener_open_fn_t)(uintptr_t)vt[2])(
                        (void *)(uintptr_t)st->orig_opener_va, purl, flags, mode);
                }
            }
            return NULL;
        }
        if (st->orig_opener_va && st->font_gfx_va && st->font_gfx_size > 0) {
            char mem_url[128];
            pic_fmt_mem_url(mem_url, sizeof(mem_url), st->font_gfx_va, st->font_gfx_size);
            uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
            if (vt && vt[2]) {
                void *gf = ((opener_open_fn_t)(uintptr_t)vt[2])(
                    (void *)(uintptr_t)st->orig_opener_va, mem_url, flags, mode);
                if (gf) {
                    __atomic_fetch_add(&st->font_open_hits, 1, __ATOMIC_RELAXED);
                    __atomic_store_n(&st->font_serve_pending, 0, __ATOMIC_RELAXED);
                    pic_step(st, RDR2_STEP_OPEN_SERVED);
                    return gf;
                }
            }
        }
        return pic_alloc_mem_gfile(st);
    }
    if (st->orig_opener_va) {
        uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
        if (vt && vt[2]) {
            __atomic_fetch_add(&st->fwd_open_hits, 1, __ATOMIC_RELAXED);
            pic_step(st, RDR2_STEP_FWD_OPEN);
            pic_blackbox_mark(st, ARABI_STAGE_OPENER_FWD, st->orig_opener_va);
            return ((opener_open_fn_t)(uintptr_t)vt[2])((void *)(uintptr_t)st->orig_opener_va, purl, flags, mode);
        }
    }
    return NULL;
}

static void *pic_opener_open_file_ex(void *opener, const char *purl, void *plog, int32_t flags, int32_t mode) {
    (void)opener;
    Rdr2HookState *st = rdr2_get_state();
    if (!st) return NULL;
    pic_blackbox_mark(st, ARABI_STAGE_OPENER_OPEN_EX, (uint64_t)(uintptr_t)purl);
    pic_note_open(st, purl);
    if (st->mode != ARABI_MODE_PASSTHROUGH && pic_should_serve(st, purl)) {
        if (st->mode == ARABI_MODE_PURE_CAPTURE || st->capture_mode) {
            pic_capture_orig_font(st, purl);
            if (st->orig_opener_va) {
                uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
                if (vt && vt[4]) {
                    __atomic_fetch_add(&st->fwd_open_hits, 1, __ATOMIC_RELAXED);
                    pic_step(st, RDR2_STEP_FWD_OPEN);
                    pic_blackbox_mark(st, ARABI_STAGE_OPENER_FWD, st->orig_opener_va);
                    return ((opener_open_ex_fn_t)(uintptr_t)vt[4])(
                        (void *)(uintptr_t)st->orig_opener_va, purl, plog, flags, mode);
                }
            }
            return NULL;
        }
        if (st->orig_opener_va && st->font_gfx_va && st->font_gfx_size > 0) {
            char mem_url[128];
            pic_fmt_mem_url(mem_url, sizeof(mem_url), st->font_gfx_va, st->font_gfx_size);
            uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
            if (vt && vt[4]) {
                void *gf = ((opener_open_ex_fn_t)(uintptr_t)vt[4])(
                    (void *)(uintptr_t)st->orig_opener_va, mem_url, plog, flags, mode);
                if (gf) {
                    __atomic_fetch_add(&st->font_open_hits, 1, __ATOMIC_RELAXED);
                    __atomic_store_n(&st->font_serve_pending, 0, __ATOMIC_RELAXED);
                    pic_step(st, RDR2_STEP_OPEN_SERVED);
                    return gf;
                }
            }
        }
        return pic_alloc_mem_gfile(st);
    }
    if (st->orig_opener_va) {
        uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
        if (vt && vt[4]) {
            __atomic_fetch_add(&st->fwd_open_hits, 1, __ATOMIC_RELAXED);
            pic_step(st, RDR2_STEP_FWD_OPEN);
            pic_blackbox_mark(st, ARABI_STAGE_OPENER_FWD, st->orig_opener_va);
            return ((opener_open_ex_fn_t)(uintptr_t)vt[4])((void *)(uintptr_t)st->orig_opener_va, purl, plog, flags, mode);
        }
    }
    return NULL;
}

static int64_t pic_opener_dtor(Rdr2FakeOpener *o) {
    if (o) o->ref = 0x100000;
    return 0;
}

static uint64_t pic_opener_slot5(void *opener, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)opener;
    Rdr2HookState *st = rdr2_get_state();
    pic_blackbox_mark(st, ARABI_STAGE_OPENER_SLOT5, a1);
    if (st && st->orig_opener_va) {
        uint64_t *vt = *(uint64_t **)(uintptr_t)st->orig_opener_va;
        if (vt && vt[5]) {
            return ((opener_slot5_fn_t)(uintptr_t)vt[5])((void *)(uintptr_t)st->orig_opener_va, a1, a2, a3);
        }
    }
    return 0;
}

static void pic_init_gfile_vtables(Rdr2HookState *st) {
    if (st->gfile_vtable[11] != 0 && st->opener_vtable[4] != 0) return;
    st->gfile_vtable[0]  = (uint64_t)(uintptr_t)pic_gfile_dtor;
    st->gfile_vtable[1]  = (uint64_t)(uintptr_t)pic_gfile_dtor;
    st->gfile_vtable[2]  = (uint64_t)(uintptr_t)pic_gfile_get_path;
    st->gfile_vtable[3]  = (uint64_t)(uintptr_t)pic_gfile_ret1;
    st->gfile_vtable[4]  = (uint64_t)(uintptr_t)pic_gfile_ret0;
    st->gfile_vtable[5]  = (uint64_t)(uintptr_t)pic_gfile_tell;
    st->gfile_vtable[6]  = (uint64_t)(uintptr_t)pic_gfile_tell;
    st->gfile_vtable[7]  = (uint64_t)(uintptr_t)pic_gfile_len;
    st->gfile_vtable[8]  = (uint64_t)(uintptr_t)pic_gfile_len;
    st->gfile_vtable[9]  = (uint64_t)(uintptr_t)pic_gfile_ret0;
    st->gfile_vtable[10] = (uint64_t)(uintptr_t)pic_gfile_ret0;
    st->gfile_vtable[11] = (uint64_t)(uintptr_t)pic_gfile_read;
    st->gfile_vtable[12] = (uint64_t)(uintptr_t)pic_gfile_skip;
    st->gfile_vtable[13] = (uint64_t)(uintptr_t)pic_gfile_avail;
    st->gfile_vtable[14] = (uint64_t)(uintptr_t)pic_gfile_ret1;
    st->gfile_vtable[15] = (uint64_t)(uintptr_t)pic_gfile_seek32;
    st->gfile_vtable[16] = (uint64_t)(uintptr_t)pic_gfile_seek64;
    st->gfile_vtable[17] = (uint64_t)(uintptr_t)pic_gfile_ret0;
    st->gfile_vtable[18] = (uint64_t)(uintptr_t)pic_gfile_ret0;
    st->gfile_vtable[19] = (uint64_t)(uintptr_t)pic_gfile_ret1;

    st->opener_vtable[0] = (uint64_t)(uintptr_t)pic_opener_dtor;
    st->opener_vtable[1] = (uint64_t)(uintptr_t)pic_opener_dtor;
    st->opener_vtable[2] = (uint64_t)(uintptr_t)pic_opener_open_file;
    st->opener_vtable[3] = (uint64_t)(uintptr_t)pic_opener_get_modify_time;
    st->opener_vtable[4] = (uint64_t)(uintptr_t)pic_opener_open_file_ex;
    st->opener_vtable[5] = (uint64_t)(uintptr_t)pic_opener_slot5;
    for (size_t vi = 6; vi < 16; vi++) {
        st->opener_vtable[vi] = (uint64_t)(uintptr_t)pic_gfile_ret0;
    }

    st->mem_gfile.vtable = (uint64_t)(uintptr_t)st->gfile_vtable;
    st->mem_gfile.ref = 0x100000;
    st->mem_gfile.data = st->font_gfx_va;
    st->mem_gfile.size = (uint64_t)st->font_gfx_size;
    st->mem_gfile.pos = 0;

    st->fake_opener.vtable = (uint64_t)(uintptr_t)st->opener_vtable;
    st->fake_opener.ref = 0x100000;
}

/* +0x10: 0x21b6b70 — CText::Get(uint32_t hash in rdi) for footer buttons */
uint64_t rdr2_hook_entry_1(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_get_text_1) return 0;
    pic_blackbox_mark(st, ARABI_STAGE_ENTRY1_ENTER, rdi);
    __atomic_fetch_add(&st->call_count, 1, __ATOMIC_RELAXED);
    const char *orig = (const char *)(uintptr_t)((rdr2_gfx_fn_t)(uintptr_t)st->orig_get_text_1)(rdi, rsi, rdx, rcx, r8, r9);
    if (st->mode != ARABI_MODE_LIVE_INJECTION || st->capture_mode) {
        pic_blackbox_mark(st, ARABI_STAGE_ENTRY1_EXIT, (uint64_t)(uintptr_t)orig);
        return (uint64_t)(uintptr_t)orig;
    }
    uint64_t out = (uint64_t)(uintptr_t)rdr2_post_lookup(st, (uint32_t)rdi, orig);
    pic_blackbox_mark(st, ARABI_STAGE_ENTRY1_EXIT, out);
    return out;
}

static int pic_extract_exporter_name(const uint8_t *buf, uint32_t sz, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    if (!buf || sz < 24U) return 0;
    if (buf[0] == 'C' && buf[1] == 'F' && buf[2] == 'X') {
        const char *cfx = "(CFX)";
        size_t i = 0;
        while (cfx[i] && i + 1 < out_cap) { out[i] = cfx[i]; i++; }
        out[i] = '\0';
        return 0;
    }
    if (!(buf[0] == 'G' && buf[1] == 'F' && buf[2] == 'X')) return 0;
    uint32_t nbits = (uint32_t)((buf[8] >> 3) & 0x1FU);
    uint32_t rect_bytes = (5U + 4U * nbits + 7U) >> 3;
    uint32_t pos = 8U + rect_bytes + 4U;
    for (int iter = 0; iter < 16 && pos + 2U <= sz; iter++) {
        uint16_t tc = (uint16_t)buf[pos] | ((uint16_t)buf[pos + 1] << 8);
        pos += 2U;
        uint16_t tid = (uint16_t)(tc >> 6);
        uint32_t tlen = (uint32_t)(tc & 0x3FU);
        if (tlen == 0x3FU) {
            if (pos + 4U > sz) break;
            tlen = (uint32_t)buf[pos] | ((uint32_t)buf[pos + 1] << 8) |
                   ((uint32_t)buf[pos + 2] << 16) | ((uint32_t)buf[pos + 3] << 24);
            pos += 4U;
        }
        if (tlen > sz - pos) break;
        if (tid == 1000U) {
            if (tlen >= 11U) {
                uint32_t prefix_len = (uint32_t)buf[pos + 8U];
                if (10U + prefix_len <= tlen) {
                    uint32_t name_len = (uint32_t)buf[pos + 9U + prefix_len];
                    uint32_t avail = tlen - (10U + prefix_len);
                    uint32_t n = (name_len < avail) ? name_len : avail;
                    size_t k = 0;
                    while (k < n && k + 1 < out_cap) {
                        char ch = (char)buf[pos + 10U + prefix_len + k];
                        if (ch == '\0') break;
                        out[k++] = ch;
                    }
                    out[k] = '\0';
                    return (k > 0) ? 1 : 0;
                }
            }
            break;
        }
        if (tid == 0U) break;
        pos += tlen;
    }
    const char *unk = "(unknown)";
    size_t i = 0;
    while (unk[i] && i + 1 < out_cap) { out[i] = unk[i]; i++; }
    out[i] = '\0';
    return 0;
}

static void pic_fmt_gfx_log(char *dst, size_t cap, const char *exp_name, uint32_t sz, const uint8_t *hdr) {
    if (!dst || cap == 0) return;
    static const char hex[] = "0123456789abcdef";
    size_t pos = 0;
    const char *nm = (exp_name && exp_name[0]) ? exp_name : "(no-name)";
    for (size_t i = 0; nm[i] && pos + 1 < cap; i++) dst[pos++] = nm[i];
    if (pos + 1 < cap) dst[pos++] = '|';
    char tmp[16];
    size_t n = 0;
    uint32_t v = sz;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    if (pos + 1 < cap) dst[pos++] = '|';
    for (int i = 0; i < 4 && pos + 2 < cap; i++) {
        uint8_t b = hdr[i];
        dst[pos++] = hex[(b >> 4) & 0xF];
        dst[pos++] = hex[b & 0xF];
    }
    dst[pos] = '\0';
}

/* +0x18: 0x4934a80 — fiDeviceMemory::Open(this, const char *filename, bool readOnly)
 * Direct clean hook with zero fake_opener / zero vtable spoofing.
 * Returns orig_get_text_2 VA so the naked asm wrapper can restore all GPRs + XMM0..7 and tail-jump. */
uint64_t rdr2_mem_open_inspect(uint64_t rdi, uint64_t rsi, uint64_t rdx) {
    (void)rdi;
    (void)rdx;
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_get_text_2) return 0;
    if (__atomic_load_n(&st->in_inject, __ATOMIC_ACQUIRE) != 0) {
        return st->orig_get_text_2;
    }

    pic_blackbox_mark(st, ARABI_STAGE_ENTRY2_ENTER, rsi);
    const char *purl = (const char *)(uintptr_t)rsi;
    if (purl && purl[0]) {
        __atomic_fetch_add(&st->open_any_hits, 1, __ATOMIC_RELAXED);
        uint64_t addr = 0;
        uint32_t sz = 0;
        if (st->mode != ARABI_MODE_PASSTHROUGH &&
            pic_parse_mem_url(purl, &addr, &sz) &&
            addr >= 0x10000ULL && addr < 0x800000000000ULL &&
            sz >= 16U && sz <= 2500000U) {
            const uint8_t *hdr = (const uint8_t *)(uintptr_t)addr;
            int is_gfx_magic = (((hdr[0] == 'G' || hdr[0] == 'C') && hdr[1] == 'F' && hdr[2] == 'X') ||
                                ((hdr[0] == 'F' || hdr[0] == 'C') && hdr[1] == 'W' && hdr[2] == 'S'));
            int is_gfx_ext = pic_ends_with_ci(purl, ".gfx");
            if (is_gfx_magic || is_gfx_ext) {
                __atomic_fetch_add(&st->font_hits, 1, __ATOMIC_RELAXED);
                pic_step(st, RDR2_STEP_HOOK_ENTER);
                size_t k = 0;
                while (k + 1 < sizeof(st->last_gfx_url) && purl[k]) {
                    st->last_gfx_url[k] = purl[k];
                    k++;
                }
                st->last_gfx_url[k] = '\0';

                char exp_name[32];
                (void)pic_extract_exporter_name(hdr, sz, exp_name, sizeof(exp_name));

                char log_line[RDR2_LOG_STR_MAX];
                pic_fmt_gfx_log(log_line, sizeof(log_line), exp_name, sz, hdr);
                rdr2_log_record(st, pic_joaat(log_line), log_line);

                int is_named_font = (pic_strstr_ci(exp_name, "font") ||
                                     pic_strstr_ci(exp_name, "efigs") ||
                                     pic_strstr_ci(purl, "font") ||
                                     pic_strstr_ci(purl, "efigs"));
                int prev_captured = (__atomic_load_n(&st->orig_font_captured, __ATOMIC_ACQUIRE) != 0);
                int prev_named = (st->_pad_font != 0);
                int should_capture = 0;
                if (st->mode == ARABI_MODE_PURE_CAPTURE || st->capture_mode) {
                    if (!prev_captured) {
                        should_capture = (is_named_font || sz >= 500000U);
                    } else if (is_named_font) {
                        should_capture = (!prev_named || sz > st->orig_font_size);
                    } else {
                        should_capture = (!prev_named && sz >= 500000U && sz > st->orig_font_size);
                    }
                }

                int captured_now = 0;
                if (should_capture) {
                    if (pic_copy_font_buf(st, addr, sz, 16U)) {
                        st->_pad_font = is_named_font ? 1U : 0U;
                        __atomic_fetch_add(&st->font_create_ok, 1, __ATOMIC_RELAXED);
                        pic_step(st, RDR2_STEP_ORIG_OK);
                        captured_now = 1;
                    }
                }
                if (captured_now || !__atomic_load_n(&st->orig_font_captured, __ATOMIC_ACQUIRE)) {
                    pic_fmt_open_log(st->last_open_url, sizeof(st->last_open_url), hdr, sz, purl);
                }
            } else {
                /* Safety net: record top 5 largest non-GFX memory:$ calls in logs[] */
                size_t min_i = 0;
                for (size_t i = 1; i < 5U; i++) {
                    if (st->top_mem_sz[i] < st->top_mem_sz[min_i]) min_i = i;
                }
                if (sz > st->top_mem_sz[min_i]) {
                    st->top_mem_sz[min_i] = sz;
                    char top_line[RDR2_LOG_STR_MAX];
                    pic_fmt_open_log(top_line, sizeof(top_line), hdr, sz, purl);
                    rdr2_log_record(st, pic_joaat(top_line), top_line);
                }
            }
        }
    }
    pic_blackbox_mark(st, ARABI_STAGE_ENTRY2_EXIT, st->orig_get_text_2);
    return st->orig_get_text_2;
}

#ifdef RDR2_PIC_FLAT
__attribute__((naked))
void rdr2_hook_entry_2(void) {
    __asm__ volatile(
        "push %rdi\n\t"
        "push %rsi\n\t"
        "push %rdx\n\t"
        "push %rcx\n\t"
        "push %r8\n\t"
        "push %r9\n\t"
        "sub $136, %rsp\n\t"
        "movdqu %xmm0, 0(%rsp)\n\t"
        "movdqu %xmm1, 16(%rsp)\n\t"
        "movdqu %xmm2, 32(%rsp)\n\t"
        "movdqu %xmm3, 48(%rsp)\n\t"
        "movdqu %xmm4, 64(%rsp)\n\t"
        "movdqu %xmm5, 80(%rsp)\n\t"
        "movdqu %xmm6, 96(%rsp)\n\t"
        "movdqu %xmm7, 112(%rsp)\n\t"
        "call rdr2_mem_open_inspect\n\t"
        "movdqu 0(%rsp), %xmm0\n\t"
        "movdqu 16(%rsp), %xmm1\n\t"
        "movdqu 32(%rsp), %xmm2\n\t"
        "movdqu 48(%rsp), %xmm3\n\t"
        "movdqu 64(%rsp), %xmm4\n\t"
        "movdqu 80(%rsp), %xmm5\n\t"
        "movdqu 96(%rsp), %xmm6\n\t"
        "movdqu 112(%rsp), %xmm7\n\t"
        "add $136, %rsp\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rcx\n\t"
        "pop %rdx\n\t"
        "pop %rsi\n\t"
        "pop %rdi\n\t"
        "test %rax, %rax\n\t"
        "jz 1f\n\t"
        "jmp *%rax\n\t"
        "1:\n\t"
        "ret\n\t"
    );
}
#else
uint64_t rdr2_hook_entry_2(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    uint64_t orig_fn = rdr2_mem_open_inspect(rdi, rsi, rdx);
    if (!orig_fn) return 0;
    return ((rdr2_gfx_fn_t)(uintptr_t)orig_fn)(rdi, rsi, rdx, rcx, r8, r9);
}
#endif

static inline int pic_va_ok(uint64_t p) {
    return (p >= 0x10000ULL && p < 0x0000800000000000ULL);
}

static void pic_fmt_ar_mem_url(char *dst, size_t cap, uint64_t va, uint32_t size) {
    const char *pfx = "memory:$";
    const char *sfx = ",0:font_lib_efigs_ar.gfx";
    size_t pos = 0;
    for (size_t i = 0; pfx[i] && pos + 1 < cap; i++) dst[pos++] = pfx[i];
    char tmp[24];
    size_t n = 0;
    uint64_t v = va;
    do {
        uint8_t d = (uint8_t)(v & 0xFULL);
        tmp[n++] = (d < 10) ? (char)('0' + d) : (char)('a' + (d - 10));
        v >>= 4;
    } while (v && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    if (pos + 1 < cap) dst[pos++] = ',';
    n = 0;
    uint32_t sz = size;
    do {
        tmp[n++] = (char)('0' + (sz % 10U));
        sz /= 10U;
    } while (sz && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    for (size_t i = 0; sfx[i] && pos + 1 < cap; i++) dst[pos++] = sfx[i];
    dst[pos] = '\0';
}

static void pic_append_str(char *dst, size_t cap, size_t *pos, const char *s) {
    for (size_t i = 0; s[i] && *pos + 1 < cap; i++) dst[(*pos)++] = s[i];
}

static void pic_append_hex(char *dst, size_t cap, size_t *pos, uint64_t v) {
    char tmp[24];
    size_t n = 0;
    do {
        uint8_t d = (uint8_t)(v & 0xFULL);
        tmp[n++] = (d < 10) ? (char)('0' + d) : (char)('a' + (d - 10));
        v >>= 4;
    } while (v && n < sizeof(tmp));
    while (n > 0 && *pos + 1 < cap) dst[(*pos)++] = tmp[--n];
}

static void pic_append_u32(char *dst, size_t cap, size_t *pos, uint32_t v) {
    char tmp[16];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v && n < sizeof(tmp));
    while (n > 0 && *pos + 1 < cap) dst[(*pos)++] = tmp[--n];
}

static void pic_fmt_tagged_addr(char *dst, size_t cap, const char *pfx, uint64_t val, int has_cnt, uint32_t cnt) {
    size_t pos = 0;
    pic_append_str(dst, cap, &pos, pfx);
    pic_append_hex(dst, cap, &pos, val);
    if (has_cnt) {
        if (pos + 1 < cap) dst[pos++] = '|';
        pic_append_u32(dst, cap, &pos, cnt);
    }
    dst[pos] = '\0';
}

static void pic_fmt_probe_log(char *dst, size_t cap, uint64_t mgr, uint64_t lib,
                              uint64_t impl, uint32_t cnt, uint64_t loc_va) {
    size_t pos = 0;
    uint64_t q0 = 0, q1 = 0, q2 = 0, q3 = 0;
    if (pic_va_ok(loc_va)) {
        const uint64_t *lq = (const uint64_t *)(uintptr_t)loc_va;
        q0 = lq[0]; q1 = lq[1]; q2 = lq[2]; q3 = lq[3];
    }
    pic_append_str(dst, cap, &pos, "PROBE|mgr=");
    pic_append_hex(dst, cap, &pos, mgr);
    pic_append_str(dst, cap, &pos, "|lib=");
    pic_append_hex(dst, cap, &pos, lib);
    pic_append_str(dst, cap, &pos, "|impl=");
    pic_append_hex(dst, cap, &pos, impl);
    pic_append_str(dst, cap, &pos, "|cnt=");
    pic_append_u32(dst, cap, &pos, cnt);
    pic_append_str(dst, cap, &pos, "|loc=");
    pic_append_hex(dst, cap, &pos, q0);
    if (pos + 1 < cap) dst[pos++] = ',';
    pic_append_hex(dst, cap, &pos, q1);
    if (pos + 1 < cap) dst[pos++] = ',';
    pic_append_hex(dst, cap, &pos, q2);
    if (pos + 1 < cap) dst[pos++] = ',';
    pic_append_hex(dst, cap, &pos, q3);
    dst[pos] = '\0';
}

static uint64_t pic_bag_get_fontlib(uint64_t bag_va) {
    if (!pic_va_ok(bag_va)) return 0;
    const uint64_t *vt = *(const uint64_t * const *)(uintptr_t)bag_va;
    if (!pic_va_ok((uint64_t)(uintptr_t)vt) || !pic_va_ok(vt[4])) return 0;
    typedef uint64_t (*get_state_fn_t)(uint64_t, uint32_t);
    return ((get_state_fn_t)(uintptr_t)vt[4])(bag_va, 0x13U);
}

static uint64_t pic_resolve_fontlib(Rdr2HookState *st, uint64_t *out_mgr) {
    uint64_t p_mgr = 0;
    uint64_t p_font_lib = 0;
    if (pic_va_ok(st->p_mgr_global_va)) {
        p_mgr = *(const uint64_t *)(uintptr_t)st->p_mgr_global_va;
        if (pic_va_ok(p_mgr)) {
            uint64_t p_ctx = *(const uint64_t *)(uintptr_t)(p_mgr + 8ULL);
            if (pic_va_ok(p_ctx)) {
                uint64_t p_bag = *(const uint64_t *)(uintptr_t)(p_ctx + 0x10ULL);
                p_font_lib = pic_bag_get_fontlib(p_bag);
                if (!pic_va_ok(p_font_lib)) {
                    uint64_t p_loader = *(const uint64_t *)(uintptr_t)(p_ctx + 0x18ULL);
                    if (pic_va_ok(p_loader)) {
                        p_font_lib = pic_bag_get_fontlib(p_loader + 0x10ULL);
                    }
                }
            }
        }
    }
    if (out_mgr) *out_mgr = p_mgr;
    return p_font_lib;
}

static uint64_t pic_load_ar_font_movie(Rdr2HookState *st, uint64_t loader_impl,
                                       uint64_t caller_loc_va, uint64_t caller_flags) {
    pic_fmt_ar_mem_url(st->ar_url_desc.data, sizeof(st->ar_url_desc.data),
                       st->font_gfx_va, st->font_gfx_size);
    st->ar_url_desc.size = ((uint64_t)pic_strlen(st->ar_url_desc.data)) | 0x8000000000000000ULL;
    st->ar_url_desc.ref = 0x10000000;

    st->empty_str_desc.data[0] = '\0';
    st->empty_str_desc.size = 0x8000000000000000ULL;
    st->empty_str_desc.ref = 0x10000000;

    Rdr2LocationInfo loc;
    if (pic_va_ok(caller_loc_va)) {
        loc = *(const Rdr2LocationInfo *)(uintptr_t)caller_loc_va;
        if (!pic_va_ok(loc.parent_path_pdata)) {
            loc.parent_path_pdata = (uint64_t)(uintptr_t)&st->empty_str_desc;
        }
    } else {
        loc.use_flag = 3ULL;
        loc.parent_path_pdata = (uint64_t)(uintptr_t)&st->empty_str_desc;
    }
    loc.file_name_pdata = (uint64_t)(uintptr_t)&st->ar_url_desc;

    uint64_t flags = caller_flags ? caller_flags : 0x80041ULL;
    typedef uint64_t (*create_movie_fn_t)(uint64_t, const Rdr2LocationInfo *, uint64_t, uint64_t);
    uint64_t new_mdef = ((create_movie_fn_t)(uintptr_t)st->orig_create_movie)(
        loader_impl, &loc, flags, 0ULL);

    uint64_t bind_states = pic_va_ok(new_mdef) ? *(const uint64_t *)(uintptr_t)(new_mdef + 0x38ULL) : 0ULL;
    uint64_t data_def = pic_va_ok(bind_states) ? *(const uint64_t *)(uintptr_t)(bind_states + 0x18ULL) : 0ULL;
    if (!pic_va_ok(new_mdef) || !pic_va_ok(data_def)) {
        return 0ULL;
    }
    return new_mdef;
}

static void pic_insert_fontlib_first(Rdr2HookState *st, uint64_t impl, uint64_t new_mdef) {
    uint64_t old_cnt = *(const uint64_t *)(uintptr_t)(impl + 0x08ULL);
    typedef void (*add_fonts_fn_t)(uint64_t, uint64_t);
    ((add_fonts_fn_t)(uintptr_t)st->fn_add_fonts_from)(impl, new_mdef);

    uint64_t new_cnt = *(const uint64_t *)(uintptr_t)(impl + 0x08ULL);
    uint64_t *arr = *(uint64_t **)(uintptr_t)(impl + 0x00ULL);
    if (new_cnt > old_cnt && new_cnt <= 1024ULL && pic_va_ok((uint64_t)(uintptr_t)arr)) {
        uint64_t inserted = arr[new_cnt - 1ULL];
        for (uint64_t i = new_cnt - 1ULL; i > 0ULL; i--) {
            arr[i] = arr[i - 1ULL];
        }
        arr[0] = inserted;
    }

    char ok_log[RDR2_LOG_STR_MAX];
    pic_fmt_tagged_addr(ok_log, sizeof(ok_log), "AR_INJECT_OK|0x", new_mdef, 1, (uint32_t)new_cnt);
    rdr2_log_record(st, pic_joaat(ok_log), ok_log);
}

static void rdr2_try_inject_fontlib(Rdr2HookState *st, uint64_t loader_impl,
                                    uint64_t caller_loc_va, uint64_t caller_flags) {
    if (!st) return;
    uint32_t mode = __atomic_load_n(&st->mode, __ATOMIC_ACQUIRE);
    if (mode == ARABI_MODE_PASSTHROUGH) return;

    /* Stage 1 (mode == 0): 100% read-only PROBE on first CreateMovie_LoadState call; never calls game functions */
    if (mode == ARABI_MODE_PURE_CAPTURE) {
        uint32_t expected_probe = 0;
        if (__atomic_compare_exchange_n(&st->probe_logged, &expected_probe, 1U, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            uint64_t p_mgr = 0;
            uint64_t p_font_lib = pic_resolve_fontlib(st, &p_mgr);
            uint64_t impl = pic_va_ok(p_font_lib) ? *(const uint64_t *)(uintptr_t)(p_font_lib + 0x10ULL) : 0ULL;
            uint64_t cnt = pic_va_ok(impl) ? *(const uint64_t *)(uintptr_t)(impl + 0x08ULL) : 0ULL;
            char probe_log[RDR2_LOG_STR_MAX];
            pic_fmt_probe_log(probe_log, sizeof(probe_log), p_mgr, p_font_lib, impl, (uint32_t)cnt, caller_loc_va);
            rdr2_log_record(st, pic_joaat(probe_log), probe_log);
        }
        return;
    }

    if (!pic_va_ok(st->font_gfx_va) || st->font_gfx_size < 16U) return;
    if (!pic_va_ok(st->fn_add_fonts_from) || !pic_va_ok(st->orig_create_movie)) return;
    if (!pic_va_ok(loader_impl)) return;

    /* Stage 2 (mode == 3): load font_lib_efigs_ar.gfx via CreateMovie_LoadState once; do NOT touch GFxFontLib */
    if (mode == ARABI_MODE_FONT_LOAD_ONLY) {
        if (__atomic_load_n(&st->load_done, __ATOMIC_ACQUIRE) != 0) return;
        uint32_t expected_in = 0;
        if (!__atomic_compare_exchange_n(&st->in_inject, &expected_in, 1U, 0,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return;
        }
        uint32_t expected_ld = 0;
        if (!__atomic_compare_exchange_n(&st->load_done, &expected_ld, 1U, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_store_n(&st->in_inject, 0U, __ATOMIC_RELEASE);
            return;
        }
        uint64_t new_mdef = pic_load_ar_font_movie(st, loader_impl, caller_loc_va, caller_flags);
        if (!pic_va_ok(new_mdef)) {
            rdr2_log_record(st, pic_joaat("AR_LOAD_FAIL"), "AR_LOAD_FAIL");
        } else {
            st->pending_new_mdef = new_mdef;
            char ld_log[RDR2_LOG_STR_MAX];
            pic_fmt_tagged_addr(ld_log, sizeof(ld_log), "LOAD_OK|0x", new_mdef, 0, 0);
            rdr2_log_record(st, pic_joaat(ld_log), ld_log);
        }
        __atomic_store_n(&st->in_inject, 0U, __ATOMIC_RELEASE);
        return;
    }

    /* Stage 3 (mode == 4): insert already-loaded pending_new_mdef into GFxFontLib once */
    if (mode == ARABI_MODE_FONT_INSERT) {
        if (__atomic_load_n(&st->injected_done, __ATOMIC_ACQUIRE) != 0) return;
        uint64_t new_mdef = st->pending_new_mdef;
        if (!pic_va_ok(new_mdef)) return;
        uint64_t p_font_lib = pic_resolve_fontlib(st, NULL);
        if (!pic_va_ok(p_font_lib)) return;
        uint64_t impl = *(const uint64_t *)(uintptr_t)(p_font_lib + 0x10ULL);
        if (!pic_va_ok(impl)) return;
        uint64_t old_cnt = *(const uint64_t *)(uintptr_t)(impl + 0x08ULL);
        uint64_t arr_va = *(const uint64_t *)(uintptr_t)(impl + 0x00ULL);
        if (old_cnt == 0ULL || old_cnt > 1024ULL || !pic_va_ok(arr_va)) return;

        uint32_t expected_in = 0;
        if (!__atomic_compare_exchange_n(&st->in_inject, &expected_in, 1U, 0,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return;
        }
        uint32_t expected_done = 0;
        if (!__atomic_compare_exchange_n(&st->injected_done, &expected_done, 1U, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_store_n(&st->in_inject, 0U, __ATOMIC_RELEASE);
            return;
        }
        pic_insert_fontlib_first(st, impl, new_mdef);
        __atomic_store_n(&st->in_inject, 0U, __ATOMIC_RELEASE);
        return;
    }

    /* Mode 2 (ARABI_MODE_LIVE_INJECTION): combined one-shot load + insert */
    if (__atomic_load_n(&st->injected_done, __ATOMIC_ACQUIRE) != 0) return;
    uint64_t p_font_lib = pic_resolve_fontlib(st, NULL);
    if (!pic_va_ok(p_font_lib)) return;
    uint64_t impl = *(const uint64_t *)(uintptr_t)(p_font_lib + 0x10ULL);
    if (!pic_va_ok(impl)) return;
    uint64_t old_cnt = *(const uint64_t *)(uintptr_t)(impl + 0x08ULL);
    uint64_t arr_va = *(const uint64_t *)(uintptr_t)(impl + 0x00ULL);
    if (old_cnt == 0ULL || old_cnt > 1024ULL || !pic_va_ok(arr_va)) return;

    uint32_t expected_in = 0;
    if (!__atomic_compare_exchange_n(&st->in_inject, &expected_in, 1U, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    uint32_t expected_done = 0;
    if (!__atomic_compare_exchange_n(&st->injected_done, &expected_done, 1U, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        __atomic_store_n(&st->in_inject, 0U, __ATOMIC_RELEASE);
        return;
    }
    uint64_t new_mdef = pic_load_ar_font_movie(st, loader_impl, caller_loc_va, caller_flags);
    if (!pic_va_ok(new_mdef)) {
        rdr2_log_record(st, pic_joaat("AR_LOAD_FAIL"), "AR_LOAD_FAIL");
        __atomic_store_n(&st->in_inject, 0U, __ATOMIC_RELEASE);
        return;
    }
    st->pending_new_mdef = new_mdef;
    pic_insert_fontlib_first(st, impl, new_mdef);
    __atomic_store_n(&st->in_inject, 0U, __ATOMIC_RELEASE);
}

/* +0x20: 0x54d7bb0 — GFxLoaderImpl::CreateMovie_LoadState(this, const GFxURLBuilder::LocationInfo& loc, loadFlags, pLoadArg)
 * Post-hook: calls orig_create_movie first, then runs PROBE (mode 0) or Stage 2/3 font load/insert (modes 2/3/4).
 * Disassembly proven (0x54d7bb0): rsi = LocationInfo* (+0x00 UseFormat, +0x08 FileName, +0x10 ParentPath),
 * DataDesc* = pData & ~3ULL, const char* at desc + 0x0C. */
__attribute__((used))
uint64_t rdr2_createmovie_hook(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                               uint64_t rcx, uint64_t r8, uint64_t r9) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_create_movie) return 0;

    uint64_t ret = ((rdr2_gfx_fn_t)(uintptr_t)st->orig_create_movie)(rdi, rsi, rdx, rcx, r8, r9);

    if (__atomic_load_n(&st->in_inject, __ATOMIC_ACQUIRE) != 0) {
        return ret;
    }

    rdr2_try_inject_fontlib(st, rdi, rsi, rdx);

    if (rsi >= 0x10000ULL && rsi < 0x800000000000ULL) {
        uint64_t raw_p = *(const uint64_t *)(uintptr_t)(rsi + 8ULL);
        uint64_t desc = raw_p & ~3ULL;
        if (desc >= 0x10000ULL && desc < 0x800000000000ULL) {
            const char *purl = (const char *)(uintptr_t)(desc + 0x0C);
            if (purl[0]) {
                uint64_t addr = 0;
                uint32_t sz = 0;
                if (pic_parse_mem_url(purl, &addr, &sz) &&
                    addr >= 0x10000ULL && addr < 0x800000000000ULL && sz >= 16U) {
                    const uint8_t *hdr = (const uint8_t *)(uintptr_t)addr;
                    char log_line[RDR2_LOG_STR_MAX];
                    pic_fmt_open_log(log_line, sizeof(log_line), hdr, sz, purl);
                    rdr2_log_record(st, pic_joaat(log_line), log_line);

                    __atomic_fetch_add(&st->font_hits, 1, __ATOMIC_RELAXED);
                    size_t k = 0;
                    while (k + 1 < sizeof(st->last_gfx_url) && purl[k]) {
                        st->last_gfx_url[k] = purl[k];
                        k++;
                    }
                    st->last_gfx_url[k] = '\0';

                    if (st->mode == ARABI_MODE_PURE_CAPTURE || st->capture_mode) {
                        char exp_name[32];
                        (void)pic_extract_exporter_name(hdr, sz, exp_name, sizeof(exp_name));
                        int is_named_font = (pic_strstr_ci(exp_name, "font") ||
                                             pic_strstr_ci(exp_name, "efigs") ||
                                             pic_strstr_ci(purl, "font") ||
                                             pic_strstr_ci(purl, "efigs"));
                        int prev_captured = (__atomic_load_n(&st->orig_font_captured, __ATOMIC_ACQUIRE) != 0);
                        int prev_named = (st->_pad_font != 0);
                        int in_range = (sz >= 500000U && sz <= 2500000U);
                        int should_capture = 0;
                        if (!prev_captured) {
                            should_capture = (in_range || (is_named_font && sz <= 2500000U));
                        } else if (is_named_font && sz <= 2500000U) {
                            should_capture = (!prev_named || sz > st->orig_font_size);
                        } else if (in_range) {
                            should_capture = (!prev_named && sz > st->orig_font_size);
                        }
                        if (should_capture && pic_copy_font_buf(st, addr, sz, 16U)) {
                            st->_pad_font = is_named_font ? 1U : 0U;
                            __atomic_fetch_add(&st->font_create_ok, 1, __ATOMIC_RELAXED);
                            pic_step(st, RDR2_STEP_ORIG_OK);
                            pic_fmt_open_log(st->last_open_url, sizeof(st->last_open_url), hdr, sz, purl);
                        }
                    }
                } else {
                    rdr2_log_record(st, pic_joaat(purl), purl);
                }
            }
        }
    }

    return ret;
}

#ifdef RDR2_PIC_FLAT
__attribute__((naked))
void rdr2_hook_entry_3(void) {
    __asm__ volatile(
        "push %rdi\n\t"
        "push %rsi\n\t"
        "push %rdx\n\t"
        "push %rcx\n\t"
        "push %r8\n\t"
        "push %r9\n\t"
        "sub $136, %rsp\n\t"
        "movdqu %xmm0, 0(%rsp)\n\t"
        "movdqu %xmm1, 16(%rsp)\n\t"
        "movdqu %xmm2, 32(%rsp)\n\t"
        "movdqu %xmm3, 48(%rsp)\n\t"
        "movdqu %xmm4, 64(%rsp)\n\t"
        "movdqu %xmm5, 80(%rsp)\n\t"
        "movdqu %xmm6, 96(%rsp)\n\t"
        "movdqu %xmm7, 112(%rsp)\n\t"
        "call rdr2_createmovie_hook\n\t"
        "movdqu 0(%rsp), %xmm0\n\t"
        "movdqu 16(%rsp), %xmm1\n\t"
        "movdqu 32(%rsp), %xmm2\n\t"
        "movdqu 48(%rsp), %xmm3\n\t"
        "movdqu 64(%rsp), %xmm4\n\t"
        "movdqu 80(%rsp), %xmm5\n\t"
        "movdqu 96(%rsp), %xmm6\n\t"
        "movdqu 112(%rsp), %xmm7\n\t"
        "add $136, %rsp\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rcx\n\t"
        "pop %rdx\n\t"
        "pop %rsi\n\t"
        "pop %rdi\n\t"
        "ret\n\t"
    );
}
#else
uint64_t rdr2_hook_entry_3(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    return rdr2_createmovie_hook(rdi, rsi, rdx, rcx, r8, r9);
}
#endif

/* +0x28: 0x5456ad0 — sfFileOpener::OpenFile(this, purl, flags, mode)
 * Calls orig_open_file trampoline first to obtain GFile*; if purl does NOT contain "font" or "efigs",
 * returns GFile* immediately without touching it. Otherwise (Mode 0, orig_font_captured == 0) reads
 * GFile* bytes into orig_font_buf_va, restores Seek(orig_pos), and logs OF|<size>|<url>. */
static void pic_fmt_of_log(char *dst, size_t cap, uint32_t sz, const char *purl) {
    const char *pfx = "OF|";
    size_t pos = 0;
    for (size_t i = 0; pfx[i] && pos + 1 < cap; i++) dst[pos++] = pfx[i];
    char tmp[16];
    size_t n = 0;
    uint32_t v = sz;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    if (pos + 1 < cap) dst[pos++] = '|';
    for (size_t k = 0; purl && purl[k] && pos + 1 < cap; k++) dst[pos++] = purl[k];
    dst[pos] = '\0';
}

typedef void *(*rdr2_open_file_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t);
typedef int32_t (*gf_tell_fn_t)(void *);
typedef int32_t (*gf_len_fn_t)(void *);
typedef int32_t (*gf_read_fn_t)(void *, uint8_t *, int32_t);
typedef int32_t (*gf_seek_fn_t)(void *, int32_t, int32_t);

__attribute__((used))
uint64_t rdr2_open_file_hook(uint64_t rdi, uint64_t rsi, uint64_t rdx, uint64_t rcx) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_open_file) return 0;

    void *gf = ((rdr2_open_file_fn_t)(uintptr_t)st->orig_open_file)(rdi, rsi, rdx, rcx);
    if (!gf) return 0;
    if (__atomic_load_n(&st->in_inject, __ATOMIC_ACQUIRE) != 0) {
        return (uint64_t)(uintptr_t)gf;
    }
    if (rsi < 0x10000ULL || rsi >= 0x0000800000000000ULL) return (uint64_t)(uintptr_t)gf;

    const char *purl = (const char *)(uintptr_t)rsi;
    if (!purl[0]) return (uint64_t)(uintptr_t)gf;

    if (!pic_strstr_ci(purl, "font") && !pic_strstr_ci(purl, "efigs")) {
        return (uint64_t)(uintptr_t)gf;
    }

    __atomic_fetch_add(&st->open_any_hits, 1, __ATOMIC_RELAXED);
    pic_step(st, RDR2_STEP_OPEN_ANY);

    if ((st->mode == ARABI_MODE_PURE_CAPTURE || st->capture_mode) &&
        __atomic_load_n(&st->orig_font_captured, __ATOMIC_ACQUIRE) == 0 &&
        st->orig_font_buf_va && st->orig_font_buf_cap > 0) {
        uint64_t *vt = *(uint64_t **)gf;
        if (vt && vt[5] && vt[7] && vt[11] && vt[15]) {
            int32_t orig_pos = ((gf_tell_fn_t)(uintptr_t)vt[5])(gf);
            int32_t flen = ((gf_len_fn_t)(uintptr_t)vt[7])(gf);
            if (flen >= 16 && (uint32_t)flen <= 2500000U &&
                (uint32_t)flen <= st->orig_font_buf_cap) {
                if (orig_pos != 0) ((gf_seek_fn_t)(uintptr_t)vt[15])(gf, 0, 0);
                uint8_t *dst = (uint8_t *)(uintptr_t)st->orig_font_buf_va;
                int32_t nread = ((gf_read_fn_t)(uintptr_t)vt[11])(gf, dst, flen);
                ((gf_seek_fn_t)(uintptr_t)vt[15])(gf, (orig_pos >= 0) ? orig_pos : 0, 0);
                if (nread == flen) {
                    st->orig_font_addr = (uint64_t)(uintptr_t)gf;
                    st->orig_font_size = (uint32_t)flen;
                    st->_pad_font = 1U;
                    __atomic_store_n(&st->orig_font_captured, 1U, __ATOMIC_RELEASE);
                    __atomic_fetch_add(&st->font_create_ok, 1, __ATOMIC_RELAXED);
                    pic_step(st, RDR2_STEP_ORIG_OK);
                    char log_line[RDR2_LOG_STR_MAX];
                    pic_fmt_of_log(log_line, sizeof(log_line), (uint32_t)flen, purl);
                    rdr2_log_record(st, pic_joaat(log_line), log_line);
                }
            }
        }
    }
    return (uint64_t)(uintptr_t)gf;
}

#if defined(RDR2_PIC_FLAT) || defined(__x86_64__)
__attribute__((naked))
void rdr2_hook_entry_4(void) {
    __asm__ volatile(
        "push %rdi\n\t"
        "push %rsi\n\t"
        "push %rdx\n\t"
        "push %rcx\n\t"
        "push %r8\n\t"
        "push %r9\n\t"
        "sub $136, %rsp\n\t"
        "movdqu %xmm0, 0(%rsp)\n\t"
        "movdqu %xmm1, 16(%rsp)\n\t"
        "movdqu %xmm2, 32(%rsp)\n\t"
        "movdqu %xmm3, 48(%rsp)\n\t"
        "movdqu %xmm4, 64(%rsp)\n\t"
        "movdqu %xmm5, 80(%rsp)\n\t"
        "movdqu %xmm6, 96(%rsp)\n\t"
        "movdqu %xmm7, 112(%rsp)\n\t"
        "call rdr2_open_file_hook\n\t"
        "movdqu 0(%rsp), %xmm0\n\t"
        "movdqu 16(%rsp), %xmm1\n\t"
        "movdqu 32(%rsp), %xmm2\n\t"
        "movdqu 48(%rsp), %xmm3\n\t"
        "movdqu 64(%rsp), %xmm4\n\t"
        "movdqu 80(%rsp), %xmm5\n\t"
        "movdqu 96(%rsp), %xmm6\n\t"
        "movdqu 112(%rsp), %xmm7\n\t"
        "add $136, %rsp\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rcx\n\t"
        "pop %rdx\n\t"
        "pop %rsi\n\t"
        "pop %rdi\n\t"
        "ret\n\t"
    );
}
#else
uint64_t rdr2_hook_entry_4(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                           uint64_t rcx, uint64_t r8, uint64_t r9) {
    (void)r8; (void)r9;
    return rdr2_open_file_hook(rdi, rsi, rdx, rcx);
}
#endif

uint64_t rdr2_hook_entry(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                         uint64_t rcx, uint64_t r8, uint64_t r9) {
    return rdr2_hook_entry_0(rdi, rsi, rdx, rcx, r8, r9);
}

/* ===== Universal Decompression Gate v2 (OodleLZDecoder_DecodeSome 12-arg hook, 100% read-only) ===== */
typedef struct {
    int32_t decodedCount; /* +0x00 (verified: movsxd rax, DWORD PTR [rbp-0xb0] @ 0x457d97 & [rbp-0x40] @ 0x49e9eb8) */
    int32_t compBufUsed;  /* +0x04 (verified: movsxd rsi, DWORD PTR [rbp-0x3c] @ 0x49e9eb4) */
} Rdr2OodleDecodeOut;

typedef int64_t (*rdr2_oodle_decodesome_fn_t)(
    uint64_t decoder,       /* rdi */
    uint64_t out_ptr,       /* rsi -> Rdr2OodleDecodeOut* */
    uint64_t decBuf,        /* rdx */
    int64_t  decBufPos,     /* rcx */
    int64_t  decBufferSize, /* r8  */
    int64_t  decBufAvail,   /* r9  */
    uint64_t compBuf,       /* stack 1 */
    int64_t  compAvail,     /* stack 2 */
    uint64_t fuzzSafe,      /* stack 3 */
    uint64_t checkCRC,      /* stack 4 */
    uint64_t verbosity,     /* stack 5 */
    uint64_t threadPhase    /* stack 6 */
);

static void pic_append_hex_pad(char *dst, size_t cap, size_t *pos, uint64_t v, int width) {
    static const char hex[] = "0123456789abcdef";
    for (int sh = (width - 1) * 4; sh >= 0 && *pos + 1 < cap; sh -= 4) {
        dst[(*pos)++] = hex[(v >> sh) & 0xFULL];
    }
}

static void pic_append_u64_dec(char *dst, size_t cap, size_t *pos, uint64_t v) {
    char tmp[24];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    } while (v && n < sizeof(tmp));
    while (n > 0 && *pos + 1 < cap) dst[(*pos)++] = tmp[--n];
}

static int pic_gate_match_magic(const uint8_t *p, uint32_t *magic_be_out) {
    uint32_t m = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                 ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
    /* Fonts: GFX\x08 / CFX\x08 (incl. GFX/CFX v6..20), FWS, CWS, TTF (00010000), OTTO, ttcf */
    if (m == 0x47465808U || m == 0x43465808U ||
        ((p[0] == 'G' || p[0] == 'C') && p[1] == 'F' && p[2] == 'X' && p[3] >= 6U && p[3] <= 20U) ||
        (p[0] == 'F' && p[1] == 'W' && p[2] == 'S') ||
        (p[0] == 'C' && p[1] == 'W' && p[2] == 'S') ||
        m == 0x00010000U || m == 0x4F54544FU || m == 0x74746366U) {
        *magic_be_out = m;
        return 1;
    }
    /* Text / Resources: 2TXG (GXT2 LE), GXT2 (BE), 0E147475 (.locres), GMSG (RE), RSC8 / RSC7 */
    if (m == 0x32545847U || m == 0x47585432U || m == 0x0E147475U || m == 0x474D5347U ||
        m == 0x52534338U || m == 0x52534337U) {
        *magic_be_out = m;
        return 1;
    }
    return 0;
}

static int pic_gate_match_text_magic(const uint8_t *p, uint32_t *magic_be_out) {
    uint32_t m = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                 ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
    if (m == 0x32545847U || m == 0x47585432U || m == 0x0E147475U || m == 0x474D5347U) {
        *magic_be_out = m;
        return 1;
    }
    return 0;
}

static uint64_t pic_gate_fnv1a_64(const uint8_t *dst, uint64_t ret_sz) {
    uint64_t h = 14695981039346656037ULL;
    uint64_t sample = (ret_sz < 256ULL) ? ret_sz : 256ULL;
    for (uint64_t i = 0; i < sample; i++) {
        h ^= (uint64_t)dst[i];
        h *= 1099511628211ULL;
    }
    for (int b = 0; b < 8; b++) {
        h ^= (ret_sz >> (b * 8)) & 0xFFULL;
        h *= 1099511628211ULL;
    }
    return h;
}

#define RDR2_TEXT_LOG_SLOTS 8U
#define RDR2_MAIN_LOG_CAP   (RDR2_LOG_CAP - RDR2_TEXT_LOG_SLOTS)

static void pic_ring_write_slot(Rdr2HookState *st, uint32_t idx, uint32_t hash32, const char *msg) {
    st->logs[idx].hash = hash32;
    st->logs[idx].seen_count = 1U;
    size_t k = 0;
    while (k + 1 < RDR2_LOG_STR_MAX && msg[k]) {
        st->logs[idx].orig[k] = msg[k];
        k++;
    }
    st->logs[idx].orig[k] = '\0';
}

static void pic_ring_append_lockfree(Rdr2HookState *st, uint32_t hash32, const char *msg) {
    uint32_t widx = __sync_fetch_and_add(&st->log_write_idx, 1U);
    uint32_t idx = widx % RDR2_MAIN_LOG_CAP;
    pic_ring_write_slot(st, idx, hash32, msg);

    uint32_t target_cnt = (widx + 1U <= RDR2_MAIN_LOG_CAP) ? (widx + 1U) : RDR2_MAIN_LOG_CAP;
    for (;;) {
        uint32_t cur = __atomic_load_n(&st->log_count, __ATOMIC_RELAXED);
        if (cur >= target_cnt) break;
        if (__sync_bool_compare_and_swap(&st->log_count, cur, target_cnt)) break;
    }
}

static void pic_ring_append_text_reserved(Rdr2HookState *st, uint32_t hash32, const char *msg) {
    uint32_t t_no = __sync_fetch_and_add(&st->text_hits, 1U);
    uint32_t idx = RDR2_MAIN_LOG_CAP + (t_no % RDR2_TEXT_LOG_SLOTS);
    pic_ring_write_slot(st, idx, hash32, msg);
}

static void pic_gate_log_record(Rdr2HookState *st, const char *tag, uint32_t magic_be,
                                uint64_t ret_sz, uint64_t dst_sz, int has_dst, uint64_t h64, int is_text) {
    char msg[RDR2_LOG_STR_MAX];
    size_t pos = 0;
    pic_append_str(msg, sizeof(msg), &pos, tag);
    pic_append_str(msg, sizeof(msg), &pos, "|magic=");
    pic_append_hex_pad(msg, sizeof(msg), &pos, (uint64_t)magic_be, 8);
    pic_append_str(msg, sizeof(msg), &pos, "|sz=");
    pic_append_u64_dec(msg, sizeof(msg), &pos, ret_sz);
    if (has_dst) {
        pic_append_str(msg, sizeof(msg), &pos, "|dst=");
        pic_append_u64_dec(msg, sizeof(msg), &pos, dst_sz);
    }
    pic_append_str(msg, sizeof(msg), &pos, "|h=");
    pic_append_hex_pad(msg, sizeof(msg), &pos, h64, 16);
    msg[pos] = '\0';
    if (is_text) pic_ring_append_text_reserved(st, (uint32_t)(h64 ^ (h64 >> 32)), msg);
    else pic_ring_append_lockfree(st, (uint32_t)(h64 ^ (h64 >> 32)), msg);
}

static void pic_gate_log_dec(Rdr2HookState *st, uint32_t magic_be,
                             uint64_t decoded_cnt, uint64_t bsz, uint64_t h64, int is_text) {
    char msg[RDR2_LOG_STR_MAX];
    size_t pos = 0;
    pic_append_str(msg, sizeof(msg), &pos, "DEC|magic=");
    pic_append_hex_pad(msg, sizeof(msg), &pos, (uint64_t)magic_be, 8);
    pic_append_str(msg, sizeof(msg), &pos, "|out=");
    pic_append_u64_dec(msg, sizeof(msg), &pos, decoded_cnt);
    pic_append_str(msg, sizeof(msg), &pos, "|bsz=");
    pic_append_u64_dec(msg, sizeof(msg), &pos, bsz);
    pic_append_str(msg, sizeof(msg), &pos, "|h=");
    pic_append_hex_pad(msg, sizeof(msg), &pos, h64, 16);
    msg[pos] = '\0';
    if (is_text) pic_ring_append_text_reserved(st, (uint32_t)(h64 ^ (h64 >> 32)), msg);
    else pic_ring_append_lockfree(st, (uint32_t)(h64 ^ (h64 >> 32)), msg);
}

static void pic_copy_bytes(uint8_t *dst, const uint8_t *src, uint64_t n) {
    uint64_t i = 0;
    if ((((uintptr_t)dst | (uintptr_t)src) & 7ULL) == 0ULL) {
        uint64_t *d64 = (uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        uint64_t n64 = n >> 3;
        for (uint64_t j = 0; j < n64; j++) d64[j] = s64[j];
        i = n64 << 3;
    }
    for (; i < n; i++) dst[i] = src[i];
}

static void pic_copy_ar_slice(uint8_t *dst, const uint8_t *ar, uint64_t ar_sz, uint64_t off, uint64_t n) {
    uint64_t cpy = 0;
    if (off < ar_sz) {
        uint64_t avail = ar_sz - off;
        cpy = (n < avail) ? n : avail;
        pic_copy_bytes(dst, ar + off, cpy);
    }
    for (uint64_t i = cpy; i < n; i++) dst[i] = 0;
}

static void pic_gate_log_swap_ok(Rdr2HookState *st, uint32_t smode, uint64_t tot, uint32_t ar_sz) {
    char msg[RDR2_LOG_STR_MAX];
    size_t pos = 0;
    if (smode == 1U) {
        pic_append_str(msg, sizeof(msg), &pos, "ID_SWAP_OK|tot=");
        pic_append_u64_dec(msg, sizeof(msg), &pos, tot);
        pic_append_str(msg, sizeof(msg), &pos, "|h=53bd9bae9f5dd870");
    } else {
        pic_append_str(msg, sizeof(msg), &pos, "SWAP_OK|tot=");
        pic_append_u64_dec(msg, sizeof(msg), &pos, tot);
        pic_append_str(msg, sizeof(msg), &pos, "|ar=");
        pic_append_u64_dec(msg, sizeof(msg), &pos, (uint64_t)ar_sz);
        pic_append_str(msg, sizeof(msg), &pos, "|h=53bd9bae9f5dd870");
    }
    msg[pos] = '\0';
    pic_ring_append_text_reserved(st, 0x53bd9baeU, msg);
}

/* Shadow-Window Streaming Swap:
 * swap_mode: 0 = read-only, 1 = Identity Swap (shadow_buf -> decBuf), 2 = AR GFX swap (ar_buf -> decBuf). */
int64_t rdr2_hook_entry_5(
    uint64_t decoder, uint64_t out_ptr, uint64_t decBuf, int64_t decBufPos,
    int64_t decBufferSize, int64_t decBufAvail, uint64_t compBuf, int64_t compAvail,
    uint64_t fuzzSafe, uint64_t checkCRC, uint64_t verbosity, uint64_t threadPhase) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_oodle_decompress) return 0;

    (void)__sync_fetch_and_add(&st->oodle_hits, 1U);

    if (decoder != 0ULL && __atomic_load_n(&st->swap_decoder, __ATOMIC_ACQUIRE) == decoder) {
        uint64_t sbuf = st->shadow_buf_va;
        uint64_t ssz = (uint64_t)st->shadow_buf_size;
        uint64_t off = st->swap_stream_off;
        uint64_t orig_decBuf = decBuf;
        uint64_t shadow_decBuf = orig_decBuf;
        uint32_t smode = __atomic_load_n(&st->swap_mode, __ATOMIC_ACQUIRE);
        int shadow_ok = 0;

        if (pic_va_ok(sbuf) && decBufPos >= 0 && off >= (uint64_t)decBufPos) {
            uint64_t win_base = off - (uint64_t)decBufPos;
            uint64_t avail_u = (decBufAvail > 0) ? (uint64_t)decBufAvail : 0ULL;
            if (win_base <= ssz && (uint64_t)decBufPos <= ssz - win_base &&
                avail_u <= ssz - win_base - (uint64_t)decBufPos) {
                shadow_decBuf = sbuf + win_base;
                shadow_ok = 1;
            }
        }

        int64_t ret = ((rdr2_oodle_decodesome_fn_t)(uintptr_t)st->orig_oodle_decompress)(
            decoder, out_ptr, shadow_ok ? shadow_decBuf : orig_decBuf, decBufPos,
            decBufferSize, decBufAvail, compBuf, compAvail,
            fuzzSafe, checkCRC, verbosity, threadPhase);

        int32_t decoded_cnt = pic_va_ok(out_ptr) ? ((const Rdr2OodleDecodeOut *)(uintptr_t)out_ptr)->decodedCount : 0;
        if (shadow_ok && ((uint32_t)ret != 0U) && decoded_cnt > 0 && pic_va_ok(orig_decBuf) && decBufPos >= 0) {
            uint64_t wr_n = (uint64_t)decoded_cnt;
            if (decBufAvail > 0 && wr_n > (uint64_t)decBufAvail) wr_n = (uint64_t)decBufAvail;
            if (off < st->swap_total && wr_n > st->swap_total - off) wr_n = st->swap_total - off;
            if (wr_n > 0ULL && pic_va_ok(orig_decBuf + (uint64_t)decBufPos)) {
                if (smode == 1U) {
                    pic_copy_bytes(
                        (uint8_t *)(uintptr_t)(orig_decBuf + (uint64_t)decBufPos),
                        (const uint8_t *)(uintptr_t)(sbuf + off),
                        wr_n);
                } else {
                    pic_copy_ar_slice(
                        (uint8_t *)(uintptr_t)(orig_decBuf + (uint64_t)decBufPos),
                        (const uint8_t *)(uintptr_t)st->font_gfx_va,
                        (uint64_t)st->font_gfx_size,
                        off,
                        wr_n);
                }
                off += wr_n;
                st->swap_stream_off = off;
            }
        }
        if (((uint32_t)ret == 0U) || decoded_cnt <= 0 || off >= st->swap_total || !shadow_ok) {
            __atomic_store_n(&st->swap_done, 1U, __ATOMIC_RELEASE);
            __atomic_store_n(&st->swap_decoder, 0ULL, __ATOMIC_RELEASE);
            pic_gate_log_swap_ok(st, smode, off, st->font_gfx_size);
        }
        return ret;
    }

    int64_t ret = ((rdr2_oodle_decodesome_fn_t)(uintptr_t)st->orig_oodle_decompress)(
        decoder, out_ptr, decBuf, decBufPos, decBufferSize, decBufAvail,
        compBuf, compAvail, fuzzSafe, checkCRC, verbosity, threadPhase);

    if (((uint32_t)ret != 0U) && decBufPos == 0 && pic_va_ok(out_ptr) && pic_va_ok(decBuf)) {
        uint64_t ptr_va = decBuf + (uint64_t)decBufPos;
        if (pic_va_ok(ptr_va)) {
            int32_t decoded_cnt = ((const Rdr2OodleDecodeOut *)(uintptr_t)out_ptr)->decodedCount;
            if (decoded_cnt >= 16) {
                uint8_t *ptr = (uint8_t *)(uintptr_t)ptr_va;
                uint64_t bsz = (decBufferSize > 0) ? (uint64_t)decBufferSize : 0ULL;
                uint32_t magic_be = 0;
                int is_text = pic_gate_match_text_magic(ptr, &magic_be);
                if (is_text || pic_gate_match_magic(ptr, &magic_be)) {
                    (void)__sync_fetch_and_add(&st->gate_hits, 1U);
                    uint64_t h64 = pic_gate_fnv1a_64(ptr, (uint64_t)decoded_cnt);
                    pic_gate_log_dec(st, magic_be, (uint64_t)decoded_cnt, bsz, h64, is_text);

                    uint32_t smode = __atomic_load_n(&st->swap_mode, __ATOMIC_ACQUIRE);
                    uint64_t want_h = st->swap_target_hash ? st->swap_target_hash : 0x53bd9bae9f5dd870ULL;
                    int ar_ready = (smode == 1U) || (pic_va_ok(st->font_gfx_va) && st->font_gfx_size > 0U && (uint64_t)st->font_gfx_size <= bsz);
                    if (smode != 0U && decoder != 0ULL && magic_be == 0x47465808U && bsz == 1487443ULL &&
                        h64 == want_h && ar_ready &&
                        pic_va_ok(st->shadow_buf_va) && (uint64_t)st->shadow_buf_size >= bsz &&
                        __atomic_load_n(&st->swap_done, __ATOMIC_ACQUIRE) == 0U &&
                        __sync_bool_compare_and_swap(&st->swap_decoder, 0ULL, decoder)) {
                        pic_copy_bytes((uint8_t *)(uintptr_t)st->shadow_buf_va, ptr, (uint64_t)decoded_cnt);
                        if (smode == 2U) {
                            pic_copy_ar_slice(
                                ptr,
                                (const uint8_t *)(uintptr_t)st->font_gfx_va,
                                (uint64_t)st->font_gfx_size,
                                0ULL,
                                (uint64_t)decoded_cnt);
                        }
                        st->swap_stream_off = (uint64_t)decoded_cnt;
                        st->swap_total = bsz;
                        if ((uint64_t)decoded_cnt >= bsz) {
                            __atomic_store_n(&st->swap_done, 1U, __ATOMIC_RELEASE);
                            __atomic_store_n(&st->swap_decoder, 0ULL, __ATOMIC_RELEASE);
                            pic_gate_log_swap_ok(st, smode, (uint64_t)decoded_cnt, st->font_gfx_size);
                        }
                    }
                }
            }
        }
    }
    return ret;
}

/* LP64 z_stream layout verified in 0x49b6610 (zlib 1.2.3 inflate):
 * +0x18 next_out, +0x28 total_out, +0x30 msg, +0x38 state */
typedef struct {
    uint64_t next_in;   /* +0x00 */
    uint32_t avail_in;  /* +0x08 */
    uint32_t _pad0;     /* +0x0C */
    uint64_t total_in;  /* +0x10 */
    uint64_t next_out;  /* +0x18 */
    uint32_t avail_out; /* +0x20 */
    uint32_t _pad1;     /* +0x24 */
    uint64_t total_out; /* +0x28 */
} Rdr2ZStreamRaw;

typedef int32_t (*rdr2_inflate_fn_t)(uint64_t, uint64_t);

int64_t rdr2_hook_entry_6(uint64_t rdi, uint64_t rsi) {
    Rdr2HookState *st = rdr2_get_state();
    if (!st || !st->orig_zlib_inflate) return 0;

    (void)__sync_fetch_and_add(&st->zlib_hits, 1U);

    uint64_t out_before = 0;
    uint64_t tot_before = 0;
    int z_ok = pic_va_ok(rdi);
    if (z_ok) {
        const Rdr2ZStreamRaw *zs = (const Rdr2ZStreamRaw *)(uintptr_t)rdi;
        out_before = zs->next_out;
        tot_before = zs->total_out;
    }

    int64_t ret = (int64_t)((rdr2_inflate_fn_t)(uintptr_t)st->orig_zlib_inflate)(rdi, rsi);

    if (z_ok && tot_before == 0ULL && pic_va_ok(out_before)) {
        const Rdr2ZStreamRaw *zs = (const Rdr2ZStreamRaw *)(uintptr_t)rdi;
        uint64_t tot_after = zs->total_out;
        if (tot_after >= 16ULL) {
            const uint8_t *dst = (const uint8_t *)(uintptr_t)out_before;
            uint32_t magic_be = 0;
            int is_text = pic_gate_match_text_magic(dst, &magic_be);
            if (is_text || pic_gate_match_magic(dst, &magic_be)) {
                (void)__sync_fetch_and_add(&st->zlib_gate_hits, 1U);
                uint64_t chunk_out = tot_after - tot_before;
                uint64_t h64 = pic_gate_fnv1a_64(dst, chunk_out);
                pic_gate_log_record(st, "ZLIB", magic_be, chunk_out, 0ULL, 0, h64, is_text);
            }
        }
    }
    return ret;
}

/* Kept for compatibility with unit tests */
size_t rdr2_translate_and_shape_str(const char *orig, char *out_buf, size_t out_cap) {
    if (!orig || !out_buf || out_cap == 0) return 0;
    const Rdr2MenuStrEntry *m = rdr2_match_orig(orig);
    if (!m) return 0;
    return arabi_shape_utf8(m->ar_utf8, pic_strlen(m->ar_utf8), out_buf, out_cap, 0);
}
