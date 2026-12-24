#!/usr/bin/env python3
"""Universal RAGE GXT2 (2TXG) and YLDB/OLDB text database reader, builder, and verifier.

Zero hardcoded Title IDs, keys, or game-specific strings. Supports:
  - GXT2 ('2TXG') hash/offset table parsing & byte-exact rebuilding
  - RAGE YLDB/OLDB paged resource text tables (virtual base 0x50000000)
  - 16-byte page tail alignment on rebuilt YLDB/OLDB buffers
  - Hash-preserving translation injection and round-trip verification
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

GXT2_MAGIC = b"2TXG"
RAGE_VIRT_BASE = 0x50000000
RAGE_PAGE_ALIGN = 16


def _align_up(n: int, align: int = RAGE_PAGE_ALIGN) -> int:
    return (n + (align - 1)) & ~(align - 1)


def _read_cstr(buf: bytes, off: int) -> str:
    if off < 0 or off >= len(buf):
        return ""
    end = buf.find(b"\x00", off)
    if end == -1:
        end = len(buf)
    return buf[off:end].decode("utf-8", errors="replace")


# ─────────────────────────── GXT2 (2TXG) ───────────────────────────

def parse_gxt2(data: bytes) -> List[Tuple[int, str]]:
    """Parse a raw GXT2 ('2TXG') binary into ordered (hash_u32, text) pairs."""
    if len(data) < 16 or data[:4] != GXT2_MAGIC:
        raise ValueError(f"Not a GXT2 table (magic={data[:4]!r})")
    num_entries = struct.unpack_from("<I", data, 4)[0]
    table_end = 8 + num_entries * 8
    if table_end + 8 > len(data):
        raise ValueError("GXT2 entry table truncated")
    entries: List[Tuple[int, str]] = []
    for i in range(num_entries):
        h, off = struct.unpack_from("<II", data, 8 + i * 8)
        entries.append((h, _read_cstr(data, off)))
    return entries


def build_gxt2(entries: List[Tuple[int, str]]) -> bytes:
    """Build a GXT2 ('2TXG') binary preserving entry order and uint32 hashes."""
    num_entries = len(entries)
    header_size = 8 + num_entries * 8 + 8  # magic+count + entries + trailing 2TXG+end_off
    str_buf = bytearray()
    table = bytearray()
    for h, text in entries:
        off = header_size + len(str_buf)
        table += struct.pack("<II", h & 0xFFFFFFFF, off)
        str_buf += text.encode("utf-8") + b"\x00"
    total_len = header_size + len(str_buf)
    out = bytearray()
    out += GXT2_MAGIC + struct.pack("<I", num_entries)
    out += table
    out += GXT2_MAGIC + struct.pack("<I", total_len)
    out += str_buf
    return bytes(out)


# ─────────────────────────── YLDB / OLDB (Resource Base 0x50000000) ───────────────────────────

def _is_virt_ptr(val: int, buf_len: int) -> bool:
    if val < RAGE_VIRT_BASE:
        return False
    rel = val - RAGE_VIRT_BASE
    return 0 <= rel < buf_len


def parse_yldb(data: bytes) -> Dict[str, object]:
    """Parse a decompressed RAGE YLDB/OLDB resource text dictionary.

    Layout (RAGE virtual memory mapped at 0x50000000):
      - Header at 0x00 contains:
          * +0x00..0x08: vtable / base tag (preserved verbatim)
          * +0x08..0x10: metadata / hash table pointer (preserved verbatim)
          * Hash-bucket / linear array of { u32 hash; u32 pad; u64 str_ptr; } or
            { u64 str_ptr; u64 next_ptr; u32 hash; ... } nodes.
    Because exact struct versions vary slightly across RAGE builds, we support:
      1. Direct GXT2 ('2TXG') if present at offset 0.
      2. Classic RAGE YLDB/OLDB hash-node table anchored at +0x10 (buckets pointer)
         or linear (hash_u32, str_ptr_u64) table.
    """
    if data[:4] == GXT2_MAGIC:
        pairs = parse_gxt2(data)
        return {
            "format": "gxt2",
            "entries": [{"hash": h, "text": s} for h, s in pairs],
        }

    n = len(data)
    if n < 0x30:
        raise ValueError(f"YLDB/OLDB too short: {n} bytes")

    # Detect standard RAGE RDR2 OLDB/YLDB (atTable header: +0x10 ptr, +0x18 count/cap)
    # Try walking bucket linked lists first (generic atHashMap / pgDictionary layout).
    entries: List[Dict[str, object]] = []
    seen_nodes = set()

    # Primary RAGE YLDB/OLDB format (atHashTable<atHashValue, TextEntry>):
    #   +0x10: u64 buckets_ptr (virtual base 0x50000000)
    #   +0x18: u16 bucket_count
    #   +0x20: u16 entry_count
    #   Node (24B): { u32 hash; u32 pad; u64 val_ptr; u64 next_ptr; }
    #   Value:      { u64 pad0; u64 pad1; u64 str_ptr @ +0x10; u64 str_len @ +0x18; }
    if n >= 0x30:
        b_ptr = struct.unpack_from("<Q", data, 0x10)[0]
        b_cnt = struct.unpack_from("<H", data, 0x18)[0]
        if _is_virt_ptr(b_ptr, n) and 0 < b_cnt <= 200000:
            b_off = b_ptr - RAGE_VIRT_BASE
            if b_off + b_cnt * 8 <= n:
                cand_oldb: List[Dict[str, object]] = []
                visited = set()
                ok_oldb = True
                for b in range(b_cnt):
                    np = struct.unpack_from("<Q", data, b_off + b * 8)[0]
                    steps = 0
                    while np != 0 and steps < 512:
                        if not _is_virt_ptr(np, n):
                            ok_oldb = False
                            break
                        no = np - RAGE_VIRT_BASE
                        if no + 24 > n or no in visited:
                            ok_oldb = False
                            break
                        visited.add(no)
                        h, _pad, vptr, nxt = struct.unpack_from("<IIQQ", data, no)
                        if not _is_virt_ptr(vptr, n):
                            ok_oldb = False
                            break
                        vo = vptr - RAGE_VIRT_BASE
                        if vo + 0x20 > n:
                            ok_oldb = False
                            break
                        sptr = struct.unpack_from("<Q", data, vo + 0x10)[0]
                        if not _is_virt_ptr(sptr, n):
                            ok_oldb = False
                            break
                        so = sptr - RAGE_VIRT_BASE
                        end = data.find(b"\x00", so)
                        if end == -1:
                            end = n
                        cand_oldb.append({
                            "hash": h,
                            "node_off": no,
                            "val_off": vo,
                            "str_ptr_off": vo + 0x10,
                            "str_len_off": vo + 0x18,
                            "str_off": so,
                            "text": data[so:end].decode("utf-8", errors="replace"),
                        })
                        np = nxt
                        steps += 1
                    if not ok_oldb:
                        break
                if ok_oldb and cand_oldb:
                    return {
                        "format": "oldb_hash_table",
                        "hdr_ptr_off": 0x10,
                        "hdr_cnt_off": 0x18,
                        "entries": cand_oldb,
                    }

    # Check header pointer at +0x10, +0x18 (u16 count, u16 cap) or +0x20 (buckets ptr)
    # Generic scan of header pointers pointing into buffer:
    for hdr_ptr_off, hdr_cnt_off in ((0x10, 0x18), (0x18, 0x20), (0x20, 0x28)):
        if hdr_ptr_off + 8 > n or hdr_cnt_off + 4 > n:
            continue
        arr_ptr = struct.unpack_from("<Q", data, hdr_ptr_off)[0]
        cnt = struct.unpack_from("<H", data, hdr_cnt_off)[0]
        cap = struct.unpack_from("<H", data, hdr_cnt_off + 2)[0]
        if not _is_virt_ptr(arr_ptr, n):
            continue
        arr_off = arr_ptr - RAGE_VIRT_BASE
        if cnt == 0 or cnt > 200000 or cap < cnt or arr_off + cnt * 8 > n:
            continue

        # Attempt bucketed linked-list nodes: { u32 hash; u32 pad; u64 str_ptr; u64 next_ptr } (24B)
        cand_entries: List[Dict[str, object]] = []
        valid_ptrs = 0
        for b in range(min(cap, (n - arr_off) // 8)):
            node_ptr = struct.unpack_from("<Q", data, arr_off + b * 8)[0]
            if node_ptr == 0:
                continue
            if not _is_virt_ptr(node_ptr, n):
                valid_ptrs = -1
                break
            cur_ptr = node_ptr
            steps = 0
            while cur_ptr != 0 and steps < 256:
                noff = cur_ptr - RAGE_VIRT_BASE
                if noff < 0 or noff + 24 > n or noff in seen_nodes:
                    break
                seen_nodes.add(noff)
                h, _pad, sptr, nptr = struct.unpack_from("<IIQQ", data, noff)
                if not _is_virt_ptr(sptr, n):
                    valid_ptrs = -1
                    break
                if nptr != 0 and not _is_virt_ptr(nptr, n):
                    valid_ptrs = -1
                    break
                soff = sptr - RAGE_VIRT_BASE
                end = data.find(b"\x00", soff)
                if end == -1:
                    end = n
                cand_entries.append({
                    "hash": h,
                    "node_off": noff,
                    "str_ptr_off": noff + 8,
                    "str_off": soff,
                    "text": data[soff:end].decode("utf-8", errors="replace"),
                })
                valid_ptrs += 1
                cur_ptr = nptr
                steps += 1
            if valid_ptrs < 0:
                break
        if valid_ptrs > 0 and cand_entries:
            entries = cand_entries
            return {
                "format": "yldb_buckets",
                "hdr_ptr_off": hdr_ptr_off,
                "hdr_cnt_off": hdr_cnt_off,
                "entries": entries,
            }
        seen_nodes.clear()

    # Fallback: linear { u32 hash; u32 pad; u64 str_ptr } array inside buffer
    for hdr_ptr_off, hdr_cnt_off in ((0x10, 0x18), (0x18, 0x20), (0x20, 0x28)):
        if hdr_ptr_off + 8 > n or hdr_cnt_off + 4 > n:
            continue
        arr_ptr = struct.unpack_from("<Q", data, hdr_ptr_off)[0]
        cnt = struct.unpack_from("<I", data, hdr_cnt_off)[0]
        if not _is_virt_ptr(arr_ptr, n) or cnt == 0 or cnt > 200000:
            continue
        arr_off = arr_ptr - RAGE_VIRT_BASE
        if arr_off + cnt * 16 > n:
            continue
        cand_entries = []
        ok = True
        for i in range(cnt):
            noff = arr_off + i * 16
            h, _pad, sptr = struct.unpack_from("<IIQ", data, noff)
            if not _is_virt_ptr(sptr, n):
                ok = False
                break
            soff = sptr - RAGE_VIRT_BASE
            end = data.find(b"\x00", soff)
            if end == -1:
                end = n
            cand_entries.append({
                "hash": h,
                "node_off": noff,
                "str_ptr_off": noff + 8,
                "str_off": soff,
                "text": data[soff:end].decode("utf-8", errors="replace"),
            })
        if ok and cand_entries:
            return {
                "format": "yldb_linear",
                "hdr_ptr_off": hdr_ptr_off,
                "hdr_cnt_off": hdr_cnt_off,
                "entries": cand_entries,
            }

    raise ValueError("Unsupported or unrecognized YLDB/OLDB layout")


def rebuild_yldb(orig_data: bytes, replacements: Dict[int, str], *, align: int = RAGE_PAGE_ALIGN) -> Tuple[bytes, int]:
    """Rebuild a GXT2 or YLDB/OLDB binary replacing strings by uint32 hash.

    Appends modified UTF-8 strings cleanly at the aligned tail, updates only their
    string pointers (preserving every hash, bucket link, and metadata field verbatim),
    and pads the final buffer to `align` (default 16 bytes for RAGE default page size).
    """
    if orig_data[:4] == GXT2_MAGIC:
        pairs = parse_gxt2(orig_data)
        updated = 0
        new_pairs: List[Tuple[int, str]] = []
        for h, text in pairs:
            if h in replacements and replacements[h] != text:
                new_pairs.append((h, replacements[h]))
                updated += 1
            else:
                new_pairs.append((h, text))
        rebuilt = build_gxt2(new_pairs)
        pad = _align_up(len(rebuilt), align) - len(rebuilt)
        return rebuilt + (b"\x00" * pad), updated

    parsed = parse_yldb(orig_data)
    out = bytearray(orig_data)
    # Pad tail before appending new strings
    tail_pad = _align_up(len(out), align) - len(out)
    if tail_pad:
        out += b"\x00" * tail_pad

    updated = 0
    for ent in parsed["entries"]:  # type: ignore[index]
        h = int(ent["hash"])
        if h not in replacements:
            continue
        new_txt = replacements[h]
        if new_txt == ent["text"]:
            continue
        enc = new_txt.encode("utf-8") + b"\x00"
        new_off = len(out)
        out += enc
        struct.pack_into("<Q", out, int(ent["str_ptr_off"]), RAGE_VIRT_BASE + new_off)
        if "str_len_off" in ent:
            struct.pack_into("<Q", out, int(ent["str_len_off"]), len(enc))
        updated += 1

    final_pad = _align_up(len(out), align) - len(out)
    if final_pad:
        out += b"\x00" * final_pad
    return bytes(out), updated


def verify_yldb_roundtrip(data: bytes, sample_updates: Optional[Dict[int, str]] = None) -> Tuple[bool, str]:
    """Verify round-trip integrity of a GXT2/YLDB/OLDB binary."""
    if data[:4] == GXT2_MAGIC:
        pairs = parse_gxt2(data)
        rebuilt = build_gxt2(pairs)
        if rebuilt != data:
            return False, f"GXT2 byte mismatch: orig={len(data)} rebuilt={len(rebuilt)}"
        return True, f"GXT2 OK ({len(data)} bytes, {len(pairs)} entries)"

    parsed = parse_yldb(data)
    entries = parsed["entries"]  # type: ignore[assignment]
    if not sample_updates and entries:
        h0 = int(entries[0]["hash"])
        sample_updates = {h0: str(entries[0]["text"]) + " [TEST]"}
    if not sample_updates:
        return True, "YLDB OK (0 entries)"
    rebuilt, upd = rebuild_yldb(data, sample_updates)
    if len(rebuilt) % RAGE_PAGE_ALIGN != 0:
        return False, f"YLDB tail not 16-byte aligned: {len(rebuilt)}"
    reparsed = parse_yldb(rebuilt)
    map_after = {int(e["hash"]): str(e["text"]) for e in reparsed["entries"]}  # type: ignore[index]
    for h, expected in sample_updates.items():
        if map_after.get(h) != expected:
            return False, f"YLDB mismatch for 0x{h:08x}"
    return True, f"YLDB OK ({len(rebuilt)} bytes, {len(entries)} entries, {upd} updated)"


def _selftest() -> int:
    sample = [(0x12345678, "Hello World"), (0x87654321, "مرحبا بالعالم")]
    raw = build_gxt2(sample)
    ok, msg = verify_yldb_roundtrip(raw)
    print(f"GXT2 SELF-TEST {'OK' if ok else 'FAIL'}: {msg}")
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Universal RAGE GXT2/YLDB/OLDB tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sp_st = sub.add_parser("selftest", help="Run built-in GXT2 round-trip self-test")
    sp_st.set_defaults(func=lambda _a: _selftest())

    sp_ex = sub.add_parser("extract", help="Extract entries from a GXT2/YLDB/OLDB file to JSON")
    sp_ex.add_argument("input", help="Input .gxt2/.oldb/.yldb file")
    sp_ex.add_argument("--out", required=True, help="Output JSON path")
    def _do_ex(args: argparse.Namespace) -> int:
        raw = Path(args.input).read_bytes()
        parsed = parse_yldb(raw)
        out_map = {f"0x{int(e['hash']):08x}": str(e["text"]) for e in parsed["entries"]}  # type: ignore[index]
        Path(args.out).write_text(json.dumps(out_map, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Extracted {len(out_map)} entries -> {args.out}")
        return 0
    sp_ex.set_defaults(func=_do_ex)

    args = ap.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
