#!/usr/bin/env python3
"""
PS5 Arabi Studio — Universal Unity TextMeshPro SDF Font Forge (`studio/unity_tmp_sdf_forge.py`)

100% generic across all Unity games (Addressables .bundle, .assets, .sharedAssets):
  1. Invokes `/usr/local/bin/msdf-atlas-gen` (`-type sdf`) with `Tajawal-Bold.ttf` (or any
     specified TTF) to bake a single-channel SDF atlas (`PNG` + `JSON` glyph metrics)
     covering:
       - ASCII (0x20-0x7E)
       - Arabic Core (0x0600-0x06FF)
       - Arabic Presentation Forms-A (0xFB50-0xFDFF) & Forms-B (0xFE70-0xFEFC)
     If the source TrueType font lacks any Presentation Forms-B codepoints (such as the
     36 isolated forms in stock Tajawal), automatically completes them via
     `arabi_font_factory.build_master_font` into a temporary TTF before baking.
  2. Scans any `.bundle` or `.assets` via `UnityPy` to locate `TMP_FontAsset` MonoBehaviours
     (`m_GlyphTable` / `m_CharacterTable` / `m_AtlasTextures` or `m_fontInfo`) and their
     linked `Texture2D` atlas textures.
  3. Protects against `Stripped TypeTree`: if a `MonoBehaviour` has no TypeTree, refuses
     to write corrupt raw bytes and reports clearly what TypeTree data is needed.
  4. Embeds the baked SDF atlas into the linked `Texture2D` in a compatible format
     (`Alpha8` or `RGBA32`), sets `m_MipCount = 1`, clears `m_StreamData`
     (`offset=0, size=0, path=""`) so the texture is self-contained inline, updates
     `TMP_FontAsset` tables (`m_GlyphTable`, `m_CharacterTable`, `m_FaceInfo`,
     `m_AtlasWidth`, `m_AtlasHeight`, `m_AtlasPadding`), and syncs `_TextureWidth`,
     `_TextureHeight`, `_GradientScale` on any `Material` in the bundle referencing that
     `Texture2D`.
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ps_texture_swizzle as ps_swizzle


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_FONT = ROOT / "assets" / "fonts" / "Tajawal-Bold.ttf"
MSDF_ATLAS_GEN_BIN = "/usr/local/bin/msdf-atlas-gen"

CHARSET_SPEC = (
    "[0x0020, 0x007E]\n"
    "[0x0600, 0x06FF]\n"
    "[0xFB50, 0xFDFF]\n"
    "[0xFE70, 0xFEFC]\n"
)


def _prepare_complete_ttf(src_font: Path, work_dir: Path) -> Tuple[Path, bool]:
    """
    If `src_font` is a TrueType (glyf) font missing Presentation Forms-B codepoints,
    synthesize a complete temporary TTF via `arabi_font_factory.build_master_font`.
    """
    try:
        from fontTools.ttLib import TTFont

        tt = TTFont(str(src_font))
        cmap = tt.getBestCmap() or {}
        missing_pfb = [cp for cp in range(0xFE80, 0xFEFD) if cp not in cmap]
        if missing_pfb and "glyf" in tt:
            sys.path.insert(0, str(ROOT / "studio"))
            import arabi_font_factory as aff

            fixed_path = work_dir / f"{src_font.stem}_complete.ttf"
            aff.build_master_font(src_font, fixed_path)
            return fixed_path, True
    except Exception:
        pass
    return src_font, False


def generate_sdf_atlas(
    font_path: Path,
    out_dir: Path,
    em_size: int = 42,
    padding: int = 5,
    msdf_bin: str = MSDF_ATLAS_GEN_BIN,
) -> Dict[str, Any]:
    """Run `msdf-atlas-gen -type sdf` and return atlas metadata + PNG/JSON paths."""
    if not shutil.which(msdf_bin) and not os.path.isfile(msdf_bin):
        raise FileNotFoundError(f"msdf-atlas-gen binary not found at {msdf_bin}")
    if not font_path.is_file():
        raise FileNotFoundError(f"Source TTF font not found: {font_path}")

    out_dir.mkdir(parents=True, exist_ok=True)
    effective_font, synthesized = _prepare_complete_ttf(font_path, out_dir)

    charset_file = out_dir / "charset.txt"
    charset_file.write_text(CHARSET_SPEC, encoding="utf-8")

    tag = f"s{em_size}_p{padding}"
    png_path = out_dir / f"sdf_atlas_{tag}.png"
    json_path = out_dir / f"sdf_atlas_{tag}.json"
    pxrange = max(2, int(padding) * 2)

    cmd = [
        msdf_bin,
        "-font", str(effective_font),
        "-charset", str(charset_file),
        "-type", "sdf",
        "-format", "png",
        "-pots",
        "-size", str(em_size),
        "-pxrange", str(pxrange),
        "-yorigin", "bottom",
        "-imageout", str(png_path),
        "-json", str(json_path),
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(
            f"msdf-atlas-gen failed (exit {proc.returncode}): {proc.stderr or proc.stdout}"
        )

    atlas_meta = json.loads(json_path.read_text(encoding="utf-8"))
    return {
        "png_path": png_path,
        "json_path": json_path,
        "effective_font": str(effective_font),
        "pfb_completed": synthesized,
        "em_size": em_size,
        "padding": padding,
        "pxrange": pxrange,
        "atlas": atlas_meta,
    }


def _check_monobehaviour_typetree(obj: Any) -> Tuple[bool, Optional[Dict[str, Any]], Optional[str]]:
    """
    Safely detect whether a MonoBehaviour has a valid TypeTree vs Stripped TypeTree.
    Returns (has_typetree, tree_dict_or_None, error_reason_or_None).
    """
    st = getattr(obj, "serialized_type", None)
    nodes = getattr(st, "nodes", None) if st is not None else None
    if not nodes:
        return False, None, "Stripped TypeTree (serialized_type.nodes is empty)"
    try:
        tree = obj.read_typetree()
        if not isinstance(tree, dict):
            return False, None, "TypeTree read returned non-dict object"
        return True, tree, None
    except Exception as exc:
        return False, None, f"Failed to read TypeTree ({type(exc).__name__}: {exc})"


def _is_tmp_font_asset(tree: Dict[str, Any]) -> bool:
    if not isinstance(tree, dict):
        return False
    has_modern = "m_GlyphTable" in tree and "m_CharacterTable" in tree
    has_legacy = "m_fontInfo" in tree and "m_glyphInfoList" in tree
    has_tex_ref = "m_AtlasTextures" in tree or "atlas" in tree
    return bool((has_modern or has_legacy) and has_tex_ref)


def _get_linked_texture_path_ids(tree: Dict[str, Any]) -> List[Tuple[int, int]]:
    """Return list of (m_FileID, m_PathID) pairs referenced by TMP_FontAsset."""
    refs: List[Tuple[int, int]] = []
    for p in tree.get("m_AtlasTextures") or []:
        if isinstance(p, dict) and p.get("m_PathID", 0) != 0:
            refs.append((int(p.get("m_FileID", 0)), int(p.get("m_PathID", 0))))
    atlas_p = tree.get("atlas")
    if isinstance(atlas_p, dict) and atlas_p.get("m_PathID", 0) != 0:
        pair = (int(atlas_p.get("m_FileID", 0)), int(atlas_p.get("m_PathID", 0)))
        if pair not in refs:
            refs.append(pair)
    return refs


def inspect_unity_fonts(asset_path: str) -> Dict[str, Any]:
    """Inspect all TMP_FontAsset candidates and Texture2Ds in a Unity .bundle / .assets."""
    import UnityPy

    env = UnityPy.load(asset_path)
    tex_by_pid: Dict[int, Dict[str, Any]] = {}
    for obj in env.objects:
        if obj.type.name == "Texture2D":
            tex = obj.read()
            fmt_obj = getattr(tex, "m_TextureFormat", None)
            try:
                from UnityPy.enums import TextureFormat
                fmt_name = TextureFormat(int(fmt_obj)).name
            except Exception:
                fmt_name = getattr(fmt_obj, "name", str(fmt_obj))
            stream = getattr(tex, "m_StreamData", None)
            tex_by_pid[int(obj.path_id)] = {
                "path_id": int(obj.path_id),
                "name": getattr(tex, "m_Name", ""),
                "width": int(getattr(tex, "m_Width", 0)),
                "height": int(getattr(tex, "m_Height", 0)),
                "format": fmt_name,
                "format_id": int(fmt_obj) if fmt_obj is not None else -1,
                "mip_count": int(getattr(tex, "m_MipCount", 0)),
                "stream_size": int(getattr(stream, "size", 0)) if stream is not None else 0,
            }

    tmp_assets: List[Dict[str, Any]] = []
    stripped_monobehaviours = 0
    for obj in env.objects:
        if obj.type.name != "MonoBehaviour":
            continue
        has_tt, tree, err = _check_monobehaviour_typetree(obj)
        if not has_tt:
            stripped_monobehaviours += 1
            continue
        if not _is_tmp_font_asset(tree):
            continue

        refs = _get_linked_texture_path_ids(tree)
        linked_textures = []
        for file_id, pid in refs:
            if file_id == 0 and pid in tex_by_pid:
                linked_textures.append(tex_by_pid[pid])
            else:
                linked_textures.append({"file_id": file_id, "path_id": pid, "external": True})

        face_info = tree.get("m_FaceInfo") or {}
        legacy_info = tree.get("m_fontInfo") or {}
        tmp_assets.append({
            "path_id": int(obj.path_id),
            "name": tree.get("m_Name", ""),
            "version": tree.get("m_Version", ""),
            "typetree": "full",
            "mode": "modern" if "m_GlyphTable" in tree else "legacy",
            "point_size": face_info.get("m_PointSize") or legacy_info.get("PointSize", 0),
            "padding": tree.get("m_AtlasPadding") or legacy_info.get("Padding", 0),
            "atlas_width": tree.get("m_AtlasWidth") or legacy_info.get("AtlasWidth", 0),
            "atlas_height": tree.get("m_AtlasHeight") or legacy_info.get("AtlasHeight", 0),
            "glyph_count": len(tree.get("m_GlyphTable") or tree.get("m_glyphInfoList") or []),
            "char_count": len(tree.get("m_CharacterTable") or []),
            "linked_textures": linked_textures,
        })

    return {
        "ok": True,
        "file": asset_path,
        "total_objects": len(env.objects),
        "tmp_font_assets": tmp_assets,
        "stripped_monobehaviours": stripped_monobehaviours,
        "has_stripped_typetrees": stripped_monobehaviours > 0,
        "textures": list(tex_by_pid.values()),
    }


def _build_tmp_tables_from_msdf(
    atlas_json: Dict[str, Any],
    family_name: str,
    style_name: str = "Bold",
) -> Dict[str, Any]:
    """Convert msdf-atlas-gen JSON output into TMP_FontAsset FaceInfo, GlyphTable, CharacterTable."""
    atlas_info = atlas_json["atlas"]
    metrics = atlas_json["metrics"]
    em_size = float(atlas_info["size"])
    dist_range = float(atlas_info.get("distanceRange", 8.0))
    pad = dist_range / 2.0
    pad_px = int(round(pad))
    atlas_w = int(atlas_info["width"])
    atlas_h = int(atlas_info["height"])

    asc = float(metrics.get("ascender", 0.85)) * em_size
    desc = float(metrics.get("descender", -0.25)) * em_size
    line_h = float(metrics.get("lineHeight", 1.2)) * em_size

    face_info = {
        "m_FaceIndex": 0,
        "m_FamilyName": family_name,
        "m_StyleName": style_name,
        "m_PointSize": int(round(em_size)),
        "m_Scale": 1.0,
        "m_UnitsPerEM": 1000,
        "m_LineHeight": round(line_h, 4),
        "m_AscentLine": round(asc, 4),
        "m_CapLine": round(asc * 0.72, 4),
        "m_MeanLine": round(asc * 0.52, 4),
        "m_Baseline": 0.0,
        "m_DescentLine": round(desc, 4),
        "m_SuperscriptOffset": round(asc, 4),
        "m_SuperscriptSize": 0.5,
        "m_SubscriptOffset": round(desc, 4),
        "m_SubscriptSize": 0.5,
        "m_UnderlineOffset": round(float(metrics.get("underlineY", -0.1)) * em_size, 4),
        "m_UnderlineThickness": round(max(1.0, float(metrics.get("underlineThickness", 0.05)) * em_size), 4),
        "m_StrikethroughOffset": round(asc * 0.3, 4),
        "m_StrikethroughThickness": round(max(1.0, float(metrics.get("underlineThickness", 0.05)) * em_size), 4),
        "m_TabWidth": round(em_size * 0.5, 4),
    }

    glyph_table: List[Dict[str, Any]] = []
    char_table: List[Dict[str, Any]] = []
    used_rects: List[Dict[str, int]] = []

    for idx, g in enumerate(atlas_json.get("glyphs") or []):
        cp = int(g["unicode"])
        adv = float(g.get("advance", 0.0)) * em_size
        glyph_idx = idx + 1  # non-zero glyph index

        ab = g.get("atlasBounds")
        pb = g.get("planeBounds")
        if ab and pb:
            raw_x = int(round(float(ab["left"]) - 0.5))
            raw_y = int(round(float(ab["bottom"]) - 0.5))
            raw_w = int(round(float(ab["right"]) - float(ab["left"])))
            raw_h = int(round(float(ab["top"]) - float(ab["bottom"])))

            eff_pad_x = min(pad_px, max(0, (raw_w - 1) // 2))
            eff_pad_y = min(pad_px, max(0, (raw_h - 1) // 2))

            gx = max(0, raw_x + eff_pad_x)
            gy = max(0, raw_y + eff_pad_y)
            gw = max(1, raw_w - 2 * eff_pad_x)
            gh = max(1, raw_h - 2 * eff_pad_y)

            pw = (float(pb["right"]) - float(pb["left"])) * em_size - 2.0 * eff_pad_x
            ph = (float(pb["top"]) - float(pb["bottom"])) * em_size - 2.0 * eff_pad_y
            bx = float(pb["left"]) * em_size + eff_pad_x
            by = float(pb["top"]) * em_size - eff_pad_y

            g_metrics = {
                "m_Width": round(max(0.5, pw), 4),
                "m_Height": round(max(0.5, ph), 4),
                "m_HorizontalBearingX": round(bx, 4),
                "m_HorizontalBearingY": round(by, 4),
                "m_HorizontalAdvance": round(adv, 4),
            }
            g_rect = {"m_X": gx, "m_Y": gy, "m_Width": gw, "m_Height": gh}
            used_rects.append({"m_X": raw_x, "m_Y": raw_y, "m_Width": raw_w, "m_Height": raw_h})
        else:
            g_metrics = {
                "m_Width": 0.0,
                "m_Height": 0.0,
                "m_HorizontalBearingX": 0.0,
                "m_HorizontalBearingY": 0.0,
                "m_HorizontalAdvance": round(adv, 4),
            }
            g_rect = {"m_X": 0, "m_Y": 0, "m_Width": 0, "m_Height": 0}

        glyph_table.append({
            "m_Index": glyph_idx,
            "m_Metrics": g_metrics,
            "m_GlyphRect": g_rect,
            "m_Scale": 1.0,
            "m_AtlasIndex": 0,
            "m_ClassDefinitionType": 0,
        })
        char_table.append({
            "m_ElementType": 1,
            "m_Unicode": cp,
            "m_GlyphIndex": glyph_idx,
            "m_Scale": 1.0,
        })

    return {
        "face_info": face_info,
        "glyph_table": glyph_table,
        "char_table": char_table,
        "used_rects": used_rects,
        "atlas_width": atlas_w,
        "atlas_height": atlas_h,
        "padding": pad_px,
    }


def _inject_texture2d(
    tex_obj: Any,
    sdf_png_path: Path,
    swizzle_mode: str = "auto",
    res_buffers: Optional[Dict[str, bytearray]] = None,
) -> Dict[str, Any]:
    """
    Inject an SDF grayscale PNG into a UnityPy Texture2D in Alpha8 or RGBA32 format.
    If the original Texture2D uses an external `.resS` stream (`m_StreamData.size > 0`),
    appends the encoded (and PlayStation GNM swizzled) bytes to `.resS` with 256-byte
    alignment, updates `m_StreamData` (`offset`, `size`, `path`), and leaves inline
    `image data` empty (`0` bytes) — matching native Unity PS4/PS5 asset layout.
    """
    from PIL import Image
    from UnityPy.enums import TextureFormat

    tex = tex_obj.read()
    orig_fmt = getattr(tex, "m_TextureFormat", TextureFormat.Alpha8)
    try:
        orig_fmt_name = TextureFormat(int(orig_fmt)).name
    except Exception:
        orig_fmt_name = getattr(orig_fmt, "name", str(orig_fmt))

    target_platform = getattr(getattr(tex_obj, "assets_file", None), "target_platform", None)

    # Preserve Alpha8 when original is Alpha8; otherwise use RGBA32
    if orig_fmt == TextureFormat.Alpha8:
        target_fmt = TextureFormat.Alpha8
        bpp = 1
    else:
        target_fmt = TextureFormat.RGBA32
        bpp = 4

    sdf_l = Image.open(sdf_png_path).convert("L")
    w, h = sdf_l.size
    if target_fmt == TextureFormat.Alpha8:
        rgba = Image.new("RGBA", (w, h), (255, 255, 255, 255))
        rgba.putalpha(sdf_l)
    else:
        # Put SDF distance in both RGB and Alpha so any TMP/custom shader variant works
        rgba = Image.merge("RGBA", (sdf_l, sdf_l, sdf_l, sdf_l))

    stream = getattr(tex, "m_StreamData", None)
    orig_stream_size = int(getattr(stream, "size", 0) or 0) if stream is not None else 0
    orig_stream_path = str(getattr(stream, "path", "") or "") if stream is not None else ""
    res_key = os.path.basename(orig_stream_path) if orig_stream_path else ""
    use_ress = (
        orig_stream_size > 0
        and res_buffers is not None
        and res_key in res_buffers
    )

    tex.m_Width = w
    tex.m_Height = h
    tex.m_MipCount = 1
    tex.m_TextureFormat = target_fmt

    if stream is not None:
        stream.offset = 0
        stream.size = 0
        stream.path = ""

    tex.set_image(rgba, target_format=target_fmt, mipmap_count=1)
    linear_bytes = bytes(tex.image_data)

    m_swiz = (swizzle_mode or "auto").strip().lower()
    apply_swizzle = (m_swiz == "ps4") or (m_swiz == "auto" and ps_swizzle.is_ps_swizzle_platform(target_platform))
    if apply_swizzle:
        encoded_bytes = ps_swizzle.swizzle_texture_bytes(
            linear_bytes, w, h, bpp=bpp, target_platform=target_platform, mode=m_swiz
        )
    else:
        encoded_bytes = linear_bytes

    if use_ress and stream is not None:
        res_buf = res_buffers[res_key]
        pad = (-len(res_buf)) % 256
        if pad:
            res_buf.extend(b"\x00" * pad)
        new_offset = len(res_buf)
        res_buf.extend(encoded_bytes)

        tex.image_data = b""
        if hasattr(tex, "m_CompleteImageSize"):
            tex.m_CompleteImageSize = len(encoded_bytes)
        stream.offset = new_offset
        stream.size = len(encoded_bytes)
        stream.path = orig_stream_path
        inline_bytes = 0
        stream_offset = new_offset
        stream_size = len(encoded_bytes)
    else:
        tex.image_data = encoded_bytes
        if hasattr(tex, "m_CompleteImageSize"):
            tex.m_CompleteImageSize = len(encoded_bytes)
        inline_bytes = len(encoded_bytes)
        stream_offset = 0
        stream_size = 0

    tex.save()

    return {
        "path_id": int(tex_obj.path_id),
        "name": getattr(tex, "m_Name", ""),
        "target_platform": target_platform,
        "swizzle_applied": bool(apply_swizzle),
        "swizzle_mode": "ps4_1d_thin" if apply_swizzle else "linear",
        "storage": "resS" if use_ress else "inline",
        "orig_format": orig_fmt_name,
        "new_format": target_fmt.name,
        "width": w,
        "height": h,
        "mip_count": int(getattr(tex, "m_MipCount", 1)),
        "stream_offset": stream_offset,
        "stream_size": stream_size,
        "stream_path": orig_stream_path if use_ress else "",
        "image_data_bytes": inline_bytes,
    }


def _resolve_external_path(obj: Any, file_id: int) -> str:
    """Resolve `m_FileID` (1-indexed) to its external serialized filename/CAB basename."""
    if file_id <= 0:
        return ""
    af = getattr(obj, "assets_file", None)
    exts = getattr(af, "externals", None) if af is not None else None
    if not exts or file_id - 1 >= len(exts):
        return ""
    raw_path = str(getattr(exts[file_id - 1], "path", "") or "")
    return os.path.basename(raw_path).lower()


def _is_tmp_sdf_material(saved_props: Dict[str, Any]) -> bool:
    """True only if Material declares all standard TMP SDF atlas float properties."""
    floats = saved_props.get("m_Floats") or []
    keys = {k for k, _ in floats if isinstance(k, str)}
    return {"_TextureWidth", "_TextureHeight", "_GradientScale"}.issubset(keys)


def _lookup_external_atlas_info(
    mat_obj: Any,
    file_id: int,
    pid: int,
    updated_textures: Dict[int, Dict[str, Any]],
    tex_padding_map: Dict[int, int],
    external_atlas_map: Optional[Dict[str, Any]] = None,
) -> Tuple[Optional[Dict[str, Any]], int]:
    """
    Resolve target atlas dimensions & padding for both local (`m_FileID == 0`) and
    external (`m_FileID != 0`) `_MainTex` PPtr references on a TMP SDF Material.
    """
    if file_id == 0 and pid in updated_textures:
        return updated_textures[pid], int(tex_padding_map.get(pid, 5))

    if file_id != 0 and external_atlas_map:
        ext_name = _resolve_external_path(mat_obj, file_id)
        by_ext = external_atlas_map.get("by_external") or {}
        by_pid = external_atlas_map.get("by_path_id") or {}

        # 1) Exact (external_basename, path_id) match
        ext_key = f"{ext_name}:{pid}" if ext_name else ""
        if ext_key and ext_key in by_ext:
            entry = by_ext[ext_key]
            return {"width": int(entry["width"]), "height": int(entry["height"])}, int(entry.get("padding", 5))

        # 2) Explicit external path_id registry match
        pid_key = str(pid)
        if pid_key in by_pid:
            entry = by_pid[pid_key]
            return {"width": int(entry["width"]), "height": int(entry["height"])}, int(entry.get("padding", 5))

        # 3) Explicit global default override (only when caller explicitly sets match_all_tmp)
        if external_atlas_map.get("match_all_tmp") and "default" in external_atlas_map:
            entry = external_atlas_map["default"]
            return {"width": int(entry["width"]), "height": int(entry["height"])}, int(entry.get("padding", 5))

    # 4) Cross-file match inside the same loaded bundle/env (only if caller passed `pid` in updated_textures)
    if file_id != 0 and pid in updated_textures:
        return updated_textures[pid], int(tex_padding_map.get(pid, 5))

    return None, 5


def _sync_material_properties(
    mat_obj: Any,
    updated_textures: Dict[int, Dict[str, Any]],
    tex_padding_map: Dict[int, int],
    external_atlas_map: Optional[Dict[str, Any]] = None,
) -> bool:
    """
    Sync `_TextureWidth`, `_TextureHeight`, and `_GradientScale` on TMP SDF Materials,
    supporting both local (`m_FileID == 0`) and external (`m_FileID != 0`) atlas refs.
    Guards strictly via `_is_tmp_sdf_material` so non-TMP materials are never modified.
    """
    try:
        tree = mat_obj.read_typetree()
    except Exception:
        return False

    saved = tree.get("m_SavedProperties") or {}
    if not _is_tmp_sdf_material(saved):
        return False

    tex_envs = saved.get("m_TexEnvs") or []
    target_info = None
    padding = 5
    for name, val in tex_envs:
        if name == "_MainTex" and isinstance(val, dict):
            mtex = val.get("m_Texture") or {}
            file_id = int(mtex.get("m_FileID", 0))
            pid = int(mtex.get("m_PathID", 0))
            if pid == 0:
                continue
            target_info, padding = _lookup_external_atlas_info(
                mat_obj,
                file_id,
                pid,
                updated_textures,
                tex_padding_map,
                external_atlas_map=external_atlas_map,
            )
            if target_info is not None:
                break

    if not target_info:
        return False

    floats = saved.get("m_Floats") or []
    new_floats = []
    replacements = {
        "_TextureWidth": float(target_info["width"]),
        "_TextureHeight": float(target_info["height"]),
        "_GradientScale": float(padding + 1),
    }
    changed = False
    for k, v in floats:
        if k in replacements:
            new_v = replacements[k]
            if float(v) != new_v:
                changed = True
            new_floats.append([k, new_v])
        else:
            new_floats.append([k, v])
    if not changed:
        return False
    saved["m_Floats"] = new_floats
    tree["m_SavedProperties"] = saved
    mat_obj.save_typetree(tree)
    return True


def _build_external_atlas_meta(
    updated_textures: Dict[int, Dict[str, Any]],
    tex_padding_map: Dict[int, int],
    source_asset_name: str = "",
) -> Dict[str, Any]:
    """Export portable external atlas metadata so separate Material bundles can sync."""
    by_external: Dict[str, Dict[str, Any]] = {}
    by_path_id: Dict[str, Dict[str, Any]] = {}
    src_base = os.path.basename(source_asset_name).lower() if source_asset_name else ""
    for pid, info in updated_textures.items():
        entry = {
            "path_id": int(pid),
            "name": str(info.get("name", "")),
            "width": int(info["width"]),
            "height": int(info["height"]),
            "padding": int(tex_padding_map.get(pid, 5)),
            "source_asset": src_base,
        }
        by_path_id[str(pid)] = entry
        if src_base:
            by_external[f"{src_base}:{pid}"] = entry
    return {
        "by_external": by_external,
        "by_path_id": by_path_id,
        "match_all_tmp": False,
    }


def discover_font_bundles(
    catalog_path: Optional[str] = None,
    tree_path: Optional[str] = None,
) -> Dict[str, Any]:
    """
    100% generic discovery of candidate font bundles & asset files from
    Unity Addressables `catalog.json` and/or `_tree.json`.
    """
    catalog_hits: Dict[str, List[str]] = {}
    tree_hits: List[Dict[str, Any]] = []
    tree_sizes: Dict[str, int] = {}

    if tree_path and os.path.isfile(tree_path):
        tdata = json.loads(Path(tree_path).read_text(encoding="utf-8"))
        raw_tree = tdata.get("tree") if isinstance(tdata, dict) else {}
        if isinstance(raw_tree, dict):
            for p, sz in raw_tree.items():
                if not isinstance(sz, int) or sz <= 0:
                    continue
                rel = p.lstrip("/")
                tree_sizes[rel.lower()] = sz
                low = rel.lower()
                if low.endswith((".bundle", ".assets", ".sharedassets")) and not any(
                    ex in low for ex in ("/audio/", "/sfx/", "/video/", "_scenes_")
                ):
                    if any(k in low for k in ("font", "shared", "resources", "tmp", "uiatlas")):
                        tree_hits.append({"path": rel, "size": sz})

    if catalog_path and os.path.isfile(catalog_path):
        cat = json.loads(Path(catalog_path).read_text(encoding="utf-8"))
        iids = cat.get("m_InternalIds") or []
        ed_b64 = cat.get("m_EntryDataString") or ""
        bd_b64 = cat.get("m_BucketDataString") or ""
        if iids and ed_b64 and bd_b64:
            ed = base64.b64decode(ed_b64)
            bd = base64.b64decode(bd_b64)
            (entry_cnt,) = struct.unpack_from("<I", ed, 0)
            entries = []
            off = 4
            for _ in range(entry_cnt):
                if off + 28 > len(ed):
                    break
                entries.append(struct.unpack_from("<7i", ed, off))
                off += 28
            (bucket_cnt,) = struct.unpack_from("<I", bd, 0)
            buckets = []
            off = 4
            for _ in range(bucket_cnt):
                if off + 8 > len(bd):
                    break
                _do, cnt = struct.unpack_from("<ii", bd, off)
                off += 8
                idxs = list(struct.unpack_from(f"<{cnt}i", bd, off)) if cnt > 0 and off + 4 * cnt <= len(bd) else []
                off += 4 * cnt
                buckets.append(idxs)

            def _resolve_bundle(dep_idx: int) -> str:
                if 0 <= dep_idx < len(buckets):
                    for bi in buckets[dep_idx]:
                        if 0 <= bi < len(entries):
                            ii = entries[bi][0]
                            if 0 <= ii < len(iids) and iids[ii].lower().endswith(".bundle"):
                                b = iids[ii]
                                for marker in ("/PS5/", "/PS4/", "/StandaloneWindows64/", "/Switch/"):
                                    if marker in b:
                                        return "Media/StreamingAssets/aa" + marker + b.split(marker)[-1]
                                return b.lstrip("/")
                return ""

            font_kws = ("/fonts/", "/font/", "sdf", "fonttable", ".ttf", ".otf")
            skip_exts = (".mat", ".shader", ".shadergraph", ".png", ".tga", ".jpg", ".psd")
            for e in entries:
                ii, _prov, dep_i = e[0], e[1], e[2]
                if not (0 <= ii < len(iids)):
                    continue
                asset = iids[ii]
                low = asset.lower()
                if low.endswith(".bundle") or low.endswith(skip_exts):
                    continue
                if "/vfx/" in low or "mask" in low:
                    continue
                if any(k in low for k in font_kws):
                    bpath = _resolve_bundle(dep_i)
                    if bpath:
                        catalog_hits.setdefault(bpath, [])
                        if asset not in catalog_hits[bpath]:
                            catalog_hits[bpath].append(asset)

    candidates: List[Dict[str, Any]] = []
    seen = set()
    for bpath, assets in sorted(catalog_hits.items()):
        seen.add(bpath.lower())
        candidates.append({
            "path": bpath,
            "source": "catalog",
            "size": tree_sizes.get(bpath.lower()),
            "matched_assets": assets[:20],
            "asset_count": len(assets),
        })
    for th in sorted(tree_hits, key=lambda x: x["size"]):
        if th["path"].lower() not in seen:
            seen.add(th["path"].lower())
            candidates.append({
                "path": th["path"],
                "source": "tree",
                "size": th["size"],
                "matched_assets": [],
                "asset_count": 0,
            })

    return {
        "ok": True,
        "catalog": catalog_path,
        "tree": tree_path,
        "candidate_count": len(candidates),
        "candidates": candidates,
    }


def patch_unity_tmp_fonts(
    asset_path: str,
    out_path: str,
    font_path: Path = DEFAULT_FONT,
    em_size_override: Optional[int] = None,
    padding_override: Optional[int] = None,
    packer: str = "original",
    swizzle_mode: str = "auto",
    external_atlas_map: Optional[Dict[str, Any]] = None,
    emit_atlas_meta_path: Optional[str] = None,
) -> Dict[str, Any]:
    """
    Locate all TMP_FontAsset + Texture2D objects in `asset_path`, generate SDF atlas
    via `msdf-atlas-gen`, inject Texture2D + TMP_FontAsset tables, and write `out_path`.
    """
    import UnityPy

    if not os.path.isfile(asset_path):
        return {"ok": False, "file": asset_path, "reason": f"Input file not found: {asset_path}"}

    env = UnityPy.load(asset_path)
    obj_by_pid: Dict[int, Any] = {int(o.path_id): o for o in env.objects}

    # Check MonoBehaviours for Stripped TypeTree & discover TMP_FontAsset objects
    tmp_entries: List[Tuple[Any, Dict[str, Any]]] = []
    stripped_errors: List[Dict[str, Any]] = []
    for obj in env.objects:
        if obj.type.name != "MonoBehaviour":
            continue
        has_tt, tree, err = _check_monobehaviour_typetree(obj)
        if not has_tt:
            stripped_errors.append({"path_id": int(obj.path_id), "reason": err})
            continue
        if _is_tmp_font_asset(tree):
            tmp_entries.append((obj, tree))

    if not tmp_entries:
        if stripped_errors:
            return {
                "ok": False,
                "file": asset_path,
                "stripped_typetree": True,
                "stripped_count": len(stripped_errors),
                "reason": (
                    "MonoBehaviour TypeTrees are stripped in this Unity asset; "
                    "generate/supply TypeTree metadata (e.g. via TypeTreeGeneratorAPI) "
                    "before patching TMP_FontAsset."
                ),
            }
        return {
            "ok": False,
            "file": asset_path,
            "stripped_typetree": False,
            "reason": "No TMP_FontAsset MonoBehaviour objects found in asset.",
        }

    with tempfile.TemporaryDirectory(prefix="tmp_sdf_forge_") as tmpdir:
        work_dir = Path(tmpdir)
        atlas_cache: Dict[Tuple[int, int], Dict[str, Any]] = {}
        patched_fonts: List[Dict[str, Any]] = []
        updated_textures: Dict[int, Dict[str, Any]] = {}
        tex_padding_map: Dict[int, int] = {}

        # Prepare mutable buffers for any `.resS` stream subfiles inside BundleFile
        root_file = env.file
        is_bundle = type(root_file).__name__ == "BundleFile"
        res_buffers: Dict[str, bytearray] = {}
        res_orig_flags: Dict[str, int] = {}
        if is_bundle and hasattr(root_file, "files") and isinstance(root_file.files, dict):
            for fname, fobj in root_file.files.items():
                if fname.endswith(".resS") and hasattr(fobj, "bytes"):
                    res_buffers[fname] = bytearray(bytes(fobj.bytes))
                    res_orig_flags[fname] = int(getattr(fobj, "flags", 0))
        res_initial_lens = {k: len(v) for k, v in res_buffers.items()}

        for mb_obj, tree in tmp_entries:
            face_info = tree.get("m_FaceInfo") or {}
            orig_pt = int(round(float(face_info.get("m_PointSize") or 42)))
            orig_pad = int(round(float(tree.get("m_AtlasPadding") or 5)))

            em_size = int(em_size_override or max(32, orig_pt))
            padding = int(padding_override or max(3, orig_pad))

            cache_key = (em_size, padding)
            if cache_key not in atlas_cache:
                atlas_cache[cache_key] = generate_sdf_atlas(
                    font_path=font_path,
                    out_dir=work_dir,
                    em_size=em_size,
                    padding=padding,
                )
            baked = atlas_cache[cache_key]

            if "m_GlyphTable" not in tree or "m_CharacterTable" not in tree:
                return {
                    "ok": False,
                    "file": asset_path,
                    "reason": f"TMP_FontAsset '{tree.get('m_Name')}' uses unsupported legacy layout without m_GlyphTable.",
                }

            tables = _build_tmp_tables_from_msdf(
                baked["atlas"],
                family_name=font_path.stem,
                style_name="Bold" if "bold" in font_path.stem.lower() else "Regular",
            )

            # Inject linked inline Texture2D(s)
            refs = _get_linked_texture_path_ids(tree)
            tex_results = []
            for file_id, tex_pid in refs:
                if file_id != 0 or tex_pid not in obj_by_pid:
                    continue
                if tex_pid not in updated_textures:
                    tex_res = _inject_texture2d(
                        obj_by_pid[tex_pid],
                        baked["png_path"],
                        swizzle_mode=swizzle_mode,
                        res_buffers=res_buffers,
                    )
                    updated_textures[tex_pid] = tex_res
                    tex_padding_map[tex_pid] = padding
                tex_results.append(updated_textures[tex_pid])

            if not tex_results:
                return {
                    "ok": False,
                    "file": asset_path,
                    "reason": f"TMP_FontAsset '{tree.get('m_Name')}' has no local Texture2D in this asset.",
                }

            # Update TMP_FontAsset fields
            tree["m_FaceInfo"] = tables["face_info"]
            tree["m_GlyphTable"] = tables["glyph_table"]
            tree["m_CharacterTable"] = tables["char_table"]
            tree["m_AtlasWidth"] = tables["atlas_width"]
            tree["m_AtlasHeight"] = tables["atlas_height"]
            tree["m_AtlasPadding"] = tables["padding"]
            tree["m_AtlasPopulationMode"] = 0  # Static
            if "m_IsMultiAtlasTexturesEnabled" in tree:
                tree["m_IsMultiAtlasTexturesEnabled"] = 0
            if "m_UsedGlyphRects" in tree:
                tree["m_UsedGlyphRects"] = tables["used_rects"]
            if "m_FreeGlyphRects" in tree:
                tree["m_FreeGlyphRects"] = []
            if "m_FontFeatureTable" in tree and isinstance(tree["m_FontFeatureTable"], dict):
                if "m_GlyphPairAdjustmentRecords" in tree["m_FontFeatureTable"]:
                    tree["m_FontFeatureTable"]["m_GlyphPairAdjustmentRecords"] = []
            if "m_KerningTable" in tree and isinstance(tree["m_KerningTable"], dict):
                if "kerningPairs" in tree["m_KerningTable"]:
                    tree["m_KerningTable"]["kerningPairs"] = []
            # Keep only primary atlas texture reference
            if isinstance(tree.get("m_AtlasTextures"), list) and len(tree["m_AtlasTextures"]) > 1:
                tree["m_AtlasTextures"] = [tree["m_AtlasTextures"][0]]

            mb_obj.save_typetree(tree)

            patched_fonts.append({
                "path_id": int(mb_obj.path_id),
                "name": tree.get("m_Name", ""),
                "em_size": em_size,
                "padding": padding,
                "pfb_completed": baked["pfb_completed"],
                "glyph_count": len(tables["glyph_table"]),
                "char_count": len(tables["char_table"]),
                "atlas_size": f"{tables['atlas_width']}x{tables['atlas_height']}",
                "textures": tex_results,
            })

        # Sync TMP Materials in the same bundle (both m_FileID == 0 and external m_FileID != 0)
        synced_materials = 0
        for obj in env.objects:
            if obj.type.name == "Material":
                if _sync_material_properties(
                    obj,
                    updated_textures,
                    tex_padding_map,
                    external_atlas_map=external_atlas_map,
                ):
                    synced_materials += 1

        if emit_atlas_meta_path:
            meta_payload = _build_external_atlas_meta(
                updated_textures,
                tex_padding_map,
                source_asset_name=os.path.basename(asset_path),
            )
            meta_p = Path(emit_atlas_meta_path)
            meta_p.parent.mkdir(parents=True, exist_ok=True)
            meta_p.write_text(json.dumps(meta_payload, ensure_ascii=False, indent=2), encoding="utf-8")

        # Commit any modified `.resS` subfile buffers back into BundleFile
        if is_bundle and res_buffers:
            from UnityPy.streams import EndianBinaryWriter
            for rname, rbuf in res_buffers.items():
                if len(rbuf) != res_initial_lens.get(rname, 0):
                    writer = EndianBinaryWriter(bytes(rbuf))
                    writer.flags = res_orig_flags.get(rname, 0)
                    root_file.files[rname] = writer

        # Save bundle / assets
        if is_bundle:
            packer_arg = None if packer in ("none", "raw", "") else packer
            saved_bytes = root_file.save(packer=packer_arg)
        else:
            saved_bytes = root_file.save()

        out_p = Path(out_path)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_bytes(saved_bytes)

    # Verification pass: re-open output with UnityPy
    ver_env = UnityPy.load(str(out_path))
    ver_fonts = 0
    ver_textures = 0
    for obj in ver_env.objects:
        if obj.type.name == "MonoBehaviour":
            has_tt, t, _ = _check_monobehaviour_typetree(obj)
            if has_tt and _is_tmp_font_asset(t):
                ver_fonts += 1
        elif obj.type.name == "Texture2D":
            tex = obj.read()
            if getattr(tex, "m_Width", 0) > 0 and getattr(tex, "m_Height", 0) > 0:
                _ = tex.image
            ver_textures += 1

    return {
        "ok": True,
        "input_file": asset_path,
        "output_file": out_path,
        "output_size": os.path.getsize(out_path),
        "font_used": str(font_path),
        "patched_font_count": len(patched_fonts),
        "synced_materials": synced_materials,
        "verified_font_objects": ver_fonts,
        "verified_texture_objects": ver_textures,
        "patched_fonts": patched_fonts,
    }


def sync_external_materials_only(
    asset_path: str,
    out_path: str,
    external_atlas_map: Dict[str, Any],
    packer: str = "original",
) -> Dict[str, Any]:
    """
    Sync `_TextureWidth`, `_TextureHeight`, and `_GradientScale` on TMP SDF Materials
    in a separate bundle referencing upgraded external font atlases (`m_FileID != 0`).
    """
    import UnityPy

    if not os.path.isfile(asset_path):
        return {"ok": False, "file": asset_path, "reason": f"Input file not found: {asset_path}"}

    env = UnityPy.load(asset_path)
    synced = 0
    for obj in env.objects:
        if obj.type.name == "Material":
            if _sync_material_properties(obj, {}, {}, external_atlas_map=external_atlas_map):
                synced += 1

    root_file = env.file
    is_bundle = type(root_file).__name__ == "BundleFile"
    if is_bundle:
        packer_arg = None if packer in ("none", "raw", "") else packer
        saved_bytes = root_file.save(packer=packer_arg)
    else:
        saved_bytes = root_file.save()

    out_p = Path(out_path)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_bytes(saved_bytes)

    return {
        "ok": True,
        "input_file": asset_path,
        "output_file": out_path,
        "output_size": os.path.getsize(out_path),
        "synced_materials": synced,
    }


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Universal Unity TMP_FontAsset SDF Forge (msdf-atlas-gen + UnityPy + PS Swizzle)"
    )
    ap.add_argument("asset", nargs="?", default=None, help="Path to Unity .bundle or .assets file")
    ap.add_argument(
        "--inspect",
        action="store_true",
        help="Inspect TMP_FontAsset & Texture2D metadata and TypeTree status without modifying",
    )
    ap.add_argument(
        "--discover",
        action="store_true",
        help="Discover all candidate font bundles generically from --catalog and/or --tree",
    )
    ap.add_argument("--catalog", default=None, help="Path to Addressables catalog.json (with --discover)")
    ap.add_argument("--tree", default=None, help="Path to _tree.json (with --discover)")
    ap.add_argument("--out", default=None, help="Output patched .bundle/.assets path")
    ap.add_argument("--font", default=str(DEFAULT_FONT), help="Source TTF font path")
    ap.add_argument("--size", type=int, default=None, help="Override SDF em size")
    ap.add_argument("--padding", type=int, default=None, help="Override SDF padding")
    ap.add_argument("--packer", default="original", help="Unity bundle packer (default: original)")
    ap.add_argument(
        "--swizzle",
        choices=["auto", "ps4", "none"],
        default="auto",
        help="PlayStation GNM texture swizzle mode (default: auto)",
    )
    ap.add_argument(
        "--external-atlas-json",
        default=None,
        help="Optional JSON atlas metadata to sync external (m_FileID != 0) TMP Material refs",
    )
    ap.add_argument(
        "--emit-atlas-meta",
        default=None,
        help="Optional output JSON path to write upgraded atlas dimensions for cross-bundle sync",
    )
    ap.add_argument(
        "--sync-materials-only",
        action="store_true",
        help="Only sync TMP SDF Materials using --external-atlas-json without baking fonts",
    )
    args = ap.parse_args()

    ext_atlas_map = None
    if args.external_atlas_json:
        ext_atlas_map = json.loads(Path(args.external_atlas_json).read_text(encoding="utf-8"))

    if args.discover:
        if not args.catalog and not args.tree:
            ap.error("--discover requires --catalog and/or --tree")
        res = discover_font_bundles(catalog_path=args.catalog, tree_path=args.tree)
    elif args.inspect:
        if not args.asset:
            ap.error("asset path is required with --inspect")
        res = inspect_unity_fonts(args.asset)
    elif args.sync_materials_only:
        if not args.asset or not args.out or not ext_atlas_map:
            ap.error("--sync-materials-only requires asset, --out, and --external-atlas-json")
        res = sync_external_materials_only(
            asset_path=args.asset,
            out_path=args.out,
            external_atlas_map=ext_atlas_map,
            packer=args.packer,
        )
    else:
        if not args.asset or not args.out:
            ap.error("asset path and --out are required unless --inspect or --discover is specified")
        res = patch_unity_tmp_fonts(
            asset_path=args.asset,
            out_path=args.out,
            font_path=Path(args.font),
            em_size_override=args.size,
            padding_override=args.padding,
            packer=args.packer,
            swizzle_mode=args.swizzle,
            external_atlas_map=ext_atlas_map,
            emit_atlas_meta_path=args.emit_atlas_meta,
        )

    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0 if res.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
