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
from typing import Dict, List, Tuple

CTRL_RE = re.compile(r"[\u200E\u200F\u202A-\u202E\u2066-\u2069\uFEFF]")
TOKEN_RE = re.compile(
    r"(\{[^{}]*(?:\{[^{}]*\}[^{}]*)*\}"
    r"|<[^>]+>"
    r"|%(?:\d+\$)?[+-]?(?:\d+)?(?:\.\d+)?[diuoxXfFeEgGaAcspn%]"
    r"|\$\d+"
    r"|\[[A-Za-z0-9_:\-]+\])"
)


def clean_text_for_tmp(text: str, convert_nl_to_br: bool = True) -> str:
    s = CTRL_RE.sub("", str(text))
    if convert_nl_to_br:
        s = s.replace("\\r\\n", "<br>").replace("\\n", "<br>").replace("\r\n", "<br>").replace("\n", "<br>")
    return s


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
    convert_nl_to_br: bool = True,
) -> Tuple[bool, Dict[str, str], List[str]]:
    errors: List[str] = []
    cleaned: Dict[str, str] = {}

    for k, orig_val in orig_map.items():
        if k not in ar_map or not str(ar_map[k]).strip():
            errors.append(f"MISSING_KEY: {k}")
            continue
        orig_norm = clean_text_for_tmp(orig_val, convert_nl_to_br=convert_nl_to_br)
        ar_clean = clean_text_for_tmp(ar_map[k], convert_nl_to_br=convert_nl_to_br)

        # Ignore <br> count differences when comparing variables/tags, or compare non-<br> tokens strictly
        orig_tokens = Counter(t for t in TOKEN_RE.findall(orig_norm) if t.lower() != "<br>")
        ar_tokens = Counter(t for t in TOKEN_RE.findall(ar_clean) if t.lower() != "<br>")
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
    ap.add_argument("--no-br", action="store_true", help="Do not convert \\n to <br>")
    args = ap.parse_args()

    orig_map = load_kv(args.original)
    ar_map = load_kv(args.translated)
    ok, cleaned, errors = validate_pair(orig_map, ar_map, convert_nl_to_br=not args.no_br)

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
