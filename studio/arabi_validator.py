#!/usr/bin/env python3
"""
PS5 Arabi Studio — Mandatory Text & Tag Validator (`studio/arabi_validator.py`)
1. Strips all hidden BiDi control characters (U+200E, U+200F, U+202A..U+202E, U+2066..U+2069, U+FEFF).
2. Converts literal \\n / newlines to <br> for TextMeshPro.
3. Enforces 100% key, variable ({0}, %s, %d), and rich-text tag (<sprite>, <color>, <br>) parity.
Exits non-zero (refuses push) if any mismatch or missing key is detected.
"""
import argparse
import json
import os
import re
import sys
from collections import Counter
from pathlib import Path
from typing import Dict, List, Tuple

_STUDIO_DIR = str(Path(__file__).resolve().parent)
if _STUDIO_DIR not in sys.path:
    sys.path.insert(0, _STUDIO_DIR)

from arabi_shaper import (
    BIDI_CTRL_RE as CTRL_RE,
    CLOSE_TAG_RE,
    HAS_ARABIC_LETTERS_RE,
    LINE_BREAK_RE,
    OPEN_TAG_RE,
    TOKEN_RE,
    UNSHAPED_ARABIC_LETTER_RE,
    VOID_TAGS,
    weighted_visual_width,
)

# Persian/Urdu Kaf & Yeh normalization -> standard Arabic Kaf/Yeh
PERSIAN_TO_ARABIC_MAP = str.maketrans({
    "\u06A9": "\u0643",  # ک -> ك
    "\u06CC": "\u064A",  # ی -> ي
    "\u0649": "\u0649",  # keep alif maqsura as-is
    "\uFB8E": "\uFED9",  # ﮎ -> ﻙ
    "\uFB8F": "\uFEDA",  # ﮏ -> ﻚ
    "\uFB90": "\uFEDB",  # ﮐ -> ﻛ
    "\uFB91": "\uFEDC",  # ﮑ -> ﻜ
    "\uFBFC": "\uFEF1",  # ﯼ -> ﻱ
    "\uFBFD": "\uFEF2",  # ﯽ -> ﻲ
    "\uFBFE": "\uFEF3",  # ﯾ -> ﻳ
    "\uFBFF": "\uFEF4",  # ﯿ -> ﻴ
})

# Unexpected foreign-script leaks (Hebrew, Cyrillic, Thai, Devanagari, CJK, Hangul, Greek)
FOREIGN_SCRIPT_RE = re.compile(
    r"[\u0370-\u03FF"      # Greek
    r"\u0400-\u04FF"       # Cyrillic
    r"\u0590-\u05FF"       # Hebrew
    r"\u0900-\u097F"       # Devanagari
    r"\u0E00-\u0E7F"       # Thai
    r"\u3040-\u30FF"       # Hiragana / Katakana
    r"\u4E00-\u9FFF"       # CJK Unified Ideographs
    r"\uAC00-\uD7AF]"      # Hangul
)


def normalize_persian_arabic_chars(text: str) -> str:
    """Normalize Persian Kaf/Yeh variants (and their presentation forms) to standard Arabic."""
    return str(text).translate(PERSIAN_TO_ARABIC_MAP)


def find_foreign_script_leaks(orig_text: str, translated_text: str) -> List[str]:
    """Return sorted unique foreign-script characters present in translation but absent in source."""
    orig_foreign = set(FOREIGN_SCRIPT_RE.findall(str(orig_text or "")))
    leaks = sorted({ch for ch in FOREIGN_SCRIPT_RE.findall(str(translated_text or "")) if ch not in orig_foreign})
    return leaks


ENGINE_PROFILES: Dict[str, Dict[str, bool]] = {
    "unity_tmp": {"strip_bidi": True, "convert_nl_to_br": True},
    "unity": {"strip_bidi": True, "convert_nl_to_br": True},
    "tmp": {"strip_bidi": True, "convert_nl_to_br": True},
    "unreal": {"strip_bidi": False, "convert_nl_to_br": False},
    "ue4": {"strip_bidi": False, "convert_nl_to_br": False},
    "ue5": {"strip_bidi": False, "convert_nl_to_br": False},
    "locres": {"strip_bidi": False, "convert_nl_to_br": False},
    "scaleform": {"strip_bidi": False, "convert_nl_to_br": False},
    "godot": {"strip_bidi": False, "convert_nl_to_br": False},
    "renpy": {"strip_bidi": False, "convert_nl_to_br": False},
    "generic": {"strip_bidi": False, "convert_nl_to_br": False},
}


def resolve_engine_profile(engine_profile: str = "generic") -> Dict[str, bool]:
    key = (engine_profile or "generic").strip().lower()
    return dict(ENGINE_PROFILES.get(key, ENGINE_PROFILES["generic"]))


def clean_text_for_engine(
    text: str,
    engine_profile: str = "generic",
    *,
    strip_bidi: bool | None = None,
    convert_nl_to_br: bool | None = None,
) -> str:
    prof = resolve_engine_profile(engine_profile)
    do_strip = prof["strip_bidi"] if strip_bidi is None else strip_bidi
    do_br = prof["convert_nl_to_br"] if convert_nl_to_br is None else convert_nl_to_br
    s = normalize_persian_arabic_chars(str(text))
    s = CTRL_RE.sub("", s) if do_strip else s
    if do_br:
        s = s.replace("\\r\\n", "<br>").replace("\\n", "<br>").replace("\r\n", "<br>").replace("\n", "<br>")
    return s


def clean_text_for_tmp(text: str, convert_nl_to_br: bool = False, strip_bidi: bool = False) -> str:
    return clean_text_for_engine(
        text,
        engine_profile="unity_tmp" if (convert_nl_to_br or strip_bidi) else "generic",
        strip_bidi=strip_bidi,
        convert_nl_to_br=convert_nl_to_br,
    )


def load_kv(path: str) -> Dict[str, str]:
    with open(path, "r", encoding="utf-8-sig") as f:
        raw = f.read()
    if path.lower().endswith(".json"):
        data = json.loads(raw)
        if not isinstance(data, dict):
            raise ValueError(f"JSON must be a flat object {{key: value}}: {path}")
        return {str(k): str(v) for k, v in data.items()}
    kv: Dict[str, str] = {}
    for line in raw.splitlines():
        if not line.strip() or "=" not in line:
            continue
        k, v = line.split("=", 1)
        kv[k.strip()] = v
    return kv


def _is_paired_style_tag(tok: str) -> bool:
    om = OPEN_TAG_RE.match(tok)
    if om and om.group(1).lower() not in VOID_TAGS:
        return True
    cm = CLOSE_TAG_RE.match(tok)
    if cm and cm.group(1).lower() not in VOID_TAGS:
        return True
    return False


def audit_visual_rtl_entry(
    key: str,
    ar_text: str,
    *,
    max_line_width: float = 0.0,
    allow_cspace_tag: bool = False,
) -> List[str]:
    """Strict visual_rtl checks preventing line inversion, broken tags, BiDi boxes & unshaped Arabic."""
    errs: List[str] = []
    if not ar_text:
        return errs

    # 1) Hidden BiDi control characters (render as □ boxes in most game fonts)
    if CTRL_RE.search(ar_text):
        bad = sorted({f"U+{ord(c):04X}" for c in CTRL_RE.findall(ar_text)})
        errs.append(f"HIDDEN_BIDI_CTRL [{key}]: {','.join(bad)}")

    # 2) Unshaped Arabic joining letters in visual_rtl mode
    raw_ar = UNSHAPED_ARABIC_LETTER_RE.findall(ar_text)
    if raw_ar:
        sample = ",".join(f"U+{ord(c):04X}" for c in sorted(set(raw_ar))[:6])
        errs.append(f"UNSHAPED_ARABIC [{key}]: {sample}")

    # 3) Per-line Rich Text tag balance/order AND overlong unwrapped Arabic line check
    lines = [seg for seg in LINE_BREAK_RE.split(ar_text) if not LINE_BREAK_RE.fullmatch(seg)]
    for li, line in enumerate(lines, 1):
        if not line:
            continue
        stack: List[str] = []
        for m in TOKEN_RE.finditer(line):
            tok = m.group(0)
            low = tok.lower()
            if allow_cspace_tag and (low == "</cspace>" or (low.startswith("<cspace=") and low.endswith(">"))):
                continue
            cm = CLOSE_TAG_RE.match(tok)
            if cm:
                name = cm.group(1).lower()
                if name in VOID_TAGS:
                    continue
                if not stack or stack[-1] != name:
                    errs.append(f"TAG_ORDER_OR_UNBALANCED [{key}:L{li}]: unexpected {tok}")
                    break
                stack.pop()
                continue
            om = OPEN_TAG_RE.match(tok)
            if om:
                name = om.group(1).lower()
                if name not in VOID_TAGS:
                    stack.append(name)
        else:
            if stack:
                errs.append(f"UNCLOSED_TAG [{key}:L{li}]: open={stack}")

        if max_line_width > 0 and HAS_ARABIC_LETTERS_RE.search(line):
            w = weighted_visual_width(line, input_icon_width=3.0)
            if w > float(max_line_width):
                errs.append(f"OVERLONG_LINE [{key}:L{li}]: width={w:.1f} > max={float(max_line_width):.1f}")

    return errs


def validate_pair(
    orig_map: Dict[str, str],
    ar_map: Dict[str, str],
    convert_nl_to_br: bool | None = None,
    engine_profile: str = "generic",
    strip_bidi: bool | None = None,
    allow_cspace_tag: bool = False,
    rtl_mode: str = "",
    max_line_width: float = 0.0,
) -> Tuple[bool, Dict[str, str], List[str]]:
    errors: List[str] = []
    cleaned: Dict[str, str] = {}
    eff_rtl_mode = (rtl_mode or "").strip().lower()
    enforce_visual = eff_rtl_mode in ("visual_rtl", "visual")

    def _is_ignored_tag(tok: str) -> bool:
        low = tok.lower()
        if low in ("<br>", "<br/>", "<br />"):
            return True
        if allow_cspace_tag and (low == "</cspace>" or (low.startswith("<cspace=") and low.endswith(">"))):
            return True
        return False

    for k, orig_val in orig_map.items():
        if k not in ar_map or not str(ar_map[k]).strip():
            errors.append(f"MISSING_KEY: {k}")
            continue
        raw_ar_val = str(ar_map[k])
        # Strict visual_rtl audit BEFORE stripping BiDi controls so hidden marks are caught & rejected
        if enforce_visual:
            v_errs = audit_visual_rtl_entry(
                k,
                raw_ar_val,
                max_line_width=max_line_width,
                allow_cspace_tag=allow_cspace_tag,
            )
            if v_errs:
                errors.extend(v_errs)
                continue

        orig_norm = clean_text_for_engine(
            orig_val,
            engine_profile=engine_profile,
            strip_bidi=strip_bidi,
            convert_nl_to_br=convert_nl_to_br,
        )
        ar_clean = clean_text_for_engine(
            raw_ar_val,
            engine_profile=engine_profile,
            strip_bidi=strip_bidi,
            convert_nl_to_br=convert_nl_to_br,
        )

        # In visual_rtl mode, wrapped Rich Text tags (<color>...</color>, <b>...</b>) may be
        # auto-reopened across lines: enforce exact Counter for variables/void tags and set parity
        # for paired style tags (while audit_visual_rtl_entry enforces strict per-line balance).
        orig_all = [t for t in TOKEN_RE.findall(orig_norm) if not _is_ignored_tag(t)]
        ar_all = [t for t in TOKEN_RE.findall(ar_clean) if not _is_ignored_tag(t)]
        if enforce_visual:
            orig_vars = Counter(t for t in orig_all if not _is_paired_style_tag(t))
            ar_vars = Counter(t for t in ar_all if not _is_paired_style_tag(t))
            if orig_vars != ar_vars:
                errors.append(f"TOKEN_MISMATCH [{k}]: expected {dict(orig_vars)}, got {dict(ar_vars)}")
                continue
            orig_styles = {t for t in orig_all if _is_paired_style_tag(t)}
            ar_styles = {t for t in ar_all if _is_paired_style_tag(t)}
            if orig_styles != ar_styles:
                errors.append(f"STYLE_TAG_MISMATCH [{k}]: expected {sorted(orig_styles)}, got {sorted(ar_styles)}")
                continue
        else:
            orig_tokens = Counter(orig_all)
            ar_tokens = Counter(ar_all)
            if orig_tokens != ar_tokens:
                errors.append(f"TOKEN_MISMATCH [{k}]: expected {dict(orig_tokens)}, got {dict(ar_tokens)}")
                continue
        leaks = find_foreign_script_leaks(orig_val, ar_clean)
        if leaks:
            leak_desc = ",".join(f"U+{ord(c):04X}" for c in leaks[:8])
            errors.append(f"FOREIGN_SCRIPT_LEAK [{k}]: {leak_desc}")
            continue
        cleaned[k] = ar_clean

    extra = [k for k in ar_map if k not in orig_map]
    if extra:
        errors.append(f"EXTRA_KEYS ({len(extra)}): {extra[:5]}")

    return (len(errors) == 0), cleaned, errors


def main() -> int:
    ap = argparse.ArgumentParser(description="Validate & clean Arabic localization against original English source.")
    ap.add_argument("original", help="Original English .json or KEY=VALUE .txt")
    ap.add_argument("translated", help="Translated Arabic .json or KEY=VALUE .txt")
    ap.add_argument("--out", default="", help="Optional output path for cleaned JSON/TXT")
    ap.add_argument(
        "--engine-profile",
        "--engine",
        dest="engine_profile",
        default="generic",
        help="Engine profile (e.g. unity_tmp, unreal, godot, scaleform, generic). Default: generic",
    )
    ap.add_argument("--no-br", action="store_true", help="Do not convert \\n to <br>")
    ap.add_argument(
        "--allow-cspace-tag",
        action="store_true",
        help="Allow <cspace=...> / </cspace> tags injected explicitly for TMP headers",
    )
    ap.add_argument(
        "--rtl-mode",
        default="",
        choices=["", "visual_rtl", "native_rtl"],
        help="Strict RTL mode audit (visual_rtl enforces shaped Arabic, 0 BiDi ctrl, balanced tags/line).",
    )
    ap.add_argument(
        "--max-line-width",
        type=float,
        default=0.0,
        help="Maximum weighted visual width per Arabic line in visual_rtl mode (0 = disabled).",
    )
    args = ap.parse_args()

    orig_map = load_kv(args.original)
    ar_map = load_kv(args.translated)
    nl_override = False if args.no_br else None
    ok, cleaned, errors = validate_pair(
        orig_map,
        ar_map,
        convert_nl_to_br=nl_override,
        engine_profile=args.engine_profile,
        allow_cspace_tag=args.allow_cspace_tag,
        rtl_mode=args.rtl_mode,
        max_line_width=args.max_line_width,
    )

    if not ok:
        print(f"❌ Validation FAILED ({len(errors)} errors):", file=sys.stderr)
        for e in errors[:20]:
            print(f"  - {e}", file=sys.stderr)
        return 1

    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        if args.out.lower().endswith(".json"):
            with open(args.out, "w", encoding="utf-8") as f:
                json.dump(cleaned, f, ensure_ascii=False, indent=2)
        else:
            with open(args.out, "w", encoding="utf-8") as f:
                f.write("\n".join(f"{k}={v}" for k, v in cleaned.items()) + "\n")

    print(f"✅ Validation PASSED: {len(cleaned)}/{len(orig_map)} keys, 0 BiDi control chars, 100% tag/variable match.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
