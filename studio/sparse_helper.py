#!/usr/bin/env python3
"""Sparse file helper for surgical byte-range extraction in /tmp with zero wasted disk space."""

from __future__ import annotations

import argparse
import os
import sys
import tempfile
from pathlib import Path

SPARSE_PREFIX = "ps5_sparse_"


class SparseFileWorkspace:
    """Context manager for a temporary sparse file in /tmp."""

    def __init__(self, total_size: int, filename: str = "image.bin", keep: bool = False) -> None:
        self.total_size = int(total_size)
        self.keep = keep
        self.tmpdir = Path(tempfile.mkdtemp(prefix=SPARSE_PREFIX))
        self.path = self.tmpdir / filename

    def __enter__(self) -> "SparseFileWorkspace":
        with self.path.open("wb") as fh:
            fh.truncate(self.total_size)
        return self

    def write_slice(self, offset: int, data: bytes) -> None:
        """Write a byte slice at the exact offset without allocating unwritten blocks."""
        if offset < 0 or offset + len(data) > self.total_size:
            raise ValueError(f"Slice [{offset}:{offset + len(data)}] exceeds size {self.total_size}")
        with self.path.open("r+b") as fh:
            fh.seek(offset)
            fh.write(data)

    def usage_bytes(self) -> tuple[int, int]:
        """Return (logical_bytes, actual_allocated_bytes)."""
        st = self.path.stat()
        return st.st_size, st.st_blocks * 512

    def cleanup(self) -> None:
        if self.path.exists():
            self.path.unlink()
        if self.tmpdir.exists():
            self.tmpdir.rmdir()

    def __exit__(self, exc_type, exc_val, exc_tb) -> None:
        if not self.keep:
            self.cleanup()


def cmd_create(args: argparse.Namespace) -> int:
    target = Path(args.path)
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open("wb") as fh:
        fh.truncate(args.size)
    st = target.stat()
    print(f"SPARSE_CREATED: {target} logical={st.st_size} allocated={st.st_blocks * 512}")
    return 0


def cmd_write_slice(args: argparse.Namespace) -> int:
    target = Path(args.path)
    data = Path(args.slice_file).read_bytes()
    with target.open("r+b") as fh:
        fh.seek(args.offset)
        fh.write(data)
    st = target.stat()
    print(f"SLICE_WRITTEN: offset={args.offset} len={len(data)} allocated={st.st_blocks * 512}")
    return 0


def cmd_stat(args: argparse.Namespace) -> int:
    st = Path(args.path).stat()
    print(f"SPARSE_STAT: logical={st.st_size} allocated={st.st_blocks * 512}")
    return 0


def cmd_cleanup(args: argparse.Namespace) -> int:
    tmp_root = Path(tempfile.gettempdir())
    removed = 0
    for item in tmp_root.glob(f"{SPARSE_PREFIX}*"):
        if item.is_dir():
            for child in item.iterdir():
                child.unlink(missing_ok=True)
            item.rmdir()
            removed += 1
        else:
            item.unlink(missing_ok=True)
            removed += 1
    if args.path:
        Path(args.path).unlink(missing_ok=True)
        removed += 1
    print(f"SPARSE_CLEANUP_OK: removed={removed}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Sparse file helper for /tmp")
    sub = parser.add_subparsers(dest="command", required=True)

    c = sub.add_parser("create", help="Create a sparse file of given byte size")
    c.add_argument("path")
    c.add_argument("size", type=int)

    w = sub.add_parser("write-slice", help="Write a binary slice file at offset")
    w.add_argument("path")
    w.add_argument("offset", type=int)
    w.add_argument("slice_file")

    s = sub.add_parser("stat", help="Show logical vs allocated bytes")
    s.add_argument("path")

    cl = sub.add_parser("cleanup", help="Remove temporary sparse files")
    cl.add_argument("--path", default=None)

    args = parser.parse_args()
    return {"create": cmd_create, "write-slice": cmd_write_slice, "stat": cmd_stat, "cleanup": cmd_cleanup}[
        args.command
    ](args)


if __name__ == "__main__":
    sys.exit(main())
