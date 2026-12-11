#!/usr/bin/env python3
"""Control script in Codespaces to dispatch translation jobs to Kaggle GPU via Google Drive."""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
KERNEL_DIR = REPO_ROOT / "studio" / "kaggle_translator"
KERNEL_SLUG = "yasserps5/ps5-arabi-translate-worker"
GDRIVE_SYNC = REPO_ROOT / "studio" / "gdrive_sync.py"

SELFTEST_ENTRIES = [
    {"id": "st_01", "text": "Press [BTN] to open the main menu."},
    {"id": "st_02", "text": "You found {0} gold coins and %d health potions!"},
    {"id": "st_03", "text": "<color=#FF0000>Warning:</color> Low health! Seek cover immediately."},
    {"id": "st_04", "text": "Mission %s completed.\\nReward: {0} XP"},
    {"id": "st_05", "text": "~r~Wanted Level~s~ increased to %d stars."},
    {"id": "st_06", "text": "Save data for {player_name} is ready."},
    {"id": "st_07", "text": "Hold ~INPUT_ATTACK~ to perform a heavy strike."},
    {"id": "st_08", "text": "Remaining time: %d minutes and %d seconds."},
    {"id": "st_09", "text": "Equip <color=#00FF00>Shadow Blade</color> (+{0} Attack)?"},
    {"id": "st_10", "text": "Loading area %s... Please do not turn off your PS5."},
]


def run_cmd(cmd: list[str], capture: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, check=True, text=True, capture_output=capture)


def upload_job(job_data: dict) -> None:
    with tempfile.TemporaryDirectory(prefix="kaggle_job_") as tmpdir:
        job_file = Path(tmpdir) / "translate_job.json"
        job_file.write_text(json.dumps(job_data, ensure_ascii=False, indent=2), encoding="utf-8")
        run_cmd([sys.executable, str(GDRIVE_SYNC), "upload", str(job_file), "inbox/translate_job.json"])


def push_and_wait(poll_interval: int = 15, timeout_seconds: int = 1800) -> str:
    print(f"Pushing kernel {KERNEL_SLUG} to Kaggle...")
    run_cmd(["kaggle", "kernels", "push", "-p", str(KERNEL_DIR)])

    deadline = time.time() + timeout_seconds
    last_status = ""
    while time.time() < deadline:
        res = run_cmd(["kaggle", "kernels", "status", KERNEL_SLUG], capture=True)
        out = res.stdout.strip()
        if out != last_status:
            print(f"[Kaggle Status] {out}")
            last_status = out
        lower = out.lower()
        if "complete" in lower:
            return "complete"
        if "error" in lower or "cancel" in lower:
            raise RuntimeError(f"Kaggle kernel failed: {out}")
        time.sleep(poll_interval)

    raise TimeoutError(f"Timed out waiting for {KERNEL_SLUG} after {timeout_seconds}s")


def main() -> int:
    parser = argparse.ArgumentParser(description="Dispatch translation jobs to Kaggle GPU")
    parser.add_argument("--selftest", action="store_true", help="Run 10-sentence GPU selftest")
    parser.add_argument("--model-mode", choices=("qwen7b", "nllb"), default="qwen7b", help="Translation model mode")
    parser.add_argument("--job-file", default=None, help="Path to local translate_job.json")
    parser.add_argument("--out-file", default=None, help="Local path to save downloaded result JSON")
    parser.add_argument("--poll-interval", type=int, default=15, help="Status poll interval in seconds")
    args = parser.parse_args()

    if args.selftest:
        job_data = {
            "job_id": "kaggle_selftest",
            "mode": "selftest",
            "model_mode": args.model_mode,
            "checkpoint_every": 500,
            "glossary": {"PS5": "PS5", "Shadow Blade": "نصل الظل"},
            "entries": SELFTEST_ENTRIES,
        }
        remote_out = "outbox/kaggle_selftest_ar.json"
        local_out = Path(args.out_file) if args.out_file else (REPO_ROOT / "workspace" / "kaggle_selftest_ar.json")
    elif args.job_file:
        job_path = Path(args.job_file).resolve()
        job_data = json.loads(job_path.read_text(encoding="utf-8"))
        job_id = job_data.get("job_id", "job")
        remote_out = f"outbox/{job_id}_ar.json"
        local_out = Path(args.out_file) if args.out_file else (REPO_ROOT / "workspace" / f"{job_id}_ar.json")
    else:
        parser.error("Either --selftest or --job-file must be specified.")
        return 2

    upload_job(job_data)
    push_and_wait(poll_interval=args.poll_interval)
    run_cmd([sys.executable, str(GDRIVE_SYNC), "download", remote_out, str(local_out)])
    print(f"DISPATCH_OK: {local_out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
