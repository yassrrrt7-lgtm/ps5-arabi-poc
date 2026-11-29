# PC Engines & Official Upstream Tooling

> **Upstream Authority:** Always treat `https://github.com/axxx503/Arabic-localization-game` (`README.md`, `toolkit/`, `examples/`) as the #1 official catalog and script source. Sync or fetch helpers from it instead of guessing unverified third-party tools.

---

## 1. Official Third-Party Engine Tool Catalog

| Tool | Target Engine / Function | Official GitHub Releases | License |
| :--- | :--- | :--- | :--- |
| **UnityPy** | Python extraction & injection of Unity assets/bundles | `https://github.com/K0lb3/UnityPy/releases` | MIT |
| **UABEA** | Modern Unity asset bundle inspection & editing | `https://github.com/nesrak1/UABEA/releases` | MIT |
| **Il2CppDumper** | Metadata & script structure extraction for Unity IL2CPP | `https://github.com/Perfare/Il2CppDumper/releases` | MIT |
| **repak / retoc** | Unpack & repack Unreal Engine `.pak` and `IoStore` | `https://github.com/trumank/repak/releases` | MIT / Apache |
| **UE4localizationsTool** | Extract & inject Unreal Engine `.locres` localization files | `https://github.com/amrshaheen61/UE4localizationsTool/releases` | GPL-3.0 |
| **GDRETools (gdsdecomp)** | Unpack Godot `.pck` packages & inspect resources | `https://github.com/bruvzg/gdsdecomp/releases` | MIT |
| **UndertaleModTool** | Inspect & edit GameMaker `data.win` | `https://github.com/UnderminersTeam/UndertaleModTool/releases` | GPL-3.0 |
| **msdf-atlas-gen** | Generate high-res SDF / MSDF font atlases | `https://github.com/Chlumsky/msdf-atlas-gen/releases` | MIT |
| **HDiffPatch** | Create & apply lightweight binary diff patches | `https://github.com/sisong/HDiffPatch/releases` | MIT |

---

## 2. Engine-Specific Investigation & Routing Playbooks

Investigate the actual build rather than assuming features exist:

### Unity (`Mono` / `IL2CPP`)
- **Detection:** Look for `<Game>_Data/globalgamemanagers` (engine version at header), `ScriptingAssemblies.json`, `GameAssembly.dll` + `il2cpp_data/Metadata/global-metadata.dat` (`IL2CPP`) vs. `Managed/*.dll` (`Mono`).
- **Localization Systems:**
  - `Unity.Localization` via `StreamingAssets/aa/StandaloneWindows64/` (`Addressables`, `catalog.bin`, `settings.json`): `localization-locales_assets_all.bundle`, `localization-string-tables-<lang>_assets_all.bundle`, `localization-asset-tables-<lang>_assets_all.bundle`, `localization-assets-shared_assets_all.bundle`.
  - File-based `StreamingAssets/Language/<Lang>/*.xml` + `Subtitles/*.srt`.
  - `resources.assets`, `sharedassets*.assets`, or `I2.Loc` / custom `MonoBehaviour` tables.
- **Text Components & Fonts:** Inspect `TextMeshPro` (`TMP_FontAsset`, `m_isRightToLeft`, `m_IsMultiAtlasTexturesEnabled`, `m_FallbackFontAssetTable`), `UIElements`, or legacy `UnityEngine.UI.Text`.
- **Critical Unity Workarounds (Verified from `over the hill` Case Study):**
  1. **Catalog CRC Check:** Inspect `catalog.bin` for `m_Crc` values before modifying Addressables bundles.
  2. **Stripped TypeTree Recovery:** If `resources.assets` strips custom MonoBehaviour TypeTrees (causing `obj.read_typetree()` to fail), extract `obj.serialized_type.nodes` from a `TMP_FontAsset` inside an Addressables bundle (e.g., `ui_assets_all_*.bundle`) and pass those nodes to `read_typetree(nodes)` and `save_typetree(tree, nodes)`.
  3. **Object-Level Patching:** Save only changed `path_id` raw object bytes (gzip-compressed JSON + base64) and apply them onto clean backed-up originals with `UnityPy` (`obj.set_raw_data(...)`) instead of redistributing huge `.assets` archives.
- **Constraint:** Do **not** automatically install a plugin loader (e.g., BepInEx/MelonLoader) unless native/asset routes are exhausted and the user approves.

### Unreal Engine (`UE4` / `UE5`)
- **Detection:** `<Game>/Content/Paks/*.pak`, `.ucas` / `.utoc` (`IoStore`), `Binaries/Win64/*-Win64-Shipping.exe`.
- **Investigation:** Inspect localization resources (`.locres`, `.locmeta`), `FText`, `String Tables`, UMG/Slate fonts, and actual `Pak`/`IoStore` mounting order (`~mods` folder support vs. `repak` / `retoc`).
- **Tooling:** `repak` / `retoc` for archive unpack/repack; `UE4localizationsTool` for `.locres` CSV/JSON export & import. Check whether Slate/HarfBuzz shapes Arabic natively in the build before adding any preprocessing.

### Godot
- **Detection:** `.pck` archive or embedded PCK, `project.binary` / `project.godot`.
- **Investigation:** Inspect packed resources, `.translation` / `.csv` / `.po` files, `TextServer` backend (HarfBuzz/ICU availability), and native RTL/BiDi support before adding external shaping.
- **Tooling:** `GDRETools (gdsdecomp)`.

### GameMaker (`VM` vs. `YYC`)
- **Detection:** `data.win` (or `game.unx` / `audiogroup*.dat`). Distinguish `VM` bytecode vs. `YYC` compiled native code.
- **Investigation:** Inspect string tables, external language files (JSON/INI/CSV), or executable strings according to evidence. Verify character encoding, `draw_text` / sprite-font rendering, and glyph index lookup.
- **Tooling:** `UndertaleModTool`.

### Ren'Py, RPG Maker & Similar Engines
- **Ren'Py:** Inspect `.rpa` archives, `game/tl/<lang>/` native translation framework, dialogue syntax, text tags (`{color}`, `{w}`), and HarfBuzz/RTL font config (`language` / `rtl` support by Ren'Py version).
- **RPG Maker (MV / MZ / VX Ace / XP):** Inspect `www/data/` or `data/` JSON files (`Map*.json`, `CommonEvents.json`, `Items.json`, `System.json`), event codes (`101`, `401`, `102`, `402`), plugin/window skin text rendering, and font files.

### Custom & Retro Engines
- Analyze character encodings (Shift-JIS, custom codepages, table `.tbl` files), pointer tables, string terminators, alignment, compression (LZSS, zlib, custom), bitmap/tile font sheets, and disc structures (`ISO`, `BIN/CUE`).
- Validate pointers, terminators, alignment, compression, and references before binary injection.

### Other Engines
- Investigate native file formats and official documentation rather than forcing another engine's workflow.

---

## 3. Python Environment & Upstream Sync

Always use an isolated local virtual environment (`.venv`)—never run global `pip install`:
```powershell
python -m venv .venv
.\.venv\Scripts\python -m pip install -r scripts\requirements.txt
```
To sync latest scripts or case studies from `https://github.com/axxx503/Arabic-localization-game`:
```powershell
git clone --depth 1 https://github.com/axxx503/Arabic-localization-game.git _upstream_cache
```
