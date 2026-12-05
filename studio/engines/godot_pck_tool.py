#!/usr/bin/env python3
"""Godot .pck (GDPC v1/v2) lightweight archive lister, extractor, and repacker."""
import argparse
import hashlib
import struct
from pathlib import Path

GODOT_MAGIC = b"GDPC"


def parse_pck(data: bytes) -> tuple[dict, list[dict]]:
    """Parses Godot .pck header and file index."""
    if not data.startswith(GODOT_MAGIC):
        raise ValueError("Not a valid Godot .pck (missing GDPC magic)")
    fmt_ver, maj, min_, patch = struct.unpack_from("<IIII", data, 4)
    off = 20
    flags = 0
    file_base = 0
    if fmt_ver >= 2:
        (flags,) = struct.unpack_from("<I", data, off)
        (file_base,) = struct.unpack_from("<Q", data, off + 4)
        off += 12
    off += 16 * 4  # reserved 16 uint32
    (file_count,) = struct.unpack_from("<I", data, off)
    off += 4

    entries = []
    for _ in range(file_count):
        (path_len,) = struct.unpack_from("<I", data, off)
        off += 4
        rel_path = data[off:off + path_len].rstrip(b"\x00").decode("utf-8", errors="replace")
        off += path_len
        f_off, f_sz = struct.unpack_from("<QQ", data, off)
        off += 16
        md5 = data[off:off + 16]
        off += 16
        f_flags = 0
        if fmt_ver >= 2:
            (f_flags,) = struct.unpack_from("<I", data, off)
            off += 4
        entries.append({
            "path": rel_path,
            "offset": file_base + f_off if fmt_ver >= 2 else f_off,
            "size": f_sz,
            "md5": md5,
            "flags": f_flags,
        })
    meta = {"fmt_ver": fmt_ver, "engine": f"{maj}.{min_}.{patch}", "flags": flags}
    return meta, entries


def unpack_pck(pck_path: Path, out_dir: Path) -> int:
    data = pck_path.read_bytes()
    _, entries = parse_pck(data)
    out_dir.mkdir(parents=True, exist_ok=True)
    for e in entries:
        clean = e["path"].replace("res://", "").lstrip("/")
        dest = out_dir / clean
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data[e["offset"]:e["offset"] + e["size"]])
    return len(entries)


def pack_pck(src_dir: Path, out_pck: Path, fmt_ver: int = 2, engine: tuple[int, int, int] = (4, 2, 0)) -> int:
    files = sorted(p for p in src_dir.rglob("*") if p.is_file())
    hdr = bytearray(GODOT_MAGIC)
    hdr += struct.pack("<IIII", fmt_ver, *engine)
    file_base_pos = len(hdr) + 4 if fmt_ver >= 2 else -1
    if fmt_ver >= 2:
        hdr += struct.pack("<IQ", 0, 0)
    hdr += b"\x00" * (16 * 4)
    hdr += struct.pack("<I", len(files))

    index_buf = bytearray()
    payload = bytearray()
    for f in files:
        rel = ("res://" + f.relative_to(src_dir).as_posix()).encode("utf-8") + b"\x00"
        pad = (-len(rel)) & 3
        rel_padded = rel + b"\x00" * pad
        raw = f.read_bytes()
        md5 = hashlib.md5(raw).digest()
        f_off = len(payload)
        payload += raw
        if len(raw) % 16:
            payload += b"\x00" * (16 - len(raw) % 16)
        index_buf += struct.pack("<I", len(rel_padded)) + rel_padded
        index_buf += struct.pack("<QQ", f_off, len(raw)) + md5
        if fmt_ver >= 2:
            index_buf += struct.pack("<I", 0)

    file_base = len(hdr) + len(index_buf)
    if file_base % 16:
        pad_len = 16 - (file_base % 16)
        index_buf += b"\x00" * pad_len
        file_base += pad_len

    if fmt_ver >= 2:
        struct.pack_into("<Q", hdr, file_base_pos, file_base)
    else:
        # Rewrite offsets relative to start of file for v1
        # Rebuild index with absolute offsets
        index_buf = bytearray()
        cur_off = file_base
        for f in files:
            rel = ("res://" + f.relative_to(src_dir).as_posix()).encode("utf-8") + b"\x00"
            rel_padded = rel + b"\x00" * ((-len(rel)) & 3)
            raw = f.read_bytes()
            index_buf += struct.pack("<I", len(rel_padded)) + rel_padded
            index_buf += struct.pack("<QQ", cur_off, len(raw)) + hashlib.md5(raw).digest()
            cur_off += len(raw) + ((16 - len(raw) % 16) if len(raw) % 16 else 0)

    out_pck.parent.mkdir(parents=True, exist_ok=True)
    out_pck.write_bytes(bytes(hdr) + bytes(index_buf) + bytes(payload))
    return len(files)


def main() -> int:
    ap = argparse.ArgumentParser(description="Godot .pck (GDPC) tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    ls = sub.add_parser("list", help="List files inside .pck")
    ls.add_argument("pck")

    ex = sub.add_parser("unpack", help="Unpack .pck to directory")
    ex.add_argument("pck")
    ex.add_argument("-o", "--out", required=True)

    pk = sub.add_parser("pack", help="Pack directory into .pck")
    pk.add_argument("src_dir")
    pk.add_argument("-o", "--out", required=True)
    pk.add_argument("--fmt-ver", type=int, default=2, choices=[1, 2])

    args = ap.parse_args()
    if args.cmd == "list":
        meta, entries = parse_pck(Path(args.pck).read_bytes())
        print(f"GDPC v{meta['fmt_ver']} (Godot {meta['engine']}), {len(entries)} files")
        for e in entries[:50]:
            print(f"  {e['path']} ({e['size']} B)")
    elif args.cmd == "unpack":
        cnt = unpack_pck(Path(args.pck), Path(args.out))
        print(f"Unpacked {cnt} files -> {args.out}")
    else:
        cnt = pack_pck(Path(args.src_dir), Path(args.out), fmt_ver=args.fmt_ver)
        print(f"Packed {cnt} files -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
