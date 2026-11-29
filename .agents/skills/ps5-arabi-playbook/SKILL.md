---
name: ps5-arabi-playbook
version: "1.0.0"
description: Verified First-Try PS5 (PPSA*) Arabic Localization Playbook for PS5 5.50 + ShadowMountPlus 1.7 + Remote Range Bridge (/mnt/ps5_game/). Use automatically for every PS5 game localization project alongside arabic-game-localization-v4 to avoid trial-and-error and ship clean Arabic patches on the first try.
---

# PS5 Arabi First-Try Playbook (`PPSA*` — Firmware 5.50 + ShadowMountPlus 1.7)

هذه الطريقة الموحّدة والمثبتة عملياً لتعريب **أي لعبة PlayStation 5 (`PPSA*`)** من **أول محاولة** وبأقل نقل بيانات ممكن عبر جسر `/mnt/ps5_game/` و`ShadowMountPlus 1.7`.

> [!IMPORTANT]
> **نطاق التطبيق (PS5 `PPSA*` فقط):**
> طبقة إعادة التوجيه الفوري (`/data/homebrew/backports/<TITLE_ID>/...` عبر `ShadowMountPlus 1.7` + `ps5_push_backport`) تعمل مباشرة على **ألعاب PS5 (`PPSA*`)**، ولا تعيد توجيه حزم PS4 `.pkg` (`CUSA*`) المثبتة.

---

## 0. التحقق الأولي والتفاعل (قبل لمس أي ملف)

1. تحقّق من اتصال السوني عبر `ps5_status` (يجب أن يكون `connected: true` و`title_id` يبدأ بـ `PPSA`).
2. أرسل فوراً إشعار البدء:
   ```bash
   ps5_notify "🔍 بدأ فحص لعبة PS5 واكتشاف المحرك..."
   ```
3. أكمل الأسئلة التفاعلية الأربعة من `arabic-game-localization-v4` بالعربية باختصار (ما لم يذكرها المستخدم مسبقاً):
   - تأكيد اللعبة / المسار (`/mnt/ps5_game/`).
   - الخط العربي (خط مخصص `.ttf`/`.otf` يرفعه المستخدم، أو الافتراضي الموثّق `Tajawal` / `ArabicGameFont.ttf`).
   - أسلوب الترجمة (ترجمة مباشرة متكاملة هنا أم استخراج ملفات JSON وإرسالها عبر `ps5_send_file` لترجمتها في تطبيق Gemini).
   - مستوى التشغيل (`Pro Mode` أو `Standard Mode`).

---

## 1. الاستكشاف الانتقائي والنسخ الاحتياطي السريع (`/mnt/ps5_game/`)

- **قاعدة السرعة (Zero Full-Game Transfer):**
  - افحص شجرة `/mnt/ps5_game/` (أو الكاش `/tmp/ps5_cache/<TITLE_ID>/_tree.json`) لتحديد المحرك وبنية الملفات.
  - **ممنوع** قراءة ملفات الفيديو (`.mp4`, `.bk2`), الصوتيات (`.bank`, `.wem`, `.wav`, `.ogg`), أو الحزم الرسومية الضخمة التي لا تحتوي نصوصاً أو خطوطاً.
- **اكتشاف المحرك من الأدلة:**
  - **Unity (`IL2CPP` / `Mono`):** وجود `Media/globalgamemanagers` أو `globalgamemanagers.assets`، و`Media/StreamingAssets/aa/catalog.json` + حزم `Media/StreamingAssets/aa/PS5/*.bundle`، أو `Media/resources.assets` / `sharedassets*.assets`.
  - **Unreal Engine 4/5:** وجود `*/Content/Paks/*.pak` (أو `.ucas` / `.utoc` لـ IoStore) وملفات `.locres`.
  - **محركات أخرى:** `.fmg` (FromSoftware)، `.msg.*` (Capcom RE Engine)، أو ملفات `JSON` / `XML` / `PO` / `CSV` / `INI` / `SRT` مباشرة.
- **حفظ النسخ الأصلية + SHA-256:**
  - أنشئ مساحة عمل معزولة: `workspace/<TITLE_ID>_arabic/` (`backups/originals/`, `extracted/`, `work/`, `out/`, `reports/`).
  - انسخ **الملفات المستهدفة فقط** من `/mnt/ps5_game/` إلى `backups/originals/` وسجّل بصماتها في `backups/original_hashes.json` (عبر `.agents/skills/arabic-game-localization-v4/scripts/backup_and_hash.py` أو `sha256_file`).
  - بمجرد اكتمال سحب النسخ الأصلية، أرسل فوراً:
    ```bash
    ps5_notify "✅ تم سحب الملفات المستهدفة وحفظ النسخ الأصلية — تقدر تفصل النت عن السوني الآن!"
    ```

---

## 2. قواعد التشكيل والخطوط المانعة للعيوب (Zero-Defect Arabic Rules)

### أ. هندسة الخط وفحصه بـ FreeType
- استخدم `cloud_worker/toolkit/arabic_font_merger_fixed.py` (وليس النسخة القديمة، لأنه يتعامل بأمان مع خطوط `.otf` CFF دون خطأ `KeyError: 'glyf'`) أو `.agents/skills/arabic-game-localization-v4/scripts/arabic_font_merger.py` للخطوط `.ttf`.
- **إصلاح الـ 36 حرفاً المعزولاً (`U+FE80..U+FEF1`):** تأكد أن كل الحروف المعزولة في Presentation Forms-B التي يخرجها `arabic_reshaper` موجودة في `cmap` (وإلا اربطها بـ `U+0621..U+064A`).
- **الفحص الإلزامي بـ `freetype-py`:** تحقّق من وجود `0` محارف مفقودة لجميع الأشكال (منفصل، ابتدائي، وسطي، نهائي)، الهمزات (`أ إ آ ؤ ئ ء`), لام ألف (`لا لأ لإ لآ`), علامات الترقيم (`، ؛ ؟ ٪`), والأرقام والحروف اللاتينية.
- الخط الافتراضي الموثّق: `assets/fonts/Tajawal-Regular.ttf` (مع إرفاق `assets/fonts/OFL.txt`) أو `arabi_hub_engine/assets/ArabicGameFont.ttf`.

### ب. التشكيل وحماية المتغيرات والتفاف الأسطر (BiDi + Token Safety)
- استخدم `cloud_worker/toolkit/safe_arabic_shaper_fixed.py` أو `shape_arabic_text` في `arabi_hub_engine/hub_pipeline.py`:
  1. **حماية غير محدودة للمتغيرات والوسوم:** استبدل جميع `%s`, `%d`, `%.1f`, `{0}`, `{name}`, `~b~`, `~s~`, `~n~`, `<color=...>`, `[BTN]` بحراس PUA (`\u200F` + `chr(0xE000 + idx)` + `\u200F`) قبل `arabic_reshaper` و`get_display(..., base_dir="R")` ثم أعدها كما هي.
  2. **التفاف الأسطر قبل BiDi:** قسّم النص عند فواصل الأسطر الصريحة (`~n~`, `\r\n`, `\n`), واحسب عرض السطر (`wrap_width`, مثلاً `32–34` لصناديق الواجهة الضيقة) **بعد تجريد وسوم الألوان/التنسيق** (`TAG_STRIP_RE`), والتف على حدود الكلمات (`break_long_words=False`).
  3. **عزل LRO/PDF لكل سطر (`\u202D...\u202C`):** عند الحاجة لتغليف بصري في محركات لا تدعم RTL أصلياً، غلّف **كل سطر بعد التقسيم والتشكيل** بـ `\u202D + shaped_line + \u202C` حتى لا ينعكس السطر الثاني داخل المربعات الضيقة أو القوائم.
  4. **قاعدة محارف الطباعة (`printf` Zero-Crash):** لا يُسمح أبداً بتمرير سطر مترجم اختلفت فيه محارف `%s/%d/%f` عن الإنجليزي الأصلي — أصلحه أو ارجع للنص الأصلي تلقائياً لتجنّب كراش اللعبة.

---

## 3. وصفات البناء المثبتة حسب المحرك على PS5

### أ. محرك Unity (مثل `PPSA19015`)
1. **فك فهرس Addressables أولاً:** شغّل `decode_unity_addressables_catalog` (في `arabi_hub_engine/hub_pipeline.py`) على `Media/StreamingAssets/aa/catalog.json` لتحديد حزم النصوص والخطوط الدقيقة فقط.
2. **تعديل `catalog.json` إلزامي:** عند تعديل أي ملف `.bundle` في Addressables، يجب تعطيل فحص CRC في `catalog.json`:
   - `"m_UseCrcForCachedBundles": false`
   - `"m_Crc": 0` (لكل الإدخالات)
   - وادفع `catalog.json` المعدّل مع حزم `.bundle` عبر `ps5_push_backport`.
3. **الضغط بـ LZ4 عند الحفظ:** احفظ ملفات `.bundle` بضغط `LZ4` (`env.file.save(packer="lz4")`) وملفات `.assets` بـ `env.file.save()`، ثم تحقّق من إعادة الفتح: `len(UnityPy.load(str(out_file)).objects) > 0`.
4. **استعادة TypeTree المحذوف (`Stripped TypeTree Recovery`):** إذا فشل `obj.read_typetree()` في `resources.assets`, استخرج `obj.serialized_type.nodes` من كائن `TMP_FontAsset` داخل إحدى حزم Addressables (`.bundle`) ومرّر `nodes` إلى `read_typetree(nodes)` و`save_typetree(tree, nodes)`.
5. **الخطوط في TextMeshPro:** فعّل `m_IsMultiAtlasTexturesEnabled = 1` على `TMP_FontAsset` أو احقن بايتات الخط داخل كائنات `Font` (`m_FontData`).

### ب. محرك Unreal Engine 4/5 (مثل `PPSA03524` GTA SA)
1. **استخراج `.locres` والخطوط فقط:** استخرج ملفات `.locres` وجميع مسارات الخطوط (`.ufont`, `.ttf`, `.otf`) من `.pak` عبر `repak` (أو `.ucas`/`.utoc` عبر `retoc`).
2. **إعادة بناء `.locres` بترميز UTF-16LE:** استخدم `rebuild_locres` في `hub_pipeline.py` (يُجبر `force_utf16=True` لكل سطر يحتوي حروفاً عربية) وتحقق من إعادة قراءته عبر `parse_locres`.
3. **استبدال جميع خانات الخطوط (All Font Slots):** انسخ ملف الخط العربي+اللاتيني الموثّق مكان **كل** ملفات `.ufont` و`.ttf` في `Engine/Content/EngineFonts/Faces/`, `Engine/Content/Slate/Fonts/`, ومجلدات خطوط اللعبة (`Content/.../Fonts/`) حتى لا تظهر مربعات `□□□` في أي شاشة.
4. **تغليف باتش خفيف بـ `repak V11`:** ضع فقط الملفات المعدّلة والخطوط داخل مجلد مرحلي بنفس المسارات النسبية، ثم ابنه بصيغة باتش أولوية عليا:
   ```bash
   repak pack --version V11 --mount-point "../../../" <stage_dir> pakchunk99-ps5_p.pak
   repak info pakchunk99-ps5_p.pak
   repak list pakchunk99-ps5_p.pak
   ```
   وادفعه إلى `<GameDir>/Content/Paks/pakchunk99-ps5_p.pak` عبر `ps5_push_backport`.
5. **حماية القوائم المرسومة (Bitmap-Font UI Keys):** إذا أظهر اختبار الـ Canary أن تبويبات معينة (مثل `Start`, `Options`, `Back`, `Map`) تستخدم خط Bitmap إنجليزياً غير Unicode وتظهر كمربعات بيضاء فارغة عند ترجمتها، أضف مفاتيحها إلى `skip_keys` لتبقى إنجليزية نظيفة بدون مربعات فارغة.

---

## 4. بوابة إثبات العرض المبكر — Canary Gate (إلزامية قبل الترجمة الشاملة)

لا تبدأ الترجمة الكاملة أبداً قبل إثبات العرض على شاشة السوني الحقيقية:
1. احقن **10–60 سطراً** نموذجياً تغطي: الحروف المتصلة، الهمزات (`أ إ آ ؤ ئ`), لام ألف (`لا لأ لإ لآ`), أرقام + إنجليزي + `%`, التفاف سطر طويل، وحفظ متغيرات `%s`/`{0}`/`~s~`.
2. أبلغ المستخدم ثم ادفع الملفات المعدّلة فقط:
   ```bash
   ps5_notify "🧪 اختبار العرض جاهز — اشبك السوني 30 ثانية لدفعه إلى backports"
   ps5_push_backport <TITLE_ID> <local_patched_file> <relative_path_inside_game>
   ps5_notify "🚀 تم تثبيت الاختبار على السوني — افصل النت وأعد تشغيل اللعبة وصوّر لي الشاشة"
   ```
3. افحص صورة التلفزيون (`workspace/screenshots/*.png`):
   - تأكد من عدم وجود `□□□`، تقطّع، عكس كلمات، انقلاب السطر الثاني، خروج عن المربع، أو اختفاء تبويبات Bitmap.
   - اضبط `render_config.json` (`reshape`, `bidi`, `use_lro`, `wrap_width`, `skip_keys`) أو `scale_factor` للخط وأعد اختبار الـ Canary عند الحاجة حتى يصبح العرض 100%.

---

## 5. الترجمة الشاملة، Auto-QA، والدفع النهائي

1. **استخراج المخزون الكامل:** احفظ `master_en_map.json` / `extracted/master_inventory.json` وبنِ `glossary.json`.
2. **الترجمة:**
   - إذا طلب المستخدم الترجمة عبر تطبيق Gemini: قسّم النصوص إلى دفعات JSON نظيفة وأرسلها عبر `ps5_send_file` مع التعليمات الصارمة، ثم استقبل الملفات من `workspace/exchange/`.
   - أو ترجم مباشرة بدفعات سياقية متصلة بالفصحى الطبيعية مع توحيد مصطلحات القوائم والأزرار.
3. **بوابة التدقيق الصارم (Zero-Crash Auto-QA):**
   - فحص `coverage_validator.py` + `qa_repair_and_validate`: 0 مفاتيح مفقودة، 0 قيم عربية فارغة، فك كيانات HTML (`&quot;`), إصلاح `[X0]`, ومطابقة 100% لمحارف `printf` والوسوم.
   - فحص `freetype-py` (0 محارف مفقودة) وإعادة فتح الحزم الناتجة (`UnityPy.load` / `parse_locres` / `repak info` + `repak list`).
4. **الدفع النهائي والتوثيق:**
   ```bash
   ps5_notify "🎉 اكتمل التعريب النهائي — اشبك السوني دقيقة للدفع النهائي"
   ps5_push_backport <TITLE_ID> <local_patched_file> <relative_path_inside_game>
   ```
   - احفظ `progress.md`, `glossary.json`, `backups/original_hashes.json`, و`README_AR.txt` (مع ذكر حقوق `V7dt / axxx503` وإرفاق `OFL.txt` عند استخدام خط `Tajawal`).
