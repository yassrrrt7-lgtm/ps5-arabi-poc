# دليل تشغيل ورشة التعريب السحابية (PS5 Arabi Studio Cloud Workshop)

المسار الموحّد المعتمد لتعريب ألعاب PS5 (`PPSA*`) دون استهلاك مساحة Codespaces (~7.5 GB) وبأعلى جودة ترجمة:

## المسار الموحّد خطوة بخطوة

1. **السحب الجراحي عبر [`sparse_helper.py`](sparse_helper.py)**
   - إنشاء ملف متناثر (Sparse File) داخل `/tmp` بحجم الصورة/الأرشيف المنطقي وكتابة الشرائح المطلوبة فقط (`offset`, `data`) دون استهلاك القرص، مع تنظيف تلقائي بعد الاستخراج.

2. **النسخ الاحتياطي والمزامنة على Google Drive عبر [`gdrive_sync.py`](gdrive_sync.py)**
   - رفع النسخ الأصلية المستهدفة والملفات المستخرجة إلى `gdrive:PS5_Arabi_Workshop/backups/` و`inbox/` مع تحقق `SHA-256`.

3. **مطابقة تعريب PC (إن وجد) عبر [`pc_port_matcher.py`](pc_port_matcher.py)**
   - مطابقة النصوص المستخرجة مع ملف تعريب PC من `gdrive:PS5_Arabi_Workshop/glossary/` أو `inbox/`.
   - نقل الترجمات المتطابقة فوراً إلى `matched_ar.json` وإرسال الباقي فقط (`remaining_translate_job.json`) إلى Kaggle.

4. **بوابة الإثبات المبكر (Canary Gate) عبر [`canary_gate.py`](canary_gate.py)**
   - اختيار 40 سطراً اختبارياً (القائمة الرئيسية + وسوم + أرقام + سطر طويل) لتوليد عينة `Canary`.
   - ترجمتها على Kaggle ودفع الباتش التجريبي للتجربة على التلفاز قبل ترجمة اللعبة كاملة.

5. **الترجمة الكاملة على Kaggle GPU (`qwen7b`) عبر [`kaggle_dispatch.py`](kaggle_dispatch.py)**
   - تشغيل [`translate_worker.ipynb`](kaggle_translator/translate_worker.ipynb) على `Tesla T4` بنموذج `Qwen/Qwen2.5-7B-Instruct` (تكميم 4-bit NF4، أو `nllb` كاحتياطي سريع).
   - حفظ نقاط الاستئناف (Checkpoints) تلقائياً إلى `gdrive:PS5_Arabi_Workshop/outbox/` كل `500` سطر، مع حماية 100% للوسوم البرمجية (`{0}`, `%s`, `%d`, `[BTN]`, `<...>`, `\n`, `~...~`).

6. **المعالجة الثقيلة على Windows (عند الحاجة) عبر [`win-worker.yml`](../.github/workflows/win-worker.yml)**
   - تشغيل أدوات ويندوز (`rpkg`, `neat`, `custom_cmd`) على `windows-latest` وسحب/رفع النتائج عبر `gdrive:PS5_Arabi_Workshop/`.

7. **البناء والحقن على PS5**
   - تشكيل وتغليف النصوص والخطوط، ثم حقن الملفات المعدّلة فقط عبر `Arabi-AFR` / `ShadowMountPlus 1.7` (`ps5_push_backport`) أو مجلد اللعبة.
