#!/usr/bin/env python3
"""Unreal Engine 4/5 .locres extraction and rebuild CLI tool.

Reuses parse_locres / rebuild_locres / load_render_cfg from arabi_hub_engine.hub_pipeline.
"""
import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from arabi_hub_engine.hub_pipeline import parse_locres, rebuild_locres


def cmd_extract(args: argparse.Namespace) -> int:
    data = Path(args.locres).read_bytes()
    meta, flat = parse_locres(data)
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(flat, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"Extracted {len(flat)} strings (locres v{meta['version']}) -> {out_path}")
    return 0


def cmd_rebuild(args: argparse.Namespace) -> int:
    orig_data = Path(args.locres).read_bytes()
    translations = json.loads(Path(args.translations).read_text(encoding="utf-8"))
    cfg = {
        "wrap_width": args.wrap_width,
        "visual_bidi": not args.logical_only,
        "skip_keys": [],
    }
    rebuilt, patched_cnt = rebuild_locres(orig_data, translations, cfg)
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(rebuilt)
    print(f"Rebuilt {out_path} ({patched_cnt} strings patched, UTF-16LE enabled)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="UE4/UE5 .locres extract & rebuild tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    ex = sub.add_parser("extract", help="Extract .locres to JSON")
    ex.add_argument("locres", help="Input .locres file")
    ex.add_argument("-o", "--out", required=True, help="Output JSON file")
    ex.set_defaults(func=cmd_extract)

    rb = sub.add_parser("rebuild", help="Rebuild .locres from translated JSON")
    rb.add_argument("locres", help="Original .locres file")
    rb.add_argument("translations", help="Translated JSON (key -> arabic_text)")
    rb.add_argument("-o", "--out", required=True, help="Output patched .locres file")
    rb.add_argument("--wrap-width", type=int, default=34, help="Line wrap width (default: 34)")
    rb.add_argument("--logical-only", action="store_true", help="Skip visual BiDi/RTL shaping")
    rb.set_defaults(func=cmd_rebuild)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
