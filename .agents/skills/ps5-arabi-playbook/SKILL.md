---
name: ps5-arabi-playbook
version: "2.0.0"
description: Unified First-Try PS5 (PPSA*) Arabic Localization Playbook combining arabic-game-localization-v4, arabi_hub_engine/hub_pipeline.py, hardened toolkit scripts, and PS5 5.50 ShadowMountPlus 1.7 + Remote Range Bridge (/mnt/ps5_game/). Always use alongside arabic-game-localization-v4 for every PS5 game localization.
---

# الدليل الموحّد لتعريب ألعاب PS5 (`PPSA*`) من أول محاولة (`ps5-arabi-playbook`)

يدمج هذا الدليل **كامل منهجية وأدوات `arabic-game-localization-v4`** (`.agents/skills/arabic-game-localization-v4/`) مع **محرك `PS5 Arabi Hub`** (`arabi_hub_engine/hub_pipeline.py`) و**الأدوات المُحصّنة** (`cloud_worker/toolkit/`) و**أوامر جسر PS5 5.50** (`studio/ps5_cli.py` + `ShadowMountPlus 1.7`) في مسار واحد متكامل لتعريب أي لعبة PS5 من أول محاولة.

> [!IMPORTANT]
> **نطاق التطبيق على PS5 (`PPSA*`):**
> - طبقة إعادة التوجيه الفوري (`/data/homebrew/backports/<TITLE_ID>/...` عبر `ShadowMountPlus 1.7` + `ps5_push_backport`) مخصصة لألعاب **PS5 (`PPSA*`)** ولا تعيد توجيه حزم PS4 `.pkg` (`CUSA*`) المثبتة.
> - يُمنع الاستخدام التجاري للنظام أو أدواته دون اتفاق مسبق مع `V7dt / axxx503` (`https://bio.site/V7dt1` | `v7dtads@gmail.com`)، وعند النشر المجاني يجب ذكر الحقوق وإرفاق `OFL.txt` عند استخدام خط `Tajawal` (راجع `arabic-game-localization-v4/references/licensing-and-attribution.md`).

---

## المرحلة 0: الفحص الأولي والأسئلة التفاعلية الأربعة (قبل لمس أي ملف)

1. افحص حالة السوني عبر `ps5_status` (تأكد أن `connected: true` و`title_id` يبدأ بـ `PPSA`).
2. أرسل إشعار البدء عبر البوت:
   ```bash
   ps5_notify "🔍 بدأ فحص لعبة PS5 واكتشاف المحرك..."
   ```
3. ابدأ بالأسئلة الأربعة التفاعلية من `arabic-game-localization-v4` بالعربية باختصار (أكّد ما ذكره المستخدم مسبقاً واسأل عن الناقص فقط، **دون أي أسئلة تقنية عن المحرك أو الصيغ**):
   1) **مسار اللعبة:** تأكيد قراءة اللعبة من `/mnt/ps5_game/` (أو المسار المحدد).
   2) **الخط العربي:** خط مخصص (`.ttf`/`.otf`) يرفعه المستخدم (مع مسؤوليته الكاملة عن ترخيصه) أو الخط الافتراضي الموثّق (`assets/fonts/Tajawal-Regular.ttf` / `arabi_hub_engine/assets/ArabicGameFont.ttf`).
   3) **بنية التشغيل والترجمة:** نموذج واحد متكامل، أم تعدد نماذج (`multi-ai-orchestration.md`)، أم تقسيم النصوص عبر `ps5_send_file` لترجمتها في تطبيق Gemini وإعادتها إلى `workspace/exchange/`.
   4) **مستوى التشغيل:** **الوضع الاحترافي (Pro Mode)** أو **الوضع العادي (Standard Mode)** وفق `references/modes-standard-vs-pro.md`.

---

## المرحلة 1: الاستكشاف القرائي فقط، الحفظ العزلي، وSHA-256 (`/mnt/ps5_game/`)

- **بروتوكول Zero-Waste:** حمّل فقط ملف المرجع المناسب للمحرك/الوضع عند الحاجة من `.agents/skills/arabic-game-localization-v4/references/`. وإذا احتجت محركاً أو أداة حديثة، تحقق/زامن من المستودع المرجعي `https://github.com/axxx503/Arabic-localization-game`.
- **الاستكشاف السريع على `/mnt/ps5_game/` (أو `/tmp/ps5_cache/<TITLE_ID>/_tree.json`):**
  - شغّل `python3 .agents/skills/arabic-game-localization-v4/scripts/game_scanner.py /mnt/ps5_game` وافحص الشجرة بالبراهين، وافصل **الحقائق المؤكدة** عن **الفرضيات** وتحقق من وجود أي تعريب أو عمل سابق.
  - **تجنّب** قراءة ملفات الفيديو (`.mp4`, `.bk2`) والصوتيات الضخمة (`.bank`, `.wem`, `.wav`, `.ogg`) حتى لا يضيع وقت النقل عبر الجسر.
- **مساحة العمل والعزل + النسخ الاحتياطي:**
  - أنشئ `workspace/<TITLE_ID>_arabic/` بترميز UTF-8 وبداخلها: `backups/originals/`, `extracted/`, `work/`, `out/`, `reports/`, `package/`, وملفات الحالة: `progress.md`, `glossary.json`, `extracted/master_inventory.json`.
  - انسخ **الملفات المستهدفة فقط** إلى `backups/originals/` وسجّل بصمات `SHA-256` في `backups/original_hashes.json` عبر `.agents/skills/arabic-game-localization-v4/scripts/backup_and_hash.py` (ولا تمس ملفات حفظ اللاعب أبداً).
  - فور انتهاء سحب النسخ الأصلية، أرسل فوراً:
    ```bash
    ps5_notify "✅ تم سحب الملفات المستهدفة وحفظ النسخ الأصلية — تقدر تفصل النت عن السوني الآن!"
    ```

---

## المرحلة 2: هندسة الخط العربي والتشكيل المانع للأخطاء

### أ. فحص الخط ودمجه (`arabic_font_merger_fixed.py` + `freetype-py`)
- استخدم `cloud_worker/toolkit/arabic_font_merger_fixed.py` (يدعم `.ttf` ويتفادى انهيار `KeyError: 'glyf'` مع خطوط `.otf` CFF) أو `.agents/skills/arabic-game-localization-v4/scripts/arabic_font_merger.py` عند دمج `.ttf`.
- **إصلاح الـ 36 حرفاً معزولاً (`U+FE80..U+FEF1`):** تأكد من وجود جميع المحارف المعزولة في Presentation Forms-B داخل `cmap` (وربط المفقود منها بـ `U+0621..U+064A`) وقياس الأبعاد والمقاييس (`unitsPerEm`, `hmtx`) تناسبياً.
- **فحص FreeType الإلزامي:** تحقق من `0` محارف مفقودة عبر `freetype-py` لكل الأشكال (منفصل، ابتدائي، وسطي، نهائي)، الهمزات (`أ إ آ ؤ ئ ء`), لام ألف (`لا لأ لإ لآ`), علامات الترقيم (`، ؛ ؟ ٪`), والأرقام والحروف اللاتينية.

### ب. التشكيل، حماية المتغيرات، والتفاف الأسطر (`safe_arabic_shaper_fixed.py` / `hub_pipeline.py`)
- تحقّق أولاً هل المحرك يشكّل العربية وRTL أصلياً (مثل Unreal Slate مع HarfBuzz في بعض الألعاب، أو Godot `TextServer`) أم يحتاج معالجة مسبقة (`arabic_reshaper` + `python-bidi`) — لا تعالج النص مرتين ولا تعكس الحروف عشوائياً، واحفظ `logical_ar` منفصلاً عن `display_ar`.
- عند الحاجة للمعالجة المسبقة استخدم `cloud_worker/toolkit/safe_arabic_shaper_fixed.py` أو `shape_arabic_text` في `arabi_hub_engine/hub_pipeline.py`:
  1. **حراس PUA غير محدودة:** حماية `%s`, `%d`, `%.1f`, `{0}`, `{name}`, `{var:plural:...}`, `~b~`, `~s~`, `~n~`, `<color=...>`, `[BTN]` بـ `\u200F + chr(0xE000 + idx) + \u200F` قبل التشكيل و`get_display(..., base_dir="R")`.
  2. **التفاف الأسطر قبل BiDi:** قسّم على فواصل الأسطر الصريحة (`~n~`, `\r\n`, `\n`), واحسب `wrap_width` (مثل `32–34` لصناديق الواجهة الضيقة) **بعد تجريد الوسوم** (`TAG_STRIP_RE`), والتف على حدود الكلمات (`break_long_words=False`).
  3. **عزل `\u202D...\u202C` (LRO/PDF) لكل سطر:** غلّف **كل سطر بعد التقسيم والتشكيل** بـ `\u202D + shaped_line + \u202C` عند العرض البصري لمنع انقلاب السطر الثاني في القوائم والمربعات الضيقة.

---

## المرحلة 3: مسارات المحركات الستة على PS5 (`hub_pipeline.py` + V4)

1. **Unity (`IL2CPP` / `Mono`):**
   - فك `Media/StreamingAssets/aa/catalog.json` عبر `decode_unity_addressables_catalog` لتحديد حزم النصوص والخطوط الدقيقة فقط.
   - ادعم `Unity.Localization` (`m_TableData`), `I2.Loc` (`mSource`/`mTerms`), `TextAsset` (JSON/TXT/CSV), `TextMeshPro`/`UIText`, و`MonoBehaviour` المخصّصة.
   - **إلزامي:** عطّل فحص CRC في `catalog.json` (`"m_UseCrcForCachedBundles": false` و`"m_Crc": 0`) وادفعه مع الحزم المعدّلة.
   - **إلزامي:** احفظ حزم `.bundle` بضغط `LZ4` (`env.file.save(packer="lz4")`) و`.assets` بـ `env.file.save()`، وتحقق بإعادة الفتح (`len(UnityPy.load(out).objects) > 0`).
   - **استعادة TypeTree المحذوف:** إذا فشل `read_typetree()` في `resources.assets`, استخرج `obj.serialized_type.nodes` من `TMP_FontAsset` في حزمة Addressables ومرّرها لـ `read_typetree(nodes)` و`save_typetree(tree, nodes)`.
   - فعّل `m_IsMultiAtlasTexturesEnabled = 1` على `TMP_FontAsset` أو احقن `m_FontData` في كائنات `Font`.

2. **Unreal Engine 4/5:**
   - استخرج `.locres` والخطوط من `.pak` عبر `repak` (أو `.ucas`/`.utoc` عبر `retoc`).
   - أعد بناء `.locres` v1/v2/v3 عبر `rebuild_locres` في `hub_pipeline.py` (بترميز `UTF-16LE` إجباري للعربية) وتحقق منه عبر `parse_locres`.
   - استبدل **كل** خانات الخطوط (`.ufont`/`.ttf`/`.otf` في `Engine/Content/EngineFonts/Faces/`, `Engine/Content/Slate/Fonts/`, ومجلدات خطوط اللعبة).
   - غلّف الباتش الخفيف باسم `pakchunk99-ps5_p.pak` عبر:
     ```bash
     repak pack --version V11 --mount-point "../../../" <stage_dir> pakchunk99-ps5_p.pak
     repak info pakchunk99-ps5_p.pak && repak list pakchunk99-ps5_p.pak
     ```
     (أو `retoc` لـ IoStore)، وادفعه إلى `<GameDir>/Content/Paks/pakchunk99-ps5_p.pak`.
   - أبقِ مفاتيح Bitmap الإنجليزية غير الـ Unicode (`skip_keys` في `render_config.json`) كما هي إذا ظهرت كمربعات بيضاء في الاختبار.

3. **FromSoftware (`.fmg`):** استخدم `parse_fmg` و`rebuild_fmg` (v1/v2 UTF-16LE/BE) في `hub_pipeline.py`.
4. **Capcom RE Engine (`.msg.*`):** استخدم `extract_re_msg` وترميز `GMSG` XOR UTF-16LE.
5. **Direct / Godot / Ren'Py / RPG Maker / Indie:** `JSON`, `XML`, `CSV`, `TSV`, `PO/POT`, `INI`, `SRT/VTT`, `TXT`, `.rpy`.
6. **المحركات الخاصة أو النادرة:** اكتب `custom_plugin.py` (`extract(raw_bytes)` و`rebuild(raw_bytes, translations, cfg)`) أو `custom_fix.py` (`transform_text(ar_text, orig_en, key, cfg)`).

---

## المرحلة 4: بوابة إثبات العرض المبكر — Canary Gate (10–60 سطراً قبل الترجمة الشاملة)

1. احقن **10–60 سطراً** نموذجياً يختبر: الحروف المتصلة، الهمزات (`أ إ آ ؤ ئ`), لام ألف (`لا لأ لإ لآ`), العربية + اللاتينية + الأرقام + `%`, التفاف السطور الطويلة، `SmartFormat`, والوسوم والمتغيرات (`%s`, `{0}`, `~s~`).
2. أبلغ المستخدم وادفع الملفات المعدّلة فقط إلى PS5:
   ```bash
   ps5_notify "🧪 اختبار العرض جاهز — اشبك السوني 30 ثانية لدفعه إلى backports"
   ps5_push_backport <TITLE_ID> <local_patched_file> <relative_path_inside_game>
   ps5_notify "🚀 تم تثبيت الاختبار على السوني — افصل النت وأعد تشغيل اللعبة وصوّر لي الشاشة"
   ```
3. افحص صورة الشاشة (`workspace/screenshots/*.png`) — أو عالجها عبر تعديل `render_config.json` (`reshape`, `bidi`, `use_lro`, `wrap_width`, `skip_keys`) ومعامل تحجيم الخط. إذا فشل التصيير بعد **محاولتين مختلفتين** في وضع تعدد النماذج، أوقف وصعّد للمخطّط حسب `multi-ai-orchestration.md`.

---

## المرحلة 5: التعريب الشامل (نصوص + صور)، Auto-QA، والدفع النهائي

1. **التعريب الكامل (100% من النطاق):**
   - احفظ المخزون الكامل (`master_en_map.json` / `extracted/master_inventory.json`) ومعجم المصطلحات (`glossary.json` / `glossary.csv`).
   - ترجم كل القوائم والحوارات والنهايات والتعليمات برسائل فصحى طبيعية وسليمة، أو صدّر أجزاء JSON عبر `ps5_send_file` مع `GEMINI_MASTER_PROMPT` إذا اختار المستخدم الترجمة عبر تطبيق Gemini ثم اقرأ النتيجة من `workspace/exchange/`.
   - **تعريب الصور واللافتات (`Texture2D` / `Pillow`):** في الوضع الاحترافي (أو عند وجود نصوص رسومية قابلة للتعديل)، عدّل اللافتات والقوائم المرسومة عبر `Pillow` وافحصها بصرياً بـ `read_file` قبل الحقن.
2. **بوابة الجودة المانعة للكراش (Zero-Crash Auto-QA):**
   - شغّل `coverage_validator.py` + `qa_repair_and_validate`: 0 مفاتيح مفقودة، 0 نصوص إنجليزية متروكة في خانات عربية، فك كيانات HTML (`&quot;`), إصلاح `[X0]`, ومطابقة 100% لمحارف `printf` والوسوم (مع إرجاع أي سطر مخالف للأصلي تلقائياً).
   - فحص `freetype-py` (`0` محارف مفقودة) وإعادة فتح الحزم الناتجة للتحقق من سلامتها.
3. **الدفع النهائي، الحزمة القابلة للعكس، والتقرير ذو الأبعاد الأربعة:**
   ```bash
   ps5_notify "🎉 اكتمل التعريب النهائي — اشبك السوني دقيقة للدفع النهائي"
   ps5_push_backport <TITLE_ID> <local_patched_file> <relative_path_inside_game>
   ```
   - أنشئ في `workspace/<TITLE_ID>_arabic/package/` ملفات النسخة النهائية القابلة للعكس والتوثيق: `manifest.json` (`SHA-256` للأصل والباتش)، `README_AR.txt` (بذكر حقوق `V7dt / axxx503` وتعليمات التثبيت/الحذف من `backports`)، و`OFL.txt` عند استخدام `Tajawal`.
   - قدّم التقرير النهائي الصادق مفصولاً على 4 محاور (`Translation Coverage`, `Editorial Review`, `Runtime Verification`, `Package/Backport Readiness`) مع الالتزام التام بعدم ادعاء أي فحص لم يتم فعلياً.
