#!/usr/bin/env python3
"""Capcom RE Engine .msg.* (GMSG) extraction & rebuild CLI tool."""
import argparse
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from arabi_hub_engine.hub_pipeline import (
    ARABIC_RE,
    _re_msg_xor,
    _re_msg_xor_enc,
    extract_re_msg,
    shape_arabic_text,
)


def rebuild_re_msg(orig_data: bytes, translations: dict[str, str], cfg: dict) -> tuple[bytes, int]:
    """Rebuilds the encrypted UTF-16LE string pool of a GMSG file and updates entry offsets."""
    if len(orig_data) < 64 or orig_data[4:8] != b"GMSG":
        raise ValueError("Not a Capcom RE Engine GMSG file")
    (data_off,) = struct.unpack_from("<Q", orig_data, 32)
    pool = _re_msg_xor(orig_data[data_off:]) if data_off < len(orig_data) else b""

    new_pool = bytearray()
    offset_map: dict[int, int] = {}
    pos, idx, patched = 0, 0, 0
    while pos + 2 <= len(pool):
        end = pos
        while end + 1 < len(pool) and (pool[end] != 0 or pool[end + 1] != 0):
            end += 2
        orig_str = pool[pos:end].decode("utf-16-le", errors="ignore")
        key = f"REMSG:{pos}:{end}:{idx}"
        out_str = orig_str
        if key in translations and ARABIC_RE.search(translations[key]):
            out_str = shape_arabic_text(translations[key], cfg, nl_token="\n")
            patched += 1
        offset_map[data_off + pos] = data_off + len(new_pool)
        new_pool += out_str.encode("utf-16-le") + b"\x00\x00"
        idx += 1
        pos = end + 2

    # Update 64-bit string pointers in header/table region that point into the pool
    header_buf = bytearray(orig_data[:data_off])
    for off in range(64, len(header_buf) - 7, 8):
        (ptr,) = struct.unpack_from("<Q", header_buf, off)
        if ptr in offset_map:
            struct.pack_into("<Q", header_buf, off, offset_map[ptr])

    return bytes(header_buf) + _re_msg_xor_enc(bytes(new_pool)), patched


def main() -> int:
    ap = argparse.ArgumentParser(description="Capcom RE Engine .msg.* (GMSG) tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    ex = sub.add_parser("extract", help="Extract .msg.* to JSON")
    ex.add_argument("msg_file", help="Input .msg.* file")
    ex.add_argument("-o", "--out", required=True, help="Output JSON file")

    rb = sub.add_parser("rebuild", help="Rebuild .msg.* from translated JSON")
    rb.add_argument("msg_file", help="Original .msg.* file")
    rb.add_argument("translations", help="Translated JSON")
    rb.add_argument("-o", "--out", required=True, help="Output .msg.* file")
    rb.add_argument("--wrap-width", type=int, default=34)
    rb.add_argument("--logical-only", action="store_true")

    args = ap.parse_args()
    if args.cmd == "extract":
        flat = extract_re_msg(Path(args.msg_file).read_bytes())
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(flat, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Extracted {len(flat)} strings -> {out}")
    else:
        cfg = {"wrap_width": args.wrap_width, "visual_bidi": not args.logical_only, "skip_keys": []}
        tr = json.loads(Path(args.translations).read_text(encoding="utf-8"))
        rebuilt, cnt = rebuild_re_msg(Path(args.msg_file).read_bytes(), tr, cfg)
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(rebuilt)
        print(f"Rebuilt {out} ({cnt} strings patched)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
