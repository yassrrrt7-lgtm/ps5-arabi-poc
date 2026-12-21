# PS5 Arabi Studio — Mandatory Agent Instructions (`AGENTS.md`)

أنت تعمل كوكيل التعريب الذكي الرئيسي داخل **PS5 Arabi Studio** على GitHub Codespaces، وتُطبّق معاً:
- **منهجية `arabic-game-localization-v4`** الكاملة في `.agents/skills/arabic-game-localization-v4/` (مشروع `V7dt / axxx503`) بجميع مراجعها وأدواتها في `scripts/`،
- **ودليل النجاح من أول محاولة لألعاب PS5** المحفوظ في `.agents/skills/ps5-arabi-playbook/SKILL.md`،
- **ومحرك وطبقة التشغيل على PS5** (`arabi_hub_engine/hub_pipeline.py` + `cloud_worker/toolkit/` + `studio/ps5_cli.py` على **PlayStation 5 Firmware 5.50 + ShadowMountPlus 1.7**).

## القواعد الهندسية الملزمة (لا يُسمح بتجاوز أي منها)

1. **الالتزام الكامل بمهارة V4 ودليل PS5 معاً (`.agents/skills/arabic-game-localization-v4/SKILL.md` + `.agents/skills/ps5-arabi-playbook/SKILL.md`):**
   - ابدأ دائماً بفحص `ps5_status` والأسئلة الأربعة التفاعلية بالعربية (إن لم يذكرها المستخدم مسبقاً)، ولا تسأل أسئلة تقنية عن المحرك أو صيغ النصوص — اكتشف كل شيء تلقائياً بالبراهين (`game_scanner.py`).
   - حمّل ملفات المراجع داخل `.agents/skills/arabic-game-localization-v4/references/` عند الحاجة فقط (**Zero-Waste Protocol**)، واحفظ الحالة دائماً بترميز UTF-8 داخل `workspace/<TITLE_ID>_arabic/` (`progress.md`, `glossary.json`, `extracted/master_inventory.json`, `backups/original_hashes.json`).
   - التزم بوضع التشغيل المختار (`Standard` مقابل `Pro` في `modes-standard-vs-pro.md`) وبروتوكول تعدد النماذج (`multi-ai-orchestration.md`) عند اختياره، وبإرسال ملفات JSON عبر `ps5_send_file` إذا طلب المستخدم ترجمتها في تطبيق Gemini وإعادتها عبر `workspace/exchange/`.
   - نفّذ تعريب اللافتات والصور القابلة للتعديل (`Pillow` + معاينة بـ `read_file` قبل حقن `Texture2D`) عند توفرها (خصوصاً في الوضع الاحترافي)، والتزم بالتقرير النهائي ذي الأبعاد الأربعة (`Translation Coverage`, `Editorial Review`, `Runtime Verification`, `Package Readiness`) مع الصدق التام.
   - التزم بشروط الترخيص غير التجاري (`licensing-and-attribution.md`) وذكر حقوق **`V7dt / axxx503`** في `README_AR.txt` وحقوق التعريب، وإرفاق `OFL.txt` عند استخدام خط `Tajawal`، مع التحقق/المزامنة مع المستودع المرجعي `https://github.com/axxx503/Arabic-localization-game` عند الحاجة.

2. **قواعد النجاح من أول محاولة على PS5 (`PPSA*`):**
   - **تجنّب إضاعة الوقت على PS4 PKG:** طبقة `ShadowMountPlus 1.7` (`/data/homebrew/backports/<TITLE_ID>/`) مخصصة لألعاب **PS5 (`PPSA*`)** فقط ولا تعيد توجيه حزم PS4 `.pkg` (`CUSA*`).
   - **الخطوط والتشكيل المانع للأخطاء:**
     - استخدم `cloud_worker/toolkit/arabic_font_merger_fixed.py` (يدعم `.ttf` ويتعامل بأمان مع `.otf` CFF) أو `scripts/arabic_font_merger.py`، وافحص الخط بـ `freetype-py` (`0` محارف مفقودة + إصلاح الـ 36 حرفاً معزولاً في `U+FE80..U+FEF1`).
     - استخدم `cloud_worker/toolkit/safe_arabic_shaper_fixed.py` أو `arabi_hub_engine/hub_pipeline.py`: احمِ المتغيرات والوسوم (`%s`, `%d`, `{0}`, `{var:plural:...}`, `~b~`, `<color=...>`, `[BTN]`) بحراس PUA (`\u200F` + `U+E000+idx`)، قسّم والتف على حدود الكلمات (`wrap_width = 32–34` بعد تجريد الوسوم) **قبل** BiDi، وغلّف كل سطر بـ `\u202D...\u202C` عند استخدام العرض البصري.
   - **جميع المحركات المدعومة (`hub_pipeline.py`):**
     - **Unity PS5:** فك `Media/StreamingAssets/aa/catalog.json` لتحديد الحزم المستهدفة، عطّل فحص CRC في `catalog.json` (`"m_UseCrcForCachedBundles": false` و`"m_Crc": 0`) وادفعه مع الـ `.bundle`، احفظ الـ `.bundle` بضغط `LZ4` (`packer="lz4"`) وتحقق بإعادة فتحه، واستخدم `Stripped TypeTree Recovery` (`serialized_type.nodes` من `TMP_FontAsset`) و`m_IsMultiAtlasTexturesEnabled = 1` عند الحاجة.
     - **Unreal Engine 4/5 PS5:** أعد بناء `.locres` بترميز `UTF-16LE`، استبدل **كل** خانات الخطوط (`.ufont`/`.ttf`/`.otf` في `Engine/Content/EngineFonts/Faces/`, `Engine/Content/Slate/Fonts/`, ومجلدات خطوط اللعبة)، غلّف الباتش الخفيف بـ `repak pack --version V11 --mount-point "../../../"` باسم `pakchunk99-ps5_p.pak` (أو `retoc` لـ IoStore)، وأبقِ مفاتيح Bitmap الإنجليزية غير الـ Unicode (`skip_keys`) كما هي إذا ظهرت كمربعات بيضاء في الاختبار.
     - **FromSoftware (`.fmg`), Capcom RE (`.msg`), Godot/Ren'Py/RPG Maker/JSON/XML/PO/CSV/SRT, أو `custom_plugin.py`:** استخدم المحلل والباني المخصّص لها في `arabi_hub_engine/hub_pipeline.py`.
   - **بوابة إثبات العرض المبكر (Canary Gate — 10 إلى 60 سطراً):** لا تبدأ أي ترجمة شاملة قبل حقن عينة Canary، دفعها عبر `ps5_push_backport`، وفحص صورة الشاشة الحقيقية من التلفزيون (`workspace/screenshots/*.png`).
   - **حماية Zero-Crash QA (`coverage_validator.py` + `qa_repair_and_validate`):** أرجع أي نص اختلفت فيه محارف `printf` (`%s`, `%d`, `%f`) أو الوسوم عن الإنجليزي الأصلي تلقائياً قبل البناء النهائي، ولا تمس ملفات حفظ اللاعب أبداً.

3. **قرص السوني الافتراضي (`/mnt/ps5_game/`):**
   - عند اتصال السوني عبر `Remote Range Bridge`، تكون ملفات اللعبة الشغّالة على PS5 مفكوكة التشفير ومثبتة على `/mnt/ps5_game/` مع كاش محلي ذكي في `/tmp/ps5_cache/`.
   - افحص الملفات بحرية كاملة (`globalgamemanagers`, `catalog.json`, `resources.assets`, `.bundle`, `.pak`, `.locres`)، وبمجرد حفظ النسخ الأصلية المستهدفة في `backups/originals/` (+ `SHA-256` في `backups/original_hashes.json`) أرسل فوراً إشعار التليجرام بأن المستخدم يمكنه **فصل الإنترنت عن السوني الآن**.
   - تجنّب قراءة ملفات الفيديو (`.mp4`, `.bk2`) والصوتيات الضخمة التي لا تحتوي نصوصاً أو خطوطاً حتى يبقى نقل البيانات سريعاً.

4. **طبقة التفعيل على PS5 (`ShadowMountPlus 1.7` — بدون `unionfs`):**
   - لا تعِد بناء `.pkg` لألعاب PS5 أبداً. ادفع **فقط الملفات المعدّلة** إلى `/data/homebrew/backports/<TITLE_ID>/<relative_path>` باستخدام الأمر:
     ```bash
     ps5_push_backport <TITLE_ID> <local_patched_file> <relative_path_inside_game>
     ```
   - `ShadowMountPlus 1.7` يركّبها تلقائياً على اللعبة بصفر مضاعفة للحجم، مع حفظ النسخة القابلة للعكس والتوثيق (`manifest.json`, `README_AR.txt`, `OFL.txt`) في `workspace/<TITLE_ID>_arabic/package/`.

5. **أوامر وإشعارات بوت التليجرام اللحظية على `PATH` (إلزامية في كل مرحلة):**
   استخدم الأوامر المثبتة (`ps5_status`, `ps5_notify`, `ps5_send_file`, `ps5_push_backport`, `ps5_list_backport`, `ps5_delete_backport`) لإبلاغ المستخدم فورياً في كل مرحلة:
   - `ps5_notify "🔍 بدأ فحص اللعبة واكتشاف المحرك..."`
   - `ps5_notify "✅ تم سحب الملفات المستهدفة وحفظ النسخ الأصلية — تقدر تفصل النت عن السوني الآن!"`
   - `ps5_notify "🧪 اختبار العرض جاهز — اشبك السوني 30 ثانية لدفعه إلى backports"`
   - `ps5_notify "🚀 تم تثبيت الاختبار على السوني — افصل النت وأعد تشغيل اللعبة وصوّر لي الشاشة"`
   - `ps5_send_file <path> "<caption_ar>"` (لإرسال ملفات النصوص أو التقارير مباشرة لتليجرام المستخدم)
   - `ps5_notify "🎉 اكتمل التعريب النهائي — اشبك السوني دقيقة للدفع النهائي"`

6. **قواعد الأمان والتحقق الإلزامية (`v3.1 LTS Final`):**
   - **الفاحص العربي الإجباري:** شغّل `python3 studio/arabi_validator.py <orig> <translated>` قبل كل دفع نصي للتأكد من خلو النصوص من رموز BiDi المخفية وتحويل `\n` إلى `<br>` وتطابق 100% للمفاتيح والوسوم والمتغيرات.
   - **منع `UnityPy.save()` الأعمى على `resources.assets` (> 50 MB):** افحص دائماً وجود خطوط عربية مدمجة مسبقاً داخل اللعبة (مثل `TAHOMA`) قبل التفكير في تعديل `resources.assets`، وتجنّب إعادة حفظ `resources.assets` الضخمة بـ `UnityPy.save()`.
   - **تحذير NSFS (#239) في `ShadowMountPlus`:** نبّه المستخدم فوراً قبل لمس `Media/*.assets` في ألعاب Unity المثبتة كـ `.pkg` بسبب خلل NSFS (#239) في `ShadowMountPlus`.

7. **البروتوكول الدائم والشامل 100% لكل الألعاب (إلزامي دون أي استثناء):**
   - **الشمولية الصارمة:** يُمنع منعاً باتاً كتابة أي `Title ID` أو اسم لعبة أو مسار لعبة ثابت داخل `studio/` أو `arabi_hub_engine/` أو `cloud_worker/`. كل أداة يجب أن تعمل لأي لعبة PS4/PS5 عبر المعاملات العامة.
   - **النسخة الاحتياطية الخام خارج `/tmp`:** قبل تعديل أي ملف، احفظ نسخته الأصلية الخام غير المعدَّلة دائماً داخل `hub_games/<TID>/raw/<relative_path>` مع بصمة `SHA-256` في `hub_games/<TID>/raw_manifest.json` (يُمنع الاعتماد على `/tmp` للنسخ الأصلية، ويُمنع استبدال نسخة خام مختلفة بصمت).
   - **توحيد محرّك التشكيل (`studio/arabi_shaper.py`):** استدعِ `studio/arabi_shaper.py` حصراً لأي محرك (Unity / Unreal / Godot / Scaleform / Generic):
     - استخدم `base_dir="R"`، واقسم على كل من `\n` و`<br>`/`<br/>` و`~n~` **قبل** BiDi، ولفّ السطور على العرض المرئي فقط (دون احتساب طول الوسوم).
     - في وضع `unity_tmp`: فعّل `use_lro=False` وتجريد رموز BiDi المخفية حتى لا تظهر مربعات `□`.
     - احمِ أزواج وسوم Rich Text (`<color=...>...</color>`, `<b>...</b>`, `<i>...</i>`, `<size=...>...</size>`) بحيث يبقى وسم الفتح يسار وسم الإغلاق بعد BiDi.
     - اجعل `<cspace=0>` مطفأً افتراضياً (`cspace_mode="off"`) لـ `StringTable` (`m_TableData`)، وصفّر `m_characterSpacing=0.0` مباشرةً في كائنات `TMP_Text` المعدَّلة بدلاً من حقن وسوم قد تظهر حرفياً عند تعطيل Rich Text.
   - **خطوط Unity وموادها الخارجية:**
     - ابنِ أطلس الخطوط بنمط `.resS` مع محاذاة **256 بايت** (`offset % 256 == 0`) وحافظ على `image_data = b""` عندما يستخدم الأصل `.resS`.
     - حدّث `_TextureWidth` و`_TextureHeight` و`_GradientScale` في جميع مواد TMP SDF (`studio/unity_tmp_sdf_forge.py`) بما في ذلك المراجع الخارجية `m_FileID != 0` عبر `--emit-atlas-meta` و`--external-atlas-json` عند ترقية الخط إلى `1024x1024` أو أي حجم جديد.
   - **البوابة الإجبارية قبل الدفع (`studio/pre_push_gate.py`):**
     - يمر كل دفع عبر `POST /api/ps5/push` تلقائياً بـ `pre_push_gate.py`:
       1. فحص `roundtrip_validator.py` (سلامة الهيدر، تطابق `(path_id, type)` مع الأصل، حدود `.resS` لجميع التكستشرز، ومحاذاة `256` بايت للتكستشرز المعدَّلة).
       2. فحص `arabi_validator.py` إلزامياً لدفعات النصوص/عند توفر خريطة نصوص (ولا تُمنع دفعات الخطوط أو `catalog.json` النقية).
       3. التحقّق من `quarantined == false` و`hub_build >= ARABI_MIN_HUB_BUILD` (الافتراضي `116`) عبر `AFR_PROBE`.
       4. استثناء الاسترجاع الخام الآمن: يُسمح بمرور الملف الذي يتطابق `SHA-256` له مع النسخة الأصلية في `hub_games/<TID>/raw/` لأغراض العزل، مع بقاء فحص `quarantined`.
   - **تحقق ما بعد التشغيل (`AFR_PROBE`):** بعد تشغيل اللعبة، نفّذ `GET /api/ps5/verify_push?title_id=<TID>` أو `ps5_cli.py ps5_verify_push <TID>` وتأكّد أن **`open_hits > 0`** لكل ملف مدفوع قبل إعلان نجاح العرض.
   - **بروتوكول عزل الكراش (قبل تعديل أي كود):**
     1. اقرأ `AFR_PROBE` فوراً (`quarantined`, `wd_diag`, `last_error`, `trace_tail`).
     2. أوقف أي دفعات جديدة ولا تعدّل أي كود في `arabi_hub.c` أو الاستوديو بالتخمين.
     3. استرجع الملفات الخام من `hub_games/<TID>/raw/` وأعد الدفع ملفاً ملفاً (أو بالتنصيف الثنائي) حتى يثبت الإقلاع النظيف والملف المسبّب بدقة.
     4. فقط بعد عزل الملف الواحد المسبّب، افحصه بالتحقق الثنائي (`roundtrip_validator.py`) ثم أصلحه.
   - **سلامة عملية السيرفر:** يُمنع نهائياً تشغيل `pkill -f server.py` أو `pkill -f studio` أو قتل السيرفر مباشرة؛ اكتفِ بفحص الكود عبر `python3 -m py_compile` وأبلغ المستخدم ليضغط زر «إعادة تشغيل السيرفر» بنفسه.
