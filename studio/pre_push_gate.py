#!/usr/bin/env python3
"""
PS5 Arabi Studio — Mandatory Pre-Push Gate & Post-Run AFR Verifier (`studio/pre_push_gate.py`)

100% game-agnostic across all PS4/PS5 titles (no Title IDs, game names, or fixed paths):
  1. Immutable raw original backups OUTSIDE `/tmp` under `hub_games/<TID>/raw/`
     with SHA-256 tracking in `hub_games/<TID>/raw_manifest.json`.
  2. Exact raw-rollback passthrough: if the file being pushed matches the SHA-256 of
     `hub_games/<TID>/raw/<rel_dest>`, bypass patch/text checks (still enforces `quarantined`
     and `hub_build`) so crash isolation rollbacks always succeed cleanly.
  3. Mandatory structural validation via `studio/roundtrip_validator.py`:
       - Unity assets: header parity, object-set parity vs original, strict `.resS` bounds
         for all textures, and 256-byte alignment for modified/upgraded textures.
       - JSON files (e.g., `catalog.json`): valid UTF-8 JSON syntax check.
  4. Mandatory text validation via `studio/arabi_validator.py` ONLY when a text pair
     (`orig_text_path`, `translated_text_path`) is supplied or `require_text_validation=True`
     (so pure font bundles and `catalog.json` pushes are never blocked).
  5. Pre-push PS5 health gate via `AFR_PROBE`: refuses push if `quarantined == True` or
     if `hub_build < MIN_HUB_BUILD` (configurable via `ARABI_MIN_HUB_BUILD`, default `116`).
  6. Post-run verifier (`verify_post_run`): reads `AFR_PROBE` after game launch and confirms
     `open_hits > 0` for every pushed file recorded in `hub_games/<TID>/pushed_manifest.json`.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

ROOT = Path(__file__).resolve().parents[1]
STUDIO_DIR = Path(__file__).resolve().parent
if str(STUDIO_DIR) not in sys.path:
    sys.path.insert(0, str(STUDIO_DIR))

import arabi_validator  # noqa: E402
import roundtrip_validator  # noqa: E402

HUB_GAMES_DIR = ROOT / "hub_games"
DEFAULT_MIN_HUB_BUILD = int(os.environ.get("ARABI_MIN_HUB_BUILD", "116") or "116")


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _normalize_rel(rel_dest: str) -> str:
    clean = str(rel_dest or "").replace("\\", "/").lstrip("/")
    # Guard against path traversal
    parts = [p for p in clean.split("/") if p and p != "."]
    if any(p == ".." for p in parts):
        raise ValueError(f"Invalid relative path (traversal blocked): {rel_dest}")
    return "/".join(parts)


def _game_dir(title_id: str, hub_games_root: Optional[Path] = None) -> Path:
    tid = str(title_id or "").strip()
    if not tid or "/" in tid or "\\" in tid or ".." in tid:
        raise ValueError(f"Invalid title_id: {title_id!r}")
    root = hub_games_root or HUB_GAMES_DIR
    return root / tid


def _load_json(path: Path, default: Any) -> Any:
    if not path.is_file():
        return default
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except Exception:
        return default


def _save_json_atomic(path: Path, payload: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    tmp.replace(path)


def ensure_raw_backup(
    title_id: str,
    rel_dest: str,
    raw_source_path: Optional[str] = None,
    hub_games_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """
    Ensure an immutable original raw backup exists under `hub_games/<TID>/raw/<rel_dest>`.
    Refuses to silently overwrite an existing backup with different SHA-256 bytes.
    """
    norm_rel = _normalize_rel(rel_dest)
    gdir = _game_dir(title_id, hub_games_root)
    backup_path = gdir / "raw" / norm_rel
    manifest_path = gdir / "raw_manifest.json"
    manifest = _load_json(manifest_path, {"title_id": title_id, "files": {}})
    files_map = manifest.setdefault("files", {})

    if backup_path.is_file():
        existing_sha = _sha256_file(backup_path)
        if raw_source_path:
            src = Path(raw_source_path)
            if not src.is_file():
                raise FileNotFoundError(f"raw_source_path not found: {raw_source_path}")
            src_sha = _sha256_file(src)
            if src_sha != existing_sha:
                raise RuntimeError(
                    f"Immutable raw backup mismatch for {norm_rel}: "
                    f"existing={existing_sha[:12]} vs new={src_sha[:12]}"
                )
        if norm_rel not in files_map:
            files_map[norm_rel] = {
                "sha256": existing_sha,
                "size": backup_path.stat().st_size,
                "path": str(backup_path),
                "recorded_at": int(time.time()),
            }
            _save_json_atomic(manifest_path, manifest)
        return {
            "exists": True,
            "path": str(backup_path),
            "sha256": existing_sha,
            "size": backup_path.stat().st_size,
            "created": False,
        }

    if raw_source_path:
        src = Path(raw_source_path)
        if not src.is_file():
            raise FileNotFoundError(f"raw_source_path not found: {raw_source_path}")
        if str(src.resolve()).startswith("/tmp/"):
            # We still copy it permanently OUTSIDE /tmp into hub_games/<TID>/raw/
            pass
        backup_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, backup_path)
        sha = _sha256_file(backup_path)
        files_map[norm_rel] = {
            "sha256": sha,
            "size": backup_path.stat().st_size,
            "path": str(backup_path),
            "recorded_at": int(time.time()),
        }
        _save_json_atomic(manifest_path, manifest)
        return {
            "exists": True,
            "path": str(backup_path),
            "sha256": sha,
            "size": backup_path.stat().st_size,
            "created": True,
        }

    return {"exists": False, "path": str(backup_path), "sha256": "", "size": 0, "created": False}


def record_pushed_file(
    title_id: str,
    rel_dest: str,
    local_file: str,
    *,
    sha256: str = "",
    bytes_sent: int = 0,
    target: str = "backport",
    is_raw_rollback: bool = False,
    hub_games_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """Record a pushed file in `hub_games/<TID>/pushed_manifest.json` for post-run AFR verification."""
    norm_rel = _normalize_rel(rel_dest)
    gdir = _game_dir(title_id, hub_games_root)
    manifest_path = gdir / "pushed_manifest.json"
    manifest = _load_json(manifest_path, {"title_id": title_id, "files": {}})
    files_map = manifest.setdefault("files", {})
    lf = Path(local_file)
    entry = {
        "rel_dest": norm_rel,
        "local_file": str(lf),
        "sha256": sha256 or (_sha256_file(lf) if lf.is_file() else ""),
        "bytes": int(bytes_sent or (lf.stat().st_size if lf.is_file() else 0)),
        "target": target,
        "is_raw_rollback": bool(is_raw_rollback),
        "pushed_at": int(time.time()),
    }
    files_map[norm_rel] = entry
    _save_json_atomic(manifest_path, manifest)
    return entry


def check_probe_health(
    bridge: Any,
    title_id: str,
    min_hub_build: Optional[int] = None,
) -> Dict[str, Any]:
    """
    Query `AFR_PROBE` on the connected PS5 and block push if `quarantined == True`
    or `hub_build < min_hub_build`.
    """
    req_build = DEFAULT_MIN_HUB_BUILD if min_hub_build is None else int(min_hub_build)
    if bridge is None or not getattr(bridge, "connected", False):
        return {
            "ok": True,
            "checked": False,
            "warning": "PS5 bridge not connected during pre-push probe check",
        }
    try:
        probe = bridge.afr_probe(title_id)
    except Exception as exc:
        return {
            "ok": True,
            "checked": False,
            "warning": f"AFR_PROBE unavailable: {exc}",
        }

    afr = probe.get("afr_status") if isinstance(probe.get("afr_status"), dict) else probe
    quarantined = bool(afr.get("quarantined", probe.get("quarantined", False)))
    wd_diag = str(afr.get("wd_diag") or probe.get("wd_diag") or "")
    last_error = str(afr.get("last_error") or probe.get("last_error") or "")
    hub_build = int(probe.get("hub_build") or getattr(bridge, "hub_build", 0) or 0)
    errors: List[str] = []

    if quarantined:
        errors.append(f"AFR is QUARANTINED for {title_id}: {wd_diag or 'clear watchdog before pushing'}")
    if req_build > 0 and hub_build > 0 and hub_build < req_build:
        errors.append(f"Connected arabi_hub build #{hub_build} is older than required minimum #{req_build}")

    return {
        "ok": len(errors) == 0,
        "checked": True,
        "quarantined": quarantined,
        "wd_diag": wd_diag,
        "last_error": last_error,
        "hub_build": hub_build,
        "min_hub_build": req_build,
        "errors": errors,
    }


def run_pre_push_gate(
    title_id: str,
    local_file: str,
    rel_dest: str,
    *,
    bridge: Any = None,
    orig_raw_path: Optional[str] = None,
    orig_text_path: Optional[str] = None,
    translated_text_path: Optional[str] = None,
    engine_profile: str = "unity_tmp",
    rtl_mode: str = "",
    max_line_width: float = 0.0,
    require_text_validation: bool = False,
    allow_cspace_tag: bool = False,
    min_hub_build: Optional[int] = None,
    hub_games_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """
    Execute all mandatory pre-push checks before allowing any file to be pushed to PS5.
    Returns structured dict with `ok: bool`, `errors: list[str]`, `warnings: list[str]`,
    and detailed sub-check results.
    """
    errors: List[str] = []
    warnings: List[str] = []
    norm_rel = _normalize_rel(rel_dest)
    lf = Path(local_file)
    if not lf.is_file():
        return {"ok": False, "errors": [f"Local file not found: {local_file}"], "warnings": []}
    if lf.stat().st_size == 0:
        return {"ok": False, "errors": [f"Refusing to push empty 0-byte file: {local_file}"], "warnings": []}

    local_sha = _sha256_file(lf)

    # 1) Immutable raw backup check (permanent under hub_games/<TID>/raw/)
    try:
        raw_info = ensure_raw_backup(
            title_id,
            norm_rel,
            raw_source_path=orig_raw_path,
            hub_games_root=hub_games_root,
        )
    except Exception as exc:
        return {"ok": False, "errors": [f"RAW_BACKUP_ERROR: {exc}"], "warnings": warnings}

    if not raw_info["exists"]:
        warnings.append(
            f"No permanent raw backup found yet at {raw_info['path']}; "
            "pass orig_raw_path or pull raw original into hub_games/<TID>/raw/ before editing."
        )

    is_raw_rollback = bool(raw_info["exists"] and local_sha == raw_info["sha256"])

    # 2) Structural validation (skipped ONLY when pushing exact raw rollback copy)
    struct_res: Dict[str, Any] = {"checked": False, "ok": True}
    if is_raw_rollback:
        struct_res = {"checked": False, "ok": True, "skipped_reason": "exact_raw_rollback"}
    else:
        detected_mode = roundtrip_validator.detect_mode(str(lf), "auto")
        if detected_mode == "unity":
            if raw_info["exists"]:
                rt = roundtrip_validator.validate_unity_patched(raw_info["path"], str(lf))
            else:
                try:
                    import UnityPy
                    env = UnityPy.load(str(lf))
                    ress = roundtrip_validator.validate_unity_ress_integrity(env, orig_env=None)
                    rt = {
                        "ok": ress["ok"],
                        "mode": "unity_ress_bounds",
                        "ress": ress,
                        "reason": None if ress["ok"] else "; ".join(ress["ress_errors"]),
                    }
                except Exception as exc:
                    rt = {"ok": False, "mode": "unity_load", "reason": f"Failed to open Unity file: {exc}"}
            struct_res = {"checked": True, **rt}
            if not rt.get("ok"):
                errors.append(f"ROUNDTRIP_VALIDATION_FAILED: {rt.get('reason')}")
        elif norm_rel.lower().endswith(".json"):
            try:
                json.loads(lf.read_text(encoding="utf-8-sig"))
                struct_res = {"checked": True, "mode": "json", "ok": True}
            except Exception as exc:
                struct_res = {"checked": True, "mode": "json", "ok": False, "reason": str(exc)}
                errors.append(f"JSON_VALIDATION_FAILED: {exc}")

    # 3) Text validation (mandatory when text pair supplied OR explicitly requested)
    text_res: Dict[str, Any] = {"checked": False, "ok": True}
    if not is_raw_rollback:
        if orig_text_path and translated_text_path:
            try:
                orig_map = arabi_validator.load_kv(orig_text_path)
                ar_map = arabi_validator.load_kv(translated_text_path)
                v_ok, _cleaned, v_errs = arabi_validator.validate_pair(
                    orig_map,
                    ar_map,
                    engine_profile=engine_profile,
                    allow_cspace_tag=allow_cspace_tag,
                    rtl_mode=rtl_mode,
                    max_line_width=max_line_width,
                )
                text_res = {
                    "checked": True,
                    "ok": v_ok,
                    "engine_profile": engine_profile,
                    "rtl_mode": rtl_mode,
                    "max_line_width": max_line_width,
                    "error_count": len(v_errs),
                    "errors": v_errs[:20],
                }
                if not v_ok:
                    errors.append(
                        f"ARABI_VALIDATOR_FAILED ({len(v_errs)} errors): " + "; ".join(v_errs[:5])
                    )
            except Exception as exc:
                text_res = {"checked": True, "ok": False, "error": str(exc)}
                errors.append(f"ARABI_VALIDATOR_ERROR: {exc}")
        elif require_text_validation:
            errors.append(
                "ARABI_VALIDATOR_REQUIRED: orig_text_path and translated_text_path are required for text pushes."
            )

    # 4) PS5 AFR health gate (quarantined & hub_build) — ALWAYS enforced even for rollback!
    probe_res = check_probe_health(bridge, title_id, min_hub_build=min_hub_build)
    if not probe_res.get("ok"):
        errors.extend(probe_res.get("errors") or [])
    elif probe_res.get("warning"):
        warnings.append(str(probe_res["warning"]))

    return {
        "ok": len(errors) == 0,
        "title_id": title_id,
        "rel_dest": norm_rel,
        "local_file": str(lf),
        "local_sha256": local_sha,
        "is_raw_rollback": is_raw_rollback,
        "raw_backup": raw_info,
        "structural_check": struct_res,
        "text_check": text_res,
        "probe_check": probe_res,
        "errors": errors,
        "warnings": warnings,
    }


def _match_probe_file(rel_dest: str, probe_files: List[Dict[str, Any]]) -> Optional[Dict[str, Any]]:
    norm_rel = _normalize_rel(rel_dest).lower()
    base = os.path.basename(norm_rel)
    best = None
    for pf in probe_files:
        p = str(pf.get("path") or "").replace("\\", "/").lower().lstrip("/")
        if p == norm_rel or p.endswith("/" + norm_rel):
            return pf
        if os.path.basename(p) == base and best is None:
            best = pf
    return best


def verify_post_run(
    title_id: str,
    bridge: Any,
    expected_files: Optional[List[str]] = None,
    hub_games_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """
    Post-launch verification: reads `AFR_PROBE` and confirms `open_hits > 0`
    for every pushed file in `hub_games/<TID>/pushed_manifest.json` (or `expected_files`).
    """
    gdir = _game_dir(title_id, hub_games_root)
    if expected_files is None:
        manifest = _load_json(gdir / "pushed_manifest.json", {"files": {}})
        expected_files = [
            rel
            for rel, meta in (manifest.get("files") or {}).items()
            if not meta.get("is_raw_rollback")
        ]

    probe = bridge.afr_probe(title_id)
    afr = probe.get("afr_status") if isinstance(probe.get("afr_status"), dict) else probe
    probe_files = afr.get("files") if isinstance(afr.get("files"), list) else (probe.get("files") or [])
    quarantined = bool(afr.get("quarantined", probe.get("quarantined", False)))
    wd_diag = str(afr.get("wd_diag") or probe.get("wd_diag") or "")
    last_error = str(afr.get("last_error") or probe.get("last_error") or "")
    trace_tail = str(afr.get("trace_tail") or probe.get("trace_tail") or "")
    prev_trace_tail = str(afr.get("prev_trace_tail") or probe.get("prev_trace_tail") or "")

    results: List[Dict[str, Any]] = []
    all_ok = not quarantined and len(expected_files) > 0

    for rel in expected_files:
        match = _match_probe_file(rel, probe_files)
        if match is None:
            results.append({
                "rel_dest": rel,
                "status": "missing_in_probe",
                "open_hits": 0,
                "stat_hits": 0,
                "hits": 0,
            })
            all_ok = False
        else:
            oh = int(match.get("open_hits", 0) or 0)
            sh = int(match.get("stat_hits", 0) or 0)
            th = int(match.get("hits", 0) or 0)
            ok_file = oh > 0
            if not ok_file:
                all_ok = False
            results.append({
                "rel_dest": rel,
                "matched_path": match.get("path", ""),
                "status": "ok" if ok_file else "not_opened",
                "open_hits": oh,
                "stat_hits": sh,
                "hits": th,
            })

    return {
        "ok": all_ok,
        "title_id": title_id,
        "probe_title_id": probe.get("title_id", ""),
        "pid": probe.get("pid", 0),
        "hub_build": probe.get("hub_build", 0),
        "quarantined": quarantined,
        "wd_diag": wd_diag,
        "last_error": last_error,
        "checked_count": len(results),
        "opened_count": sum(1 for r in results if r["open_hits"] > 0),
        "files": results,
        "trace_tail": trace_tail,
        "prev_trace_tail": prev_trace_tail,
    }
