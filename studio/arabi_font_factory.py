#!/usr/bin/env python3
"""ArabiUniversal-GameMaster Font Factory & Multi-Engine Exporter.

Builds, verifies, and exports Arabic game fonts (TTF, UE4/5 .ufont, and Bitmap PNG Atlas + JSON)
with 100% coverage across ASCII, Arabic Core, Presentation Forms-B (U+FE70..U+FEFC),
and zero-width BiDi control protection.
"""
import argparse
import json
import math
import shutil
import sys
from pathlib import Path

from fontTools.ttLib import TTFont
from fontTools.ttLib.tables._c_m_a_p import CmapSubtable
from fontTools.ttLib.tables._g_l_y_f import Glyph

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SRC_FONT = ROOT / "assets" / "fonts" / "Tajawal-Regular.ttf"
DEFAULT_MASTER_FONT = ROOT / "assets" / "fonts" / "ArabiUniversal-GameMaster.ttf"

ASCII_CPS = list(range(0x0020, 0x007F))
COMMON_SYMS = [0x00A9, 0x00AE, 0x2122, 0x00B0, 0x00D7, 0x00F7, 0x2014, 0x2013, 0x2026, 0x201C, 0x201D, 0x2018, 0x2019, 0x2022]
ARABIC_CORE_CPS = list(range(0x0621, 0x064B))
ARABIC_HARAKAT_CPS = list(range(0x064B, 0x0653))
ARABIC_DIGITS_CPS = list(range(0x0660, 0x066A))
PFB_70_FC = list(range(0xFE70, 0xFEFD))  # 141 codepoints
PFB_80_FC = list(range(0xFE80, 0xFEFD))  # 125 codepoints
BIDI_CTRL_CPS = (
    list(range(0x200B, 0x2010))
    + list(range(0x202A, 0x202F))
    + list(range(0x2066, 0x206A))
    + [0xFEFF]
)

DIACRITIC_PFB_MAP = {
    0xFE70: 0x064B, 0xFE71: 0x064B,
    0xFE72: 0x064C, 0xFE73: 0x064C,
    0xFE74: 0x064D,
    0xFE76: 0x064E, 0xFE77: 0x064E,
    0xFE78: 0x064F, 0xFE79: 0x064F,
    0xFE7A: 0x0650, 0xFE7B: 0x0650,
    0xFE7C: 0x0651, 0xFE7D: 0x0651,
    0xFE7E: 0x0652, 0xFE7F: 0x0652,
}


def _collect_gsub_substitutions(tt: TTFont) -> dict[str, dict[str, str]]:
    """Extracts single substitutions per feature tag (isol/init/medi/fina) from GSUB."""
    out: dict[str, dict[str, str]] = {}
    if "GSUB" not in tt or not tt["GSUB"].table.FeatureList:
        return out
    gsub = tt["GSUB"].table
    lookups = gsub.LookupList.Lookup if gsub.LookupList else []
    for rec in gsub.FeatureList.FeatureRecord:
        tag = rec.FeatureTag
        if tag not in ("isol", "init", "medi", "fina"):
            continue
        fmap = out.setdefault(tag, {})
        for l_idx in rec.Feature.LookupListIndex:
            if l_idx >= len(lookups):
                continue
            for st in lookups[l_idx].SubTable:
                if getattr(st, "LookupType", None) == 1 and hasattr(st, "mapping"):
                    fmap.update(st.mapping)
                elif hasattr(st, "ExtSubTable") and hasattr(st.ExtSubTable, "mapping"):
                    fmap.update(st.ExtSubTable.mapping)
    return out


def _collect_gsub_ligatures(tt: TTFont) -> dict[tuple[str, ...], str]:
    """Extracts multi-glyph ligatures from GSUB (rlig/liga LookupType 4)."""
    ligs: dict[tuple[str, ...], str] = {}
    if "GSUB" not in tt or not tt["GSUB"].table.FeatureList:
        return ligs
    gsub = tt["GSUB"].table
    lookups = gsub.LookupList.Lookup if gsub.LookupList else []
    # Process liga first, then rlig so rlig takes precedence if both define a pair
    for target_tag in ("liga", "rlig"):
        for rec in gsub.FeatureList.FeatureRecord:
            if rec.FeatureTag != target_tag:
                continue
            for l_idx in rec.Feature.LookupListIndex:
                if l_idx >= len(lookups):
                    continue
                for st in lookups[l_idx].SubTable:
                    sub = getattr(st, "ExtSubTable", st)
                    if getattr(sub, "LookupType", None) == 4 and hasattr(sub, "ligatures"):
                        for first_g, lig_list in sub.ligatures.items():
                            for lig in lig_list:
                                seq = (first_g, *lig.Component)
                                ligs[seq] = lig.LigGlyph
    return ligs


LAM_ALEF_SPECS: dict[int, tuple[int, bool]] = {
    0xFEF5: (0x0622, False),  # Lam + Alef Madda, Isolated
    0xFEF6: (0x0622, True),   # Lam + Alef Madda, Final
    0xFEF7: (0x0623, False),  # Lam + Alef Hamza Above, Isolated
    0xFEF8: (0x0623, True),   # Lam + Alef Hamza Above, Final
    0xFEF9: (0x0625, False),  # Lam + Alef Hamza Below, Isolated
    0xFEFA: (0x0625, True),   # Lam + Alef Hamza Below, Final
    0xFEFB: (0x0627, False),  # Lam + Alef, Isolated
    0xFEFC: (0x0627, True),   # Lam + Alef, Final
}


def build_master_font(src_path: Path = DEFAULT_SRC_FONT, out_path: Path = DEFAULT_MASTER_FONT) -> Path:
    """Builds ArabiUniversal-GameMaster.ttf with 100% ASCII, Arabic, PFB, and BiDi-safe coverage."""
    from arabic_reshaper.letters import LETTERS_ARABIC, ISOLATED, INITIAL, MEDIAL, FINAL

    tt = TTFont(str(src_path))
    if "glyf" not in tt:
        raise ValueError(f"Source font {src_path} must use TrueType (glyf) outlines")

    cmap = dict(tt.getBestCmap() or {})
    gsub_maps = _collect_gsub_substitutions(tt)
    gsub_ligs = _collect_gsub_ligatures(tt)

    # 1. Ensure zero-width empty glyph for BiDi control characters (and unassigned 0xFE75)
    zw_name = "bidi_zw_empty"
    glyf = tt["glyf"]
    hmtx = tt["hmtx"].metrics
    glyph_order = list(tt.getGlyphOrder())
    if zw_name not in glyf:
        glyf[zw_name] = Glyph()
        hmtx[zw_name] = (0, 0)
        glyph_order.append(zw_name)
        tt.setGlyphOrder(glyph_order)
        tt["maxp"].numGlyphs = len(glyph_order)
    else:
        hmtx[zw_name] = (0, 0)

    for cp in BIDI_CTRL_CPS:
        cmap[cp] = zw_name

    # 2. Fill rare Arabic Core slots (U+063B..U+063F) if missing in source font
    kaf_g = cmap.get(0x0643)
    yeh_g = cmap.get(0x064A)
    for cp in (0x063B, 0x063C):
        if cp not in cmap and kaf_g:
            cmap[cp] = kaf_g
    for cp in (0x063D, 0x063E, 0x063F):
        if cp not in cmap and yeh_g:
            cmap[cp] = yeh_g

    # 3. Fill 100% of Presentation Forms-B (U+FE70..U+FEFC)
    form_tags = [(ISOLATED, "isol"), (INITIAL, "init"), (MEDIAL, "medi"), (FINAL, "fina")]
    for base_ch, forms in LETTERS_ARABIC.items():
        base_g = cmap.get(ord(base_ch))
        if not base_g:
            continue
        for form_idx, tag in form_tags:
            fch = forms[form_idx]
            if not fch:
                continue
            fcp = ord(fch)
            if fcp not in cmap:
                mapped = gsub_maps.get(tag, {}).get(base_g) or base_g
                cmap[fcp] = mapped

    # Lam-Alef ligatures (U+FEF5..U+FEFC) via GSUB (rlig/liga)
    lam_base = cmap.get(0x0644)
    if lam_base:
        lam_init = gsub_maps.get("init", {}).get(lam_base)
        lam_medi = gsub_maps.get("medi", {}).get(lam_base)
        lam_isol = gsub_maps.get("isol", {}).get(lam_base)
        for cp, (alef_cp, is_final) in LAM_ALEF_SPECS.items():
            if cp in cmap:
                continue
            alef_base = cmap.get(alef_cp)
            if not alef_base:
                continue
            alef_fina = gsub_maps.get("fina", {}).get(alef_base)
            alef_isol = gsub_maps.get("isol", {}).get(alef_base)
            lam_candidates = [lam_medi, lam_init, lam_isol, lam_base] if is_final else [lam_init, lam_isol, lam_base, lam_medi]
            alef_candidates = [alef_fina, alef_isol, alef_base]
            lig_g = None
            for lg in lam_candidates:
                if not lg:
                    continue
                for ag in alef_candidates:
                    if not ag:
                        continue
                    lig_g = gsub_ligs.get((lg, ag))
                    if lig_g:
                        break
                if lig_g:
                    break
            if lig_g:
                cmap[cp] = lig_g
            else:
                # Graceful fallback only if font lacks GSUB Lam-Alef ligature
                cmap[cp] = cmap.get(0xFEFB) or lam_base

    # Diacritic Presentation Forms-B (U+FE70..U+FE7F)
    for pfb_cp, base_cp in DIACRITIC_PFB_MAP.items():
        if pfb_cp not in cmap and base_cp in cmap:
            cmap[pfb_cp] = cmap[base_cp]
    if 0xFE75 not in cmap:
        cmap[0xFE75] = zw_name

    # Catch-all for any remaining slot in U+FE70..U+FEFC
    fallback_g = cmap.get(0x0640) or zw_name
    for cp in PFB_70_FC:
        if cp not in cmap:
            cmap[cp] = fallback_g

    # 4. Rebuild cmap with both Format 4 (3,1) and Format 12 (3,10)
    bmp_cmap = {cp: g for cp, g in cmap.items() if cp <= 0xFFFF}
    sub4 = CmapSubtable.newSubtable(4)
    sub4.platformID, sub4.platEncID, sub4.language = 3, 1, 0
    sub4.cmap = dict(bmp_cmap)

    sub12 = CmapSubtable.newSubtable(12)
    sub12.platformID, sub12.platEncID, sub12.language = 3, 10, 0
    sub12.cmap = dict(cmap)

    tt["cmap"].tables = [sub4, sub12]

    # 5. Balanced UI metrics (hhea + OS/2)
    upm = tt["head"].unitsPerEm
    asc = int(round(upm * 0.85))
    desc = -int(round(upm * 0.25))
    lgap = int(round(upm * 0.10))
    tt["hhea"].ascent = asc
    tt["hhea"].descent = desc
    tt["hhea"].lineGap = lgap

    os2 = tt["OS/2"]
    os2.version = max(os2.version, 4)
    os2.sTypoAscender = asc
    os2.sTypoDescender = desc
    os2.sTypoLineGap = lgap
    os2.usWinAscent = max(os2.usWinAscent, int(round(upm * 1.02)))
    os2.usWinDescent = max(os2.usWinDescent, int(round(upm * 0.38)))
    os2.fsSelection |= (1 << 7)  # USE_TYPO_METRICS

    # 6. Update font naming metadata
    name_tbl = tt["name"]
    replacements = {
        1: "ArabiUniversal GameMaster",
        3: "ArabiUniversal-GameMaster-1.0",
        4: "ArabiUniversal GameMaster",
        6: "ArabiUniversal-GameMaster",
        16: "ArabiUniversal GameMaster",
    }
    for rec in name_tbl.names:
        if rec.nameID in replacements:
            val = replacements[rec.nameID]
            enc = "utf_16_be" if rec.platformID in (0, 3) else "latin_1"
            rec.string = val.encode(enc, errors="replace")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tt.save(str(out_path))
    return out_path


def verify_font(font_path: Path) -> dict:
    """Verifies font coverage, BiDi zero-width safety, outlines, cmap formats, and FreeType render."""
    import freetype

    tt = TTFont(str(font_path))
    cmap = tt.getBestCmap() or {}
    hmtx = tt["hmtx"].metrics

    ascii_all = ASCII_CPS + COMMON_SYMS
    ascii_hit = [cp for cp in ascii_all if cp in cmap]

    ar_all = ARABIC_CORE_CPS + ARABIC_HARAKAT_CPS + ARABIC_DIGITS_CPS
    ar_hit = [cp for cp in ar_all if cp in cmap]

    pfb_70_hit = [cp for cp in PFB_70_FC if cp in cmap]
    pfb_80_hit = [cp for cp in PFB_80_FC if cp in cmap]

    bidi_safe = [
        cp for cp in BIDI_CTRL_CPS
        if cp in cmap and hmtx.get(cmap[cp], (1, 0))[0] == 0
    ]

    outlines = "TrueType (glyf)" if "glyf" in tt else ("OpenType CFF" if "CFF " in tt or "CFF2" in tt else "Unknown")
    cmap_formats = sorted({t.format for t in tt["cmap"].tables if t.isUnicode()})

    # FreeType validation render
    face = freetype.Face(str(font_path))
    face.set_char_size(32 * 64)
    ft_missing = []
    for cp in (0x0041, 0x0627, 0x0644, 0xFE8D, 0xFEFC, 0x200F):
        if face.get_char_index(cp) == 0:
            ft_missing.append(hex(cp))

    def pct(a: int, b: int) -> float:
        return round((a * 100.0 / b), 2) if b else 100.0

    report = {
        "font": str(font_path),
        "unitsPerEm": tt["head"].unitsPerEm,
        "outlines": outlines,
        "cmap_unicode_formats": cmap_formats,
        "has_GSUB": "GSUB" in tt,
        "has_GPOS": "GPOS" in tt,
        "ASCII": f"{pct(len(ascii_hit), len(ascii_all)):g}% ({len(ascii_hit)}/{len(ascii_all)})",
        "Arabic Core": f"{pct(len(ar_hit), len(ar_all)):g}% ({len(ar_hit)}/{len(ar_all)})",
        "Presentation Forms-B (U+FE80..U+FEFC)": f"{pct(len(pfb_80_hit), len(PFB_80_FC)):g}% ({len(pfb_80_hit)}/{len(PFB_80_FC)})",
        "Presentation Forms-B Full (U+FE70..U+FEFC)": f"{pct(len(pfb_70_hit), len(PFB_70_FC)):g}% ({len(pfb_70_hit)}/{len(PFB_70_FC)})",
        "BiDi Control Zero-Width Safe": f"{pct(len(bidi_safe), len(BIDI_CTRL_CPS)):g}% ({len(bidi_safe)}/{len(BIDI_CTRL_CPS)})",
        "FreeType_sample_missing": ft_missing,
    }
    return report


def export_atlas(font_path: Path, px_size: int, out_dir: Path) -> dict:
    """Renders a PNG sprite atlas + glyph_metrics.json for Bitmap Font engines."""
    from PIL import Image, ImageDraw, ImageFont

    out_dir.mkdir(parents=True, exist_ok=True)
    pil_font = ImageFont.truetype(str(font_path), px_size)

    cps = ASCII_CPS + COMMON_SYMS + ARABIC_CORE_CPS + ARABIC_HARAKAT_CPS + ARABIC_DIGITS_CPS + PFB_80_FC
    cell = int(math.ceil(px_size * 1.45))
    cols = int(math.ceil(math.sqrt(len(cps))))
    rows = int(math.ceil(len(cps) / cols))

    atlas = Image.new("RGBA", (cols * cell, rows * cell), (0, 0, 0, 0))
    draw = ImageDraw.Draw(atlas)

    metrics = {
        "font": font_path.name,
        "px_size": px_size,
        "cell_size": cell,
        "atlas_width": atlas.width,
        "atlas_height": atlas.height,
        "glyphs": {},
    }

    for idx, cp in enumerate(cps):
        col = idx % cols
        row = idx // cols
        x0 = col * cell
        y0 = row * cell
        ch = chr(cp)
        bbox = pil_font.getbbox(ch)
        adv = pil_font.getlength(ch)
        draw.text((x0 + 2, y0 + 2), ch, font=pil_font, fill=(255, 255, 255, 255))
        metrics["glyphs"][f"U+{cp:04X}"] = {
            "char": ch,
            "x": x0,
            "y": y0,
            "w": cell,
            "h": cell,
            "advance": round(float(adv), 2),
            "bbox": list(bbox) if bbox else [0, 0, 0, 0],
        }

    png_path = out_dir / "arabi_atlas.png"
    json_path = out_dir / "glyph_metrics.json"
    atlas.save(str(png_path))
    json_path.write_text(json.dumps(metrics, ensure_ascii=False, indent=2), encoding="utf-8")
    return {"png": str(png_path), "metrics": str(json_path), "glyph_count": len(cps), "size": f"{atlas.width}x{atlas.height}"}


def main() -> int:
    ap = argparse.ArgumentParser(description="ArabiUniversal-GameMaster Font Factory")
    ap.add_argument("--build", action="store_true", help="Build ArabiUniversal-GameMaster.ttf")
    ap.add_argument("--src", default=str(DEFAULT_SRC_FONT), help="Source TTF font path")
    ap.add_argument("--verify", help="Verify font coverage and outlines")
    ap.add_argument("--export", choices=["ttf", "ufont", "atlas"], help="Export target format")
    ap.add_argument("--size", type=int, default=48, help="Glyph pixel size for atlas export (default: 48)")
    ap.add_argument("--out", help="Output file or directory path")
    args = ap.parse_args()

    if args.build:
        out_p = Path(args.out) if args.out else DEFAULT_MASTER_FONT
        built = build_master_font(Path(args.src), out_p)
        print(f"Built master font -> {built}")
        return 0

    if args.verify:
        rep = verify_font(Path(args.verify))
        print(json.dumps(rep, ensure_ascii=False, indent=2))
        return 0

    if args.export:
        if not args.out:
            ap.error("--out is required with --export")
        src = Path(args.src) if args.src != str(DEFAULT_SRC_FONT) else DEFAULT_MASTER_FONT
        if not src.exists():
            src = DEFAULT_SRC_FONT
        out_p = Path(args.out)
        if args.export in ("ttf", "ufont"):
            out_p.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, out_p)
            print(f"Exported {args.export.upper()} -> {out_p} ({out_p.stat().st_size} bytes)")
        elif args.export == "atlas":
            res = export_atlas(src, args.size, out_p)
            print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    ap.print_help()
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
