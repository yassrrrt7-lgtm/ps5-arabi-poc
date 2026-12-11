#!/usr/bin/env python3
"""Google Drive sync utility for PS5 Arabi Studio (Codespaces <-> gdrive:PS5_Arabi_Workshop)."""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_REMOTE_BASE = "gdrive:PS5_Arabi_Workshop"
WORKSHOP_DIRS = ("inbox", "outbox", "backups", "glossary", "packs", "tmp")


def sha256_file(path: Path) -> str:
    """Return the lowercase SHA-256 hex digest of a local file."""
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run_rclone(args: list[str], capture: bool = False) -> subprocess.CompletedProcess[str]:
    """Run rclone with the given arguments and raise on failure."""
    cmd = ["rclone", *args]
    return subprocess.run(
        cmd,
        check=True,
        text=True,
        capture_output=capture,
    )


def join_remote(remote_base: str, rel_path: str) -> str:
    """Join remote base and relative path cleanly."""
    clean_rel = rel_path.strip("/")
    return f"{remote_base.rstrip('/')}/{clean_rel}" if clean_rel else remote_base.rstrip("/")


def cmd_init(args: argparse.Namespace) -> int:
    """Create the workshop folder structure on Google Drive."""
    run_rclone(["mkdir", args.remote])
    for folder in WORKSHOP_DIRS:
        run_rclone(["mkdir", join_remote(args.remote, folder)])
    print(f"INITIALIZED: {args.remote}/{{{','.join(WORKSHOP_DIRS)}}}")
    return 0


def cmd_upload(args: argparse.Namespace) -> int:
    """Upload a local file to Google Drive with SHA-256 verification."""
    local_path = Path(args.local_path).resolve()
    if not local_path.is_file():
        print(f"ERROR: Local file not found: {local_path}", file=sys.stderr)
        return 1

    local_sha = sha256_file(local_path)
    remote_target = join_remote(args.remote, args.remote_rel_path)

    run_rclone(["copyto", str(local_path), remote_target])

    if args.verify_roundtrip:
        with tempfile.TemporaryDirectory(prefix="gdrive_verify_") as tmpdir:
            verify_path = Path(tmpdir) / local_path.name
            run_rclone(["copyto", remote_target, str(verify_path)])
            remote_sha = sha256_file(verify_path)
        if remote_sha != local_sha:
            print(
                f"ERROR: SHA-256 mismatch after upload! local={local_sha} remote={remote_sha}",
                file=sys.stderr,
            )
            return 1
    else:
        run_rclone(["check", str(local_path.parent), remote_target.rsplit("/", 1)[0], "--include", local_path.name, "--one-way"])

    print(f"UPLOAD_OK: {local_path} -> {remote_target} (sha256={local_sha})")
    return 0


def cmd_download(args: argparse.Namespace) -> int:
    """Download a file from Google Drive safely via temp dir with optional SHA-256 check."""
    remote_target = join_remote(args.remote, args.remote_rel_path)
    dest_path = Path(args.local_path).resolve()
    dest_path.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="gdrive_dl_") as tmpdir:
        tmp_file = Path(tmpdir) / dest_path.name
        run_rclone(["copyto", remote_target, str(tmp_file)])
        if not tmp_file.is_file():
            print(f"ERROR: Download failed for {remote_target}", file=sys.stderr)
            return 1
        dl_sha = sha256_file(tmp_file)
        if args.expected_sha256 and dl_sha != args.expected_sha256.lower():
            print(
                f"ERROR: SHA-256 mismatch! expected={args.expected_sha256} actual={dl_sha}",
                file=sys.stderr,
            )
            return 1
        shutil.move(str(tmp_file), str(dest_path))

    print(f"DOWNLOAD_OK: {remote_target} -> {dest_path} (sha256={dl_sha})")
    return 0


def cmd_ls(args: argparse.Namespace) -> int:
    """List files in the workshop remote."""
    target = join_remote(args.remote, args.remote_rel_path or "")
    res = run_rclone(["ls", target], capture=True)
    print(res.stdout, end="")
    return 0


def cmd_cleanup(args: argparse.Namespace) -> int:
    """Clean temporary files on Google Drive tmp/ and local /tmp/gdrive_* leftovers."""
    tmp_remote = join_remote(args.remote, "tmp")
    run_rclone(["delete", tmp_remote])
    for pattern in ("gdrive_verify_*", "gdrive_dl_*"):
        for item in Path(tempfile.gettempdir()).glob(pattern):
            shutil.rmtree(item, ignore_errors=True)
    print(f"CLEANUP_OK: {tmp_remote}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="PS5 Arabi Studio Google Drive sync")
    parser.add_argument("--remote", default=DEFAULT_REMOTE_BASE, help="Remote workshop base path")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("init", help="Create workshop directories in Google Drive")

    up = sub.add_parser("upload", help="Upload file to Google Drive")
    up.add_argument("local_path")
    up.add_argument("remote_rel_path")
    up.add_argument(
        "--verify-roundtrip",
        action="store_true",
        help="Re-download to temp dir to verify exact SHA-256 match",
    )

    dl = sub.add_parser("download", help="Download file from Google Drive")
    dl.add_argument("remote_rel_path")
    dl.add_argument("local_path")
    dl.add_argument("--expected-sha256", default=None, help="Verify downloaded SHA-256")

    ls_p = sub.add_parser("ls", help="List files in remote workshop")
    ls_p.add_argument("remote_rel_path", nargs="?", default="")

    sub.add_parser("cleanup", help="Clean remote tmp/ and local temp dirs")
    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    handlers = {
        "init": cmd_init,
        "upload": cmd_upload,
        "download": cmd_download,
        "ls": cmd_ls,
        "cleanup": cmd_cleanup,
    }
    return handlers[args.command](args)


if __name__ == "__main__":
    sys.exit(main())
