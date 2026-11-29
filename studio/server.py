#!/usr/bin/env python3
"""
PS5 Arabi Studio Backend (FastAPI + WebSocket)
Wraps Google Antigravity CLI (agy) with live streaming, auto-PNG screenshot conversion,
Gemini <-> Antigravity text file exchange, Telegram live notifications, GitHub auto-save,
and the PS5 Remote Range Bridge (/mnt/ps5_game/).
"""
import asyncio
import json
import os
import re
import shutil
import signal
import subprocess
import time
import uuid
from pathlib import Path
from typing import Dict, List, Optional

from fastapi import FastAPI, File, Form, HTTPException, UploadFile, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, HTMLResponse, JSONResponse
from fastapi.staticfiles import StaticFiles
from PIL import Image
import uvicorn

from ps5_fuse_bridge import PS5ReverseBridge

REPO_ROOT = Path(__file__).resolve().parent.parent
WORKSPACE_DIR = REPO_ROOT / "workspace"
SCREENSHOTS_DIR = WORKSPACE_DIR / "screenshots"
EXCHANGE_DIR = WORKSPACE_DIR / "exchange"
STATIC_DIR = Path(__file__).resolve().parent / "static"

for d in (WORKSPACE_DIR, SCREENSHOTS_DIR, EXCHANGE_DIR):
    d.mkdir(parents=True, exist_ok=True)

app = FastAPI(title="PS5 Arabi Studio")
bridge = PS5ReverseBridge(host="0.0.0.0", port=9001)

# Active Antigravity process & broadcast clients
SERVER_BOOT_ID = uuid.uuid4().hex[:10]
active_proc: Optional[asyncio.subprocess.Process] = None
ws_clients: List[WebSocket] = []
event_history: List[dict] = []
event_seq = 0
session_started = False
current_session_id: Optional[str] = None
current_msg_id: Optional[str] = None
current_run_started_at: Optional[float] = None
current_activity: str = ""
stop_requested_msg_id: Optional[str] = None
turn_texts: Dict[str, str] = {}


async def broadcast(event: dict):
    global event_seq
    event_seq += 1
    event["seq"] = event_seq
    event["boot_id"] = SERVER_BOOT_ID
    event["ts"] = time.strftime("%H:%M:%S")
    event_history.append(event)
    if len(event_history) > 400:
        del event_history[:100]
    dead = []
    for ws in list(ws_clients):
        try:
            await ws.send_json(event)
        except Exception:
            dead.append(ws)
    for ws in dead:
        if ws in ws_clients:
            ws_clients.remove(ws)


def _extract_response_text(obj: dict) -> str:
    if not isinstance(obj, dict):
        return ""
    if isinstance(obj.get("response"), str):
        return obj["response"]
    res = obj.get("result")
    if isinstance(res, dict) and isinstance(res.get("response"), str):
        return res["response"]
    return ""


def _extract_error_text(obj: dict) -> str:
    if not isinstance(obj, dict):
        return ""
    if isinstance(obj.get("error"), str):
        return obj["error"]
    res = obj.get("result")
    if isinstance(res, dict) and isinstance(res.get("error"), str):
        return res["error"]
    return ""


def _is_filter_blocked(text: str) -> bool:
    low = (text or "").lower()
    return "blocked by gemini's filters" in low or "blocked by gemini" in low


def _detect_agy_activity(obj: dict) -> Optional[str]:
    if not isinstance(obj, dict):
        return None
    ev_type = str(obj.get("type", "")).lower()
    su = obj.get("step_update") if isinstance(obj.get("step_update"), dict) else {}
    step_type = str(su.get("step_type", "")).lower()

    if (
        ev_type in ("tool_use", "tool_call", "function_call", "tool_result")
        or step_type in ("tool_call", "tool_use", "function_call", "tool_execution", "command_execution", "tool_result")
        or "tool_name" in obj
        or "tool_name" in su
    ):
        return "⚙️ ينفّذ أداة/أمراً..."
    if ev_type in ("thinking", "thought", "reasoning") or step_type in ("thinking", "thought", "reasoning"):
        return "🧠 يفكر ويحلّل..."
    if _extract_response_text(obj) or (step_type == "agent_response" and isinstance(su.get("text_delta"), str)) or ev_type == "assistant":
        return "✍️ يكتب الرد..."
    return None


def get_bore_endpoint() -> str:
    log_file = Path("/tmp/bore_tunnel.log")
    if not log_file.exists():
        return ""
    txt = log_file.read_text(errors="ignore")
    m = re.search(r"listening at (bore\.pub:\d+)", txt)
    return m.group(1) if m else ""


def check_agy_installed() -> dict:
    agy_bin = shutil.which("agy") or str(Path.home() / ".local/bin/agy")
    exists = os.path.isfile(agy_bin)
    ver = ""
    if exists:
        try:
            ver = subprocess.check_output([agy_bin, "--version"], text=True, timeout=5).strip()
        except Exception:
            ver = "installed"
    return {"installed": exists, "path": agy_bin, "version": ver}


@app.get("/", response_class=HTMLResponse)
async def index():
    return (STATIC_DIR / "index.html").read_text(encoding="utf-8")


@app.get("/api/status")
async def api_status():
    is_running = active_proc is not None and active_proc.returncode is None
    return {
        "ps5": bridge.status(),
        "tunnel": get_bore_endpoint(),
        "agy": check_agy_installed(),
        "running": is_running,
        "msg_id": current_msg_id if is_running else None,
        "started_at": current_run_started_at if is_running else None,
        "activity": current_activity if is_running else "",
        "session_id": current_session_id,
        "boot_id": SERVER_BOOT_ID,
        "telegram_configured": bool(os.environ.get("TG_BOT_TOKEN") and os.environ.get("TG_CHAT_ID")),
    }


@app.post("/api/internal/notify")
async def internal_notify(body: dict):
    msg = body.get("message", "")
    await broadcast({"type": "notify", "text": msg})
    return {"ok": True}


@app.post("/api/ps5/push")
async def api_ps5_push(body: dict):
    try:
        res = bridge.push_backport(body["title_id"], body["local_file"], body["rel_dest"])
        await broadcast({"type": "notify", "text": f"🚀 تم دفع الباتش إلى السوني: {body['rel_dest']} ({res['bytes']:,} بايت)"})
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/push_pkg")
async def api_ps5_push_pkg(body: dict):
    try:
        res = bridge.push_pkg(body["local_file"], body.get("filename", ""))
        await broadcast({"type": "notify", "text": f"📦 تم دفع الحزمة إلى السوني: {res['remote_path']} ({res['bytes']:,} بايت)"})
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/pkg_stat")
async def api_ps5_pkg_stat(title_id: str = ""):
    try:
        return bridge.refresh_pkg_stat(title_id)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/upload/screenshot")
async def upload_screenshot(file: UploadFile = File(...)):
    """Converts any iPhone JPEG/HEIC/PNG TV photo into a clean PNG to avoid Antigravity JPEG INVALID_MEDIA bug."""
    ts = int(time.time())
    out_name = f"tv_{ts}.png"
    out_path = SCREENSHOTS_DIR / out_name
    raw_bytes = await file.read()
    tmp_in = SCREENSHOTS_DIR / f"raw_{ts}_{file.filename or 'img'}"
    tmp_in.write_bytes(raw_bytes)
    try:
        with Image.open(tmp_in) as im:
            im = im.convert("RGB")
            im.thumbnail((1920, 1920))
            im.save(out_path, format="PNG", optimize=True)
    finally:
        if tmp_in.exists():
            tmp_in.unlink()
    rel_path = f"workspace/screenshots/{out_name}"
    return {"ok": True, "path": rel_path, "name": out_name}


@app.post("/api/upload/exchange")
async def upload_exchange_file(file: UploadFile = File(...)):
    """Upload translated text files (from Gemini app) or custom Arabic .ttf/.otf fonts."""
    safe_name = os.path.basename(file.filename or f"upload_{int(time.time())}.txt")
    out_path = EXCHANGE_DIR / safe_name
    out_path.write_bytes(await file.read())
    rel_path = f"workspace/exchange/{safe_name}"
    await broadcast({"type": "notify", "text": f"📥 تم رفع الملف بنجاح: {rel_path}"})
    return {"ok": True, "path": rel_path, "name": safe_name}


@app.get("/api/exchange/list")
async def list_exchange_files():
    files = []
    for p in sorted(EXCHANGE_DIR.glob("*"), key=lambda x: x.stat().st_mtime, reverse=True):
        if p.is_file():
            files.append({"name": p.name, "size": p.stat().st_size, "path": f"workspace/exchange/{p.name}"})
    return {"files": files}


@app.get("/api/exchange/download/{filename}")
async def download_exchange_file(filename: str):
    p = EXCHANGE_DIR / os.path.basename(filename)
    if not p.is_file():
        raise HTTPException(status_code=404, detail="الملف غير موجود")
    return FileResponse(p, filename=p.name)


@app.post("/api/agent/run")
async def run_agent(
    prompt: str = Form(...),
    model: str = Form("auto"),
    mode: str = Form("auto"),
    screenshot_path: str = Form(""),
    continue_session: bool = Form(True),
):
    global active_proc, session_started, current_session_id, current_msg_id, current_run_started_at, current_activity
    if active_proc is not None and active_proc.returncode is None:
        raise HTTPException(status_code=409, detail="Antigravity يعمل على مهمة حالياً — أوقفه أولاً أو انتظر انتهاءه.")

    agy_info = check_agy_installed()
    if not agy_info["installed"]:
        raise HTTPException(status_code=500, detail="أداة Antigravity CLI (agy) غير مثبتة بعد.")

    full_prompt = prompt.strip()
    if screenshot_path:
        full_prompt = f"{full_prompt}\n\n[صورة شاشة اللعبة على التلفاز مرفقة للفحص البصري الدقيق: @{screenshot_path}]"

    msg_id = f"msg_{int(time.time() * 1000)}_{uuid.uuid4().hex[:6]}"
    started_at = time.time()
    current_msg_id = msg_id
    current_run_started_at = started_at
    current_activity = "⏳ جاري المعالجة..."
    turn_texts[msg_id] = ""
    if len(turn_texts) > 80:
        for old_key in list(turn_texts.keys())[:-40]:
            turn_texts.pop(old_key, None)

    await broadcast({"type": "user", "msg_id": msg_id, "text": prompt, "screenshot": screenshot_path})

    cmd = [agy_info["path"], "-p", full_prompt, "--output-format", "stream-json"] + (["--dangerously-skip-permissions"] if mode == "auto" else ["--mode", mode])
    if model and model != "auto":
        cmd.extend(["--model", model])
    used_continue = False
    if continue_session and current_session_id:
        cmd.extend(["--conversation", current_session_id])
        used_continue = True
    elif continue_session and session_started:
        cmd.append("--continue")
        used_continue = True

    env = os.environ.copy()
    env["PATH"] = f"{Path.home() / '.local/bin'}:{REPO_ROOT / '.venv/bin'}:{env.get('PATH', '')}"

    async def _stream_runner():
        global active_proc, session_started, current_session_id, current_msg_id, current_run_started_at, current_activity
        done_sent = False
        filter_notified = False
        last_err_text = ""

        async def _reset_for_filter():
            global session_started, current_session_id
            nonlocal filter_notified
            session_started = False
            current_session_id = None
            if not filter_notified:
                filter_notified = True
                await broadcast({
                    "type": "error",
                    "msg_id": msg_id,
                    "filter_blocked": True,
                    "text": "🛡️ تم حظر الرد بواسطة فلتر أمان Gemini — أُعيد ضبط الجلسة تلقائياً لبدء جلسة جديدة نظيفة.",
                })

        async def _set_activity(label: str):
            global current_activity
            if label and label != current_activity:
                current_activity = label
                await broadcast({
                    "type": "activity",
                    "msg_id": msg_id,
                    "activity": label,
                    "started_at": started_at,
                })

        try:
            active_proc = await asyncio.create_subprocess_exec(
                *cmd,
                cwd=str(REPO_ROOT),
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
                env=env,
                start_new_session=True,
            )
            session_started = True
            await broadcast({
                "type": "status",
                "running": True,
                "msg_id": msg_id,
                "started_at": started_at,
                "activity": current_activity,
            })

            async def _read_stdout():
                global current_session_id
                nonlocal last_err_text
                assert active_proc and active_proc.stdout
                while True:
                    line = await active_proc.stdout.readline()
                    if not line:
                        break
                    text = line.decode("utf-8", errors="replace").strip()
                    if not text:
                        continue
                    try:
                        obj = json.loads(text)
                        if isinstance(obj, dict):
                            res_obj = obj.get("result") if isinstance(obj.get("result"), dict) else {}
                            sid = (
                                obj.get("session_id")
                                or obj.get("conversation_id")
                                or res_obj.get("session_id")
                                or res_obj.get("conversation_id")
                            )
                            if isinstance(sid, str) and sid.strip() and not filter_notified:
                                current_session_id = sid.strip()

                            act = _detect_agy_activity(obj)
                            if act:
                                await _set_activity(act)

                            resp = _extract_response_text(obj)
                            if resp:
                                turn_texts[msg_id] = resp
                                if _is_filter_blocked(resp):
                                    await _reset_for_filter()
                                    continue

                            su = obj.get("step_update")
                            if isinstance(su, dict) and su.get("step_type") == "agent_response" and isinstance(su.get("text_delta"), str):
                                turn_texts[msg_id] = turn_texts.get(msg_id, "") + su["text_delta"]
                                if _is_filter_blocked(turn_texts[msg_id]):
                                    await _reset_for_filter()
                                    continue

                            err_txt = _extract_error_text(obj)
                            if err_txt:
                                last_err_text = err_txt
                                if _is_filter_blocked(err_txt):
                                    await _reset_for_filter()
                                    continue

                        await broadcast({
                            "type": "agy_event",
                            "msg_id": msg_id,
                            "payload": obj,
                            "full_text": turn_texts.get(msg_id, ""),
                        })
                    except json.JSONDecodeError:
                        if _is_filter_blocked(text):
                            await _reset_for_filter()
                            continue
                        prev = turn_texts.get(msg_id, "")
                        turn_texts[msg_id] = (prev + "\n" + text) if prev else text
                        await _set_activity("✍️ يكتب الرد...")
                        await broadcast({
                            "type": "assistant_chunk",
                            "msg_id": msg_id,
                            "text": text,
                            "full_text": turn_texts[msg_id],
                        })

            async def _read_stderr():
                nonlocal last_err_text
                assert active_proc and active_proc.stderr
                while True:
                    line = await active_proc.stderr.readline()
                    if not line:
                        break
                    text = line.decode("utf-8", errors="replace").strip()
                    if text:
                        last_err_text = text
                        if _is_filter_blocked(text):
                            await _reset_for_filter()
                        await broadcast({"type": "stderr", "msg_id": msg_id, "text": text})

            await asyncio.gather(_read_stdout(), _read_stderr())
            rc = await active_proc.wait()
            was_stopped = (stop_requested_msg_id == msg_id)
            if rc != 0 and not filter_notified and not was_stopped:
                if used_continue and not turn_texts.get(msg_id):
                    session_started = False
                    current_session_id = None
                err_detail = last_err_text or f"انتهت عملية agy برمز خطأ ({rc})"
                await broadcast({"type": "error", "msg_id": msg_id, "exit_code": rc, "text": err_detail})
            await broadcast({"type": "done", "msg_id": msg_id, "exit_code": rc})
            done_sent = True
        except Exception as e:
            await broadcast({"type": "error", "msg_id": msg_id, "text": str(e)})
        finally:
            active_proc = None
            current_msg_id = None
            current_run_started_at = None
            current_activity = ""
            if stop_requested_msg_id == msg_id:
                stop_requested_msg_id = None
            if not done_sent:
                await broadcast({"type": "done", "msg_id": msg_id, "exit_code": -1})
            await broadcast({"type": "status", "running": False, "msg_id": msg_id})

    asyncio.create_task(_stream_runner())
    return {"ok": True, "msg_id": msg_id, "started_at": started_at}


@app.post("/api/agent/stop")
async def stop_agent():
    global active_proc, stop_requested_msg_id
    proc = active_proc
    if proc and proc.returncode is None:
        stop_requested_msg_id = current_msg_id
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except Exception:
            try:
                proc.terminate()
            except Exception:
                pass
        try:
            await asyncio.wait_for(proc.wait(), timeout=2.0)
        except asyncio.TimeoutError:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
        await broadcast({"type": "notify", "text": "⏹️ تم إيقاف مهمة Antigravity بناءً على طلبك."})
    return {"ok": True}


@app.post("/api/agent/reset")
async def reset_session():
    global session_started, current_session_id, current_msg_id, current_run_started_at, current_activity
    if active_proc and active_proc.returncode is None:
        await stop_agent()
    session_started = False
    current_session_id = None
    current_msg_id = None
    current_run_started_at = None
    current_activity = ""
    turn_texts.clear()
    event_history.clear()
    await broadcast({"type": "reset"})
    return {"ok": True}


@app.post("/api/github/save")
async def github_save():
    """Commits progress.md, glossary.json, and small state files to GitHub so Codespace can be safely deleted."""
    try:
        cmds = [
            ["git", "add", "workspace/"],
            ["git", "commit", "-m", f"Save PS5 Arabi Studio progress ({time.strftime('%Y-%m-%d %H:%M')})"],
            ["git", "push"],
        ]
        out_msgs = []
        for c in cmds:
            p = subprocess.run(c, cwd=str(REPO_ROOT), capture_output=True, text=True)
            out_msgs.append((p.stdout + p.stderr).strip())
        msg = "✅ تم حفظ التقدم في GitHub! يمكنك الآن حذف هذا الـ Codespace لتصفير استهلاك التخزين."
        await broadcast({"type": "notify", "text": msg})
        return {"ok": True, "details": "\n".join(out_msgs)}
    except Exception as e:
        raise HTTPException(status_code=500, detail=str(e))


@app.websocket("/ws")
async def websocket_endpoint(ws: WebSocket):
    await ws.accept()
    ws_clients.append(ws)
    try:
        since_raw = ws.query_params.get("since", "0")
        boot_param = ws.query_params.get("boot_id", "")
        try:
            since_seq = int(since_raw) if (not boot_param or boot_param == SERVER_BOOT_ID) else 0
        except ValueError:
            since_seq = 0
        replay = [ev for ev in event_history if ev.get("seq", 0) > since_seq][-80:]
        for ev in replay:
            await ws.send_json(ev)
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        if ws in ws_clients:
            ws_clients.remove(ws)


if __name__ == "__main__":
    uvicorn.run(app, host="0.0.0.0", port=3000, log_level="warning")
