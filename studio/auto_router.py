#!/usr/bin/env python3
"""Game-Agnostic Blind Localization Router (Extract, Rebuild, Probe) for PS5 Arabi Studio.

Inspects any folder or file pulled from Google Drive using both file extensions
and binary Magic Bytes without relying on the game's title.

Supported engines & formats:
  - Unreal Engine (.locres v1/v2/v3+, plus unencrypted .pak inspection & .locres extraction)
  - Unity (.assets, .bundle via UnityPy TextAsset extraction & re-injection)
  - Standard text formats (.json, .xml, .csv, .tsv, .po, .ini, .srt, .yaml/.yml, .txt)

Unknown or encrypted files never crash the router; instead a technical report is
written to outbox/<job_id>_probe.json with extensions, Hex headers, and suspected engine.
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import re
import struct
import sys
import xml.etree.ElementTree as ET
import zlib
from pathlib import Path
from typing import Any

# ─────────────────────────── CONSTANTS & SIGNATURES ───────────────────────────

LOCRES_MAGIC = bytes([
    0x0E, 0x14, 0x74, 0x75, 0x67, 0x4A, 0x03, 0xFC,
    0x4A, 0x15, 0x90, 0x9D, 0xC3, 0x37, 0x7F, 0x1B,
])
UE_PAK_MAGIC = b"\xe1\x12\x6f\x5a"  # 0x5A6F12E1 little-endian
UNITY_SIGNATURES = (b"UnityFS", b"UnityWeb", b"UnityRaw", b"UnityArchive")

_STUDIO_DIR = str(Path(__file__).resolve().parent)
if _STUDIO_DIR not in sys.path:
    sys.path.insert(0, _STUDIO_DIR)

from arabi_shaper import (  # noqa: E402
    ARABIC_RE,
    TOKEN_RE,
    shape_arabic_text as _unified_shape_arabic_text,
)

TECH_ONLY_RE = re.compile(r"^(?:[0-9]+(?:\.[0-9]+)?|#[0-9a-fA-F]{3,8}|[0-9a-fA-F]{16,}|https?://\S+)$")
_B64_CHARS_RE = re.compile(r"^[A-Za-z0-9+/]+={0,2}$")
PROG_CLASS_RE = re.compile(
    r"^(?:UnityEngine|UnityEditor|Unity|System|Microsoft|Mono|TMPro|I2\.Loc|Newtonsoft|Rewired|Sony)\.[A-Za-z0-9_.+`\[\]]+(?:,\s*.*)?$"
)
GUID_RE = re.compile(r"^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$")
ISO_DATETIME_RE = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})?$")
PATH_OR_ASSET_RE = re.compile(
    r"^(?:(?:[A-Za-z]:)?[/\\]?[^\s]+\.(?:json|bundle|assets|dll|exe|xml|txt|ini|png|jpg|jpeg|tga|dds|wav|ogg|mp3|mp4|shader|mat|prefab|asset)|/?(?:Media|StreamingAssets|Assets|Prefabs)/[^\s]*)$",
    re.IGNORECASE,
)
DOTTED_IDENT_RE = re.compile(r"^[A-Z][A-Za-z0-9_]*(?:\.[A-Za-z0-9_+`\[\]]+)+$")
PASCAL_IDENT_RE = re.compile(r"^(?:[A-Z][a-z0-9]+){3,}$")

WORKSHOP_SKIP_FILES = {
    "path_map.json",
    "scan_report.txt",
    "manifest.json",
    "extracted.json",
    "original_hashes.json",
    "glossary.json",
    "progress.md",
    "readme_ar.txt",
    "ofl.txt",
}
WORKSHOP_SKIP_SUFFIXES = (
    "_probe.json",
    "_canary.json",
    "_canary_ar.json",
    "_extracted.json",
    "_translated.json",
)
WORKSHOP_SKIP_DIRS = {"pak_cache", "backups", ".git", "__pycache__", ".venv"}

UNITY_SKIP_FILES = {
    "catalog.bundle",
    "catalog.json",
    "settings.json",
    "runtimeinitializeonloads.json",
    "scriptingassemblies.json",
    "unityservicesprojectconfiguration.json",
    "platform_native_link.xml",
    "link.xml",
}
SKIP_TEXTASSET_NAMES = ("catalog", "linebreaking", "billingmode")
SKIP_JSON_KEYS = {
    "m_keydatastring",
    "m_bucketdatastring",
    "m_entrydatastring",
    "m_extradatastring",
    "m_internalids",
    "m_providerids",
    "m_classname",
    "m_assemblyname",
    "assemblyname",
    "namespace",
    "classname",
    "methodname",
    "relative_path",
    "original_path",
    "screenshottextureguid",
    "minigamenametoken",
    "descriptiontoken",
    "lastmodified",
    "guid",
    "m_guid",
    "references",
    "refids",
    "class",
    "ns",
    "asm",
    "assembly",
    "selectedlightingpreset",
    "selectedpostprocessingpreset",
}

TEXT_EXTS = {
    ".json": "json",
    ".xml": "xml",
    ".csv": "csv",
    ".tsv": "tsv",
    ".po": "po",
    ".pot": "po",
    ".ini": "ini",
    ".srt": "srt",
    ".vtt": "vtt",
    ".yaml": "yaml",
    ".yml": "yaml",
    ".txt": "txt",
}

_SUBTITLE_TIME_RE = re.compile(
    r"(?:\d{1,2}:)?\d{2}:\d{2}[,.]\d{3}\s*-->\s*(?:\d{1,2}:)?\d{2}:\d{2}[,.]\d{3}"
)
_MB_LOCALE_FIELDS = ("m_locale", "locale", "m_language", "language", "m_lang", "lang")
_MB_INTERNAL_SKIP = {
    "m_gameobject", "m_enabled", "m_script", "m_name", "m_guid", "guid",
    "m_fileid", "m_pathid", "m_id", "m_hash", "hash", "id",
}
_KNOWN_LOCALES_RE = re.compile(
    r"/(en|en-us|en-gb|de|fr|es|es-es|es-419|it|pt|pt-br|pt-pt|ru|pl|nl|sv|da|no|fi|cs|hu|tr|ar|he|ja|jp|ko|kr|zh|zh-cn|zh-tw|zh-hans|zh-hant)(?:/|$)",
    re.IGNORECASE,
)
_CUE_START_RE = re.compile(r"(start|begin|from|in_?time|time_?start)", re.IGNORECASE)
_CUE_END_RE = re.compile(r"(end|stop|to|out_?time|time_?end|dur|duration)", re.IGNORECASE)
_CUE_TEXT_RE = re.compile(r"(text|line|caption|subtitle|dialog|msg|message|content|body|value|localized)", re.IGNORECASE)
_CATALOG_LOC_KW_RE = re.compile(
    r"(localiz|subtitle|srt|vtt|caption|voiceover|\bvo_|dialog|stringtable|i2loc|lang|texts?/)",
    re.IGNORECASE,
)
_CATALOG_LOC_TYPE_RE = re.compile(
    r"(stringtable|i2\.loc\.|languagedata|localized|subtitle|caption|dialog|loc_)",
    re.IGNORECASE,
)
_CATALOG_FONT_TYPE_RE = re.compile(
    r"(tmp_fontasset|unityengine\.font\b|fontasset)",
    re.IGNORECASE,
)
_CATALOG_FONT_KW_RE = re.compile(r"(font|\.ttf\b|\.otf\b|sdf)", re.IGNORECASE)
_CATALOG_UI_KW_RE = re.compile(r"(ingameui|mainmenu|menuui|ui_assets|\bui/|hud)", re.IGNORECASE)


def _is_subtitle_blob(text: str) -> bool:
    if not text or len(text) < 12:
        return False
    stripped = text.lstrip("\ufeff \t\r\n")
    if stripped.startswith("WEBVTT") and "-->" in stripped:
        return True
    return bool(_SUBTITLE_TIME_RE.search(stripped))


def _parse_subtitle_blocks(raw_text: str) -> list[tuple[str, str]]:
    """Parse SRT or WebVTT text into (key, cue_text) pairs, preserving headers & timings."""
    out: list[tuple[str, str]] = []
    norm = raw_text.lstrip("\ufeff").replace("\r\n", "\n").replace("\r", "\n")
    for b_idx, blk in enumerate(re.split(r"\n{2,}", norm.strip())):
        lines = blk.split("\n")
        arrow_i = -1
        for i, ln in enumerate(lines[:3]):
            if _SUBTITLE_TIME_RE.search(ln):
                arrow_i = i
                break
        if arrow_i == -1:
            continue
        sub_text = "\n".join(lines[arrow_i + 1:]).strip("\n")
        if sub_text.strip() and is_translatable_string(sub_text):
            out.append((f"cue_{b_idx}", sub_text))
    return out


def _rebuild_subtitle_blocks(raw_text: str, translations: dict[str, str], shape_rtl: bool, **shape_kw: Any) -> tuple[str, int]:
    """Rebuild SRT or WebVTT text replacing only cue text lines; timestamps/headers stay verbatim."""
    bom = "\ufeff" if raw_text.startswith("\ufeff") else ""
    nl = "\r\n" if "\r\n" in raw_text else "\n"
    body = raw_text[1:] if bom else raw_text
    norm = body.replace("\r\n", "\n").replace("\r", "\n")
    trailing_nl = "\n" if norm.endswith("\n") else ""
    parts = re.split(r"(\n{2,})", norm.strip("\n"))
    out_parts: list[str] = []
    b_idx = 0
    patched = 0
    for part in parts:
        if not part or re.fullmatch(r"\n{2,}", part):
            out_parts.append(part)
            continue
        lines = part.split("\n")
        arrow_i = -1
        for i, ln in enumerate(lines[:3]):
            if _SUBTITLE_TIME_RE.search(ln):
                arrow_i = i
                break
        key = f"cue_{b_idx}"
        alt_key = f"srt_{b_idx}"
        repl = translations.get(key) if key in translations else translations.get(alt_key)
        if arrow_i != -1 and repl is not None and repl.strip():
            shaped = maybe_shape_arabic(repl, shape_rtl, **shape_kw)
            out_parts.append("\n".join(lines[:arrow_i + 1] + [shaped]))
            patched += 1
        else:
            out_parts.append(part)
        b_idx += 1
    rebuilt = bom + "".join(out_parts) + trailing_nl
    return rebuilt.replace("\n", nl), patched


def _norm_locale_tag(val: str) -> str:
    s = val.strip().lower().replace("_", "-")
    if s in ("english", "eng"):
        return "en"
    if s.startswith("en-"):
        return "en"
    return s.split("-", 1)[0]


def _is_source_locale_match(tree: dict[str, Any] | None, container_path: str, source_locale: str = "en") -> bool:
    """Generic source-locale guard: never touch non-source language assets."""
    src = _norm_locale_tag(source_locale)
    if isinstance(tree, dict):
        for k, v in tree.items():
            if str(k).lower() in _MB_LOCALE_FIELDS and isinstance(v, str) and v.strip():
                return _norm_locale_tag(v) == src
    if container_path:
        m = _KNOWN_LOCALES_RE.search(container_path.replace("\\", "/"))
        if m:
            return _norm_locale_tag(m.group(1)) == src
    return True


def _detect_cue_dict_text_fields(item: dict[str, Any]) -> list[str]:
    """Return text field names if dict looks like a timed subtitle cue block."""
    has_start = False
    has_end = False
    text_fields: list[str] = []
    for k, v in item.items():
        kl = str(k).lower()
        if isinstance(v, (int, float)) and not isinstance(v, bool):
            if _CUE_START_RE.search(kl):
                has_start = True
            elif _CUE_END_RE.search(kl):
                has_end = True
        elif isinstance(v, str) and _CUE_TEXT_RE.search(kl):
            text_fields.append(str(k))
    if has_start and has_end and text_fields:
        return text_fields
    return []


def _walk_mb_subtitles_extract(obj: Any, pid: int, path: str, out: dict[str, str]) -> None:
    if isinstance(obj, dict):
        for k, v in obj.items():
            kl = str(k).lower()
            if kl in _MB_INTERNAL_SKIP or kl in _MB_LOCALE_FIELDS:
                continue
            p = f"{path}.{k}" if path else str(k)
            if isinstance(v, str):
                if _is_subtitle_blob(v):
                    for ck, cv in _parse_subtitle_blocks(v):
                        out[f"MBSUB::{pid}::{p}::{ck}"] = cv
            elif isinstance(v, list) and v and len(v) <= 20000:
                if all(isinstance(it, dict) for it in v[:min(5, len(v))]):
                    sample_tfs = _detect_cue_dict_text_fields(v[0])
                    if sample_tfs:
                        for idx, it in enumerate(v):
                            if not isinstance(it, dict):
                                continue
                            for tf in sample_tfs:
                                tv = it.get(tf)
                                if isinstance(tv, str) and is_translatable_string(tv):
                                    out[f"MBCUE::{pid}::{p}::{idx}::{tf}"] = tv
                        continue
                _walk_mb_subtitles_extract(v, pid, p, out)
            elif isinstance(v, dict):
                _walk_mb_subtitles_extract(v, pid, p, out)
    elif isinstance(obj, list) and len(obj) <= 5000:
        for idx, v in enumerate(obj):
            if isinstance(v, (dict, list)):
                _walk_mb_subtitles_extract(v, pid, f"{path}[{idx}]", out)


def _walk_mb_subtitles_patch(
    obj: Any,
    pid: int,
    path: str,
    cue_map: dict[str, str],
    sub_map: dict[str, dict[str, str]],
    shape_rtl: bool,
    **shape_kw: Any,
) -> int:
    cnt = 0
    if isinstance(obj, dict):
        for k in list(obj.keys()):
            v = obj[k]
            p = f"{path}.{k}" if path else str(k)
            if isinstance(v, str) and p in sub_map:
                new_s, c = _rebuild_subtitle_blocks(v, sub_map[p], shape_rtl, **shape_kw)
                if c:
                    obj[k] = new_s
                    cnt += c
            elif isinstance(v, list) and v:
                prefix = f"{p}::"
                if any(ck.startswith(prefix) for ck in cue_map):
                    for idx, it in enumerate(v):
                        if not isinstance(it, dict):
                            continue
                        for tk in list(it.keys()):
                            ck = f"{p}::{idx}::{tk}"
                            if ck in cue_map and isinstance(it[tk], str):
                                it[tk] = maybe_shape_arabic(cue_map[ck], shape_rtl, **shape_kw)
                                cnt += 1
                else:
                    cnt += _walk_mb_subtitles_patch(v, pid, p, cue_map, sub_map, shape_rtl, **shape_kw)
            elif isinstance(v, (dict, list)):
                cnt += _walk_mb_subtitles_patch(v, pid, p, cue_map, sub_map, shape_rtl, **shape_kw)
    elif isinstance(obj, list) and len(obj) <= 5000:
        for idx, v in enumerate(obj):
            if isinstance(v, (dict, list)):
                cnt += _walk_mb_subtitles_patch(v, pid, f"{path}[{idx}]", cue_map, sub_map, shape_rtl, **shape_kw)
    return cnt

MEDIA_SKIP_EXTS = {
    ".png", ".jpg", ".jpeg", ".webp", ".bmp", ".tga", ".dds",
    ".wav", ".ogg", ".mp3", ".flac", ".wem", ".bnk",
    ".mp4", ".bk2", ".bik", ".webm", ".avi",
    ".ttf", ".otf", ".woff", ".woff2",
}

KNOWN_MAGIC_HINTS: list[tuple[bytes, str]] = [
    (b"GDPC", "Godot Engine (.pck)"),
    (b"PSARC", "PlayStation Archive (.psarc)"),
    (b"GMSG", "Capcom RE Engine (.msg)"),
    (b"SQLite format 3", "SQLite Database"),
    (b"PK\x03\x04", "ZIP / Archive"),
    (b"Rar!", "RAR Archive"),
    (b"7z\xbc\xaf\x27\x1c", "7-Zip Archive"),
    (b"utoc", "Unreal Engine IoStore (.utoc/.ucas)"),
    (b"\x7fELF", "ELF Executable / Shared Library"),
    (b"MZ", "Windows PE Executable / DLL"),
]


# ─────────────────────────── ARABIC SHAPING (OPTIONAL) ───────────────────────────

def maybe_shape_arabic(
    text: str,
    shape_rtl: bool,
    *,
    engine_profile: str = "unity_tmp",
    wrap_width: int = 0,
    use_lro: bool | None = None,
    cspace_mode: str = "off",
    rich_text_enabled: bool | None = None,
) -> str:
    """Delegate Arabic reshaping & BiDi ordering to unified `studio/arabi_shaper.py`."""
    if not shape_rtl or not text or not ARABIC_RE.search(text):
        return text
    return _unified_shape_arabic_text(
        text,
        engine_profile=engine_profile,
        wrap_width=wrap_width,
        use_lro=use_lro,
        cspace_mode=cspace_mode,
        rich_text_enabled=rich_text_enabled,
    )


# ─────────────────────────── FILE & MAGIC DETECTION ───────────────────────────

def read_header_footer(path: Path, head_bytes: int = 64, tail_bytes: int = 512) -> tuple[bytes, bytes]:
    size = path.stat().st_size
    with path.open("rb") as fh:
        head = fh.read(head_bytes)
        if size > tail_bytes:
            fh.seek(size - tail_bytes)
            tail = fh.read(tail_bytes)
        else:
            fh.seek(0)
            tail = fh.read(size)
    return head, tail


def suspect_engine(ext: str, head: bytes, tail: bytes) -> str:
    if ext == ".pak" or UE_PAK_MAGIC in tail:
        return "Unreal Engine (.pak)"
    if ext in (".ucas", ".utoc"):
        return "Unreal Engine IoStore (.ucas/.utoc)"
    if ext == ".locres" or head.startswith(LOCRES_MAGIC):
        return "Unreal Engine (.locres)"
    if ext in (".assets", ".bundle", ".unity3d", ".ress") or any(head.startswith(s) for s in UNITY_SIGNATURES):
        return "Unity Engine"
    if ext == ".fmg":
        return "FromSoftware (.fmg)"
    if ext == ".msg" or head.startswith(b"GMSG"):
        return "Capcom RE Engine (.msg)"
    if ext == ".pck" or head.startswith(b"GDPC"):
        return "Godot Engine (.pck)"
    for sig, label in KNOWN_MAGIC_HINTS:
        if head.startswith(sig):
            return label
    return "Unknown / Custom Proprietary"


def detect_file_type(path: Path) -> tuple[str, str]:
    """Return (kind, detail) using binary signatures first, then extension."""
    ext = path.suffix.lower()
    if ext in MEDIA_SKIP_EXTS:
        return "media_skip", f"Media/font asset ({ext})"

    head, tail = read_header_footer(path)

    if head.startswith(LOCRES_MAGIC):
        return "locres", "Unreal Engine .locres (Magic Bytes)"
    if any(head.startswith(sig) for sig in UNITY_SIGNATURES):
        return "unity", "Unity Bundle (Magic Bytes)"
    if UE_PAK_MAGIC in tail:
        return "pak", "Unreal Engine .pak (Footer Magic)"

    if ext == ".locres":
        return "locres", "Unreal Engine .locres (Extension)"
    if ext == ".pak":
        return "pak", "Unreal Engine .pak (Extension)"
    if ext in (".assets", ".bundle", ".unity3d"):
        return "unity", f"Unity Container ({ext})"
    if ext in TEXT_EXTS:
        # Check if binary garbage masquerading as text
        if b"\x00" in head and not head.startswith((b"\xff\xfe", b"\xfe\xff")):
            return "unknown", "Binary content with text extension"
        return TEXT_EXTS[ext], f"Text format ({ext})"

    return "unknown", f"Unsupported or proprietary format ({ext or 'no-ext'})"


def _is_base64_blob(s: str) -> bool:
    if len(s) < 24 or any(ch.isspace() for ch in s):
        return False
    if not _B64_CHARS_RE.match(s):
        return False
    if "+" in s or "/" in s or s.endswith("="):
        return True
    return len(s) % 4 == 0 and (any(c.isdigit() for c in s) or len(s) >= 32)


def should_skip_file(path: Path, rel_path: str) -> bool:
    name_low = path.name.lower()
    if name_low in WORKSHOP_SKIP_FILES or name_low in UNITY_SKIP_FILES:
        return True
    if any(name_low.endswith(suf) for suf in WORKSHOP_SKIP_SUFFIXES):
        return True
    parts_low = {p.lower() for p in Path(rel_path).parts[:-1]}
    if parts_low & WORKSHOP_SKIP_DIRS:
        return True
    return False


def is_translatable_string(val: str) -> bool:
    s = val.strip()
    if not s or len(s) < 2:
        return False
    if TECH_ONLY_RE.match(s):
        return False
    if _is_base64_blob(s):
        return False
    if PROG_CLASS_RE.match(s) or ("Version=" in s and "PublicKeyToken=" in s):
        return False
    if DOTTED_IDENT_RE.match(s) or PASCAL_IDENT_RE.match(s) or s == "Assembly-CSharp":
        return False
    if GUID_RE.match(s) or ISO_DATETIME_RE.match(s) or PATH_OR_ASSET_RE.match(s):
        return False
    return any(ch.isalpha() for ch in s)


# ─────────────────────────── UE4/UE5 .LOCRES PARSER/REBUILDER ───────────────────────────

def _read_fstring(data: bytes, off: int) -> tuple[str, int]:
    (length,) = struct.unpack_from("<i", data, off)
    off += 4
    if length == 0:
        return "", off
    if length < 0:
        byte_len = (-length) * 2
        raw = data[off:off + byte_len]
        return raw.decode("utf-16-le", errors="replace").rstrip("\x00"), off + byte_len
    raw = data[off:off + length]
    return raw.decode("utf-8", errors="replace").rstrip("\x00"), off + length


def _write_fstring(text: str, force_utf16: bool = False) -> bytes:
    if not text:
        return struct.pack("<i", 0)
    if force_utf16 or any(ord(c) > 127 for c in text):
        enc = (text + "\x00").encode("utf-16-le")
        return struct.pack("<i", -(len(enc) // 2)) + enc
    enc = (text + "\x00").encode("utf-8")
    return struct.pack("<i", len(enc)) + enc


def parse_locres(data: bytes) -> tuple[dict[str, Any], dict[str, str]]:
    if not data.startswith(LOCRES_MAGIC):
        raise ValueError("Invalid UE4/UE5 .locres magic header")
    off = 16
    version = data[off]
    off += 1
    (str_arr_off,) = struct.unpack_from("<q", data, off)
    off += 8

    sa_off = str_arr_off
    (sa_count,) = struct.unpack_from("<I", data, sa_off)
    sa_off += 4
    strings_arr: list[str] = []
    ref_counts: list[int] = []
    for _ in range(sa_count):
        s, sa_off = _read_fstring(data, sa_off)
        strings_arr.append(s)
        if version >= 2:
            (rc,) = struct.unpack_from("<i", data, sa_off)
            sa_off += 4
            ref_counts.append(rc)
        else:
            ref_counts.append(1)

    entries_count = 0
    if version >= 2:
        (entries_count,) = struct.unpack_from("<I", data, off)
        off += 4

    (ns_count,) = struct.unpack_from("<I", data, off)
    off += 4
    namespaces: list[dict[str, Any]] = []
    flat: dict[str, str] = {}
    for _ in range(ns_count):
        ns_hash = 0
        if version >= 3:
            (ns_hash,) = struct.unpack_from("<I", data, off)
            off += 4
        ns_name, off = _read_fstring(data, off)
        (k_count,) = struct.unpack_from("<I", data, off)
        off += 4
        k_list: list[dict[str, Any]] = []
        for _ in range(k_count):
            k_hash = 0
            if version >= 3:
                (k_hash,) = struct.unpack_from("<I", data, off)
                off += 4
            k_name, off = _read_fstring(data, off)
            (src_hash,) = struct.unpack_from("<I", data, off)
            off += 4
            (str_idx,) = struct.unpack_from("<i", data, off)
            off += 4
            k_list.append({"hash": k_hash, "key": k_name, "src_hash": src_hash, "idx": str_idx})
            if 0 <= str_idx < len(strings_arr) and strings_arr[str_idx].strip():
                flat[f"{ns_name}::{k_name}"] = strings_arr[str_idx]
        namespaces.append({"hash": ns_hash, "name": ns_name, "keys": k_list})

    meta = {
        "version": version,
        "entries_count": entries_count,
        "namespaces": namespaces,
        "strings_arr": strings_arr,
        "ref_counts": ref_counts,
    }
    return meta, flat


def rebuild_locres(orig_data: bytes, translations: dict[str, str], shape_rtl: bool = False) -> tuple[bytes, int]:
    meta, _ = parse_locres(orig_data)
    version = meta["version"]
    strings_arr = list(meta["strings_arr"])
    ref_counts = list(meta["ref_counts"])
    patched_cnt = 0

    for ns in meta["namespaces"]:
        for k in ns["keys"]:
            full_key = f"{ns['name']}::{k['key']}"
            if full_key in translations and translations[full_key].strip():
                val = maybe_shape_arabic(translations[full_key], shape_rtl)
                k["idx"] = len(strings_arr)
                strings_arr.append(val)
                ref_counts.append(1)
                patched_cnt += 1

    body = bytearray()
    if version >= 2:
        body += struct.pack("<I", meta["entries_count"])
    body += struct.pack("<I", len(meta["namespaces"]))
    for ns in meta["namespaces"]:
        if version >= 3:
            body += struct.pack("<I", ns["hash"])
        body += _write_fstring(ns["name"])
        body += struct.pack("<I", len(ns["keys"]))
        for k in ns["keys"]:
            if version >= 3:
                body += struct.pack("<I", k["hash"])
            body += _write_fstring(k["key"])
            body += struct.pack("<I", k["src_hash"])
            body += struct.pack("<i", k["idx"])

    out = bytearray(LOCRES_MAGIC)
    out.append(version)
    out += struct.pack("<q", 25 + len(body))
    out += body
    out += struct.pack("<I", len(strings_arr))
    for i, s in enumerate(strings_arr):
        out += _write_fstring(s, force_utf16=bool(ARABIC_RE.search(s)))
        if version >= 2:
            out += struct.pack("<i", ref_counts[i])

    # Integrity roundtrip verification
    parse_locres(bytes(out))
    return bytes(out), patched_cnt


# ─────────────────────────── UE4/UE5 .PAK INSPECTOR ───────────────────────────

def inspect_and_extract_pak(pak_path: Path) -> tuple[dict[str, bytes], str | None]:
    """Inspect an unencrypted UE4/UE5 .pak and extract any .locres payloads.

    Returns (extracted_locres_map, error_or_encrypted_reason).
    """
    file_size = pak_path.stat().st_size
    if file_size < 64:
        return {}, "File too small to be a valid .pak"

    _, tail = read_header_footer(pak_path, head_bytes=32, tail_bytes=512)
    magic_idx = tail.rfind(UE_PAK_MAGIC)
    if magic_idx == -1:
        return {}, "UE .pak footer magic (0x5A6F12E1) not found (encrypted or non-UE .pak)"

    if magic_idx + 24 > len(tail):
        return {}, "Truncated FPakInfo footer"

    version, index_offset, index_size = struct.unpack_from("<iqq", tail, magic_idx + 4)
    encrypted_index = tail[magic_idx - 1] if (version >= 4 and magic_idx >= 1) else 0
    if encrypted_index != 0:
        return {}, f"Encrypted .pak index (version={version}, bEncryptedIndex={encrypted_index})"

    if index_offset <= 0 or index_offset >= file_size or index_size <= 0:
        return {}, f"Invalid or obfuscated .pak index (version={version}, offset={index_offset})"

    extracted: dict[str, bytes] = {}
    with pak_path.open("rb") as fh:
        fh.seek(index_offset)
        idx_data = fh.read(min(index_size, 64 * 1024 * 1024))

        try:
            pos = 0
            mount_point, pos = _read_fstring(idx_data, pos)
            (num_entries,) = struct.unpack_from("<I", idx_data, pos)
            pos += 4

            # Standard v1-v9 unencrypted index entry parsing
            if version <= 9 and num_entries <= 200000:
                for _ in range(num_entries):
                    if pos >= len(idx_data):
                        break
                    name, pos = _read_fstring(idx_data, pos)
                    offset, comp_size, uncomp_size, comp_method = struct.unpack_from("<qqqI", idx_data, pos)
                    pos += 28
                    pos += 20  # SHA1 hash
                    if version >= 3:
                        if comp_method != 0:
                            (block_cnt,) = struct.unpack_from("<I", idx_data, pos)
                            pos += 4 + block_cnt * 16
                        pos += 1  # bEncrypted
                        pos += 4  # CompressionBlockSize
                    if name.lower().endswith(".locres"):
                        if comp_method == 0 and 0 <= offset < file_size:
                            # Skip FPakEntry header before payload (variable, locate LOCRES_MAGIC nearby)
                            fh.seek(offset)
                            chunk = fh.read(min(uncomp_size + 256, 8 * 1024 * 1024))
                            m = chunk.find(LOCRES_MAGIC)
                            if m != -1:
                                extracted[name.lstrip("/")] = chunk[m:m + uncomp_size]
                        elif comp_method == 1 and 0 <= offset < file_size:
                            # Zlib compressed: try reading blocks or raw stream
                            fh.seek(offset)
                            chunk = fh.read(min(comp_size + 256, 8 * 1024 * 1024))
                            for z_sig in (b"\x78\x9c", b"\x78\xda", b"\x78\x01"):
                                z_pos = chunk.find(z_sig)
                                if z_pos != -1:
                                    try:
                                        dec = zlib.decompress(chunk[z_pos:])
                                        if dec.startswith(LOCRES_MAGIC):
                                            extracted[name.lstrip("/")] = dec
                                            break
                                    except zlib.error:
                                        pass
        except Exception:
            # Fall back to scanning for uncompressed LOCRES_MAGIC if index format differs (e.g. UE5 v11)
            pass

        if not extracted and file_size <= 256 * 1024 * 1024:
            # Lightweight chunked scan for uncompressed .locres inside .pak
            fh.seek(0)
            buf = b""
            base_off = 0
            idx_cnt = 0
            while True:
                block = fh.read(4 * 1024 * 1024)
                if not block:
                    break
                data_win = buf + block
                search_from = 0
                while True:
                    hit = data_win.find(LOCRES_MAGIC, search_from)
                    if hit == -1:
                        break
                    abs_off = base_off - len(buf) + hit
                    fh.seek(abs_off)
                    candidate = fh.read(8 * 1024 * 1024)
                    try:
                        parse_locres(candidate)
                        extracted[f"extracted_{idx_cnt}.locres"] = candidate
                        idx_cnt += 1
                    except Exception:
                        pass
                    search_from = hit + len(LOCRES_MAGIC)
                base_off += len(block)
                buf = data_win[-32:]

    if not extracted:
        return {}, f"Unencrypted .pak (version={version}) contains no readable .locres or uses unsupported compression"
    return extracted, None


# ─────────────────────────── TEXT FORMAT EXTRACT & REBUILD ───────────────────────────

def _extract_json_obj(obj: Any, prefix: str, out: dict[str, str]) -> None:
    if isinstance(obj, dict):
        for k, v in obj.items():
            kl = str(k).lower()
            if kl in SKIP_JSON_KEYS:
                continue
            if isinstance(v, str) and (kl.endswith("token") or kl.endswith("guid")) and not any(c.isspace() for c in v):
                continue
            _extract_json_obj(v, f"{prefix}.{k}" if prefix else str(k), out)
    elif isinstance(obj, list):
        for idx, v in enumerate(obj):
            _extract_json_obj(v, f"{prefix}[{idx}]", out)
    elif isinstance(obj, str) and is_translatable_string(obj):
        out[prefix] = obj


def _rebuild_json_obj(obj: Any, prefix: str, translations: dict[str, str], shape_rtl: bool) -> Any:
    if isinstance(obj, dict):
        return {k: _rebuild_json_obj(v, f"{prefix}.{k}" if prefix else str(k), translations, shape_rtl) for k, v in obj.items()}
    if isinstance(obj, list):
        return [_rebuild_json_obj(v, f"{prefix}[{idx}]", translations, shape_rtl) for idx, v in enumerate(obj)]
    if isinstance(obj, str) and prefix in translations:
        return maybe_shape_arabic(translations[prefix], shape_rtl)
    return obj


def extract_text_format(kind: str, raw_text: str) -> dict[str, str]:
    extracted: dict[str, str] = {}
    if kind == "json":
        data = json.loads(raw_text)
        _extract_json_obj(data, "", extracted)
    elif kind == "yaml":
        import yaml
        data = yaml.safe_load(raw_text)
        _extract_json_obj(data, "", extracted)
    elif kind == "xml":
        root = ET.fromstring(raw_text)
        for idx, elem in enumerate(root.iter()):
            if elem.text and is_translatable_string(elem.text):
                extracted[f"xml_{idx}::{elem.tag}"] = elem.text.strip()
    elif kind in ("csv", "tsv"):
        delim = "\t" if kind == "tsv" else ","
        reader = csv.reader(io.StringIO(raw_text), delimiter=delim)
        for r_idx, row in enumerate(reader):
            for c_idx, cell in enumerate(row):
                if is_translatable_string(cell):
                    extracted[f"r{r_idx}_c{c_idx}"] = cell
    elif kind == "po":
        blocks = re.split(r"\r?\n\r?\n", raw_text)
        for b_idx, blk in enumerate(blocks):
            m_id = re.search(r'^msgid\s+"(.*)"\s*$', blk, re.MULTILINE)
            if m_id and is_translatable_string(m_id.group(1)):
                extracted[f"po_{b_idx}"] = m_id.group(1)
    elif kind == "ini":
        section = "DEFAULT"
        for l_idx, line in enumerate(raw_text.splitlines()):
            stripped = line.strip()
            if not stripped or stripped.startswith((";", "#")):
                continue
            if stripped.startswith("[") and stripped.endswith("]"):
                section = stripped[1:-1]
                continue
            if "=" in line:
                k, v = line.split("=", 1)
                if is_translatable_string(v):
                    extracted[f"{section}::{k.strip()}::{l_idx}"] = v.strip()
    elif kind in ("srt", "vtt"):
        for ck, cv in _parse_subtitle_blocks(raw_text):
            extracted[ck] = cv
    elif kind == "txt":
        for l_idx, line in enumerate(raw_text.splitlines()):
            if is_translatable_string(line):
                extracted[f"line_{l_idx}"] = line
    return extracted


def rebuild_text_format(kind: str, raw_text: str, translations: dict[str, str], shape_rtl: bool) -> str:
    if kind == "json":
        data = json.loads(raw_text)
        rebuilt = _rebuild_json_obj(data, "", translations, shape_rtl)
        return json.dumps(rebuilt, ensure_ascii=False, indent=2)
    if kind == "yaml":
        import yaml
        data = yaml.safe_load(raw_text)
        rebuilt = _rebuild_json_obj(data, "", translations, shape_rtl)
        return yaml.safe_dump(rebuilt, allow_unicode=True, sort_keys=False)
    if kind == "xml":
        root = ET.fromstring(raw_text)
        for idx, elem in enumerate(root.iter()):
            key = f"xml_{idx}::{elem.tag}"
            if key in translations:
                elem.text = maybe_shape_arabic(translations[key], shape_rtl)
        return ET.tostring(root, encoding="unicode")
    if kind in ("csv", "tsv"):
        delim = "\t" if kind == "tsv" else ","
        rows = list(csv.reader(io.StringIO(raw_text), delimiter=delim))
        for r_idx, row in enumerate(rows):
            for c_idx in range(len(row)):
                key = f"r{r_idx}_c{c_idx}"
                if key in translations:
                    row[c_idx] = maybe_shape_arabic(translations[key], shape_rtl)
        buf = io.StringIO()
        writer = csv.writer(buf, delimiter=delim, lineterminator="\n")
        writer.writerows(rows)
        return buf.getvalue()
    if kind == "po":
        blocks = re.split(r"(\r?\n\r?\n)", raw_text)
        out_blocks: list[str] = []
        b_idx = 0
        for part in blocks:
            if not part.strip():
                out_blocks.append(part)
                continue
            key = f"po_{b_idx}"
            b_idx += 1
            if key in translations:
                ar_val = maybe_shape_arabic(translations[key], shape_rtl).replace('"', '\\"')
                if re.search(r'^msgstr\s+".*"\s*$', part, re.MULTILINE):
                    part = re.sub(r'^msgstr\s+".*"\s*$', f'msgstr "{ar_val}"', part, flags=re.MULTILINE)
                else:
                    part = part + f'\nmsgstr "{ar_val}"'
            out_blocks.append(part)
        return "".join(out_blocks)
    if kind == "ini":
        section = "DEFAULT"
        out_lines: list[str] = []
        for l_idx, line in enumerate(raw_text.splitlines()):
            stripped = line.strip()
            if stripped.startswith("[") and stripped.endswith("]"):
                section = stripped[1:-1]
                out_lines.append(line)
                continue
            if "=" in line and not stripped.startswith((";", "#")):
                k, _ = line.split("=", 1)
                key = f"{section}::{k.strip()}::{l_idx}"
                if key in translations:
                    out_lines.append(f"{k}={maybe_shape_arabic(translations[key], shape_rtl)}")
                    continue
            out_lines.append(line)
        return "\n".join(out_lines) + ("\n" if raw_text.endswith("\n") else "")
    if kind in ("srt", "vtt"):
        rebuilt, _ = _rebuild_subtitle_blocks(raw_text, translations, shape_rtl)
        return rebuilt
    if kind == "txt":
        out_lines = []
        for l_idx, line in enumerate(raw_text.splitlines()):
            key = f"line_{l_idx}"
            if key in translations:
                out_lines.append(maybe_shape_arabic(translations[key], shape_rtl))
            else:
                out_lines.append(line)
        return "\n".join(out_lines) + ("\n" if raw_text.endswith("\n") else "")
    return raw_text


# ─────────────────────────── UNITY EXTRACT & REBUILD ───────────────────────────

def _read_unity_str(buf: bytes, off: int) -> tuple[str, int]:
    if off + 4 > len(buf):
        raise ValueError("EOF reading Unity string length")
    (n,) = struct.unpack_from("<i", buf, off)
    if n < 0 or n > 100000 or off + 4 + n > len(buf):
        raise ValueError(f"Invalid Unity string length {n} at {off}")
    off += 4
    s = buf[off:off + n].decode("utf-8", errors="strict")
    off += n
    if off % 4 != 0:
        off += 4 - (off % 4)
    return s, off


def _write_unity_str(text: str) -> bytes:
    raw = text.encode("utf-8")
    pad = (4 - (len(raw) % 4)) % 4
    return struct.pack("<i", len(raw)) + raw + (b"\x00" * pad)


def _parse_i2_binary(raw: bytes) -> dict[str, Any] | None:
    """Parse stripped-TypeTree I2.Loc.LanguageSourceAsset MonoBehaviour binary."""
    if len(raw) < 48:
        return None
    try:
        name, name_end = _read_unity_str(raw, 28)
    except Exception:
        return None

    for delta in (12, 8, 16, 4):
        terms_start = name_end + delta
        if terms_start + 4 > len(raw):
            continue
        (term_count,) = struct.unpack_from("<i", raw, terms_start)
        if not (1 <= term_count <= 200000):
            continue
        off = terms_start + 4
        terms: list[dict[str, Any]] = []
        ok = True
        try:
            for _ in range(term_count):
                term, off = _read_unity_str(raw, off)
                if off + 8 > len(raw):
                    ok = False
                    break
                (term_type, lang_cnt) = struct.unpack_from("<ii", raw, off)
                off += 8
                if not (0 <= term_type <= 32 and 0 <= lang_cnt <= 200):
                    ok = False
                    break
                langs: list[str] = []
                for _ in range(lang_cnt):
                    ls, off = _read_unity_str(raw, off)
                    langs.append(ls)
                if off + 4 > len(raw):
                    ok = False
                    break
                (flags_cnt,) = struct.unpack_from("<i", raw, off)
                off += 4
                if not (0 <= flags_cnt <= 200) or off + flags_cnt > len(raw):
                    ok = False
                    break
                flags = raw[off:off + flags_cnt]
                off += flags_cnt
                if off % 4 != 0:
                    off += 4 - (off % 4)
                if off + 4 > len(raw):
                    ok = False
                    break
                (touch_cnt,) = struct.unpack_from("<i", raw, off)
                off += 4
                if not (0 <= touch_cnt <= 200):
                    ok = False
                    break
                touch_langs: list[str] = []
                for _ in range(touch_cnt):
                    tl, off = _read_unity_str(raw, off)
                    touch_langs.append(tl)
                terms.append({
                    "term": term,
                    "term_type": term_type,
                    "langs": langs,
                    "flags": flags,
                    "touch_langs": touch_langs,
                })
        except Exception:
            ok = False
        if ok and len(terms) == term_count:
            return {
                "name": name,
                "terms_start": terms_start,
                "terms_end": off,
                "terms": terms,
            }
    return None


def _rebuild_i2_binary(raw: bytes, local_map: dict[str, str], shape_rtl: bool) -> tuple[bytes, int]:
    parsed = _parse_i2_binary(raw)
    if not parsed:
        return raw, 0
    patched = 0
    buf = bytearray()
    terms = parsed["terms"]
    buf += struct.pack("<i", len(terms))
    for idx, item in enumerate(terms):
        key = f"{idx}::{item['term']}"
        langs = list(item["langs"])
        if key in local_map and langs:
            langs[0] = maybe_shape_arabic(local_map[key], shape_rtl)
            patched += 1
        buf += _write_unity_str(item["term"])
        buf += struct.pack("<ii", item["term_type"], len(langs))
        for ls in langs:
            buf += _write_unity_str(ls)
        flags = item["flags"]
        buf += struct.pack("<i", len(flags))
        buf += flags
        pad = (4 - (len(flags) % 4)) % 4
        if pad:
            buf += b"\x00" * pad
        touch_langs = item["touch_langs"]
        buf += struct.pack("<i", len(touch_langs))
        for tl in touch_langs:
            buf += _write_unity_str(tl)
    new_raw = raw[:parsed["terms_start"]] + bytes(buf) + raw[parsed["terms_end"]:]
    return new_raw, patched


def _extract_i2_typetree(tree: dict[str, Any], pid: int, extracted: dict[str, str]) -> None:
    src = tree.get("mSource") or tree
    for idx, t in enumerate(src.get("mTerms") or []):
        if isinstance(t, dict):
            langs = t.get("Languages") or []
            if langs and isinstance(langs[0], str) and is_translatable_string(langs[0]):
                term_name = t.get("Term") or f"idx{idx}"
                extracted[f"I2::{pid}::{idx}::{term_name}"] = langs[0]


def _patch_i2_typetree(tree: dict[str, Any], local_map: dict[str, str], shape_rtl: bool) -> int:
    src = tree.get("mSource") or tree
    patched = 0
    for idx, t in enumerate(src.get("mTerms") or []):
        if isinstance(t, dict):
            langs = t.get("Languages") or []
            term_name = t.get("Term") or f"idx{idx}"
            key = f"{idx}::{term_name}"
            if langs and key in local_map:
                langs[0] = maybe_shape_arabic(local_map[key], shape_rtl)
                patched += 1
    return patched


def _build_unity_container_map(env: Any) -> dict[int, str]:
    cmap: dict[int, str] = {}
    for obj in env.objects:
        if obj.type.name == "AssetBundle":
            try:
                ab = obj.read()
                for k, info in getattr(ab, "m_Container", []):
                    pid = getattr(getattr(info, "asset", None), "path_id", None)
                    if pid is not None:
                        cmap[int(pid)] = str(k)
            except Exception:
                pass
    return cmap


def extract_unity_file(path: Path, source_locale: str = "en") -> dict[str, str]:
    import UnityPy
    env = UnityPy.load(str(path))
    container_map = _build_unity_container_map(env)
    extracted: dict[str, str] = {}
    for obj in env.objects:
        cpath = container_map.get(obj.path_id, "")
        if obj.type.name == "MonoBehaviour":
            try:
                tree = obj.read_typetree()
                if isinstance(tree, dict) and isinstance(tree.get("m_TableData"), list):
                    for ent in tree["m_TableData"]:
                        if not isinstance(ent, dict):
                            continue
                        eid = str(ent.get("m_Id", ""))
                        val = ent.get("m_Localized", "")
                        if eid and isinstance(val, str) and val.strip():
                            extracted[f"ST::{obj.path_id}::{eid}"] = val
                elif isinstance(tree, dict) and ("mSource" in tree or "mTerms" in tree):
                    _extract_i2_typetree(tree, obj.path_id, extracted)
                elif isinstance(tree, dict) and isinstance(tree.get("m_text"), str) and is_translatable_string(tree["m_text"]):
                    extracted[f"TMP::{obj.path_id}"] = tree["m_text"]
                elif isinstance(tree, dict) and isinstance(tree.get("m_Text"), str) and is_translatable_string(tree["m_Text"]):
                    extracted[f"UIT::{obj.path_id}"] = tree["m_Text"]
                elif isinstance(tree, dict) and _is_source_locale_match(tree, cpath, source_locale):
                    _walk_mb_subtitles_extract(tree, obj.path_id, "", extracted)
            except Exception:
                try:
                    parsed = _parse_i2_binary(obj.get_raw_data())
                except Exception:
                    parsed = None
                if parsed:
                    for idx, item in enumerate(parsed["terms"]):
                        langs = item["langs"]
                        if langs and is_translatable_string(langs[0]):
                            term_name = item["term"] or f"idx{idx}"
                            extracted[f"I2::{obj.path_id}::{idx}::{term_name}"] = langs[0]
            continue

        if obj.type.name != "TextAsset":
            continue
        if not _is_source_locale_match(None, cpath, source_locale):
            continue
        try:
            data = obj.read()
            name = getattr(data, "m_Name", None) or getattr(data, "name", f"obj_{obj.path_id}")
            if any(skip in str(name).lower() for skip in SKIP_TEXTASSET_NAMES):
                continue
            script = getattr(data, "m_Script", None)
            if script is None:
                continue
            raw_bytes = script if isinstance(script, (bytes, bytearray)) else str(script).encode("utf-8", errors="replace")
            text = raw_bytes.decode("utf-8", errors="strict")
            if not is_translatable_string(text):
                continue
            # Detect structured TextAsset (SRT/VTT, JSON) or plain lines
            if _is_subtitle_blob(text):
                sub_blocks = _parse_subtitle_blocks(text)
                if sub_blocks:
                    for ck, cv in sub_blocks:
                        extracted[f"TextAsset::{obj.path_id}::{name}::sub::{ck}"] = cv
                    continue
            stripped = text.lstrip()
            if stripped.startswith(("{", "[")):
                try:
                    sub = extract_text_format("json", text)
                    for k, v in sub.items():
                        extracted[f"TextAsset::{obj.path_id}::{name}::json::{k}"] = v
                    continue
                except Exception:
                    pass
            for l_idx, line in enumerate(text.splitlines()):
                if is_translatable_string(line):
                    extracted[f"TextAsset::{obj.path_id}::{name}::line::{l_idx}"] = line
        except Exception:
            continue
    return extracted


def rebuild_unity_file(
    path: Path,
    translations: dict[str, str],
    shape_rtl: bool,
    out_path: Path,
    *,
    engine_profile: str = "unity_tmp",
    wrap_width: int = 0,
    cspace_mode: str = "off",
    source_locale: str = "en",
) -> int:
    import UnityPy
    env = UnityPy.load(str(path))
    container_map = _build_unity_container_map(env)
    patched = 0
    ta_by_pid: dict[int, dict[str, str]] = {}
    i2_by_pid: dict[int, dict[str, str]] = {}
    st_by_pid: dict[int, dict[str, str]] = {}
    tmp_by_pid: dict[int, str] = {}
    uit_by_pid: dict[int, str] = {}
    mbcue_by_pid: dict[int, dict[str, str]] = {}
    mbsub_by_pid: dict[int, dict[str, dict[str, str]]] = {}
    for k, v in translations.items():
        parts = k.split("::", 4)
        if len(parts) == 5 and parts[0] == "TextAsset":
            pid = int(parts[1])
            ta_by_pid.setdefault(pid, {})[f"{parts[3]}::{parts[4]}"] = v
            continue
        if len(parts) == 5 and parts[0] == "MBCUE":
            pid = int(parts[1])
            mbcue_by_pid.setdefault(pid, {})[f"{parts[2]}::{parts[3]}::{parts[4]}"] = v
            continue
        if len(parts) == 4 and parts[0] == "MBSUB":
            pid = int(parts[1])
            mbsub_by_pid.setdefault(pid, {}).setdefault(parts[2], {})[parts[3]] = v
            continue
        st_parts = k.split("::", 2)
        if len(st_parts) == 3 and st_parts[0] == "ST":
            st_by_pid.setdefault(int(st_parts[1]), {})[st_parts[2]] = v
            continue
        if len(parts) >= 2 and parts[0] == "TMP":
            tmp_by_pid[int(parts[1])] = v
            continue
        if len(parts) >= 2 and parts[0] == "UIT":
            uit_by_pid[int(parts[1])] = v
            continue
        # Also accept hub_pipeline.py's "<path_id>:<m_Id>" StringTable key convention
        if ":" in k and "::" not in k:
            p0, p1 = k.split(":", 1)
            if p0.isdigit() and p1:
                st_by_pid.setdefault(int(p0), {})[p1] = v
                continue
        i2_parts = k.split("::", 3)
        if len(i2_parts) == 4 and i2_parts[0] == "I2":
            pid = int(i2_parts[1])
            i2_by_pid.setdefault(pid, {})[f"{i2_parts[2]}::{i2_parts[3]}"] = v

    for obj in env.objects:
        if obj.type.name == "MonoBehaviour" and (obj.path_id in mbcue_by_pid or obj.path_id in mbsub_by_pid):
            cpath = container_map.get(obj.path_id, "")
            try:
                tree = obj.read_typetree()
                if isinstance(tree, dict) and _is_source_locale_match(tree, cpath, source_locale):
                    c = _walk_mb_subtitles_patch(
                        tree,
                        obj.path_id,
                        "",
                        mbcue_by_pid.get(obj.path_id, {}),
                        mbsub_by_pid.get(obj.path_id, {}),
                        shape_rtl,
                        engine_profile=engine_profile,
                        wrap_width=wrap_width,
                        cspace_mode=cspace_mode,
                    )
                    if c:
                        obj.save_typetree(tree)
                        patched += c
                    continue
            except Exception:
                pass

        if obj.type.name == "MonoBehaviour" and obj.path_id in st_by_pid:
            local_st = st_by_pid[obj.path_id]
            try:
                tree = obj.read_typetree()
                if isinstance(tree, dict) and isinstance(tree.get("m_TableData"), list):
                    c = 0
                    for ent in tree["m_TableData"]:
                        if not isinstance(ent, dict):
                            continue
                        eid = str(ent.get("m_Id", ""))
                        if eid in local_st:
                            ent["m_Localized"] = maybe_shape_arabic(
                                local_st[eid],
                                shape_rtl,
                                engine_profile=engine_profile,
                                wrap_width=wrap_width,
                                cspace_mode=cspace_mode,
                            )
                            c += 1
                    if c:
                        obj.save_typetree(tree)
                        patched += c
                    continue
            except Exception:
                pass

        if obj.type.name == "MonoBehaviour" and obj.path_id in tmp_by_pid:
            try:
                tree = obj.read_typetree()
                if isinstance(tree, dict) and isinstance(tree.get("m_text"), str):
                    ar_val = tmp_by_pid[obj.path_id]
                    rt_enabled = bool(tree.get("m_enableRichText", 0))
                    if ARABIC_RE.search(ar_val) and "m_characterSpacing" in tree:
                        try:
                            if float(tree["m_characterSpacing"]) != 0.0:
                                tree["m_characterSpacing"] = 0.0
                        except (TypeError, ValueError):
                            pass
                    tree["m_text"] = maybe_shape_arabic(
                        ar_val,
                        shape_rtl,
                        engine_profile=engine_profile,
                        wrap_width=wrap_width,
                        cspace_mode=cspace_mode,
                        rich_text_enabled=rt_enabled,
                    )
                    obj.save_typetree(tree)
                    patched += 1
                    continue
            except Exception:
                pass

        if obj.type.name == "MonoBehaviour" and obj.path_id in uit_by_pid:
            try:
                tree = obj.read_typetree()
                if isinstance(tree, dict) and isinstance(tree.get("m_Text"), str):
                    tree["m_Text"] = maybe_shape_arabic(
                        uit_by_pid[obj.path_id],
                        shape_rtl,
                        engine_profile=engine_profile,
                        wrap_width=wrap_width,
                        cspace_mode="off",
                    )
                    obj.save_typetree(tree)
                    patched += 1
                    continue
            except Exception:
                pass

        if obj.type.name == "MonoBehaviour" and obj.path_id in i2_by_pid:
            local_i2 = i2_by_pid[obj.path_id]
            try:
                tree = obj.read_typetree()
                if isinstance(tree, dict) and ("mSource" in tree or "mTerms" in tree):
                    c = _patch_i2_typetree(tree, local_i2, shape_rtl)
                    if c:
                        obj.save_typetree(tree)
                        patched += c
                    continue
            except Exception:
                pass
            new_raw, c = _rebuild_i2_binary(obj.get_raw_data(), local_i2, shape_rtl)
            if c:
                obj.set_raw_data(new_raw)
                patched += c
            continue

        if obj.type.name != "TextAsset" or obj.path_id not in ta_by_pid:
            continue
        data = obj.read()
        script = getattr(data, "m_Script", None)
        if script is None:
            continue
        raw_bytes = script if isinstance(script, (bytes, bytearray)) else str(script).encode("utf-8", errors="replace")
        text = raw_bytes.decode("utf-8", errors="replace")
        sub_map = ta_by_pid[obj.path_id]

        sub_sub = {k[5:]: v for k, v in sub_map.items() if k.startswith("sub::")}
        json_sub = {k[6:]: v for k, v in sub_map.items() if k.startswith("json::")}
        if sub_sub:
            new_text, _ = _rebuild_subtitle_blocks(
                text,
                sub_sub,
                shape_rtl,
                engine_profile=engine_profile,
                wrap_width=wrap_width,
                cspace_mode=cspace_mode,
            )
        elif json_sub:
            new_text = rebuild_text_format("json", text, json_sub, shape_rtl)
        else:
            line_sub = {k[6:]: v for k, v in sub_map.items() if k.startswith("line::")}
            out_lines = []
            for l_idx, line in enumerate(text.splitlines()):
                out_lines.append(maybe_shape_arabic(line_sub[str(l_idx)], shape_rtl) if str(l_idx) in line_sub else line)
            new_text = "\n".join(out_lines) + ("\n" if text.endswith("\n") else "")

        data.m_Script = new_text.encode("utf-8") if isinstance(script, (bytes, bytearray)) else new_text
        data.save()
        patched += 1

    out_path.parent.mkdir(parents=True, exist_ok=True)
    if path.suffix.lower() == ".bundle":
        out_path.write_bytes(env.file.save(packer="lz4"))
    else:
        out_path.write_bytes(env.file.save())
    return patched


def discover_unity_catalog_bundles(catalog_path: Path, source_locale: str = "en") -> list[dict[str, Any]]:
    """Generic Unity Addressables catalog (.json or binary catalog.bundle) bundle discovery via m_InternalIds & m_resourceTypes."""
    import base64
    from studio.unity_addressables_crc import load_catalog_json

    cat, _ = load_catalog_json(catalog_path)
    iids = cat.get("m_InternalIds") or []
    rtypes = cat.get("m_resourceTypes") or []
    ed_b64 = cat.get("m_EntryDataString") or ""
    bd_b64 = cat.get("m_BucketDataString") or ""
    if not iids or not ed_b64 or not bd_b64:
        return []

    def _norm_bundle_path(raw_b: str) -> str:
        if "/PS5/" in raw_b:
            return "Media/StreamingAssets/aa/PS5/" + raw_b.split("/PS5/")[-1]
        if "/PS4/" in raw_b:
            return "Media/StreamingAssets/aa/PS4/" + raw_b.split("/PS4/")[-1]
        return raw_b

    ed = base64.b64decode(ed_b64)
    bd = base64.b64decode(bd_b64)
    (entry_cnt,) = struct.unpack_from("<I", ed, 0)
    entries = [struct.unpack_from("<7i", ed, 4 + i * 28) for i in range(entry_cnt) if 4 + (i + 1) * 28 <= len(ed)]

    (bucket_cnt,) = struct.unpack_from("<I", bd, 0)
    buckets: list[list[int]] = []
    pos = 4
    for _ in range(bucket_cnt):
        if pos + 8 > len(bd):
            break
        _off, cnt = struct.unpack_from("<ii", bd, pos)
        pos += 8
        idxs = list(struct.unpack_from(f"<{cnt}i", bd, pos)) if cnt > 0 and pos + 4 * cnt <= len(bd) else []
        pos += 4 * cnt
        buckets.append(idxs)

    by_bundle: dict[str, dict[str, Any]] = {}

    def _record(owner: str, role: str, cls_name: str, sample: str) -> None:
        rec = by_bundle.setdefault(
            owner,
            {"bundle": owner, "count": 0, "roles": set(), "types": set(), "samples": []},
        )
        rec["count"] += 1
        rec["roles"].add(role)
        if cls_name:
            rec["types"].add(cls_name)
        if sample and len(rec["samples"]) < 3 and sample not in rec["samples"]:
            rec["samples"].append(sample)

    for e in entries:
        iid_i, _prov, dep_i, _dh, _di, _pk, rt_i = e
        if not (0 <= iid_i < len(iids)):
            continue
        asset = str(iids[iid_i])
        if asset.lower().endswith(".bundle"):
            continue
        cls_name = str(rtypes[rt_i].get("m_ClassName", "")) if 0 <= rt_i < len(rtypes) else ""

        is_font = bool(_CATALOG_FONT_TYPE_RE.search(cls_name) or _CATALOG_FONT_KW_RE.search(asset))
        is_loc = bool(_CATALOG_LOC_TYPE_RE.search(cls_name) or _CATALOG_LOC_KW_RE.search(asset))
        if not (is_font or is_loc):
            continue
        if is_loc and not is_font and not _is_source_locale_match(None, asset, source_locale):
            continue
        if not (0 <= dep_i < len(buckets)):
            continue
        owner = ""
        for be_i in buckets[dep_i]:
            if 0 <= be_i < len(entries):
                bi = entries[be_i][0]
                if 0 <= bi < len(iids) and str(iids[bi]).lower().endswith(".bundle"):
                    owner = _norm_bundle_path(str(iids[bi]))
                    break
        if not owner:
            continue
        if is_font:
            _record(owner, "font", cls_name, asset)
        if is_loc:
            _record(owner, "localization", cls_name, asset)

    # Secondary discovery directly from bundle names when internal asset IDs lack extensions
    for raw_id in iids:
        raw_s = str(raw_id)
        if not raw_s.lower().endswith(".bundle"):
            continue
        norm_b = _norm_bundle_path(raw_s)
        b_name = Path(norm_b).name.lower()
        if norm_b in by_bundle:
            continue
        if _CATALOG_FONT_KW_RE.search(b_name):
            _record(norm_b, "font", "", raw_s)
        elif _CATALOG_LOC_KW_RE.search(b_name):
            _record(norm_b, "localization", "", raw_s)
        elif _CATALOG_UI_KW_RE.search(b_name):
            _record(norm_b, "ui_candidate", "", raw_s)

    role_rank = {"localization": 0, "font": 1, "ui_candidate": 2}
    result = [
        {
            "bundle": r["bundle"],
            "role": sorted(r["roles"], key=lambda x: role_rank.get(x, 9))[0],
            "roles": sorted(r["roles"]),
            "count": r["count"],
            "types": sorted(r["types"]),
            "samples": r["samples"],
        }
        for r in by_bundle.values()
    ]
    result.sort(key=lambda x: (role_rank.get(x["role"], 9), -x["count"], x["bundle"]))
    return result


# ─────────────────────────── PIPELINE COMMANDS ───────────────────────────

def collect_files(input_path: Path) -> list[Path]:
    if input_path.is_file():
        return [input_path]
    return sorted(p for p in input_path.rglob("*") if p.is_file())


def make_entry_id(file_idx: int, rel_path: str, local_key: str) -> str:
    return f"{file_idx}::{rel_path}::{local_key}"


def load_translations_map(path: Path) -> dict[str, str]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(data, dict):
        if "results" in data and isinstance(data["results"], list):
            return {str(r["id"]): str(r.get("ar") or r.get("text") or "") for r in data["results"] if isinstance(r, dict)}
        if "entries" in data and isinstance(data["entries"], list):
            return {str(r["id"]): str(r.get("ar") or r.get("text") or "") for r in data["entries"] if isinstance(r, dict)}
        return {str(k): str(v) for k, v in data.items()}
    return {}


def cmd_extract(args: argparse.Namespace) -> int:
    input_path = Path(args.input).resolve()
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    base_dir = input_path.parent if input_path.is_file() else input_path

    entries: list[dict[str, str]] = []
    files_manifest: list[dict[str, Any]] = []
    probe_items: list[dict[str, Any]] = []
    catalog_discovery: list[dict[str, Any]] = []
    ext_counts: dict[str, int] = {}

    for file_idx, fpath in enumerate(collect_files(input_path)):
        rel = str(fpath.relative_to(base_dir)).replace("\\", "/")
        if should_skip_file(fpath, rel):
            # Still run generic Addressables discovery on skipped catalog.json / catalog.bundle without extracting text
            if fpath.name.lower() in ("catalog.json", "catalog.bundle"):
                try:
                    hits = discover_unity_catalog_bundles(fpath)
                    if hits:
                        catalog_discovery.append({"catalog": rel, "bundles": hits})
                except Exception:
                    pass
            continue
        ext = fpath.suffix.lower() or "<none>"
        ext_counts[ext] = ext_counts.get(ext, 0) + 1
        kind, detail = detect_file_type(fpath)

        if kind == "media_skip":
            continue

        try:
            if kind == "locres":
                _, flat = parse_locres(fpath.read_bytes())
                files_manifest.append({"file_idx": file_idx, "rel_path": rel, "kind": "locres", "count": len(flat)})
                for k, v in flat.items():
                    entries.append({"id": make_entry_id(file_idx, rel, k), "text": v})

            elif kind == "pak":
                extracted_map, err = inspect_and_extract_pak(fpath)
                if err or not extracted_map:
                    head, tail = read_header_footer(fpath)
                    probe_items.append({
                        "path": rel,
                        "extension": ext,
                        "size": fpath.stat().st_size,
                        "hex_header": head[:32].hex(" "),
                        "suspected_engine": suspect_engine(ext, head, tail),
                        "reason": err or "No .locres found in .pak",
                    })
                    continue
                for sub_name, loc_bytes in extracted_map.items():
                    _, flat = parse_locres(loc_bytes)
                    cache_name = f"pak_{file_idx}_{Path(sub_name).name}"
                    cache_file = out_dir / "pak_cache" / cache_name
                    cache_file.parent.mkdir(parents=True, exist_ok=True)
                    cache_file.write_bytes(loc_bytes)
                    files_manifest.append({
                        "file_idx": file_idx,
                        "rel_path": sub_name,
                        "source_pak": rel,
                        "cache_file": str(cache_file.relative_to(out_dir)),
                        "kind": "pak_locres",
                        "count": len(flat),
                    })
                    for k, v in flat.items():
                        entries.append({"id": make_entry_id(file_idx, sub_name, k), "text": v})

            elif kind == "unity":
                flat = extract_unity_file(fpath)
                if flat:
                    files_manifest.append({"file_idx": file_idx, "rel_path": rel, "kind": "unity", "count": len(flat)})
                    for k, v in flat.items():
                        entries.append({"id": make_entry_id(file_idx, rel, k), "text": v})

            elif kind in TEXT_EXTS.values():
                raw_text = fpath.read_text(encoding="utf-8-sig")
                flat = extract_text_format(kind, raw_text)
                if flat:
                    files_manifest.append({"file_idx": file_idx, "rel_path": rel, "kind": kind, "count": len(flat)})
                    for k, v in flat.items():
                        entries.append({"id": make_entry_id(file_idx, rel, k), "text": v})

            else:
                head, tail = read_header_footer(fpath)
                probe_items.append({
                    "path": rel,
                    "extension": ext,
                    "size": fpath.stat().st_size,
                    "hex_header": head[:32].hex(" "),
                    "suspected_engine": suspect_engine(ext, head, tail),
                    "reason": detail,
                })
        except Exception as exc:
            head, tail = read_header_footer(fpath)
            probe_items.append({
                "path": rel,
                "extension": ext,
                "size": fpath.stat().st_size,
                "hex_header": head[:32].hex(" "),
                "suspected_engine": suspect_engine(ext, head, tail),
                "reason": f"Parser error ({type(exc).__name__}): {exc}",
            })

    job_payload = {
        "job_id": args.job_id,
        "mode": "translate",
        "model_mode": "qwen7b",
        "checkpoint_every": 500,
        "glossary": {},
        "entries": entries,
    }
    (out_dir / "extracted.json").write_text(json.dumps(job_payload, ensure_ascii=False, indent=2), encoding="utf-8")

    manifest_payload = {
        "job_id": args.job_id,
        "input_root": str(base_dir),
        "files": files_manifest,
        "total_entries": len(entries),
        "unknown_count": len(probe_items),
        "catalog_discovery": catalog_discovery,
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest_payload, ensure_ascii=False, indent=2), encoding="utf-8")

    if probe_items:
        probe_payload = {
            "job_id": args.job_id,
            "summary": {
                "supported_files": len(files_manifest),
                "unknown_or_encrypted_files": len(probe_items),
                "extensions": ext_counts,
            },
            "unknown_or_encrypted_files": probe_items,
        }
        probe_path = Path(args.probe_out) if args.probe_out else (out_dir / f"{args.job_id}_probe.json")
        probe_path.parent.mkdir(parents=True, exist_ok=True)
        probe_path.write_text(json.dumps(probe_payload, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"PROBE_WRITTEN: {probe_path} ({len(probe_items)} unknown/encrypted files)")

    print(f"EXTRACT_OK: files={len(files_manifest)} entries={len(entries)} unknown={len(probe_items)}")
    return 0


def cmd_rebuild(args: argparse.Namespace) -> int:
    input_path = Path(args.input).resolve()
    base_dir = input_path.parent if input_path.is_file() else input_path
    manifest_path = Path(args.manifest).resolve()
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    manifest_dir = manifest_path.parent
    translations = load_translations_map(Path(args.translations).resolve())
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    # Group translations by (file_idx, rel_path) -> {local_key: ar_text}
    grouped: dict[tuple[int, str], dict[str, str]] = {}
    for full_id, ar_text in translations.items():
        if not ar_text.strip():
            continue
        parts = full_id.split("::", 2)
        if len(parts) != 3:
            continue
        f_idx, rel_path, local_key = int(parts[0]), parts[1], parts[2]
        grouped.setdefault((f_idx, rel_path), {})[local_key] = ar_text

    rebuilt_files = 0
    total_patched = 0

    for item in manifest.get("files", []):
        f_idx = int(item["file_idx"])
        rel_path = item["rel_path"]
        kind = item["kind"]
        local_map = grouped.get((f_idx, rel_path), {})
        if not local_map:
            continue

        out_file = out_dir / rel_path
        out_file.parent.mkdir(parents=True, exist_ok=True)

        if kind == "locres":
            orig_bytes = (base_dir / rel_path).read_bytes()
            rebuilt_bytes, cnt = rebuild_locres(orig_bytes, local_map, shape_rtl=args.shape_rtl)
            out_file.write_bytes(rebuilt_bytes)
            rebuilt_files += 1
            total_patched += cnt
        elif kind == "pak_locres":
            orig_bytes = (manifest_dir / item["cache_file"]).read_bytes()
            rebuilt_bytes, cnt = rebuild_locres(orig_bytes, local_map, shape_rtl=args.shape_rtl)
            out_file.write_bytes(rebuilt_bytes)
            rebuilt_files += 1
            total_patched += cnt
        elif kind == "unity":
            cnt = rebuild_unity_file(
                base_dir / rel_path,
                local_map,
                args.shape_rtl,
                out_file,
                engine_profile=args.engine_profile,
                wrap_width=args.wrap_width,
                cspace_mode=args.cspace_mode,
            )
            rebuilt_files += 1
            total_patched += cnt
        elif kind in TEXT_EXTS.values():
            raw_text = (base_dir / rel_path).read_text(encoding="utf-8-sig")
            rebuilt_text = rebuild_text_format(kind, raw_text, local_map, args.shape_rtl)
            out_file.write_text(rebuilt_text, encoding="utf-8")
            rebuilt_files += 1
            total_patched += len(local_map)

    print(f"REBUILD_OK: files={rebuilt_files} patched={total_patched} shape_rtl={args.shape_rtl} -> {out_dir}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Game-Agnostic Blind Localization Auto-Router")
    sub = parser.add_subparsers(dest="command", required=True)

    ex = sub.add_parser("extract", help="Auto-detect and extract translatable strings")
    ex.add_argument("--input", required=True, help="Input file or directory")
    ex.add_argument("--out-dir", required=True, help="Working directory for extracted.json & manifest.json")
    ex.add_argument("--job-id", default="auto_job", help="Job ID")
    ex.add_argument("--probe-out", default=None, help="Optional path for probe report JSON")
    ex.set_defaults(func=cmd_extract)

    rb = sub.add_parser("rebuild", help="Rebuild localized game files from translated JSON")
    rb.add_argument("--input", required=True, help="Original input file or directory")
    rb.add_argument("--manifest", required=True, help="Path to manifest.json from extract")
    rb.add_argument("--translations", required=True, help="Translated JSON (Kaggle results or flat dict)")
    rb.add_argument("--out-dir", required=True, help="Output directory for rebuilt files")
    rb.add_argument("--shape-rtl", action="store_true", help="Apply Arabic reshaping and BiDi visual reversal")
    rb.add_argument("--engine-profile", default="unity_tmp", help="Shaper profile (default: unity_tmp)")
    rb.add_argument("--wrap-width", type=int, default=0, help="Visible wrap width (0 = disabled)")
    rb.add_argument(
        "--cspace-mode",
        choices=["off", "auto_richtext", "always"],
        default="off",
        help="Optional <cspace=0> mode for TMP titles (default: off)",
    )
    rb.set_defaults(func=cmd_rebuild)

    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
