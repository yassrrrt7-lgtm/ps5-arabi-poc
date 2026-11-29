# Core Localization Pipeline, Safety, and QA

## 1. Automatic Discovery & Safe Workspace

1. **Path Access Verification:** Verify read access to the target game directory (or console package/disc image). If unavailable, clearly explain what access or permissions are needed—never claim to have inspected an inaccessible path.
2. **Evidence-Based Identification:** Identify from actual files and binaries:
   - Game title, developer/publisher, build ID (`appmanifest_*.acf` on Steam: `appid`, `buildid`, `TargetBuildID`, `LastUpdated`), and platform (`StandaloneWindows64`, `x86`, etc.).
   - Engine and exact version (e.g., Unity `6000.0.75f1` from `globalgamemanagers`, Unreal `Pak`/`IoStore`, Godot `.pck`, GameMaker `data.win`).
   - Architecture & runtime (`x86`/`x86_64`, `Mono` vs. `IL2CPP`, `VM` vs. `YYC`).
   - Active locale, text sources, font assets, and archive formats.
   - Always distinguish **confirmed findings** from **hypotheses**.
3. **Prior Work & Integrity Check:**
   - Search for existing localization work, progress files, extracted text, or verified backups before starting over.
   - If files appear modified or an unknown patch is present, advise verifying game integrity (e.g., Steam Verify Integrity of Game Files) before proceeding. Never treat unknown modified files as clean originals.
4. **Isolated Workspace:**
   - Create a separate writable workspace outside the game folder: `<scratch>/<game_name>_arabic/` with subdirectories: `backups/originals/`, `extracted/`, `tools/`, `work/`, `reports/`, `package/`.
   - Never modify original game assets directly during discovery, extraction, or early testing.
5. **SHA-256 Baseline & Save Protection:**
   - Compute and record `SHA-256` hashes of all targeted original files in `backups/original_hashes.json` and copy clean originals to `backups/originals/`.
   - Identify user save locations (e.g., `Documents\My Games\<Game>`, `SavesDir`, `%AppData%`) and **never** modify, overwrite, or delete user saves.
6. **Least-Invasive Viable Route:**
   - Prefer in strict order: (1) native localization system, (2) supported resource overrides, (3) targeted object-level / binary patch, (4) compatible runtime plugin only when necessary.
   - A method that worked in one game does **not** guarantee compatibility with another.
7. **DRM, Encryption & Anti-Cheat Boundary:**
   - Never bypass DRM, encryption, or anti-cheat. Seek a legitimate supported route and request user intervention only when a genuine blocker exists.

---

## 2. Early In-Game Rendering Proof (Mandatory Before Bulk Translation)

Before translating thousands of strings, inject a small representative Arabic test (30–60 strings) into a separate test copy of the game.

### What the Rendering Proof Must Test
- Connected and isolated Arabic letters, hamzas (`أ إ آ ؤ ئ ء`), and lam-alef ligatures (`لا لأ لإ لآ`).
- Reading direction (RTL) and line order in multi-line paragraphs.
- Mixed Arabic + Latin names + numerals + currency (`$100`, `100%`) + punctuation.
- Long text wrapping at word boundaries without clipping or overlapping.
- Buttons, menus, settings, tooltips, and confirmation dialogs.
- Rich-text tags (`<color=...>`, `<b>`), variables (`{0}`, `{player}`, `%s`), and `SmartFormat` plurals.
- Typewriter / character-by-character reveal effects, if present.

### Shaping & Crash Isolation Rules
- Determine early whether the engine shapes Arabic & BiDi natively or requires preprocessing (`arabic_reshaper` + `python-bidi`).
- **Never** double-process text and **never** naively reverse characters.
- Keep logical Arabic (`logical_ar`) strictly separate from shaped/visual display Arabic (`display_ar`) or custom-encoded binary output.
- Inspect in-game screenshots and logs (e.g., `Player.log`) to confirm `0` missing-character warnings and `0` asset/bundle load errors.
- **Crash Isolation:** If the unmodded original game also crashes, separate environment failures from localization failures. Never blame every crash on the patch and never automatically alter global machine settings.

---

## 3. Complete Contextual Localization

1. **Master Inventory (`extracted/master_inventory.json` / `inventory.csv`):**
   - Maintain stable IDs, source file/table provenance, context/speaker, original text, `logical_ar`, `display_ar` (if preprocessed), review status, and constraints (placeholders, tags, byte/line limits).
2. **Full In-Game Scope:**
   - Story, dialogue branches, endings, menus, settings, tutorials, save/load screens, confirmations, items, skills, combat, error messages, and editable graphical text/posters (localized with `Pillow` and visually verified via `read_file` before `Texture2D` injection).
3. **Translation Quality & Glossary:**
   - Use natural Modern Standard Arabic (فصحى طبيعية) preserving meaning, tone, speaker voice, gender, relationships, and humor.
   - Maintain `reports/glossary.json` / `glossary.csv` and review adjacent scenes in context.
4. **Strict Protection Rules:**
   - Preserve 100% of placeholders, tags, control codes, events, and timing.
   - Never translate programming identifiers, file paths, or asset names.
   - Never count leftover English in an Arabic slot as completed translation.
   - Never blindly merge identical English strings if their in-game context differs.
5. **Binary Format Safety:**
   - `offset` and `max_bytes` alone do **not** describe binary formats. Always validate pointers, string terminators, alignment, compression, and cross-references before binary injection.

---

## 4. Verification, Object-Level Packaging & Acceptance Gate

### Separate Progress Reporting
Report these 4 dimensions independently (raw extracted string count is **not** a verified completion denominator):
1. **Translation Coverage** (strings translated vs. total in-scope).
2. **Editorial Review** (contextual & glossary review status).
3. **Runtime Verification** (in-game inspection of menus, dialogue, combat, inventory, settings, confirmations, long/mixed text).
4. **Package Readiness** (clean install, update, and uninstall tests).

### Technical & Runtime QA Checks
- Validate JSON/XML/CSV structure, 100% placeholder/tag parity, 100% FreeType glyph coverage, and clean resource reopening (`UnityPy` reload / engine load check).
- Inspect actual in-game screens (old screenshots from an earlier build never verify a new build).

### Beginner-Friendly Reversible Package (`package/`)
- **Lightweight Payload (Object-Level Patching):** Distribute only translations, licensed assets, and minimal object-level patches (`payload/font_objects_patch.json.gz` + localized string/asset bundles, or `HDiffPatch` binary diffs) — **never** redistribute full proprietary game archives or user saves.
- **Required Package Contents:**
  - `Install-Arabic.bat` & `Install-Arabic.ps1`: auto-detect common Steam paths + allow manual `-GameDir` selection; verify supported build via `SHA-256` against `manifest.json` before modifying; reject unsupported builds with a clear error; create verified `_ArabicPatchBackup`; apply patch atomically (`.tmp` -> replace); write persistent `arabic_patch.log` and keep errors visible; auto-rollback on failure; never request unnecessary administrator privileges or machine-policy changes.
  - `Uninstall-Arabic.bat` & `Uninstall-Arabic.ps1`: restore backups, verify restored `SHA-256` hashes match `orig_sha256` 100%, remove `_ArabicPatchBackup`, and leave user saves untouched.
  - `README_AR.txt`: short Arabic instructions for beginners (including which language slot to select if an existing language slot was replaced), supported build/version, limitations, credits, and save-safety notice.
  - Licenses (`OFL.txt` or applicable font/tool licenses), source/build instructions, and `manifest.json`.
- **Clean Install / Update / Uninstall Tests:** Test clean install, re-install/update, and full uninstall in a separate test copy before declaring completion.

### Strict Acceptance Gate
- Claim completion **only** after documented coverage, editorial review, and required rendering/install/uninstall tests pass.
- State exact tested builds and platforms rather than guaranteeing every device.
- If any work or verification remains, label the state accurately and disclose it honestly—never claim unperformed tests.
