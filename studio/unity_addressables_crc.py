#!/usr/bin/env python3
"""
PS5 Arabi Studio — Universal Unity Addressables `catalog.json` CRC Inspector & Patcher
(`studio/unity_addressables_crc.py`)

100% generic across all Unity Addressables games:
  - Decodes `m_ExtraDataString` and `m_EntryDataString` from `catalog.json`.
  - Inspects `AssetBundleRequestOptions` payloads for `m_Crc != 0` and
    `m_UseCrcForCachedBundles == true`.
  - Patches `m_Crc` -> `0` and `m_UseCrcForCachedBundles` -> `false` for either
    specific modified bundle names (`--bundles`) or all entries (`--all`), while
    recomputing shifted `dataIndex` offsets in `m_EntryDataString` so every
    subsequent Addressables entry remains 100% valid.
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import struct
import sys
from typing import Any, Dict, List, Optional, Tuple


OBJ_TYPE_JSON = 7


def _parse_extra_records(extra_bytes: bytes) -> List[Dict[str, Any]]:
    """
    Sequentially parse `m_ExtraDataString` binary records.
    Supports Unity Addressables SerializationUtilities object encoding.
    """
    records: List[Dict[str, Any]] = []
    off = 0
    total = len(extra_bytes)
    while off < total:
        rec_off = off
        tag = extra_bytes[off]
        off += 1

        if tag == OBJ_TYPE_JSON:
            if off >= total:
                raise ValueError(f"Truncated JsonObject asm_len at offset {rec_off}")
            asm_len = extra_bytes[off]
            off += 1
            asm_bytes = extra_bytes[off : off + asm_len]
            off += asm_len

            if off >= total:
                raise ValueError(f"Truncated JsonObject cls_len at offset {rec_off}")
            cls_len = extra_bytes[off]
            off += 1
            cls_bytes = extra_bytes[off : off + cls_len]
            off += cls_len

            if off + 4 > total:
                raise ValueError(f"Truncated JsonObject payload length at offset {rec_off}")
            (j_len,) = struct.unpack_from("<I", extra_bytes, off)
            off += 4
            j_bytes = extra_bytes[off : off + j_len]
            off += j_len

            cls_name = cls_bytes.decode("utf-8", errors="replace")
            json_text = j_bytes.decode("utf-16le", errors="replace")
            try:
                json_obj = json.loads(json_text)
            except json.JSONDecodeError:
                json_obj = None

            records.append({
                "orig_offset": rec_off,
                "tag": tag,
                "asm_bytes": asm_bytes,
                "cls_bytes": cls_bytes,
                "cls_name": cls_name,
                "raw_payload": extra_bytes[rec_off:off],
                "json_obj": json_obj,
            })
        else:
            # Fallback: preserve opaque trailing tail if an unknown serialization tag appears
            records.append({
                "orig_offset": rec_off,
                "tag": tag,
                "cls_name": f"UnknownTag({tag})",
                "raw_payload": extra_bytes[rec_off:],
                "json_obj": None,
            })
            break

    return records


def _serialize_json_record(rec: Dict[str, Any], json_obj: Dict[str, Any]) -> bytes:
    j_str = json.dumps(json_obj, ensure_ascii=False, separators=(",", ":"))
    j_bytes = j_str.encode("utf-16le")
    asm_bytes = rec["asm_bytes"]
    cls_bytes = rec["cls_bytes"]
    return (
        bytes([OBJ_TYPE_JSON, len(asm_bytes)])
        + asm_bytes
        + bytes([len(cls_bytes)])
        + cls_bytes
        + struct.pack("<I", len(j_bytes))
        + j_bytes
    )


def _map_extra_offset_to_internal_ids(cat: Dict[str, Any]) -> Dict[int, List[str]]:
    iids = cat.get("m_InternalIds") or []
    ent_b64 = cat.get("m_EntryDataString") or ""
    if not ent_b64:
        return {}
    ent_b = base64.b64decode(ent_b64)
    if len(ent_b) < 4:
        return {}
    (cnt,) = struct.unpack_from("<I", ent_b, 0)
    mapping: Dict[int, List[str]] = {}
    for i in range(cnt):
        pos = 4 + i * 28
        if pos + 28 > len(ent_b):
            break
        iid_idx, _prov, _dep, _dhash, data_idx, _pk, _rt = struct.unpack_from("<7i", ent_b, pos)
        if data_idx >= 0 and 0 <= iid_idx < len(iids):
            mapping.setdefault(data_idx, []).append(iids[iid_idx])
    return mapping


def inspect_catalog(catalog_path: str) -> Dict[str, Any]:
    with open(catalog_path, "r", encoding="utf-8") as f:
        cat = json.load(f)

    ed_b64 = cat.get("m_ExtraDataString") or ""
    extra_bytes = base64.b64decode(ed_b64) if ed_b64 else b""
    records = _parse_extra_records(extra_bytes)
    off_to_iids = _map_extra_offset_to_internal_ids(cat)

    bundle_opts: List[Dict[str, Any]] = []
    nonzero_crc: List[Dict[str, Any]] = []
    use_crc_entries: List[Dict[str, Any]] = []

    for rec in records:
        obj = rec.get("json_obj")
        if not isinstance(obj, dict):
            continue
        if "AssetBundleRequestOptions" not in rec.get("cls_name", "") and "m_Crc" not in obj:
            continue

        crc = int(obj.get("m_Crc", 0) or 0)
        use_crc = bool(obj.get("m_UseCrcForCachedBundles", False))
        iids = off_to_iids.get(rec["orig_offset"], [])
        entry_info = {
            "offset": rec["orig_offset"],
            "bundle_name": obj.get("m_BundleName", ""),
            "internal_ids": iids,
            "m_Crc": crc,
            "m_UseCrcForCachedBundles": use_crc,
            "m_BundleSize": obj.get("m_BundleSize", 0),
        }
        bundle_opts.append(entry_info)
        if crc != 0:
            nonzero_crc.append(entry_info)
        if use_crc:
            use_crc_entries.append(entry_info)

    return {
        "ok": True,
        "catalog": catalog_path,
        "extra_bytes_len": len(extra_bytes),
        "total_extra_records": len(records),
        "asset_bundle_options_count": len(bundle_opts),
        "nonzero_crc_count": len(nonzero_crc),
        "use_crc_for_cached_bundles_count": len(use_crc_entries),
        "has_nonzero_crc": len(nonzero_crc) > 0,
        "nonzero_crc_entries": nonzero_crc,
        "use_crc_entries": use_crc_entries,
    }


def _matches_target(
    entry_iids: List[str],
    bundle_name: str,
    target_tokens: List[str],
) -> bool:
    if not target_tokens:
        return True
    candidates = [bundle_name.lower()] + [iid.lower() for iid in entry_iids] + [
        os.path.basename(iid).lower() for iid in entry_iids
    ]
    for tok in target_tokens:
        t = tok.strip().lower()
        if not t:
            continue
        for c in candidates:
            if t == c or t in c:
                return True
    return False


def patch_catalog(
    catalog_path: str,
    out_path: Optional[str] = None,
    bundles: Optional[List[str]] = None,
    patch_all: bool = False,
) -> Dict[str, Any]:
    with open(catalog_path, "r", encoding="utf-8") as f:
        cat = json.load(f)

    ed_b64 = cat.get("m_ExtraDataString") or ""
    extra_bytes = base64.b64decode(ed_b64) if ed_b64 else b""
    records = _parse_extra_records(extra_bytes)
    off_to_iids = _map_extra_offset_to_internal_ids(cat)

    target_tokens = [] if patch_all else [b for b in (bundles or []) if b.strip()]
    use_all = patch_all or not target_tokens

    new_extra = bytearray()
    offset_remap: Dict[int, int] = {}
    patched_entries: List[Dict[str, Any]] = []

    for rec in records:
        old_off = rec["orig_offset"]
        new_off = len(new_extra)
        offset_remap[old_off] = new_off

        obj = rec.get("json_obj")
        is_bundle_opt = isinstance(obj, dict) and (
            "AssetBundleRequestOptions" in rec.get("cls_name", "") or "m_Crc" in obj
        )
        iids = off_to_iids.get(old_off, [])

        if is_bundle_opt and (use_all or _matches_target(iids, str(obj.get("m_BundleName", "")), target_tokens)):
            old_crc = int(obj.get("m_Crc", 0) or 0)
            old_use_crc = bool(obj.get("m_UseCrcForCachedBundles", False))
            if old_crc != 0 or old_use_crc:
                obj["m_Crc"] = 0
                if "m_UseCrcForCachedBundles" in obj:
                    obj["m_UseCrcForCachedBundles"] = False
                patched_entries.append({
                    "bundle_name": obj.get("m_BundleName", ""),
                    "internal_ids": iids,
                    "old_crc": old_crc,
                    "new_crc": 0,
                    "old_use_crc": old_use_crc,
                    "new_use_crc": obj.get("m_UseCrcForCachedBundles"),
                })
            new_extra.extend(_serialize_json_record(rec, obj))
        else:
            new_extra.extend(rec["raw_payload"])

    # Update dataIndex offsets in m_EntryDataString so every entry points accurately
    ent_b64 = cat.get("m_EntryDataString") or ""
    updated_entry_offsets = 0
    if ent_b64:
        ent_buf = bytearray(base64.b64decode(ent_b64))
        if len(ent_buf) >= 4:
            (cnt,) = struct.unpack_from("<I", ent_buf, 0)
            for i in range(cnt):
                pos = 4 + i * 28
                if pos + 28 > len(ent_buf):
                    break
                vals = list(struct.unpack_from("<7i", ent_buf, pos))
                old_data_idx = vals[4]
                if old_data_idx >= 0 and old_data_idx in offset_remap:
                    new_data_idx = offset_remap[old_data_idx]
                    if new_data_idx != old_data_idx:
                        vals[4] = new_data_idx
                        struct.pack_into("<7i", ent_buf, pos, *vals)
                        updated_entry_offsets += 1
        cat["m_EntryDataString"] = base64.b64encode(bytes(ent_buf)).decode("ascii")

    cat["m_ExtraDataString"] = base64.b64encode(bytes(new_extra)).decode("ascii")

    dest = out_path or catalog_path
    out_dir = os.path.dirname(os.path.abspath(dest))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    with open(dest, "w", encoding="utf-8") as f:
        json.dump(cat, f, ensure_ascii=False, separators=(",", ":"))

    # Verify re-readability and zero remaining targets
    verify = inspect_catalog(dest)
    return {
        "ok": verify["ok"],
        "mode": "patch",
        "input_catalog": catalog_path,
        "output_catalog": dest,
        "scope": "all" if use_all else target_tokens,
        "patched_count": len(patched_entries),
        "updated_entry_offsets": updated_entry_offsets,
        "patched_entries": patched_entries,
        "remaining_nonzero_crc": verify["nonzero_crc_count"],
        "remaining_use_crc_true": verify["use_crc_for_cached_bundles_count"],
    }


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Universal Unity Addressables catalog.json CRC Inspector & Patcher"
    )
    ap.add_argument("catalog", help="Path to Addressables catalog.json")
    ap.add_argument(
        "--mode",
        choices=["inspect", "patch"],
        default="inspect",
        help="Operation mode (default: inspect)",
    )
    ap.add_argument(
        "--out",
        default=None,
        help="Output path for patched catalog.json (defaults to in-place if omitted)",
    )
    ap.add_argument(
        "--bundles",
        default="",
        help="Comma-separated bundle filenames/names to zero m_Crc for (omit or use --all for all)",
    )
    ap.add_argument(
        "--all",
        action="store_true",
        help="Patch m_Crc=0 for all AssetBundleRequestOptions entries",
    )
    args = ap.parse_args()

    if args.mode == "inspect":
        res = inspect_catalog(args.catalog)
    else:
        bundle_list = [x.strip() for x in args.bundles.split(",") if x.strip()]
        res = patch_catalog(
            args.catalog,
            out_path=args.out,
            bundles=bundle_list,
            patch_all=args.all or not bundle_list,
        )

    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0 if res.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
