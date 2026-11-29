"""
Coverage & Placeholder Integrity Validator for JSON Inventories
Checks: missing keys, empty values, English-only leftovers, and {placeholder}/<tag> parity.
"""

import json
import re
import sys
from pathlib import Path

AR_RE = re.compile(r"[\u0600-\u06FF\uFB50-\uFDFF\uFE70-\uFEFF]")
LAT_RE = re.compile(r"[A-Za-z]{3,}")
PH_RE = re.compile(r"\{[^}]*\}|<[^>]+>|%[sd0-9]|\[[A-Za-z_]+\]")


def validate_inventory(inv_path: Path) -> dict:
    items = json.loads(inv_path.read_text(encoding="utf-8"))
    total = len(items)
    empty, no_arabic, ph_mismatch = [], [], []
    for item in items:
        sid = item.get("id", "<no-id>")
        src = item.get("original", "")
        ar = item.get("logical_ar", "")
        if src.strip() and not ar.strip():
            empty.append(sid)
            continue
        if src.strip() and not AR_RE.search(ar) and LAT_RE.search(ar):
            no_arabic.append(sid)
        if sorted(PH_RE.findall(src)) != sorted(PH_RE.findall(ar)):
            ph_mismatch.append(sid)

    return {
        "total": total,
        "empty_count": len(empty),
        "no_arabic_letters_count": len(no_arabic),
        "placeholder_mismatch_count": len(ph_mismatch),
        "empty_sample": empty[:20],
        "no_arabic_sample": no_arabic[:20],
        "placeholder_mismatch_sample": ph_mismatch[:20],
    }


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: python coverage_validator.py <master_inventory.json>")
        sys.exit(1)
    report = validate_inventory(Path(sys.argv[1]))
    print(json.dumps(report, ensure_ascii=False, indent=2))
