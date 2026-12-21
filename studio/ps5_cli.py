#!/usr/bin/env python3
"""
CLI helpers on PATH for Antigravity CLI (agy):
  - ps5_notify "<message>"
  - ps5_send_file <file_path> "<caption_ar>"
  - ps5_push_backport <TITLE_ID> <local_file> <rel_dest_path>
  - ps5_list_backport <TITLE_ID>
  - ps5_delete_backport <TITLE_ID> [rel_path]
  - ps5_push_pkg <local_pkg_file> [remote_filename]
  - ps5_pull_file <rel_path> <local_out_path>
  - ps5_status
"""
import json
import os
import sys
import requests

STUDIO_URL = os.environ.get("PS5_STUDIO_URL", "http://127.0.0.1:3000")
TG_TOKEN = os.environ.get("TG_BOT_TOKEN", "")
TG_CHAT_ID = os.environ.get("TG_CHAT_ID", "")


def tg_notify(text: str):
    if TG_TOKEN and TG_CHAT_ID:
        try:
            requests.post(
                f"https://api.telegram.org/bot{TG_TOKEN}/sendMessage",
                json={"chat_id": TG_CHAT_ID, "text": text, "parse_mode": "HTML"},
                timeout=15,
            )
        except Exception as e:
            print(f"[warn] Telegram notify failed: {e}", file=sys.stderr)
    # Always mirror notification to Studio Web UI log
    try:
        requests.post(f"{STUDIO_URL}/api/internal/notify", json={"message": text}, timeout=5)
    except Exception:
        pass
    print(f"[ps5_notify] {text}")


def tg_send_file(file_path: str, caption: str = ""):
    if not os.path.isfile(file_path):
        print(f"ERROR: file not found: {file_path}", file=sys.stderr)
        sys.exit(1)
    # Copy to workspace/exchange so user can also download from Studio UI
    ex_dir = os.path.join(os.getcwd(), "workspace", "exchange")
    os.makedirs(ex_dir, exist_ok=True)
    dst = os.path.join(ex_dir, os.path.basename(file_path))
    if os.path.abspath(file_path) != os.path.abspath(dst):
        import shutil
        shutil.copy2(file_path, dst)

    if TG_TOKEN and TG_CHAT_ID:
        try:
            with open(file_path, "rb") as f:
                requests.post(
                    f"https://api.telegram.org/bot{TG_TOKEN}/sendDocument",
                    data={"chat_id": TG_CHAT_ID, "caption": caption[:1000]},
                    files={"document": (os.path.basename(file_path), f)},
                    timeout=60,
                )
        except Exception as e:
            print(f"[warn] Telegram sendDocument failed: {e}", file=sys.stderr)
    tg_notify(f"📄 تم إرسال الملف: <b>{os.path.basename(file_path)}</b>\n{caption}")


def push_backport(title_id: str, local_file: str, rel_dest: str):
    r = requests.post(
        f"{STUDIO_URL}/api/ps5/push",
        json={"title_id": title_id, "local_file": os.path.abspath(local_file), "rel_dest": rel_dest},
        timeout=900,
    )
    data = r.json()
    if r.status_code != 200 or not data.get("ok"):
        print(f"ERROR: {data}", file=sys.stderr)
        sys.exit(1)
    print(json.dumps(data, ensure_ascii=False))


def list_backport(title_id: str):
    r = requests.get(f"{STUDIO_URL}/api/backports/{title_id}", timeout=60)
    data = r.json()
    if r.status_code != 200 or not data.get("ok"):
        print(f"ERROR: {data}", file=sys.stderr)
        sys.exit(1)
    print(json.dumps(data, ensure_ascii=False, indent=2))


def delete_backport(title_id: str, rel_path: str = ""):
    r = requests.post(
        f"{STUDIO_URL}/api/backports/delete",
        json={"title_id": title_id, "rel_path": rel_path},
        timeout=60,
    )
    data = r.json()
    if r.status_code != 200 or not data.get("ok"):
        print(f"ERROR: {data}", file=sys.stderr)
        sys.exit(1)
    print(json.dumps(data, ensure_ascii=False))


def ps5_push_pkg(local_file: str, remote_filename: str = "") -> dict:
    if not os.path.isfile(local_file):
        raise FileNotFoundError(f"الملف غير موجود: {local_file}")
    fname = remote_filename.strip() if remote_filename else os.path.basename(local_file)
    r = requests.post(
        f"{STUDIO_URL}/api/ps5/push_pkg",
        json={"local_file": os.path.abspath(local_file), "filename": fname},
        timeout=600,
    )
    data = r.json()
    if r.status_code != 200 or not data.get("ok"):
        raise RuntimeError(f"ERROR: {data}")
    return data


def ps5_pull_file(rel_path: str, local_out_path: str) -> dict:
    r = requests.post(
        f"{STUDIO_URL}/api/ps5/pull_file",
        json={"rel_path": rel_path, "local_out_path": os.path.abspath(local_out_path)},
        timeout=3600,
    )
    data = r.json()
    if r.status_code != 200 or not data.get("ok"):
        raise RuntimeError(f"ERROR: {data}")
    return data


def verify_push(title_id: str):
    r = requests.get(f"{STUDIO_URL}/api/ps5/verify_push", params={"title_id": title_id}, timeout=60)
    data = r.json()
    print(json.dumps(data, ensure_ascii=False, indent=2))
    if r.status_code != 200 or not data.get("ok"):
        sys.exit(1)


def status():
    r = requests.get(f"{STUDIO_URL}/api/status", timeout=10)
    print(json.dumps(r.json(), ensure_ascii=False, indent=2))


def main():
    if len(sys.argv) < 2:
        print("Usage: ps5_cli.py <ps5_notify|ps5_send_file|ps5_push_backport|ps5_list_backport|ps5_delete_backport|ps5_push_pkg|ps5_pull_file|ps5_status> [args...]")
        sys.exit(1)
    cmd = sys.argv[1]
    if cmd == "ps5_notify":
        tg_notify(" ".join(sys.argv[2:]))
    elif cmd == "ps5_send_file":
        tg_send_file(sys.argv[2], " ".join(sys.argv[3:]) if len(sys.argv) > 3 else "")
    elif cmd == "ps5_push_backport":
        push_backport(sys.argv[2], sys.argv[3], sys.argv[4])
    elif cmd == "ps5_list_backport":
        if len(sys.argv) < 3:
            print("Usage: ps5_cli.py ps5_list_backport <TITLE_ID>", file=sys.stderr)
            sys.exit(1)
        list_backport(sys.argv[2])
    elif cmd == "ps5_delete_backport":
        if len(sys.argv) < 3:
            print("Usage: ps5_cli.py ps5_delete_backport <TITLE_ID> [rel_path]", file=sys.stderr)
            sys.exit(1)
        delete_backport(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "")
    elif cmd == "ps5_push_pkg":
        if len(sys.argv) < 3:
            print("Usage: ps5_cli.py ps5_push_pkg <local_pkg_file> [remote_filename]", file=sys.stderr)
            sys.exit(1)
        try:
            res = ps5_push_pkg(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "")
            print(json.dumps(res, ensure_ascii=False))
        except Exception as e:
            print(f"ERROR: {e}", file=sys.stderr)
            sys.exit(1)
    elif cmd == "ps5_pull_file":
        if len(sys.argv) < 4:
            print("Usage: ps5_cli.py ps5_pull_file <rel_path> <local_out_path>", file=sys.stderr)
            sys.exit(1)
        try:
            res = ps5_pull_file(sys.argv[2], sys.argv[3])
            print(json.dumps(res, ensure_ascii=False))
        except Exception as e:
            print(f"ERROR: {e}", file=sys.stderr)
            sys.exit(1)
    elif cmd == "ps5_verify_push":
        if len(sys.argv) < 3:
            print("Usage: ps5_cli.py ps5_verify_push <TITLE_ID>", file=sys.stderr)
            sys.exit(1)
        verify_push(sys.argv[2])
    elif cmd == "ps5_status":
        status()
    else:
        print(f"Unknown command: {cmd}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
