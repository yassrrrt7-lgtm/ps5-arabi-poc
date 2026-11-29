"""
Read-Only Game & Engine Scanner for Arabic Game Localization System
Detects PC engines (Unity, Unreal, Godot, GameMaker, Ren'Py, RPG Maker) and
console/emulator packages without modifying any target files.
"""

import json
import os
import re
import sys
from pathlib import Path


def scan_target(target_path: str) -> dict:
    p = Path(target_path)
    if not p.exists():
        return {"accessible": False, "error": f"Path not found or inaccessible: {target_path}"}

    info = {
        "accessible": True,
        "path": str(p),
        "is_file": p.is_file(),
        "confirmed": {},
        "hypotheses": [],
        "localization_candidates": [],
        "prior_work": [],
    }

    if p.is_file():
        ext = p.suffix.lower()
        console_map = {
            ".pkg": "PS4 PKG (PS4 PKG Tool / shadPKG)",
            ".iso": "Disc Image (PS3 / Wii / GameCube / Retro)",
            ".xci": "Nintendo Switch XCI (Switch-ROM-Tools)",
            ".nsp": "Nintendo Switch NSP (Switch-ROM-Tools / HACBrewPack)",
            ".wud": "Nintendo Wii U WUD (Cemu / U-King Tools)",
            ".wux": "Nintendo Wii U WUX (Cemu / U-King Tools)",
            ".wbfs": "Nintendo Wii WBFS (Wiimms ISO Tools)",
            ".cia": "Nintendo 3DS CIA (3DS Simple CIA Converter / GodMode9)",
            ".3ds": "Nintendo 3DS ROM (GodMode9)",
        }
        info["confirmed"]["package_format"] = console_map.get(ext, f"Unknown file ({ext})")
        return info

    top_names = {c.name.lower(): c for c in p.iterdir()}

    # Prior localization or backup check
    for marker in ["_arabicpatchbackup", "arabic_patch.log", "bepinex", "melonloader"]:
        if marker in top_names:
            info["prior_work"].append(str(top_names[marker]))

    # Unity detection
    data_dirs = [c for c in p.iterdir() if c.is_dir() and c.name.endswith("_Data")]
    if data_dirs or "unityplayer.dll" in top_names:
        dd = data_dirs[0] if data_dirs else None
        info["confirmed"]["engine"] = "Unity"
        if "gameassembly.dll" in top_names:
            info["confirmed"]["runtime"] = "IL2CPP"
        elif dd and (dd / "Managed").exists():
            info["confirmed"]["runtime"] = "Mono"
        if dd:
            ggm = dd / "globalgamemanagers"
            if ggm.exists():
                raw = ggm.read_bytes()[:128].decode("ascii", errors="ignore")
                m = re.search(r"(20\d{2}|6000)\.\d+\.\d+[a-z]\d+", raw)
                if m:
                    info["confirmed"]["engine_version"] = m.group(0)
            sa = dd / "StreamingAssets"
            if (sa / "aa").exists():
                info["confirmed"]["asset_system"] = "Addressables"
                loc_bundles = [f.name for f in (sa / "aa").rglob("*localization*.bundle")]
                info["localization_candidates"].extend(loc_bundles[:50])
            if (sa / "Language").exists():
                info["localization_candidates"].append(str(sa / "Language"))

    # Unreal Engine detection
    paks = list(p.rglob("*.pak")) + list(p.rglob("*.utoc"))
    if paks or "engine" in top_names:
        info["confirmed"]["engine"] = "Unreal Engine"
        info["confirmed"]["archive_types"] = sorted({f.suffix.lower() for f in paks})
        info["localization_candidates"].extend(str(f) for f in list(p.rglob("*.locres"))[:30])

    # Godot detection
    pcks = list(p.glob("*.pck"))
    if pcks:
        info["confirmed"]["engine"] = "Godot"
        info["localization_candidates"].extend(str(f) for f in pcks)

    # GameMaker detection
    if "data.win" in top_names or "game.unx" in top_names:
        info["confirmed"]["engine"] = "GameMaker"
        info["hypotheses"].append("Check VM vs YYC and string storage via UndertaleModTool")

    # Ren'Py / RPG Maker detection
    if "renpy" in top_names and "game" in top_names:
        info["confirmed"]["engine"] = "Ren'Py"
        info["localization_candidates"].append(str(top_names["game"] / "tl"))
    elif (p / "www" / "data").exists() or ((p / "data").exists() and (p / "data" / "System.json").exists()):
        info["confirmed"]["engine"] = "RPG Maker (MV/MZ)"

    if "engine" not in info["confirmed"]:
        info["hypotheses"].append("Custom or unrecognized engine; inspect executables, archives, and text tables manually.")

    return info


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: python game_scanner.py <game_folder_or_package>")
        sys.exit(1)
    print(json.dumps(scan_target(sys.argv[1]), ensure_ascii=False, indent=2))
