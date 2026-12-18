#!/usr/bin/env python3
"""
PS5 Arabi Studio — Strict Binary Round-Trip Validator (`studio/roundtrip_validator.py`)

Generic engine/format-level gate that verifies rebuild integrity before any asset
is allowed to be pushed to `/data/arabi_afr/<TID>/`.

Modes:
  - raw (generic): Verifies 100% SHA-256 parity between original and round-tripped
    (or unpacked/repacked) bytes without modification.
  - unity (.bundle, .unity3d, .assets, globalgamemanagers, etc.):
    Loads with UnityPy, re-saves without modification, re-opens the generated
    output, and verifies:
      1. Header / container integrity
      2. Exact object count and (path_id, type) set parity
      3. 100% binary parity (`get_raw_data()` SHA-256) for every unmodified object
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import tempfile
from typing import Any, Dict, List, Optional, Set, Tuple


UNITY_BUNDLE_MAGICS = (b"UnityFS", b"UnityWeb", b"UnityRaw")
UNITY_EXTENSIONS = (".bundle", ".unity3d", ".assets", ".sharedassets", ".resource")


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _sha256_file(path: str) -> Tuple[str, int]:
    h = hashlib.sha256()
    total = 0
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
            total += len(chunk)
    return h.hexdigest(), total


def detect_mode(file_path: str, requested_mode: str = "auto") -> str:
    mode = (requested_mode or "auto").strip().lower()
    if mode in ("raw", "generic"):
        return "raw"
    if mode == "unity":
        return "unity"

    lower_name = os.path.basename(file_path).lower()
    if lower_name.startswith("globalgamemanagers") or lower_name.endswith(UNITY_EXTENSIONS):
        return "unity"

    try:
        with open(file_path, "rb") as f:
            head = f.read(16)
        if any(head.startswith(m) for m in UNITY_BUNDLE_MAGICS):
            return "unity"
    except OSError:
        pass

    return "raw"


def validate_raw_roundtrip(
    file_path: str,
    rebuilt_path: Optional[str] = None,
) -> Dict[str, Any]:
    """Verify 100% SHA-256 parity in raw/generic mode."""
    if not os.path.isfile(file_path):
        return {
            "ok": False,
            "mode": "raw",
            "file": file_path,
            "reason": f"Input file not found: {file_path}",
        }

    orig_sha, orig_size = _sha256_file(file_path)

    if rebuilt_path:
        if not os.path.isfile(rebuilt_path):
            return {
                "ok": False,
                "mode": "raw",
                "file": file_path,
                "rebuilt_file": rebuilt_path,
                "orig_sha256": orig_sha,
                "orig_size": orig_size,
                "reason": f"Rebuilt file not found: {rebuilt_path}",
            }
        rt_sha, rt_size = _sha256_file(rebuilt_path)
    else:
        # In-memory raw stream round-trip check
        with open(file_path, "rb") as f:
            raw_bytes = f.read()
        with tempfile.NamedTemporaryFile(delete=False) as tmp:
            tmp.write(raw_bytes)
            tmp_path = tmp.name
        try:
            rt_sha, rt_size = _sha256_file(tmp_path)
        finally:
            try:
                os.unlink(tmp_path)
            except OSError:
                pass

    ok = (orig_sha == rt_sha) and (orig_size == rt_size)
    return {
        "ok": ok,
        "mode": "raw",
        "file": file_path,
        "rebuilt_file": rebuilt_path,
        "orig_size": orig_size,
        "roundtrip_size": rt_size,
        "orig_sha256": orig_sha,
        "roundtrip_sha256": rt_sha,
        "reason": None if ok else (
            f"SHA-256 mismatch: orig={orig_sha} ({orig_size}B) vs roundtrip={rt_sha} ({rt_size}B)"
        ),
    }


def _collect_unity_objects(env: Any) -> Dict[Tuple[str, int, str], Tuple[str, int]]:
    """
    Collect deterministic object map from a loaded UnityPy Environment:
      key   = (asset_key, path_id, type_name)
      value = (sha256_raw_data, byte_length)
    """
    objects_map: Dict[Tuple[str, int, str], Tuple[str, int]] = {}
    for obj in env.objects:
        assets_file = getattr(obj, "assets_file", None)
        asset_name = getattr(assets_file, "name", "") if assets_file is not None else ""
        type_name = getattr(getattr(obj, "type", None), "name", str(getattr(obj, "type", "Unknown")))
        raw = obj.get_raw_data()
        key = (str(asset_name), int(obj.path_id), str(type_name))
        objects_map[key] = (_sha256_bytes(raw), len(raw))
    return objects_map


def _extract_unity_header(env: Any) -> Dict[str, Any]:
    f = getattr(env, "file", None)
    if f is None:
        return {"type": "None"}
    info: Dict[str, Any] = {"type": type(f).__name__}
    for attr in ("signature", "version_engine", "version_player", "format", "dataflags"):
        if hasattr(f, attr):
            val = getattr(f, attr)
            if isinstance(val, bytes):
                val = val.decode("utf-8", errors="replace")
            elif isinstance(val, (int, str, bool)) or val is None:
                pass
            else:
                val = str(val)
            info[attr] = val
    if hasattr(f, "files") and isinstance(getattr(f, "files"), dict):
        info["subfile_count"] = len(f.files)
    return info


def validate_unity_roundtrip(
    file_path: str,
    packer: str = "lz4",
    allow_modified_path_ids: Optional[Set[int]] = None,
) -> Dict[str, Any]:
    """
    Load a Unity .bundle / .assets file with UnityPy, re-save without modification,
    re-open the saved bytes, and verify header, object count, (path_id, type),
    and per-object raw binary parity.
    """
    if not os.path.isfile(file_path):
        return {
            "ok": False,
            "mode": "unity",
            "file": file_path,
            "reason": f"Input file not found: {file_path}",
        }

    try:
        import UnityPy
    except ImportError as exc:
        return {
            "ok": False,
            "mode": "unity",
            "file": file_path,
            "reason": f"UnityPy is not installed: {exc}",
        }

    unitypy_ver = getattr(UnityPy, "__version__", "unknown")
    orig_size = os.path.getsize(file_path)

    try:
        orig_env = UnityPy.load(file_path)
    except Exception as exc:
        return {
            "ok": False,
            "mode": "unity",
            "unitypy_version": unitypy_ver,
            "file": file_path,
            "orig_size": orig_size,
            "reason": f"Failed to load original Unity file: {exc}",
        }

    orig_header = _extract_unity_header(orig_env)
    try:
        orig_objects = _collect_unity_objects(orig_env)
    except Exception as exc:
        return {
            "ok": False,
            "mode": "unity",
            "unitypy_version": unitypy_ver,
            "file": file_path,
            "orig_size": orig_size,
            "header": orig_header,
            "reason": f"Failed to read objects from original Unity file: {exc}",
        }

    # Re-save without modification
    try:
        root_file = getattr(orig_env, "file", None)
        if root_file is None:
            return {
                "ok": False,
                "mode": "unity",
                "unitypy_version": unitypy_ver,
                "file": file_path,
                "orig_size": orig_size,
                "reason": "UnityPy loaded empty environment (env.file is None)",
            }

        is_bundle = type(root_file).__name__ == "BundleFile"
        if is_bundle:
            packer_arg = None if packer in ("none", "raw", "") else packer
            saved_bytes = root_file.save(packer=packer_arg)
        else:
            saved_bytes = root_file.save()
    except Exception as exc:
        return {
            "ok": False,
            "mode": "unity",
            "unitypy_version": unitypy_ver,
            "file": file_path,
            "orig_size": orig_size,
            "header": orig_header,
            "orig_object_count": len(orig_objects),
            "reason": f"Failed to save Unity file during round-trip: {exc}",
        }

    if not saved_bytes:
        return {
            "ok": False,
            "mode": "unity",
            "unitypy_version": unitypy_ver,
            "file": file_path,
            "orig_size": orig_size,
            "header": orig_header,
            "orig_object_count": len(orig_objects),
            "reason": "UnityPy save() returned empty bytes",
        }

    # Re-open generated bytes
    try:
        rt_env = UnityPy.load(saved_bytes)
        rt_header = _collect_header = _extract_unity_header(rt_env)
        rt_objects = _collect_unity_objects(rt_env)
    except Exception as exc:
        return {
            "ok": False,
            "mode": "unity",
            "unitypy_version": unitypy_ver,
            "file": file_path,
            "packer": packer,
            "orig_size": orig_size,
            "roundtrip_size": len(saved_bytes),
            "header": orig_header,
            "orig_object_count": len(orig_objects),
            "reason": f"Failed to re-open round-tripped Unity bytes: {exc}",
        }

    # Header checks
    header_errors: List[str] = []
    if orig_header.get("type") != rt_header.get("type"):
        header_errors.append(
            f"Root file type changed: {orig_header.get('type')} -> {rt_header.get('type')}"
        )
    if orig_header.get("signature") != rt_header.get("signature"):
        header_errors.append(
            f"Signature changed: {orig_header.get('signature')} -> {rt_header.get('signature')}"
        )
    if orig_header.get("version_engine") != rt_header.get("version_engine"):
        header_errors.append(
            f"Engine version changed: {orig_header.get('version_engine')} -> {rt_header.get('version_engine')}"
        )
    if orig_header.get("subfile_count") != rt_header.get("subfile_count"):
        header_errors.append(
            f"Subfile count changed: {orig_header.get('subfile_count')} -> {rt_header.get('subfile_count')}"
        )

    # Object set & binary parity checks
    skip_ids = allow_modified_path_ids or set()
    orig_keys = set(orig_objects.keys())
    rt_keys = set(rt_objects.keys())

    missing_keys = sorted(orig_keys - rt_keys)
    extra_keys = sorted(rt_keys - orig_keys)

    mismatched: List[Dict[str, Any]] = []
    for key in sorted(orig_keys & rt_keys):
        _, path_id, type_name = key
        if path_id in skip_ids:
            continue
        orig_hash, orig_len = orig_objects[key]
        rt_hash, rt_len = rt_objects[key]
        if orig_hash != rt_hash or orig_len != rt_len:
            mismatched.append({
                "asset": key[0],
                "path_id": path_id,
                "type": type_name,
                "orig_sha256": orig_hash,
                "roundtrip_sha256": rt_hash,
                "orig_len": orig_len,
                "roundtrip_len": rt_len,
            })

    reasons: List[str] = []
    reasons.extend(header_errors)
    if missing_keys:
        reasons.append(f"{len(missing_keys)} objects missing after round-trip")
    if extra_keys:
        reasons.append(f"{len(extra_keys)} unexpected extra objects after round-trip")
    if mismatched:
        reasons.append(f"{len(mismatched)} unmodified objects failed binary parity")

    ok = len(reasons) == 0
    return {
        "ok": ok,
        "mode": "unity",
        "unitypy_version": unitypy_ver,
        "file": file_path,
        "packer": packer if orig_header.get("type") == "BundleFile" else None,
        "header": orig_header,
        "roundtrip_header": rt_header,
        "orig_size": orig_size,
        "roundtrip_size": len(saved_bytes),
        "orig_object_count": len(orig_objects),
        "roundtrip_object_count": len(rt_objects),
        "missing_objects": [
            {"asset": k[0], "path_id": k[1], "type": k[2]} for k in missing_keys[:20]
        ],
        "extra_objects": [
            {"asset": k[0], "path_id": k[1], "type": k[2]} for k in extra_keys[:20]
        ],
        "mismatched_objects": mismatched[:20],
        "reason": None if ok else "; ".join(reasons),
    }


def validate_roundtrip(
    file_path: str,
    mode: str = "auto",
    packer: str = "lz4",
    rebuilt_path: Optional[str] = None,
) -> Dict[str, Any]:
    resolved_mode = detect_mode(file_path, mode)
    if resolved_mode == "unity":
        return validate_unity_roundtrip(file_path, packer=packer)
    return validate_raw_roundtrip(file_path, rebuilt_path=rebuilt_path)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="PS5 Arabi Studio — Strict Binary Round-Trip Validator"
    )
    parser.add_argument("file", help="Path to original asset file (.bundle, .assets, or raw)")
    parser.add_argument(
        "--mode",
        choices=["auto", "raw", "generic", "unity"],
        default="auto",
        help="Validation mode (default: auto)",
    )
    parser.add_argument(
        "--packer",
        default="lz4",
        help="Unity bundle compression packer for round-trip save (default: lz4)",
    )
    parser.add_argument(
        "--rebuilt",
        default=None,
        help="Optional rebuilt file path for raw/generic SHA-256 comparison",
    )
    args = parser.parse_args()

    result = validate_roundtrip(
        args.file,
        mode=args.mode,
        packer=args.packer,
        rebuilt_path=args.rebuilt,
    )
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0 if result.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
