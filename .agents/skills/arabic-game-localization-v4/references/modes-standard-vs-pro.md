# Operating Modes: Standard Mode vs. Pro Mode

> Do not expose raw internal rule tables to the user; use this specification internally to govern depth, verification rigor, and deliverable packaging after Step 4 of onboarding.

| Dimension | Standard Mode (الوضع العادي) | Pro Mode (الوضع الاحترافي) |
| :--- | :--- | :--- |
| **Target User** | General players wanting a fast, clean, working Arabic localization | Power users, multi-AI setups, complex/large games, or public community releases |
| **Discovery & Reverse Engineering** | Rapid engine, locale, font, and archive identification; confirmed vs. hypothesis separation | Deep binary/TypeTree/catalog/CRC audit, full asset dependency mapping, and custom/retro pointer/compression analysis |
| **Glossary & Consistency** | Core UI + main terms glossary (`glossary.json`) | Exhaustive character, faction, item, skill, and tone glossary (`glossary.json` + `glossary.csv`) enforced across all batches |
| **Translation & Cultural Adaptation** | Natural MSA, single-pass contextual translation with placeholder/tag parity | Multi-pass contextual & cultural adaptation: gender, speaker voice, humor, branching dialogue, and adjacent-scene editorial review |
| **Graphical & Poster Text** | Localize critical menu/title graphics if easily editable | Full audit and `Pillow` localization + visual `read_file` verification of all editable in-game posters, signs, and textures |
| **Font & Rendering Proof** | Early 30-string test + FreeType glyph check + basic wrapping check | Early 30–60 string stress test covering mixed Latin/numbers/currency, `SmartFormat` plurals, typewriter effects, multi-line wrapping, and UI overflow across resolutions |
| **QA & Verification** | Structural check, 100% coverage & placeholder parity, clean bundle reopen, basic install/uninstall test | Full 4-metric reporting (Translation, Editorial, Runtime, Package), `Player.log` 0-warning check, and verified clean install + update + full uninstall `SHA-256` restoration test |
| **Packaging (`package/`)** | Clean reversible patch + `README_AR.txt` + backup/restore scripts | Full object-level payload (`font_objects_patch.json.gz` / `HDiffPatch`), `Install-Arabic.bat/.ps1`, `Uninstall-Arabic.bat/.ps1`, `manifest.json`, persistent `arabic_patch.log`, `OFL.txt`, credits, and build docs |
