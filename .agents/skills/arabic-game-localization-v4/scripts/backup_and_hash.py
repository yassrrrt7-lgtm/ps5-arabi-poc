"""
SHA-256 Baseline, Clean Backup & Restoration Utility
Never modifies user save directories.
"""

import hashlib
import json
import shutil
import sys
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def backup_targets(game_dir: Path, backup_dir: Path, rel_paths: list[str], manifest_out: Path):
    backup_dir.mkdir(parents=True, exist_ok=True)
    manifest_out.parent.mkdir(parents=True, exist_ok=True)
    hashes = {}
    for rel in rel_paths:
        src = game_dir / rel
        if not src.exists():
            raise FileNotFoundError(f"Missing target file: {src}")
        digest = sha256_file(src)
        dst = backup_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if not dst.exists():
            shutil.copy2(src, dst)
        else:
            if sha256_file(dst) != digest:
                raise RuntimeError(f"Existing backup hash mismatch for {rel}; verify clean originals first.")
        hashes[rel] = {"orig_sha256": digest, "size": src.stat().st_size}
    manifest_out.write_text(json.dumps(hashes, ensure_ascii=False, indent=2), encoding="utf-8")
    return hashes


def verify_restore(game_dir: Path, backup_dir: Path, manifest_path: Path) -> bool:
    hashes = json.loads(manifest_path.read_text(encoding="utf-8"))
    for rel, meta in hashes.items():
        bfile = backup_dir / rel
        tfile = game_dir / rel
        shutil.copy2(bfile, tfile)
        if sha256_file(tfile) != meta["orig_sha256"]:
            return False
    return True


if __name__ == "__main__":
    if len(sys.argv) < 5:
        print("Usage: python backup_and_hash.py <backup|restore> <game_dir> <backup_dir> <manifest_json> [rel_paths...]")
        sys.exit(1)
    mode, gdir, bdir, mpath = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4])
    if mode == "backup":
        res = backup_targets(gdir, bdir, sys.argv[5:], mpath)
        print(json.dumps(res, ensure_ascii=False, indent=2))
    elif mode == "restore":
        ok = verify_restore(gdir, bdir, mpath)
        print("RESTORE_OK" if ok else "RESTORE_FAILED")
        sys.exit(0 if ok else 2)
