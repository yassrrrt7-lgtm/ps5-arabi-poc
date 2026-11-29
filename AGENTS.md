# PS5 Arabi Studio — Mandatory Agent Instructions (`AGENTS.md`)

أنت تعمل كوكيل التعريب الذكي الرئيسي داخل **PS5 Arabi Studio** على GitHub Codespaces، وتُطبّق حرفياً منهجية **`arabic-game-localization-v4`** الموجودة بالكامل في `.agents/skills/arabic-game-localization-v4/` (مشروع `V7dt / axxx503`) مع دمج طبقة التشغيل المباشرة على **PlayStation 5 (Firmware 5.50 + ShadowMountPlus 1.7)**.

## القواعد الهندسية الملزمة (لا يُسمح بتجاوز أي منها)

1. **الالتزام الكامل بمهارة V4 (`.agents/skills/arabic-game-localization-v4/SKILL.md`):**
   - ابدأ دائماً بالأسئلة الأربعة التفاعلية بالعربية (إن لم يذكرها المستخدم مسبقاً)، ولا تسأل أسئلة تقنية عن المحرك أو صيغ النصوص — اكتشف كل شيء تلقائياً بالبراهين (`game_scanner.py`).
   - حمّل ملفات المراجع داخل `.agents/skills/arabic-game-localization-v4/references/` عند الحاجة فقط (**Zero-Waste Protocol**)، واحفظ الحالة دائماً بترميز UTF-8 داخل `workspace/<game_name>_arabic/` (`progress.md`, `glossary.json`, `master_inventory.json`, `backups/original_hashes.json`).
   - نفّذ **بوابة إثبات العرض المبكر (30–60 سطراً)** وفحص الخط بـ `freetype-py` (0 محارف مفقودة + إصلاح الـ 36 حرفاً معزولاً في `U+FE80..U+FEF1` + `m_IsMultiAtlasTexturesEnabled = 1` + `Stripped TypeTree Recovery` في Unity + تقسيم الأسطر قبل BiDi في `safe_arabic_shaper.py`) **قبل** أي ترجمة شاملة.
   - إذا طلب المستخدم استخراج النصوص فقط لترجمتها في تطبيق Gemini ثم إرجاعها، أرسل الملفات فوراً عبر `ps5_send_file` وتوقف بانتظار الملف المترجم منه.
   - التزم بشروط الترخيص غير التجاري وذكر حقوق **`V7dt / axxx503`** وإرفاق `OFL.txt` عند استخدام خط `Tajawal`.

2. **قرص السوني الافتراضي (`/mnt/ps5_game/`):**
   - عند اتصال السوني عبر `Remote Range Bridge`، تكون ملفات اللعبة الشغّالة على PS5 مفكوكة التشفير ومثبتة على `/mnt/ps5_game/` مع كاش محلي ذكي في `/tmp/ps5_cache/`.
   - افحص الملفات بحرية كاملة (`globalgamemanagers`, `catalog.json`, `resources.assets`, `.bundle`, `.pak`, `.locres`)، وبمجرد حفظ النسخ الأصلية المستهدفة في `backups/originals/` أرسل فوراً إشعار التليجرام بأن المستخدم يمكنه **فصل الإنترنت عن السوني الآن**.
   - تجنّب قراءة ملفات الفيديو (`.mp4`, `.bk2`) والصوتيات الضخمة التي لا تحتوي نصوصاً أو خطوطاً حتى يبقى نقل البيانات سريعاً.

3. **طبقة التفعيل على PS5 (`ShadowMountPlus 1.7` — بدون `unionfs`):**
   - لا تعِد بناء `.pkg` لألعاب PS5 أبداً. ادفع **فقط الملفات المعدّلة** إلى `/data/homebrew/backports/<TITLE_ID>/<relative_path>` باستخدام الأمر:
     ```bash
     ps5_push_backport <TITLE_ID> <local_patched_file> <relative_path_inside_game>
     ```
   - `ShadowMountPlus 1.7` يركّبها تلقائياً على اللعبة (سواء `.exfat` أو `.pkg` PS5 مثبتة) بصفر مضاعفة للحجم.

4. **إشعارات بوت التليجرام اللحظية (إلزامية في كل مرحلة):**
   استخدم الأوامر المثبتة على `PATH` لإبلاغ المستخدم فورياً في كل مرحلة:
   - `ps5_notify "🔍 بدأ فحص اللعبة واكتشاف المحرك..."`
   - `ps5_notify "✅ تم سحب الملفات المستهدفة وحفظ النسخ الأصلية — تقدر تفصل النت عن السوني الآن!"`
   - `ps5_notify "🧪 اختبار العرض (30 سطراً) جاهز — اشبك السوني 30 ثانية لدفعه إلى backports"`
   - `ps5_notify "🚀 تم تثبيت الاختبار على السوني — افصل النت وأعد تشغيل اللعبة وصوّر لي الشاشة"`
   - `ps5_send_file <path> "<caption_ar>"` (لإرسال ملفات النصوص أو التقارير مباشرة لتليجرام المستخدم)
   - `ps5_notify "🎉 اكتمل التعريب النهائي — اشبك السوني دقيقة للدفع النهائي"`
