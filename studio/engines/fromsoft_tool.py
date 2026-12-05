#!/usr/bin/env python3
"""FromSoftware .fmg & .dcx (zlib/zstd) extraction and rebuild CLI tool."""
import argparse
import json
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from arabi_hub_engine.hub_pipeline import parse_fmg, rebuild_fmg


def decompress_dcx(data: bytes) -> tuple[bytes, bytes | None]:
    """Decompresses FromSoftware DCX (DFLT/ZSTD) returning (payload, dcx_header_if_dcx)."""
    if not data.startswith(b"DCX\x00"):
        return data, None
    dcp_idx = data.find(b"DCP\x00")
    dca_idx = data.find(b"DCA\x00")
    if dcp_idx == -1 or dca_idx == -1:
        raise ValueError("Unsupported DCX structure (missing DCP/DCA)")
    method = data[dcp_idx + 4:dcp_idx + 8]
    (dca_hdr_sz,) = struct.unpack_from(">I", data, dca_idx + 4)
    comp_off = dca_idx + dca_hdr_sz
    payload = data[comp_off:]
    if method == b"DFLT":
        return zlib.decompress(payload), data[:comp_off]
    if method == b"ZSTD":
        proc = subprocess.run(["zstd", "-d", "-c"], input=payload, capture_output=True, check=True)
        return proc.stdout, data[:comp_off]
    raise ValueError(f"Unsupported DCX compression method: {method!r}")


def compress_dcx(raw: bytes, dcx_header: bytes) -> bytes:
    """Re-wraps payload into DCX using the original DCX header template."""
    dcp_idx = dcx_header.find(b"DCP\x00")
    dcs_idx = dcx_header.find(b"DCS\x00")
    method = dcx_header[dcp_idx + 4:dcp_idx + 8]
    if method == b"DFLT":
        comp = zlib.compress(raw, level=6)
    elif method == b"ZSTD":
        proc = subprocess.run(["zstd", "-c"], input=raw, capture_output=True, check=True)
        comp = proc.stdout
    else:
        raise ValueError(f"Unsupported DCX compression method: {method!r}")
    hdr = bytearray(dcx_header)
    if dcs_idx != -1:
        struct.pack_into(">II", hdr, dcs_idx + 4, len(raw), len(comp))
    return bytes(hdr) + comp


def main() -> int:
    ap = argparse.ArgumentParser(description="FromSoftware .fmg / .dcx tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    ex = sub.add_parser("extract", help="Extract .fmg or .fmg.dcx to JSON")
    ex.add_argument("input", help="Input .fmg or .fmg.dcx file")
    ex.add_argument("-o", "--out", required=True, help="Output JSON file")

    rb = sub.add_parser("rebuild", help="Rebuild .fmg or .fmg.dcx from JSON")
    rb.add_argument("input", help="Original .fmg or .fmg.dcx file")
    rb.add_argument("translations", help="Translated JSON")
    rb.add_argument("-o", "--out", required=True, help="Output file")
    rb.add_argument("--wrap-width", type=int, default=34)
    rb.add_argument("--logical-only", action="store_true")

    args = ap.parse_args()
    raw_in = Path(args.input).read_bytes()
    payload, dcx_hdr = decompress_dcx(raw_in)

    if args.cmd == "extract":
        _, flat = parse_fmg(payload)
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(flat, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Extracted {len(flat)} FMG strings -> {out}")
    else:
        cfg = {"wrap_width": args.wrap_width, "visual_bidi": not args.logical_only, "skip_keys": []}
        tr = json.loads(Path(args.translations).read_text(encoding="utf-8"))
        rebuilt, cnt = rebuild_fmg(payload, tr, cfg)
        final_bytes = compress_dcx(rebuilt, dcx_hdr) if dcx_hdr is not None else rebuilt
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(final_bytes)
        print(f"Rebuilt {out} ({cnt} strings patched)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
