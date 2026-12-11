#!/usr/bin/env python3
"""Canary Gate selector: picks 40 diverse test lines (UI, tags, numbers, long lines) for TV verification."""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

UI_RE = re.compile(
    r"\b(new game|continue|options|settings|save|load|quit|exit|menu|press|inventory|map|audio|video|controls)\b",
    re.IGNORECASE,
)
TAG_RE = re.compile(r"(<[^>]+>|~[A-Za-z0-9_]+~|\[[A-Z0-9_:]+\]|\\n)")
NUM_VAR_RE = re.compile(r"(\{[^{}]+\}|%\d*\$?[sdif]|(?<!\w)\d+(?!\w))")


def load_entries(path: Path) -> list[dict[str, str]]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(data, dict) and "entries" in data:
        data = data["entries"]
    entries: list[dict[str, str]] = []
    if isinstance(data, list):
        for idx, item in enumerate(data):
            if isinstance(item, dict):
                text = str(item.get("en") or item.get("text") or "").strip()
                if text:
                    entries.append({"id": str(item.get("id", f"row_{idx}")), "text": text})
    elif isinstance(data, dict):
        for k, v in data.items():
            text = str(v).strip()
            if text:
                entries.append({"id": str(k), "text": text})
    return entries


def select_canary_lines(entries: list[dict[str, str]], target_count: int = 40) -> list[dict[str, str]]:
    """Select up to target_count diverse lines across UI, tags, numbers, and long lines."""
    selected: list[dict[str, str]] = []
    seen_ids: set[str] = set()

    def add_from(pool: list[dict[str, str]], limit: int) -> None:
        added = 0
        for item in pool:
            if len(selected) >= target_count or added >= limit:
                break
            if item["id"] not in seen_ids:
                seen_ids.add(item["id"])
                selected.append(item)
                added += 1

    ui_pool = [e for e in entries if UI_RE.search(e["text"])]
    tag_pool = [e for e in entries if TAG_RE.search(e["text"])]
    num_pool = [e for e in entries if NUM_VAR_RE.search(e["text"])]
    long_pool = sorted([e for e in entries if len(e["text"]) >= 50], key=lambda x: len(x["text"]), reverse=True)

    quarter = max(1, target_count // 4)
    add_from(ui_pool, quarter)
    add_from(tag_pool, quarter)
    add_from(num_pool, quarter)
    add_from(long_pool, quarter)
    add_from(entries, target_count - len(selected))

    return selected


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate a 40-line Canary Gate translation job")
    parser.add_argument("--extracted", required=True, help="Path to extracted game strings JSON")
    parser.add_argument("--out-job", required=True, help="Output path for canary translate_job.json")
    parser.add_argument("--job-id", default="canary_test", help="Job ID for the Canary batch")
    parser.add_argument("--count", type=int, default=40, help="Number of Canary lines (default: 40)")
    args = parser.parse_args()

    entries = load_entries(Path(args.extracted))
    canary = select_canary_lines(entries, target_count=args.count)

    payload = {
        "job_id": args.job_id,
        "mode": "translate",
        "model_mode": "qwen7b",
        "checkpoint_every": 500,
        "glossary": {},
        "entries": canary,
    }
    out_path = Path(args.out_job)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"CANARY_READY: selected={len(canary)}/{len(entries)} -> {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
