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
import subprocess
import time
from pathlib import Path
from typing import List, Optional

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
active_proc: Optional[asyncio.subprocess.Process] = None
ws_clients: List[WebSocket] = []
event_history: List[dict] = []
session_started = False


async def broadcast(event: dict):
    event["ts"] = time.strftime("%H:%M:%S")
    event_history.append(event)
    if len(event_history) > 400:
        del event_history[:100]
    dead = []
    for ws in ws_clients:
        try:
            await ws.send_json(event)
        except Exception:
            dead.append(ws)
    for ws in dead:
        if ws in ws_clients:
            ws_clients.remove(ws)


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
    return {
        "ps5": bridge.status(),
        "tunnel": get_bore_endpoint(),
        "agy": check_agy_installed(),
        "running": active_proc is not None and active_proc.returncode is None,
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
    global active_proc, session_started
    if active_proc is not None and active_proc.returncode is None:
        raise HTTPException(status_code=409, detail="Antigravity يعمل على مهمة حالياً — أوقفه أولاً أو انتظر انتهاءه.")

    agy_info = check_agy_installed()
    if not agy_info["installed"]:
        raise HTTPException(status_code=500, detail="أداة Antigravity CLI (agy) غير مثبتة بعد.")

    full_prompt = prompt.strip()
    if screenshot_path:
        full_prompt = f"{full_prompt}\n\n[صورة شاشة اللعبة على التلفاز مرفقة للفحص البصري الدقيق: @{screenshot_path}]"

    await broadcast({"type": "user", "text": prompt, "screenshot": screenshot_path})

    cmd = [agy_info["path"], "-p", full_prompt, "--output-format", "stream-json"] + (["--dangerously-skip-permissions"] if mode == "auto" else ["--mode", mode])
    if model and model != "auto":
        cmd.extend(["--model", model])
    if continue_session and session_started:
        cmd.append("--continue")

    env = os.environ.copy()
    env["PATH"] = f"{Path.home() / '.local/bin'}:{REPO_ROOT / '.venv/bin'}:{env.get('PATH', '')}"

    async def _stream_runner():
        global active_proc, session_started
        try:
            active_proc = await asyncio.create_subprocess_exec(
                *cmd,
                cwd=str(REPO_ROOT),
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
                env=env,
            )
            session_started = True
            await broadcast({"type": "status", "running": True})

            async def _read_stdout():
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
                        await broadcast({"type": "agy_event", "payload": obj})
                    except json.JSONDecodeError:
                        await broadcast({"type": "assistant_chunk", "text": text})

            async def _read_stderr():
                assert active_proc and active_proc.stderr
                while True:
                    line = await active_proc.stderr.readline()
                    if not line:
                        break
                    text = line.decode("utf-8", errors="replace").strip()
                    if text:
                        await broadcast({"type": "stderr", "text": text})

            await asyncio.gather(_read_stdout(), _read_stderr())
            rc = await active_proc.wait()
            await broadcast({"type": "done", "exit_code": rc})
        except Exception as e:
            await broadcast({"type": "error", "text": str(e)})
        finally:
            active_proc = None
            await broadcast({"type": "status", "running": False})

    asyncio.create_task(_stream_runner())
    return {"ok": True}


@app.post("/api/agent/stop")
async def stop_agent():
    global active_proc
    if active_proc and active_proc.returncode is None:
        active_proc.terminate()
        await broadcast({"type": "notify", "text": "⏹️ تم إيقاف مهمة Antigravity بناءً على طلبك."})
    return {"ok": True}


@app.post("/api/agent/reset")
async def reset_session():
    global session_started
    session_started = False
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
        for ev in event_history[-80:]:
            await ws.send_json(ev)
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        if ws in ws_clients:
            ws_clients.remove(ws)


if __name__ == "__main__":
    uvicorn.run(app, host="0.0.0.0", port=3000, log_level="warning")
