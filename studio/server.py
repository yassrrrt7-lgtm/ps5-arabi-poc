#!/usr/bin/env python3
"""
PS5 Arabi Studio Backend v2.2 (FastAPI + WebSocket)
Wraps Google Antigravity CLI (agy) with persistent chat sync (/tmp/studio_chat_history.json),
single-job lock + idle watchdog, auto-PNG screenshot conversion, HTTP /api/upload,
Gemini <-> Antigravity text file exchange, Telegram live notifications, GitHub rebase-safe save,
and the PS5 Remote Range Bridge (/mnt/ps5_game/).
"""
import asyncio
from contextlib import asynccontextmanager
import json
import os
import re
import shutil
import signal
import subprocess
import time
import uuid
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from fastapi import FastAPI, File, Form, HTTPException, UploadFile, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, HTMLResponse
from PIL import Image

from ps5_fuse_bridge import PS5ReverseBridge

REPO_ROOT = Path(__file__).resolve().parent.parent
WORKSPACE_DIR = REPO_ROOT / "workspace"
SCREENSHOTS_DIR = WORKSPACE_DIR / "screenshots"
EXCHANGE_DIR = WORKSPACE_DIR / "exchange"
STATIC_DIR = Path(__file__).resolve().parent / "static"
CHAT_HISTORY_PATH = Path("/tmp/studio_chat_history.json")
MAX_CHAT_HISTORY = 50
IDLE_TIMEOUT_SECONDS = float(os.environ.get("AGY_IDLE_TIMEOUT", "300"))
IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".webp", ".bmp", ".gif", ".heic", ".heif", ".tiff"}

for d in (WORKSPACE_DIR, SCREENSHOTS_DIR, EXCHANGE_DIR):
    d.mkdir(parents=True, exist_ok=True)

bridge = PS5ReverseBridge(host="0.0.0.0", port=9001)

# Active Antigravity process, concurrency lock & broadcast state
SERVER_BOOT_ID = uuid.uuid4().hex[:10]
active_proc: Optional[asyncio.subprocess.Process] = None
active_job_running = False
run_job_lock = asyncio.Lock()
ws_clients: List[WebSocket] = []
event_history: List[dict] = []
chat_history: List[dict] = []
event_seq = 0
session_started = False
current_session_id: Optional[str] = None
current_msg_id: Optional[str] = None
current_run_started_at: Optional[float] = None
current_activity: str = ""
stop_requested_msg_id: Optional[str] = None
turn_texts: Dict[str, str] = {}


def _save_chat_history():
    try:
        trimmed = chat_history[-MAX_CHAT_HISTORY:]
        tmp_path = CHAT_HISTORY_PATH.with_suffix(".tmp")
        tmp_path.write_text(json.dumps(trimmed, ensure_ascii=False, indent=2), encoding="utf-8")
        os.replace(tmp_path, CHAT_HISTORY_PATH)
    except Exception:
        pass


def _load_chat_history():
    global chat_history
    if not CHAT_HISTORY_PATH.is_file():
        chat_history = []
        return
    try:
        loaded = json.loads(CHAT_HISTORY_PATH.read_text(encoding="utf-8"))
        if not isinstance(loaded, list):
            chat_history = []
            return
        cleaned = []
        changed = False
        for item in loaded[-MAX_CHAT_HISTORY:]:
            if not isinstance(item, dict):
                continue
            if item.get("status") == "running":
                item["status"] = "error" if not item.get("text") else "done"
                changed = True
            cleaned.append(item)
        chat_history = cleaned
        if changed:
            _save_chat_history()
    except Exception:
        chat_history = []


def _upsert_chat_message(
    role: str,
    text: str,
    msg_id: str = "",
    status: str = "done",
    screenshot: str = "",
    error_code: str = "",
    retryable: bool = False,
) -> str:
    global chat_history
    if msg_id and role in ("user", "assistant"):
        for item in reversed(chat_history):
            if item.get("role") == role and item.get("msg_id") == msg_id:
                item["text"] = text
                item["status"] = status
                if screenshot:
                    item["screenshot"] = screenshot
                if error_code:
                    item["error_code"] = error_code
                item["retryable"] = retryable
                item["ts"] = time.strftime("%H:%M:%S")
                _save_chat_history()
                return str(item.get("id", ""))
    entry_id = f"c_{int(time.time() * 1000)}_{uuid.uuid4().hex[:5]}"
    entry = {
        "id": entry_id,
        "msg_id": msg_id,
        "role": role,
        "text": text,
        "status": status,
        "screenshot": screenshot,
        "error_code": error_code,
        "retryable": retryable,
        "ts": time.strftime("%H:%M:%S"),
    }
    chat_history.append(entry)
    if len(chat_history) > MAX_CHAT_HISTORY:
        del chat_history[: len(chat_history) - MAX_CHAT_HISTORY]
    _save_chat_history()
    return entry_id


_load_chat_history()


@asynccontextmanager
async def lifespan(_app: FastAPI):
    try:
        yield
    finally:
        bridge.cleanup_mounts()


app = FastAPI(title="PS5 Arabi Studio", lifespan=lifespan)


def _get_free_gb() -> float:
    target = "/workspaces" if os.path.exists("/workspaces") else str(REPO_ROOT)
    usage = shutil.disk_usage(target)
    return round(usage.free / (1024 ** 3), 2)


def get_bore_info() -> Tuple[str, Optional[int]]:
    log_file = Path("/tmp/bore_tunnel.log")
    if not log_file.exists():
        return "", None
    txt = log_file.read_text(errors="ignore")
    matches = re.findall(r"listening at (bore\.pub:(\d+))", txt)
    if not matches:
        return "", None
    endpoint, port_s = matches[-1]
    try:
        return endpoint, int(port_s)
    except ValueError:
        return endpoint, None


def get_bore_endpoint() -> str:
    ep, _ = get_bore_info()
    return ep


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


def _classify_agy_error(text: str) -> Optional[Tuple[str, str, bool]]:
    low = (text or "").lower()
    if not low.strip():
        return None
    if _is_filter_blocked(low):
        return (
            "filter_blocked",
            "🛡️ تم حظر الرد بواسطة فلتر أمان Gemini — أُعيد ضبط الجلسة تلقائياً لبدء جلسة جديدة نظيفة.",
            True,
        )
    if any(k in low for k in ("401", "unauthorized", "login required", "not logged in", "please log in", "authentication failed", "invalid_grant", "token expired")):
        return (
            "auth_error",
            "🔐 انتهت جلسة تسجيل الدخول (401) — يرجى إعادة تسجيل الدخول في Antigravity أو تحديث AGY_AUTH_B64.",
            True,
        )
    if any(k in low for k in ("429", "quota", "rate limit", "rate_limit", "resource_exhausted", "too many requests", "capacity exhausted")):
        return (
            "quota_error",
            "⏳ تم بلوغ حد الاستخدام المؤقت (429 / Quota) — انتظر لحظة ثم اضغط «إعادة المحاولة» أو بدّل النموذج.",
            True,
        )
    return None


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
        return "⚙️ ينفّذ أمراً/أداة..."
    if ev_type in ("thinking", "thought", "reasoning") or step_type in ("thinking", "thought", "reasoning"):
        return "⏳ جاري التفكير..."
    if _extract_response_text(obj) or (step_type == "agent_response" and isinstance(su.get("text_delta"), str)) or ev_type == "assistant":
        return "✍️ يكتب الرد..."
    return None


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


def _save_screenshot_png(raw_bytes: bytes, orig_name: str) -> Tuple[str, str]:
    ts = int(time.time() * 1000)
    out_name = f"tv_{ts}.png"
    out_path = SCREENSHOTS_DIR / out_name
    tmp_in = SCREENSHOTS_DIR / f"raw_{ts}_{os.path.basename(orig_name or 'img')}"
    tmp_in.write_bytes(raw_bytes)
    try:
        with Image.open(tmp_in) as im:
            im = im.convert("RGB")
            im.thumbnail((1920, 1920))
            im.save(out_path, format="PNG", optimize=True)
    finally:
        if tmp_in.exists():
            tmp_in.unlink()
    return f"workspace/screenshots/{out_name}", out_name


@app.get("/", response_class=HTMLResponse)
async def index():
    return (STATIC_DIR / "index.html").read_text(encoding="utf-8")


@app.get("/health")
async def health():
    return {"ok": True, "free_gb": _get_free_gb()}


@app.get("/api/status")
async def api_status():
    is_running = active_job_running or (active_proc is not None and active_proc.returncode is None)
    tunnel_ep, tunnel_port = get_bore_info()
    return {
        "ps5": bridge.status(),
        "tunnel": tunnel_ep,
        "tunnel_port": tunnel_port,
        "free_gb": _get_free_gb(),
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
    cid = _upsert_chat_message("notify", msg, status="done")
    await broadcast({"type": "notify", "chat_id": cid, "text": msg})
    return {"ok": True}


@app.post("/api/ps5/push")
async def api_ps5_push(body: dict):
    try:
        res = bridge.push_backport(body["title_id"], body["local_file"], body["rel_dest"])
        txt = f"🚀 تم دفع الباتش إلى السوني: {body['rel_dest']} ({res['bytes']:,} بايت)"
        cid = _upsert_chat_message("notify", txt, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": txt})
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/push_pkg")
async def api_ps5_push_pkg(body: dict):
    try:
        res = bridge.push_pkg(body["local_file"], body.get("filename", ""))
        txt = f"📦 تم دفع الحزمة إلى السوني: {res['remote_path']} ({res['bytes']:,} بايت)"
        cid = _upsert_chat_message("notify", txt, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": txt})
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/pkg_stat")
async def api_ps5_pkg_stat(title_id: str = ""):
    try:
        return bridge.refresh_pkg_stat(title_id)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/upload")
async def unified_upload(file: UploadFile = File(...), kind: str = Form("auto")):
    """Unified HTTP upload for compressed mobile screenshots or Gemini/font exchange files."""
    raw_bytes = await file.read()
    orig_name = os.path.basename(file.filename or f"upload_{int(time.time())}")
    ext = Path(orig_name).suffix.lower()
    is_img = (kind == "screenshot") or (kind == "auto" and (ext in IMAGE_EXTS or (file.content_type or "").startswith("image/")))
    if is_img:
        try:
            rel_path, out_name = _save_screenshot_png(raw_bytes, orig_name)
            return {"ok": True, "kind": "screenshot", "path": rel_path, "name": out_name}
        except Exception as e:
            raise HTTPException(status_code=400, detail=f"تعذر معالجة الصورة: {e}")

    out_path = EXCHANGE_DIR / orig_name
    out_path.write_bytes(raw_bytes)
    rel_path = f"workspace/exchange/{orig_name}"
    msg = f"📥 تم رفع الملف بنجاح: {rel_path}"
    cid = _upsert_chat_message("notify", msg, status="done")
    await broadcast({"type": "notify", "chat_id": cid, "text": msg})
    return {"ok": True, "kind": "exchange", "path": rel_path, "name": orig_name}


@app.post("/api/upload/screenshot")
async def upload_screenshot(file: UploadFile = File(...)):
    """Converts any iPhone JPEG/HEIC/PNG TV photo into a clean PNG to avoid Antigravity JPEG INVALID_MEDIA bug."""
    raw_bytes = await file.read()
    try:
        rel_path, out_name = _save_screenshot_png(raw_bytes, file.filename or "img")
        return {"ok": True, "path": rel_path, "name": out_name}
    except Exception as e:
        raise HTTPException(status_code=400, detail=f"تعذر معالجة الصورة: {e}")


@app.post("/api/upload/exchange")
async def upload_exchange_file(file: UploadFile = File(...)):
    """Upload translated text files (from Gemini app) or custom Arabic .ttf/.otf fonts."""
    safe_name = os.path.basename(file.filename or f"upload_{int(time.time())}.txt")
    out_path = EXCHANGE_DIR / safe_name
    out_path.write_bytes(await file.read())
    rel_path = f"workspace/exchange/{safe_name}"
    msg = f"📥 تم رفع الملف بنجاح: {rel_path}"
    cid = _upsert_chat_message("notify", msg, status="done")
    await broadcast({"type": "notify", "chat_id": cid, "text": msg})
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
    global active_proc, active_job_running, session_started, current_session_id, current_msg_id, current_run_started_at, current_activity

    async with run_job_lock:
        if active_job_running or (active_proc is not None and active_proc.returncode is None):
            raise HTTPException(status_code=409, detail="Antigravity يعمل على مهمة حالياً — أوقفه أولاً أو انتظر انتهاءه.")
        agy_info = check_agy_installed()
        if not agy_info["installed"]:
            raise HTTPException(status_code=500, detail="أداة Antigravity CLI (agy) غير مثبتة بعد.")
        active_job_running = True

    full_prompt = prompt.strip()
    if screenshot_path:
        full_prompt = f"{full_prompt}\n\n[صورة شاشة اللعبة على التلفاز مرفقة للفحص البصري الدقيق: @{screenshot_path}]"

    msg_id = f"msg_{int(time.time() * 1000)}_{uuid.uuid4().hex[:6]}"
    started_at = time.time()
    try:
        current_msg_id = msg_id
        current_run_started_at = started_at
        current_activity = "⏳ جاري التفكير..."
        turn_texts[msg_id] = ""
        if len(turn_texts) > 80:
            for old_key in list(turn_texts.keys())[:-40]:
                turn_texts.pop(old_key, None)

        _upsert_chat_message("user", prompt, msg_id=msg_id, status="done", screenshot=screenshot_path)
        _upsert_chat_message("assistant", "", msg_id=msg_id, status="running")
        await broadcast({"type": "user", "msg_id": msg_id, "text": prompt, "screenshot": screenshot_path})

        cmd = [agy_info["path"], "-p", full_prompt, "--output-format", "stream-json"] + (
            ["--dangerously-skip-permissions"] if mode == "auto" else ["--mode", mode]
        )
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
    except Exception:
        active_job_running = False
        current_msg_id = None
        current_run_started_at = None
        current_activity = ""
        raise

    async def _stream_runner():
        global active_proc, active_job_running, session_started, current_session_id, current_msg_id, current_run_started_at, current_activity
        done_sent = False
        classified_emitted = False
        timed_out = False
        last_err_text = ""
        last_output_at = time.monotonic()

        async def _emit_classified_error(code: str, msg_text: str, retryable: bool):
            global session_started, current_session_id
            nonlocal classified_emitted
            if code == "filter_blocked":
                session_started = False
                current_session_id = None
            if not classified_emitted:
                classified_emitted = True
                _upsert_chat_message(
                    "assistant",
                    turn_texts.get(msg_id, ""),
                    msg_id=msg_id,
                    status="error",
                    error_code=code,
                    retryable=retryable,
                )
                err_cid = _upsert_chat_message("error", msg_text, msg_id=msg_id, status="error", error_code=code, retryable=retryable)
                await broadcast({
                    "type": "error",
                    "chat_id": err_cid,
                    "msg_id": msg_id,
                    "error_code": code,
                    "filter_blocked": (code == "filter_blocked"),
                    "retryable": retryable,
                    "text": msg_text,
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
                nonlocal last_err_text, last_output_at
                assert active_proc and active_proc.stdout
                while True:
                    line = await active_proc.stdout.readline()
                    if not line:
                        break
                    last_output_at = time.monotonic()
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
                            if isinstance(sid, str) and sid.strip() and not classified_emitted:
                                current_session_id = sid.strip()

                            act = _detect_agy_activity(obj)
                            if act:
                                await _set_activity(act)

                            resp = _extract_response_text(obj)
                            if resp:
                                cls = _classify_agy_error(resp)
                                if cls:
                                    await _emit_classified_error(*cls)
                                    continue
                                turn_texts[msg_id] = resp
                                _upsert_chat_message("assistant", resp, msg_id=msg_id, status="running")

                            su = obj.get("step_update")
                            if isinstance(su, dict) and su.get("step_type") == "agent_response" and isinstance(su.get("text_delta"), str):
                                candidate = turn_texts.get(msg_id, "") + su["text_delta"]
                                cls = _classify_agy_error(candidate)
                                if cls:
                                    await _emit_classified_error(*cls)
                                    continue
                                turn_texts[msg_id] = candidate
                                _upsert_chat_message("assistant", candidate, msg_id=msg_id, status="running")

                            err_txt = _extract_error_text(obj)
                            if err_txt:
                                last_err_text = err_txt
                                cls = _classify_agy_error(err_txt)
                                if cls:
                                    await _emit_classified_error(*cls)
                                    continue

                        await broadcast({
                            "type": "agy_event",
                            "msg_id": msg_id,
                            "payload": obj,
                            "full_text": turn_texts.get(msg_id, ""),
                        })
                    except json.JSONDecodeError:
                        cls = _classify_agy_error(text)
                        if cls:
                            await _emit_classified_error(*cls)
                            continue
                        prev = turn_texts.get(msg_id, "")
                        turn_texts[msg_id] = (prev + "\n" + text) if prev else text
                        _upsert_chat_message("assistant", turn_texts[msg_id], msg_id=msg_id, status="running")
                        await _set_activity("✍️ يكتب الرد...")
                        await broadcast({
                            "type": "assistant_chunk",
                            "msg_id": msg_id,
                            "text": text,
                            "full_text": turn_texts[msg_id],
                        })

            async def _read_stderr():
                nonlocal last_err_text, last_output_at
                assert active_proc and active_proc.stderr
                while True:
                    line = await active_proc.stderr.readline()
                    if not line:
                        break
                    last_output_at = time.monotonic()
                    text = line.decode("utf-8", errors="replace").strip()
                    if text:
                        last_err_text = text
                        cls = _classify_agy_error(text)
                        if cls:
                            await _emit_classified_error(*cls)
                        await broadcast({"type": "stderr", "msg_id": msg_id, "text": text})

            async def _idle_watchdog():
                nonlocal timed_out
                proc = active_proc
                while proc and proc.returncode is None:
                    await asyncio.sleep(5)
                    if proc.returncode is not None:
                        break
                    if time.monotonic() - last_output_at > IDLE_TIMEOUT_SECONDS:
                        timed_out = True
                        try:
                            os.killpg(proc.pid, signal.SIGKILL)
                        except Exception:
                            try:
                                proc.kill()
                            except Exception:
                                pass
                        await _emit_classified_error(
                            "idle_timeout",
                            "⏰ انتهت مهلة الخمول دون استجابة من المحرك — تم إيقاف المهمة تلقائياً.",
                            True,
                        )
                        break

            wd_task = asyncio.create_task(_idle_watchdog())
            try:
                await asyncio.gather(_read_stdout(), _read_stderr())
            finally:
                wd_task.cancel()
                try:
                    await wd_task
                except asyncio.CancelledError:
                    pass

            rc = await active_proc.wait()
            was_stopped = (stop_requested_msg_id == msg_id)
            if rc != 0 and not classified_emitted and not was_stopped and not timed_out:
                if used_continue and not turn_texts.get(msg_id):
                    session_started = False
                    current_session_id = None
                err_detail = last_err_text or f"انتهت عملية agy برمز خطأ ({rc})"
                cls = _classify_agy_error(err_detail)
                if cls:
                    await _emit_classified_error(*cls)
                else:
                    _upsert_chat_message("assistant", turn_texts.get(msg_id, ""), msg_id=msg_id, status="error", retryable=True)
                    err_cid = _upsert_chat_message("error", err_detail, msg_id=msg_id, status="error", retryable=True)
                    await broadcast({
                        "type": "error",
                        "chat_id": err_cid,
                        "msg_id": msg_id,
                        "exit_code": rc,
                        "retryable": True,
                        "text": err_detail,
                    })
            else:
                final_status = "error" if classified_emitted else "done"
                _upsert_chat_message("assistant", turn_texts.get(msg_id, ""), msg_id=msg_id, status=final_status)
            await broadcast({"type": "done", "msg_id": msg_id, "exit_code": rc})
            done_sent = True
        except Exception as e:
            _upsert_chat_message("assistant", turn_texts.get(msg_id, ""), msg_id=msg_id, status="error", retryable=True)
            err_cid = _upsert_chat_message("error", str(e), msg_id=msg_id, status="error", retryable=True)
            await broadcast({"type": "error", "chat_id": err_cid, "msg_id": msg_id, "retryable": True, "text": str(e)})
        finally:
            active_proc = None
            active_job_running = False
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
            os.killpg(proc.pid, signal.SIGKILL)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
        try:
            await asyncio.wait_for(proc.wait(), timeout=2.0)
        except asyncio.TimeoutError:
            pass
        msg = "⏹️ تم إيقاف مهمة Antigravity بالكامل."
        cid = _upsert_chat_message("notify", msg, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": msg})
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
    chat_history.clear()
    try:
        if CHAT_HISTORY_PATH.exists():
            CHAT_HISTORY_PATH.unlink()
    except Exception:
        pass
    await broadcast({"type": "reset"})
    return {"ok": True}


@app.post("/api/github/save")
async def github_save():
    """Commits progress.md, glossary.json, and small state files to GitHub safely with pull --rebase --autostash."""
    try:
        out_msgs = []
        add_p = subprocess.run(["git", "add", "workspace/"], cwd=str(REPO_ROOT), capture_output=True, text=True)
        out_msgs.append((add_p.stdout + add_p.stderr).strip())
        if add_p.returncode != 0:
            raise RuntimeError(add_p.stderr or add_p.stdout or "git add failed")

        diff_p = subprocess.run(["git", "diff", "--cached", "--quiet"], cwd=str(REPO_ROOT))
        if diff_p.returncode != 0:
            commit_p = subprocess.run(
                ["git", "commit", "-m", f"Save PS5 Arabi Studio progress ({time.strftime('%Y-%m-%d %H:%M')})"],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
            )
            out_msgs.append((commit_p.stdout + commit_p.stderr).strip())
            if commit_p.returncode != 0:
                raise RuntimeError(commit_p.stderr or commit_p.stdout or "git commit failed")

        pull_p = subprocess.run(
            ["git", "pull", "--rebase", "--autostash"],
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
        )
        out_msgs.append((pull_p.stdout + pull_p.stderr).strip())
        if pull_p.returncode != 0:
            raise RuntimeError(pull_p.stderr or pull_p.stdout or "git pull --rebase --autostash failed")

        push_p = subprocess.run(["git", "push"], cwd=str(REPO_ROOT), capture_output=True, text=True)
        out_msgs.append((push_p.stdout + push_p.stderr).strip())
        if push_p.returncode != 0:
            raise RuntimeError(push_p.stderr or push_p.stdout or "git push failed")

        msg = "✅ تم حفظ التقدم في GitHub! يمكنك الآن حذف هذا الـ Codespace لتصفير استهلاك التخزين."
        cid = _upsert_chat_message("notify", msg, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": msg})
        return {"ok": True, "details": "\n".join(m for m in out_msgs if m)}
    except Exception as e:
        raise HTTPException(status_code=500, detail=str(e))


@app.websocket("/ws")
async def websocket_endpoint(ws: WebSocket):
    await ws.accept()
    ws_clients.append(ws)
    try:
        is_running = active_job_running or (active_proc is not None and active_proc.returncode is None)
        await ws.send_json({
            "type": "sync_state",
            "boot_id": SERVER_BOOT_ID,
            "seq": event_seq,
            "running": is_running,
            "msg_id": current_msg_id if is_running else None,
            "started_at": current_run_started_at if is_running else None,
            "activity": current_activity if is_running else "",
            "messages": chat_history[-MAX_CHAT_HISTORY:],
            "ts": time.strftime("%H:%M:%S"),
        })
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        if ws in ws_clients:
            ws_clients.remove(ws)
    except Exception:
        if ws in ws_clients:
            ws_clients.remove(ws)


if __name__ == "__main__":
    import uvicorn
    uvicorn.run(app, host="0.0.0.0", port=3000, log_level="warning")
