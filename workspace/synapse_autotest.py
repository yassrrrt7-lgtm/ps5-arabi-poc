#!/usr/bin/env python3
"""
ARABI-SYNAPSE v3.5 Phase 1 — One-Shot Auto-Test Runner
Polls /api/status every 2s for up to 10 minutes (or 3 distinct games: CUSA00069, PPSA24589, CUSA08519),
runs X-RAY -> DUMP_EBOOT_MEM (Gate 1) -> SYNAPSE_ARENA_TEST (Gate 2), saves workspace/synapse_full_report.json,
and sends instant Telegram notifications via ps5_cli.py.
"""
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request

STUDIO_URL = os.environ.get("PS5_STUDIO_URL", "http://127.0.0.1:3000").rstrip("/")
TARGET_GAMES = ["CUSA00069", "PPSA24589", "CUSA08519"]
MAX_DURATION_SEC = 900
POLL_INTERVAL_SEC = 2
STABILIZE_SEC = 6

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPORT_PATH = os.path.join(REPO_ROOT, "workspace", "synapse_full_report.json")
PS5_CLI = os.path.join(REPO_ROOT, "studio", "ps5_cli.py")
VENV_PY = os.path.join(REPO_ROOT, ".venv", "bin", "python3")


def http_json(method: str, path: str, body: dict = None, timeout: float = 90.0) -> dict:
    url = f"{STUDIO_URL}{path}"
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {"Content-Type": "application/json"} if body is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8", errors="replace"))
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", errors="replace")
        try:
            detail = json.loads(raw)
        except Exception:
            detail = {"raw": raw}
        return {"ok": False, "http_status": e.code, "error": str(detail)}
    except Exception as e:
        return {"ok": False, "error": str(e)}


def send_tg_notify(msg: str):
    py = VENV_PY if os.path.exists(VENV_PY) else sys.executable
    try:
        subprocess.run([py, PS5_CLI, "ps5_notify", msg], timeout=15, check=False)
    except Exception as e:
        print(f"[WARN] Telegram notify failed: {e}", flush=True)


def save_report(report: dict):
    os.makedirs(os.path.dirname(REPORT_PATH), exist_ok=True)
    with open(REPORT_PATH, "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)


def summarize_game(tid: str, entry: dict) -> str:
    xray = entry.get("xray_probe") or {}
    dump = entry.get("dump_eboot") or {}
    arena = entry.get("synapse_arena_test") or {}

    libs = [lib["name"] for lib in xray.get("libraries", []) if lib.get("loaded")]
    engine = xray.get("engine", "Unknown")

    segs = dump.get("segments", [])
    text_ok = any((s.get("p_flags", 0) & 1) and s.get("readable") for s in segs)
    ro_ok = any((s.get("p_flags", 0) & 4) and not (s.get("p_flags", 0) & 1) and s.get("readable") for s in segs)

    g1_ok = bool(dump.get("ok"))
    g2_ok = bool(arena.get("ok"))
    pid_alive = arena.get("pid_alive")
    arena_base = arena.get("arena_base", "-")

    return (
        f"[{tid}] Engine={engine} | Libs={len(libs)} ({', '.join(libs[:5])}) | "
        f"Gate1(dump)={'OK' if g1_ok else 'FAIL'} (.text_read={text_ok}, .ro/data_read={ro_ok}) | "
        f"Gate2(32MB)={'OK' if g2_ok else 'FAIL'} (base={arena_base}, pid_alive={pid_alive})"
    )


def main():
    if os.path.exists(REPORT_PATH):
        try:
            os.remove(REPORT_PATH)
            print(f"[*] Removed old report: {REPORT_PATH}", flush=True)
        except Exception as e:
            print(f"[WARN] Could not remove old report: {e}", flush=True)

    start_ts = time.time()
    report = {
        "started_at": start_ts,
        "target_games": TARGET_GAMES,
        "games": {},
    }
    tested = set()
    print(f"=== ARABI-SYNAPSE Auto-Test started (studio={STUDIO_URL}, max={MAX_DURATION_SEC}s) ===", flush=True)

    # Quick check that Synapse routes are loaded in server.py
    openapi = http_json("GET", "/openapi.json", timeout=10.0)
    paths = openapi.get("paths", {}) if isinstance(openapi, dict) else {}
    missing_routes = [r for r in ("/api/ps5/xray_probe", "/api/ps5/dump_eboot", "/api/ps5/synapse_arena_test") if r not in paths]
    if missing_routes:
        print(f"[ERROR] server.py is missing routes: {missing_routes}. Restart server.py first!", flush=True)
        sys.exit(2)

    while (time.time() - start_ts) < MAX_DURATION_SEC:
        if len(tested) >= 3 and all(t in tested for t in TARGET_GAMES):
            break
        if len(tested) >= 3:
            break

        st = http_json("GET", "/api/status", timeout=10.0)
        ps5 = st.get("ps5", {}) if isinstance(st, dict) else {}
        connected = bool(ps5.get("connected"))
        tid = str(ps5.get("title_id") or "").strip()

        if connected and tid and (tid.startswith("PPSA") or tid.startswith("CUSA")) and tid not in tested:
            print(f"\n[*] Detected new game {tid}! Waiting 12s for process boot/dynlib init before XRAY_PROBE...", flush=True)
            time.sleep(12.0)
            xray_res = {}
            ready = False
            for attempt in range(10):
                xray_res = http_json("GET", f"/api/ps5/xray_probe?title_id={tid}", timeout=90.0)
                if xray_res.get("ok") and int(xray_res.get("pid") or 0) > 0:
                    ready = True
                    break
                if attempt < 9:
                    time.sleep(2)
                    st_chk = http_json("GET", "/api/status", timeout=5.0)
                    ps5_chk = st_chk.get("ps5", {}) if isinstance(st_chk, dict) else {}
                    cur_tid = str(ps5_chk.get("title_id") or "").strip()
                    if not ps5_chk.get("connected") or (cur_tid and cur_tid != tid):
                        print(f"[WARN] {tid} state changed during wait (connected={ps5_chk.get('connected')}, tid={cur_tid}); aborting wait.", flush=True)
                        break

            if not ready:
                print(f"[WARN] {tid} XRAY_PROBE not ready after 20s ({xray_res.get('error', 'no pid')}); will retry on next poll.", flush=True)
                time.sleep(POLL_INTERVAL_SEC)
                continue

            print(f"[1/3] XRAY_PROBE ready on {tid} (pid={xray_res.get('pid')}, engine={xray_res.get('engine')}).", flush=True)

            print(f"[2/3] Running DUMP_EBOOT_MEM (Gate 1) on {tid}...", flush=True)
            dump_res = http_json("POST", "/api/ps5/dump_eboot", {"title_id": tid}, timeout=120.0)

            print(f"[3/3] Running SYNAPSE_ARENA_TEST (Gate 2) on {tid}...", flush=True)
            arena_res = http_json("POST", "/api/ps5/synapse_arena_test", {"title_id": tid}, timeout=60.0)

            entry = {
                "title_id": tid,
                "tested_at": time.time(),
                "xray_probe": xray_res,
                "dump_eboot": dump_res,
                "synapse_arena_test": arena_res,
            }
            report["games"][tid] = entry
            tested.add(tid)
            save_report(report)

            g1_str = "✅ نجحت" if dump_res.get("ok") else f"❌ فشلت ({dump_res.get('error', '')[:60]})"
            g2_str = "✅ نجحت 32MB" if arena_res.get("ok") else f"❌ فشلت ({arena_res.get('error', '')[:60]})"
            tg_msg = (
                f"🧪 نتائج {tid} ({xray_res.get('engine', 'Unknown')}):\n"
                f"• البوابة 1 (DUMP): {g1_str}\n"
                f"• البوابة 2 (Arena): {g2_str}\n"
                f"✅ انتهى فحص {tid} — اقفلها وافتح اللعبة التالية"
            )
            send_tg_notify(tg_msg)
            print(summarize_game(tid, entry), flush=True)

            if len(tested) >= 3:
                break

        time.sleep(POLL_INTERVAL_SEC)

    report["finished_at"] = time.time()
    save_report(report)

    print("\n=== UNIFIED SYNAPSE PHASE 1 REPORT ===", flush=True)
    if not report["games"]:
        print("No games were tested within the session window.", flush=True)
    else:
        for tid, entry in report["games"].items():
            print(summarize_game(tid, entry), flush=True)


if __name__ == "__main__":
    main()
