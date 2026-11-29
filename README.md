# PS5 Arabi Studio v1.0 (Antigravity + V4 + ShadowMountPlus 1.7)

منصة تعريب ألعاب PlayStation 5 (تحديث 5.50) المبنية على **Google Antigravity CLI (`agy`)** داخل **GitHub Codespaces** مع كامل مهارة وأدوات [`V7dt / axxx503` (Arabic Game Localization V4)](https://github.com/axxx503/Arabic-localization-game) وطبقة **القرص الافتراضي الجزئي (`Remote Range Bridge` + `FUSE`)** لتركيب الباتشات مباشرة على [`ShadowMountPlus 1.7`](https://github.com/drakmor/ShadowMountPlus/blob/1.7/README.md) دون نقل اللعبة كاملة ودون مضاعفة الحجم.

## التجهيز مرة واحدة فقط
1. ارفع محتويات هذا المشروع إلى مستودعك على GitHub.
2. في إعدادات المستودع ← **Secrets and variables → Codespaces** أضف:
   - `TG_BOT_TOKEN`: توكن بوت التليجرام (`@yasser_ps5_arabi_bot`).
   - `TG_CHAT_ID`: رقم المحادثة الخاصة بك.
3. سيقوم GitHub Actions تلقائياً ببناء ملف `arabi_hub.elf` النظيف (v8.0 — بدون `unionfs`) في تبويب **Actions → Build PS5 Arabi Hub**.

## خطوات التعريب (3 خطوات فقط من الآيفون)
1. **على السوني:** شغّل اللعبة + أرسل `arabi_hub.elf` (v8.0).
2. **في GitHub Codespaces:** افتح **Create codespace on main** ← سجل دخول `agy` مرة واحدة ← تفتح لك تلقائياً واجهة **Antigravity العربية** على المنفذ `3000`.
3. **الربط والانطلاق:** انسخ عنوان `bore.pub:PORT` من أعلى الواجهة، افتح `http://<PS5_IP>:8080` والصقه ← يظهر قرص اللعبة تلقائياً في `/mnt/ps5_game/` ← اضغط **ابدأ الفحص**، وفور وصول إشعار التليجرام *"تقدر تفصل النت عن السوني الآن"* افصل الإنترنت عن السوني!
4. **بعد الانتهاء:** اضغط زر **☁️ حفظ** في أعلى الواجهة لحفظ تقدمك في GitHub ثم احذف الـ Codespace لتصفير استهلاك التخزين.

## الحقوق والترخيص
- يعتمد المشروع في منهجية التعريب وأدوات الخطوط والتشكيل على إطار **Arabic Game Localization V4** من تطوير **`V7dt / axxx503`** (رخصة غير تجارية — يُشترط ذكر `V7dt / axxx503` في حقوق التعريب المجاني، ويُمنع الاستخدام التجاري دون اتفاق مسبق).
- الخط الافتراضي **Tajawal** مرخص برخصة **SIL Open Font License 1.1** (`OFL.txt`).
