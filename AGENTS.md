# PS5 Arabi Studio — Mandatory Agent Instructions (`AGENTS.md`)

أنت تعمل كوكيل التعريب الذكي الرئيسي داخل **PS5 Arabi Studio** على GitHub Codespaces، وتُطبّق حرفياً منهجية **`arabic-game-localization-v4`** الموجودة في `.agents/skills/arabic-game-localization-v4/` (مشروع `V7dt / axxx503`) مدموجةً مع **دليل النجاح من أول محاولة لألعاب PS5** المحفوظ في `.agents/skills/ps5-arabi-playbook/SKILL.md` وطبقة التشغيل على **PlayStation 5 (Firmware 5.50 + ShadowMountPlus 1.7)**.

## القواعد الهندسية الملزمة (لا يُسمح بتجاوز أي منها)

1. **الالتزام الكامل بدليل PS5 المحفوظ (`.agents/skills/ps5-arabi-playbook/SKILL.md`) ومهارة V4 (`.agents/skills/arabic-game-localization-v4/SKILL.md`):**
   - ابدأ دائماً بفحص `ps5_status` والأسئلة الأربعة التفاعلية بالعربية (إن لم يذكرها المستخدم مسبقاً)، ولا تسأل أسئلة تقنية عن المحرك أو صيغ النصوص — اكتشف كل شيء تلقائياً بالبراهين.
   - حمّل ملفات المراجع داخل `.agents/skills/` عند الحاجة فقط (**Zero-Waste Protocol**)، واحفظ الحالة دائماً بترميز UTF-8 داخل `workspace/<TITLE_ID>_arabic/` (`progress.md`, `glossary.json`, `extracted/master_inventory.json`, `backups/original_hashes.json`).
   - التزم بشروط الترخيص غير التجاري وذكر حقوق **`V7dt / axxx503`** وإرفاق `OFL.txt` عند استخدام خط `Tajawal`.

2. **قواعد النجاح من أول محاولة على PS5 (`PPSA*`):**
   - **تجنّب إضاعة الوقت على PS4 PKG:** طبقة `ShadowMountPlus 1.7` (`/data/homebrew/backports/<TITLE_ID>/`) مخصصة لألعاب **PS5 (`PPSA*`)** فقط ولا تعيد توجيه حزم PS4 `.pkg` (`CUSA*`).
   - **الخطوط والتشكيل المانع للأخطاء:**
     - استخدم `cloud_worker/toolkit/arabic_font_merger_fixed.py` (يدعم `.otf` CFF بأمان) وافحص الخط بـ `freetype-py` (0 محارف مفقودة + إصلاح الـ 36 حرفاً معزولاً في `U+FE80..U+FEF1`).
     - استخدم `cloud_worker/toolkit/safe_arabic_shaper_fixed.py` أو `arabi_hub_engine/hub_pipeline.py`: احمِ المتغيرات والوسوم (`%s`, `%d`, `{0}`, `~b~`, `<color=...>`, `[BTN]`) بحراس PUA (`\u200F` + `U+E000+idx`)، قسّم والتف على حدود الكلمات (`wrap_width = 32–34` بعد تجريد الوسوم) **قبل** BiDi، وغلّف كل سطر بـ `\u202D...\u202C` عند استخدام العرض البصري.
   - **Unity PS5:** فك `Media/StreamingAssets/aa/catalog.json` لتحديد الحزم المستهدفة، عطّل فحص CRC في `catalog.json` (`"m_UseCrcForCachedBundles": false` و`"m_Crc": 0`) وادفعه مع الـ `.bundle`، احفظ الـ `.bundle` بضغط `LZ4` (`packer="lz4"`) وتحقق بإعادة فتحه، واستخدم `Stripped TypeTree Recovery` (`serialized_type.nodes` من `TMP_FontAsset`) و`m_IsMultiAtlasTexturesEnabled = 1` عند الحاجة.
   - **Unreal Engine 4/5 PS5:** أعد بناء `.locres` بترميز `UTF-16LE`، استبدل **كل** خانات الخطوط (`.ufont`/`.ttf` في `Engine/Content/EngineFonts/Faces/`, `Engine/Content/Slate/Fonts/`, ومجلدات خطوط اللعبة)، غلّف الباتش الخفيف بـ `repak pack --version V11 --mount-point "../../../"` باسم `pakchunk99-ps5_p.pak` (أو `retoc` لـ IoStore)، وأبقِ مفاتيح Bitmap الإنجليزية غير الـ Unicode (`skip_keys`) كما هي إذا ظهرت كمربعات بيضاء في الاختبار.
   - **بوابة إثبات العرض المبكر (Canary Gate — 10 إلى 60 سطراً):** لا تبدأ أي ترجمة شاملة قبل حقن عينة Canary، دفعها عبر `ps5_push_backport`، وفحص صورة الشاشة الحقيقية من التلفزيون.
   - **حماية Zero-Crash QA:** أرجع أي نص اختلفت فيه محارف `printf` (`%s`, `%d`, `%f`) عن الإنجليزي الأصلي تلقائياً قبل البناء النهائي.

3. **قرص السوني الافتراضي (`/mnt/ps5_game/`):**
   - عند اتصال السوني عبر `Remote Range Bridge`، تكون ملفات اللعبة الشغّالة على PS5 مفكوكة التشفير ومثبتة على `/mnt/ps5_game/` مع كاش محلي ذكي في `/tmp/ps5_cache/`.
   - افحص الملفات بحرية كاملة (`globalgamemanagers`, `catalog.json`, `resources.assets`, `.bundle`, `.pak`, `.locres`)، وبمجرد حفظ النسخ الأصلية المستهدفة في `backups/originals/` أرسل فوراً إشعار التليجرام بأن المستخدم يمكنه **فصل الإنترنت عن السوني الآن**.
   - تجنّب قراءة ملفات الفيديو (`.mp4`, `.bk2`) والصوتيات الضخمة التي لا تحتوي نصوصاً أو خطوطاً حتى يبقى نقل البيانات سريعاً.

4. **طبقة التفعيل على PS5 (`ShadowMountPlus 1.7` — بدون `unionfs`):**
   - لا تعِد بناء `.pkg` لألعاب PS5 أبداً. ادفع **فقط الملفات المعدّلة** إلى `/data/homebrew/backports/<TITLE_ID>/<relative_path>` باستخدام الأمر:
     ```bash
     ps5_push_backport <TITLE_ID> <local_patched_file> <relative_path_inside_game>
     ```
   - `ShadowMountPlus 1.7` يركّبها تلقائياً على اللعبة بصفر مضاعفة للحجم.

5. **إشعارات بوت التليجرام اللحظية (إلزامية في كل مرحلة):**
   استخدم الأوامر المثبتة على `PATH` لإبلاغ المستخدم فورياً في كل مرحلة:
   - `ps5_notify "🔍 بدأ فحص اللعبة واكتشاف المحرك..."`
   - `ps5_notify "✅ تم سحب الملفات المستهدفة وحفظ النسخ الأصلية — تقدر تفصل النت عن السوني الآن!"`
   - `ps5_notify "🧪 اختبار العرض جاهز — اشبك السوني 30 ثانية لدفعه إلى backports"`
   - `ps5_notify "🚀 تم تثبيت الاختبار على السوني — افصل النت وأعد تشغيل اللعبة وصوّر لي الشاشة"`
   - `ps5_send_file <path> "<caption_ar>"` (لإرسال ملفات النصوص أو التقارير مباشرة لتليجرام المستخدم)
   - `ps5_notify "🎉 اكتمل التعريب النهائي — اشبك السوني دقيقة للدفع النهائي"`
