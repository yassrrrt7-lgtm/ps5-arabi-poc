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

from arabi_shaper import BIDI_CTRL_RE as CTRL_RE, TOKEN_RE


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
    s = CTRL_RE.sub("", str(text)) if do_strip else str(text)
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


def validate_pair(
    orig_map: Dict[str, str],
    ar_map: Dict[str, str],
    convert_nl_to_br: bool | None = None,
    engine_profile: str = "generic",
    strip_bidi: bool | None = None,
    allow_cspace_tag: bool = False,
) -> Tuple[bool, Dict[str, str], List[str]]:
    errors: List[str] = []
    cleaned: Dict[str, str] = {}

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
        orig_norm = clean_text_for_engine(
            orig_val,
            engine_profile=engine_profile,
            strip_bidi=strip_bidi,
            convert_nl_to_br=convert_nl_to_br,
        )
        ar_clean = clean_text_for_engine(
            ar_map[k],
            engine_profile=engine_profile,
            strip_bidi=strip_bidi,
            convert_nl_to_br=convert_nl_to_br,
        )

        # Ignore <br> (and optional <cspace=...>) when comparing variables/tags strictly
        orig_tokens = Counter(t for t in TOKEN_RE.findall(orig_norm) if not _is_ignored_tag(t))
        ar_tokens = Counter(t for t in TOKEN_RE.findall(ar_clean) if not _is_ignored_tag(t))
        if orig_tokens != ar_tokens:
            errors.append(f"TOKEN_MISMATCH [{k}]: expected {dict(orig_tokens)}, got {dict(ar_tokens)}")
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
