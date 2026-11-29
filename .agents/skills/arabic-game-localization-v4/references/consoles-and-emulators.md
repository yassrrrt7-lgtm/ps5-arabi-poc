# Modded Consoles & Emulators Localization Workflows

> **Upstream Authority:** Anchored to `https://github.com/axxx503/Arabic-localization-game` (`README.md`). Always check the upstream repo for updated tool links and workflows.

---

## 1. General Unpack -> PC Localization -> Repack Workflow

In addition to PC games, this system supports **modded console games** and **emulator formats** using a 4-stage pipeline:
1. **Transfer to PC:** Copy the legal game package / ROM / disc image (`PKG`, `ISO`, `XCI`, `NSP`, `WUD`, `WUX`, `WBFS`, `CIA`, `3DS`) to the PC workspace. Record its `SHA-256` hash.
2. **Decrypt & Unpack:** Extract the package into an editable PC folder using the platform-specific tool below. Never bypass DRM or unauthorized online checks; use legitimate user-owned dump/decryption workflows.
3. **Run PC Localization Pipeline:** Inspect the extracted inner engine (Unity, Unreal, Godot, custom, etc.) via `references/engines-and-tools.md` + `references/arabic-shaping-and-fonts.md`, prove Arabic rendering in the target emulator, and complete translation + QA.
4. **Repack / Patch & Install:** Rebuild the modified package/disc image (or emulator mod/LayeredFS/patch folder) and test clean install, play, and revert.

---

## 2. Platform-Specific Tooling Matrix

### PlayStation 4 (PS4)
- **Tool:** `PS4 PKG Tool / shadPKG`
- **Function:** Inspect, analyze, and unpack PS4 `.pkg` packages to extract the inner game data folder.
- **Official Link:** `https://github.com/pearlxcore/PS4PKGTool`
- **Reference Keywords:** `PS4 PKG extraction guide`, `how to unpack ps4 game pkg file`

### PlayStation 3 (PS3)
- **Tool:** `PS3 Decrypter / EDAT Tool`
- **Function:** Decrypt and extract PS3 `ISO` and package/EDAT files so they are ready for RPCS3 or modded console editing.
- **Official Link:** `https://rpcs3.net/quickstart`
- **Reference Keywords:** `how to extract ps3 iso game files`, `ps3 decryption tools guide`

### Nintendo Switch
- **Tool:** `Switch-ROM-Tools / HACBrewPack`
- **Function:** Inspect, unpack, and extract `XCI` and `NSP` files into readable/editable data folders (or LayeredFS `romfs` mod directories), and repack when needed.
- **Official Links:**
  - `https://github.com/tsutsen/Switch-ROM-Tools`
  - `https://github.com/TheLordScruffy/HACBrewPack`
- **Reference Keywords:** `Switch roms unpack nsp xci tools`, `extract switch game files for emulation`

### Nintendo Wii U
- **Tool:** `Cemu / NUS Downloader / U-King Tools`
- **Function:** Manage and unpack Wii U `WUD` / `WUX` images and decrypt NUS content folders for Cemu or console use.
- **Official Link:** `https://github.com/cemu-project/Cemu`
- **Reference Keywords:** `Cemu wii u game extraction tool`, `how to decrypt wii u nus files`

### Nintendo Wii & GameCube
- **Tool:** `Wiimms ISO Tools (WIT / WWT)`
- **Function:** Powerful CLI toolset to inspect, unpack, extract, and rebuild `ISO` and `WBFS` disc images for Wii and GameCube.
- **Official Link:** `https://github.com/Wiimm/wiimms-iso-tools`
- **Reference Keywords:** `Wiimms ISO Tools guide`, `extract wii iso wbfs files`

### Nintendo 3DS
- **Tool:** `3DS Simple CIA Converter / GodMode9`
- **Function:** Decrypt and extract `CIA` and `3DS` files into readable system content folders.
- **Official Link:** `https://github.com/d0k3/GodMode9`
- **Reference Keywords:** `extract 3ds cia files tool`, `how to decrypt 3ds roms`
