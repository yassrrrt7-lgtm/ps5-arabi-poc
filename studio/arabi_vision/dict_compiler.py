#!/usr/bin/env python3
"""ArabiVision Offline Dictionary Compiler (AVDICT01).

Compiles translated JSON (english -> arabic) into a compact, sorted 64-bit FNV-1a
binary dictionary for < 0.1 ms O(log N) binary search in C on PS5, with pre-shaped
Arabic strings ready for ArabiUniversal-GameMaster.ttf.
"""
import argparse
import bisect
import json
import re
import struct
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

AVDICT_MAGIC = b"AVDICT01"
AVDICT_VERSION = 1

_WS_RE = re.compile(r"\s+")
_EDGE_PUNCT = " \t\r\n.,!?;:\"'`~()[]{}<>-—–…•"


def normalize_en(text: str) -> str:
    """Lowercases, collapses whitespace, and strips outer punctuation."""
    s = _WS_RE.sub(" ", (text or "").strip().lower())
    return s.strip(_EDGE_PUNCT)


def fnv1a_64(text: str) -> int:
    """Deterministic 64-bit FNV-1a hash matching C implementation."""
    h = 0xCBF29CE484222325
    for b in text.encode("utf-8"):
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def shape_for_vision(ar_text: str, wrap_width: int = 44) -> str:
    """Shapes Arabic text cleanly for ArabiUniversal-GameMaster.ttf."""
    try:
        from arabi_hub_engine.hub_pipeline import shape_arabic_text
        return shape_arabic_text(ar_text, {"wrap_width": wrap_width, "visual_bidi": True}, nl_token="\n")
    except Exception:
        import arabic_reshaper
        from bidi.algorithm import get_display
        return "\n".join(get_display(arabic_reshaper.reshape(ln)) for ln in ar_text.splitlines())


def _extract_pairs(raw_obj: dict) -> dict[str, str]:
    """Supports {en: ar} or {key: {'en': ..., 'ar': ...}} JSON layouts."""
    pairs: dict[str, str] = {}
    for k, v in raw_obj.items():
        if isinstance(v, str):
            en_norm = normalize_en(k)
            if en_norm and v.strip():
                pairs[en_norm] = v.strip()
        elif isinstance(v, dict):
            en_val = v.get("en") or v.get("orig") or v.get("english") or ""
            ar_val = v.get("ar") or v.get("translation") or v.get("arabic") or ""
            en_norm = normalize_en(str(en_val))
            if en_norm and str(ar_val).strip():
                pairs[en_norm] = str(ar_val).strip()
    return pairs


def compile_avdict(json_path: Path, out_path: Path, wrap_width: int = 44) -> dict:
    """Compiles a JSON translation map into AVDICT01 binary format."""
    raw = json.loads(json_path.read_text(encoding="utf-8"))
    if not isinstance(raw, dict):
        raise ValueError("Input JSON must be an object mapping")

    pairs = _extract_pairs(raw)
    hashed: dict[int, bytes] = {}
    for en_norm, ar_raw in pairs.items():
        h = fnv1a_64(en_norm)
        shaped = shape_for_vision(ar_raw, wrap_width=wrap_width)
        hashed[h] = shaped.encode("utf-8") + b"\x00"

    sorted_hashes = sorted(hashed.keys())
    count = len(sorted_hashes)

    pool = bytearray()
    index_buf = bytearray()
    for h in sorted_hashes:
        s_bytes = hashed[h]
        off = len(pool)
        pool += s_bytes
        index_buf += struct.pack("<QII", h, off, len(s_bytes) - 1)

    hdr = struct.pack("<8sII", AVDICT_MAGIC, AVDICT_VERSION, count)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(hdr + bytes(index_buf) + bytes(pool))
    return {
        "entries": count,
        "bytes": out_path.stat().st_size,
        "out": str(out_path),
    }


def lookup_avdict(bin_path: Path, query_en: str) -> str | None:
    """Performs O(log N) binary search lookup on an AVDICT01 file."""
    data = bin_path.read_bytes()
    if len(data) < 16:
        raise ValueError("Truncated AVDICT01 header")
    magic, ver, count = struct.unpack_from("<8sII", data, 0)
    if magic != AVDICT_MAGIC or ver != AVDICT_VERSION:
        raise ValueError(f"Invalid AVDICT header: {magic!r} v{ver}")

    target_h = fnv1a_64(normalize_en(query_en))
    idx_base = 16
    pool_base = idx_base + count * 16

    lo, hi = 0, count - 1
    while lo <= hi:
        mid = (lo + hi) // 2
        h, s_off, s_len = struct.unpack_from("<QII", data, idx_base + mid * 16)
        if h == target_h:
            start = pool_base + s_off
            return data[start:start + s_len].decode("utf-8")
        if h < target_h:
            lo = mid + 1
        else:
            hi = mid - 1
    return None


def run_self_test() -> dict:
    """Self-tests AVDICT01 compilation, normalization, shaping, and binary search."""
    sample = {
        "Press X to Jump!": "اضغط X للقفز",
        "Dead Eye": "عين الموت",
        "Arthur Morgan": "آرثر مورغان",
        "New Game": "لعبة جديدة",
        "Save Complete...": "تم الحفظ بنجاح",
    }
    with tempfile.TemporaryDirectory() as tmpdir:
        tp = Path(tmpdir)
        jpath = tp / "sample.json"
        bpath = tp / "sample.avdict"
        jpath.write_text(json.dumps(sample, ensure_ascii=False), encoding="utf-8")
        stats = compile_avdict(jpath, bpath)
        assert stats["entries"] == len(sample), f"Expected {len(sample)} entries, got {stats['entries']}"

        checks = [
            ("press x to jump", "اضغط X للقفز"),
            ("  DEAD   EYE!! ", "عين الموت"),
            ("arthur morgan.", "آرثر مورغان"),
            ("NEW GAME", "لعبة جديدة"),
            ("save complete", "تم الحفظ بنجاح"),
        ]
        results = []
        for q, expected_ar in checks:
            got = lookup_avdict(bpath, q)
            assert got is not None and len(got) > 0, f"Lookup failed for {q!r}"
            # Verify shaped form matches expected shaping
            exp_shaped = shape_for_vision(expected_ar)
            assert got == exp_shaped, f"Shaped mismatch for {q!r}: {got!r} != {exp_shaped!r}"
            results.append({"query": q, "found": True, "shaped_len": len(got)})

        assert lookup_avdict(bpath, "nonexistent string 12345") is None
        return {"ok": True, "format": "AVDICT01", "stats": stats, "checks_passed": len(results)}


def main() -> int:
    ap = argparse.ArgumentParser(description="ArabiVision Offline Dictionary Compiler (AVDICT01)")
    ap.add_argument("--self-test", action="store_true", help="Run built-in compile & binary search test")
    sub = ap.add_subparsers(dest="cmd")

    cp = sub.add_parser("compile", help="Compile JSON dictionary to AVDICT01 binary")
    cp.add_argument("input_json", help="Input JSON (english -> arabic)")
    cp.add_argument("-o", "--out", required=True, help="Output .avdict binary path")
    cp.add_argument("--wrap-width", type=int, default=44)

    lk = sub.add_parser("lookup", help="Lookup English phrase in AVDICT01 binary")
    lk.add_argument("avdict_bin", help="Input .avdict binary path")
    lk.add_argument("query", help="English text to look up")

    args = ap.parse_args()
    if args.self_test:
        print(json.dumps(run_self_test(), ensure_ascii=False, indent=2))
        return 0
    if args.cmd == "compile":
        res = compile_avdict(Path(args.input_json), Path(args.out), wrap_width=args.wrap_width)
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0
    if args.cmd == "lookup":
        val = lookup_avdict(Path(args.avdict_bin), args.query)
        print(json.dumps({"query": args.query, "found": val is not None, "arabic": val}, ensure_ascii=False, indent=2))
        return 0
    ap.print_help()
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
