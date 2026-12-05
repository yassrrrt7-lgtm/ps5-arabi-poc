---
name: ps5-arabi-core
description: Compact core reference for PS5/PS4 FUSE paths, ps5_cli.py commands, quick_scan.py first-step rule, and quota-saving workflow.
---

# PS5 Arabi Core (Quota-Saving Workflow)

## 1. Mandatory First-Step & Quota Rules
- **ALWAYS run `python3 studio/quick_scan.py` first** when inspecting any game (reads cached `_tree.json` or `/mnt/ps5_game` in < 1s without wasting tokens).
- **NEVER translate thousands of strings inside the agent**: extract texts to JSON and export via `ps5_send_file` to Telegram for external Gemini translation, then re-import from `workspace/exchange/`.
- **NEVER run `studio/start_studio.sh`** or restart the running Studio server.

## 2. PS5 / FUSE Paths
- `/mnt/ps5_game/` — Live PS5 decrypted game files (FUSE + `/tmp/ps5_cache/<TITLE_ID>/`).
- `/mnt/ps5_pkg/` — Mounted PS4 `.pkg` files (`app.pkg` / `patch.pkg`).
- `/data/homebrew/backports/<PPSA>/` — PS5 `ShadowMountPlus 1.7` overlay target (PS5 only, no `.pkg`).
- `/data/pkg/` — PS4 `.pkg` upload directory on PS5.

## 3. Exact `studio/ps5_cli.py` Commands (on `PATH`)
- `ps5_status` — Check PS5 bridge connection, `title_id`, tunnel & disk space.
- `ps5_notify "<message>"` — Send live Arabic status update to Telegram + Studio UI.
- `ps5_send_file <file_path> "<caption_ar>"` — Send JSON/report to Telegram & `workspace/exchange/`.
- `ps5_push_backport <TITLE_ID> <local_file> <rel_dest_path>` — Push PS5 modified file to `/data/homebrew/backports/<TITLE_ID>/`.
- `ps5_list_backport <TITLE_ID>` — List all files currently in `/data/homebrew/backports/<TITLE_ID>/` on PS5.
- `ps5_delete_backport <TITLE_ID> [rel_path]` — Delete a specific file or `*`/empty to wipe `<TITLE_ID>` backport on PS5.
- `ps5_push_pkg <local_pkg_file> [remote_filename]` — Push PS4 `.pkg` to `/data/pkg/` on PS5.
- للملفات الأكبر من 5 MB استخدم `ps5_pull_file` دائماً بدل النسخ عبر FUSE.
- **فحص أول 2 MB قبل السحب (> 20 MB):** افحص أول 2 MB من أي ملف أكبر من 20 MB قبل سحبه للتحقق من وجود الخطوط أو النصوص.
- **بوابة Wi-Fi السريعة (> 25 MB):** للملفات الأكبر من 25 MB اعرض للمستخدم رابط التحميل المحلي `http://172.20.10.4:8080/api/download?path=<rel_path>` ليرفعه عبر Chunked Upload في ثوانٍ بدل الانتظار على النفق البطيء.

## 4. Mandatory v3.1 LTS Safety Rules
- **الفاحص العربي الإجباري:** شغّل `python3 studio/arabi_validator.py <orig> <translated> [--out <cleaned>]` قبل كل دفع نصي (يحذف رموز BiDi المخفية، يحوّل `\n` إلى `<br>`، ويرفض الدفع عند أي اختلاف في الوسوم أو المتغيرات).
- **منع `UnityPy.save()` الأعمى على `resources.assets` (> 50 MB):** افحص أولاً وجود خط عربي مدمج مسبقاً في اللعبة (مثل `TAHOMA` / `TAHOMA SDF`) أو استخدم التعديل الثنائي المباشر (in-place) على الملفات الصغيرة بدلاً من إعادة حفظ `resources.assets` بالكامل.
- **تحذير NSFS (#239) لألعاب `.pkg`:** نبّه المستخدم فوراً قبل لمس `Media/*.assets` في ألعاب Unity المثبتة كـ `.pkg` بسبب خلل NSFS (#239) في `ShadowMountPlus`.

## 5. Arabi-AFR v1.0 & Hybrid Engine (`target` Strategy)
- `target="afr"` (**الخيار الأول والافتراضي** لكل ألعاب PS5 `.pkg` وPS4 `.pkg` والأقراص): `/data/arabi_afr/<TITLE_ID>/` عبر محرك **Arabi-AFR v1.0 Ultimate** (تحويل مسارات فوري في الذاكرة بـ 9 خطافات GOT/PLT وتوربو على مرحلتين و0% Kernel Panic).
- `target="backport"` (لألعاب المجلدات فقط): `/data/homebrew/backports/<TITLE_ID>/` عبر `ShadowMountPlus 1.7`.
- `target="kraken"` (عند الحاجة لحقن Kraken Mount `ampr_installed`): `/data/krakenmount/caches/<TITLE_ID>/`.
- `target="overlay"` (تجريبي): `/data/arabi_overlay/<TITLE_ID>/`.

## 6. Universal Multi-Engine Pack (`studio/engines/` + CLI Tools)
| Engine | Formats | CLI / Python Tool |
|---|---|---|
| **Unity** | `.assets`, `.bundle`, `catalog.json` | `UnityPy` (`.venv`) + `arabi_hub_engine/hub_pipeline.py` |
| **Unreal Engine 4/5** | `.pak`, `.utoc`/`.ucas`, `.locres` | `repak` (0.2.3), `retoc` (0.1.5), `studio/engines/locres_tool.py` |
| **Rockstar RAGE** | `RPF7`/`RPF8`, `.yldb`/`.gxt2` | `rage` (v0.29.0), `openrage-cli` (v0.2.0) |
| **Capcom RE Engine** | `.msg.*` (`GMSG`) | `studio/engines/re_msg_tool.py` |
| **FromSoftware** | `.fmg`, `.dcx` (`DFLT`/`ZSTD`) | `studio/engines/fromsoft_tool.py` |
| **Godot** | `.pck` (`GDPC` v1/v2) | `studio/engines/godot_pck_tool.py` |
| **Archives & Compression** | `.zst`, `.lz4`, `.7z`/`.zip` | `zstd`, `lz4`, `7z` (`p7zip-full`) |

## 7. Default Font & Font Factory
- **الخط الافتراضي المعتمد:** `assets/fonts/ArabiUniversal-GameMaster.ttf` (TrueType `glyf`, تغطية 100% ASCII + Arabic Core + Presentation Forms-B `U+FE70..U+FEFC` + حماية BiDi Zero-Width).
- **مصنع الخطوط:** `python3 studio/arabi_font_factory.py --verify | --export {ttf|ufont|atlas}`.
