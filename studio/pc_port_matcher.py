#!/usr/bin/env python3
"""Smart PC Arabic port matcher: reuses existing PC translations and sends only the delta to Kaggle."""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

WS_RE = re.compile(r"\s+")


def normalize_text(text: str) -> str:
    return WS_RE.sub(" ", text).strip()


def load_entries(path: Path) -> list[dict[str, str]]:
    """Load entries from list[{id,text/en,ar}] or dict{id: text}."""
    data = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(data, dict) and "entries" in data:
        data = data["entries"]
    entries: list[dict[str, str]] = []
    if isinstance(data, list):
        for idx, item in enumerate(data):
            if isinstance(item, dict):
                eid = str(item.get("id", f"row_{idx}"))
                text = str(item.get("en") or item.get("text") or "")
                ar = str(item.get("ar") or "")
                entries.append({"id": eid, "text": text, "ar": ar})
    elif isinstance(data, dict):
        for k, v in data.items():
            entries.append({"id": str(k), "text": str(v), "ar": ""})
    return entries


def load_pc_port(source: str) -> tuple[dict[str, str], dict[str, str]]:
    """Load PC port translations from local path or gdrive: remote path."""
    with tempfile.TemporaryDirectory(prefix="pc_port_") as tmpdir:
        src_path = Path(source)
        if source.startswith("gdrive:") or source.startswith(("glossary/", "inbox/")):
            remote = source if source.startswith("gdrive:") else f"gdrive:PS5_Arabi_Workshop/{source}"
            local_tmp = Path(tmpdir) / "pc_port.json"
            subprocess.run(["rclone", "copyto", remote, str(local_tmp)], check=True)
            src_path = local_tmp

        raw = json.loads(src_path.read_text(encoding="utf-8"))

    by_id: dict[str, str] = {}
    by_norm_en: dict[str, str] = {}

    if isinstance(raw, dict) and "entries" in raw:
        raw = raw["entries"]

    if isinstance(raw, list):
        for item in raw:
            if not isinstance(item, dict):
                continue
            ar = str(item.get("ar") or item.get("translation") or "").strip()
            if not ar:
                continue
            if "id" in item:
                by_id[str(item["id"])] = ar
            en = str(item.get("en") or item.get("text") or "").strip()
            if en:
                by_norm_en[normalize_text(en)] = ar
    elif isinstance(raw, dict):
        for k, v in raw.items():
            if isinstance(v, dict):
                ar = str(v.get("ar") or v.get("translation") or "").strip()
                en = str(v.get("en") or v.get("text") or "").strip()
                if ar:
                    by_id[str(k)] = ar
                    if en:
                        by_norm_en[normalize_text(en)] = ar
            elif isinstance(v, str) and v.strip():
                by_id[str(k)] = v.strip()

    return by_id, by_norm_en


def main() -> int:
    parser = argparse.ArgumentParser(description="Match game strings against an existing PC Arabic port")
    parser.add_argument("--extracted", required=True, help="Path to extracted game strings JSON")
    parser.add_argument("--pc-port", required=True, help="Local path or gdrive: path to PC Arabic port JSON")
    parser.add_argument("--out-dir", required=True, help="Output directory for matched and delta files")
    parser.add_argument("--job-id", default="game_delta", help="Job ID for remaining Kaggle translation job")
    args = parser.parse_args()

    extracted = load_entries(Path(args.extracted))
    by_id, by_norm_en = load_pc_port(args.pc_port)

    matched: list[dict[str, str]] = []
    remaining: list[dict[str, str]] = []

    for item in extracted:
        eid = item["id"]
        en = item["text"]
        ar = by_id.get(eid) or by_norm_en.get(normalize_text(en))
        if ar:
            matched.append({"id": eid, "en": en, "ar": ar, "source": "pc_port"})
        else:
            remaining.append({"id": eid, "text": en})

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    matched_path = out_dir / "matched_ar.json"
    delta_path = out_dir / "remaining_translate_job.json"

    matched_path.write_text(json.dumps({"matched": matched}, ensure_ascii=False, indent=2), encoding="utf-8")
    delta_payload = {
        "job_id": args.job_id,
        "mode": "translate",
        "model_mode": "qwen7b",
        "checkpoint_every": 500,
        "glossary": {},
        "entries": remaining,
    }
    delta_path.write_text(json.dumps(delta_payload, ensure_ascii=False, indent=2), encoding="utf-8")

    print(
        f"PC_MATCH_OK: total={len(extracted)} matched={len(matched)} remaining_for_kaggle={len(remaining)} "
        f"out={out_dir}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
