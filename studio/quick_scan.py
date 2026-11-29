#!/usr/bin/env python3
"""Instant zero-waste game scanner reading _tree.json cache or /mnt/ps5_game (<40 lines output)."""
import argparse
import glob
import json
import os
import re
from pathlib import Path
from typing import Dict, List, Optional, Tuple

CACHE_ROOT = Path(os.environ.get("PS5_CACHE_ROOT", "/tmp/ps5_cache"))
GAME_MOUNT = Path("/mnt/ps5_game")
PKG_MOUNT = Path("/mnt/ps5_pkg")

TEXT_EXTS = (".locres", ".json", ".xml", ".csv", ".po", ".srt", ".fmg", ".msg", ".bundle", ".assets")
FONT_EXTS = (".ttf", ".otf", ".ufont", ".ttc", ".woff2")


def _fmt_size(sz: int) -> str:
    if sz >= 1024 * 1024 * 1024:
        return f"{sz / (1024 ** 3):.2f}GB"
    if sz >= 1024 * 1024:
        return f"{sz / (1024 ** 2):.1f}MB"
    if sz >= 1024:
        return f"{sz / 1024:.1f}KB"
    return f"{sz}B"


def _load_tree(title_id: str = "") -> Tuple[str, Dict[str, int], str]:
    if title_id:
        p = CACHE_ROOT / title_id / "_tree.json"
        if p.is_file():
            data = json.loads(p.read_text(encoding="utf-8", errors="replace"))
            return data.get("title_id") or title_id, {k: int(v) for k, v in data.get("tree", {}).items() if v >= 0}, str(p)

    trees = sorted(glob.glob(str(CACHE_ROOT / "*" / "_tree.json")), key=os.path.getmtime, reverse=True)
    if trees:
        p = Path(trees[0])
        data = json.loads(p.read_text(encoding="utf-8", errors="replace"))
        tid = data.get("title_id") or p.parent.name
        return tid, {k: int(v) for k, v in data.get("tree", {}).items() if v >= 0}, str(p)

    if GAME_MOUNT.is_dir():
        tree: Dict[str, int] = {}
        for root, dirs, files in os.walk(GAME_MOUNT):
            if len(tree) > 15000:
                break
            rel_dir = os.path.relpath(root, GAME_MOUNT)
            for fn in files:
                fp = os.path.join(root, fn)
                rel = fn if rel_dir == "." else f"{rel_dir}/{fn}"
                try:
                    tree[f"/{rel}"] = os.path.getsize(fp)
                except OSError:
                    pass
        if tree:
            return title_id or "UNKNOWN", tree, str(GAME_MOUNT)

    if PKG_MOUNT.is_dir():
        pkgs = [f.name for f in PKG_MOUNT.iterdir() if f.is_file()]
        if pkgs:
            m = re.search(r"(CUSA\d{5}|PPSA\d{5})", " ".join(pkgs), re.I)
            tid = m.group(1).upper() if m else (title_id or "PS4_PKG")
            return tid, {f"/{f.name}": f.stat().st_size for f in PKG_MOUNT.iterdir() if f.is_file()}, str(PKG_MOUNT)

    return title_id or "NONE", {}, "none"


def _detect_engine(paths: List[str]) -> str:
    low = [p.lower() for p in paths]
    if any("globalgamemanagers" in p or "data.unity3d" in p or "/streamingassets/aa/catalog.json" in p or "il2cpp" in p for p in low):
        return "Unity"
    has_utoc = any(p.endswith((".utoc", ".ucas")) for p in low)
    has_pak = any(p.endswith(".pak") or "/content/paks/" in p for p in low)
    if has_utoc:
        return "UE5"
    if has_pak:
        return "UE4"
    return "Unknown"


def _check_unity_crc(title_id: str, catalog_rel: str) -> Optional[str]:
    if not catalog_rel:
        return None
    rel = catalog_rel.lstrip("/")
    for base in (CACHE_ROOT / title_id, GAME_MOUNT):
        cand = base / rel
        if cand.is_file() and cand.stat().st_size > 0:
            try:
                txt = cand.read_text(encoding="utf-8", errors="replace")
                use_crc = "m_UseCrcForCachedBundles" in txt and '"m_UseCrcForCachedBundles":true' in txt.replace(" ", "")
                crc_nz = len(re.findall(r'"m_Crc"\s*:\s*[1-9]\d*', txt))
                return f"use_crc={use_crc}, nonzero_m_Crc={crc_nz}"
            except Exception as e:
                return f"read_err:{e}"
    return "catalog_not_cached_yet"


def main():
    ap = argparse.ArgumentParser(description="Quick PS5/PS4 game scan from cache/mount")
    ap.add_argument("title_id", nargs="?", default="", help="Optional TITLE_ID (e.g. PPSA01234)")
    args = ap.parse_args()

    tid, tree, source = _load_tree(args.title_id.strip())
    paths = list(tree.keys())
    platform = "PS4" if (tid.upper().startswith("CUSA") or source == str(PKG_MOUNT)) else ("PS5" if tid.upper().startswith("PPSA") else "Unknown")
    engine = _detect_engine(paths)

    text_cands: List[Tuple[int, str, int]] = []
    font_cands: List[Tuple[int, str, int]] = []
    catalog_rel = ""

    for p, sz in tree.items():
        pl = p.lower()
        if pl.endswith("/aa/catalog.json") or pl.endswith("catalog.json"):
            catalog_rel = p
        if pl.endswith(FONT_EXTS) or ("font" in pl and pl.endswith((".bundle", ".uasset", ".assets"))):
            prio = 0 if pl.endswith(FONT_EXTS) else 1
            font_cands.append((prio, p, sz))
        elif pl.endswith(TEXT_EXTS) or ("locres" in pl) or ("localiz" in pl) or ("english" in pl) or ("en_us" in pl) or ("resources.assets" in pl):
            prio = 0 if pl.endswith((".locres", ".json", ".fmg", ".msg")) else (1 if "resources.assets" in pl or ".bundle" in pl else 2)
            text_cands.append((prio, p, sz))
        elif engine in ("UE4", "UE5") and pl.endswith((".pak", ".utoc")):
            text_cands.append((3, p, sz))

    text_cands.sort(key=lambda x: (x[0], -x[2]))
    font_cands.sort(key=lambda x: (x[0], -x[2]))

    out = {
        "title_id": tid,
        "platform": platform,
        "engine": engine,
        "source": source,
        "total_files": len(tree),
        "text_candidates": [f"{p} ({_fmt_size(sz)})" for _, p, sz in text_cands[:6]],
        "font_candidates": [f"{p} ({_fmt_size(sz)})" for _, p, sz in font_cands[:5]],
    }
    if engine == "Unity":
        out["unity_catalog_crc"] = _check_unity_crc(tid, catalog_rel) or "catalog.json_not_found"

    print(json.dumps(out, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
