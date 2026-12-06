#!/usr/bin/env python3
"""
PS5 Arabi Studio Backend v2.2 Pro (FastAPI + WebSocket)
Wraps Google Antigravity CLI (agy) with atomic multi-conversation persistence (/tmp/studio_conversations.json),
single-job lock + idle watchdog, WebSocket 20s Ping/Pong keepalive, execution steps tracking,
auto-PNG screenshot conversion, HTTP /api/upload, /api/cleanup_cache, PWA manifest/icon routes,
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
import urllib.request
import uuid
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from datetime import datetime, timezone
from fastapi import FastAPI, File, Form, HTTPException, UploadFile, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, HTMLResponse
from PIL import Image

from ps5_fuse_bridge import CACHE_ROOT, PS5ReverseBridge

REPO_ROOT = Path(__file__).resolve().parent.parent
WORKSPACE_DIR = REPO_ROOT / "workspace"
SCREENSHOTS_DIR = WORKSPACE_DIR / "screenshots"
EXCHANGE_DIR = WORKSPACE_DIR / "exchange"
STATIC_DIR = Path(__file__).resolve().parent / "static"
CONVERSATIONS_PATH = Path("/tmp/studio_conversations.json")
LEGACY_CHAT_HISTORY_PATH = Path("/tmp/studio_chat_history.json")
MAX_CONVERSATIONS = 15
MAX_CHAT_HISTORY = 100
MAX_STEPS_PER_TURN = 120
IDLE_TIMEOUT_SECONDS = float(os.environ.get("AGY_IDLE_TIMEOUT", "900"))
WS_HEARTBEAT_SECONDS = 20.0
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
conversations: List[dict] = []
active_conv_id: str = ""
chat_history: List[dict] = []
event_seq = 0
session_started = False
current_session_id: Optional[str] = None
current_msg_id: Optional[str] = None
current_run_started_at: Optional[float] = None
current_activity: str = ""
stop_requested_msg_id: Optional[str] = None
turn_texts: Dict[str, str] = {}
turn_steps: Dict[str, List[dict]] = {}

_FILTER_LINE_RE = re.compile(
    r"^this request was blocked by gemini's filters(?:\b|[.!:\s]|$)",
    re.IGNORECASE,
)

MODEL_PRESETS = {
    "auto": {"model": "", "effort": ""},
    "gemini-4-hydrogen-xhigh": {"model": "gemini-4-hydrogen-xhigh", "effort": "xhigh"},
    "gemini-4-hydrogen-high": {"model": "gemini-4-hydrogen-high", "effort": "high"},
    "gemini-4-hydrogen-medium": {"model": "gemini-4-hydrogen-medium", "effort": "medium"},
    "gemini-3.8-flash-high": {"model": "gemini-3.8-flash-high", "effort": "high"},
    "claude-opus-4-6-thinking": {"model": "claude-opus-4-6-thinking", "effort": ""},
    "claude-sonnet-4-6": {"model": "claude-sonnet-4-6", "effort": ""},
}

_USAGE_LINE_RE = re.compile(
    r"^(?P<group>.+?)(?:\t+|\s{2,})(?P<window>Weekly|Five Hour)\s+Limit\s+Remaining(?:\t+|\s+)(?P<remaining>\d+)%(?:\t+|\s+)(?P<reset_utc>.+?)\s*$",
    re.IGNORECASE,
)


def _resolve_model_args(model: str, effort: str = "") -> Tuple[str, str]:
    key = (model or "auto").strip()
    preset = MODEL_PRESETS.get(key)
    if preset is not None:
        resolved_model = preset["model"]
        resolved_effort = (effort or preset["effort"] or "").strip().lower()
    else:
        resolved_model = "" if key == "auto" else key
        resolved_effort = (effort or "").strip().lower()
    if resolved_effort not in ("low", "medium", "high", "xhigh", "max"):
        resolved_effort = ""
    return resolved_model, resolved_effort


def _parse_utc_to_iso(raw_ts: str) -> str:
    txt = (raw_ts or "").strip()
    for fmt in ("%Y-%m-%dT%H:%M:%SZ", "%Y-%m-%d %H:%M UTC", "%Y-%m-%d %H:%M:%S UTC", "%Y-%m-%d %H:%M"):
        try:
            dt = datetime.strptime(txt, fmt).replace(tzinfo=timezone.utc)
            return dt.strftime("%Y-%m-%dT%H:%M:%SZ")
        except ValueError:
            continue
    return ""


def _parse_agy_usage(raw_output: str) -> dict:
    groups = {
        "gemini": {"label": "مجموعة Gemini", "raw_name": "Gemini Models", "five_hour": None, "weekly": None},
        "claude": {"label": "مجموعة Claude و GPT", "raw_name": "Claude and GPT models", "five_hour": None, "weekly": None},
    }
    for line in (raw_output or "").replace("\r\n", "\n").splitlines():
        m = _USAGE_LINE_RE.match(line.strip())
        if not m:
            continue
        grp_name = m.group("group").strip()
        grp_key = "claude" if ("claude" in grp_name.lower() or "gpt" in grp_name.lower()) else "gemini"
        win_key = "weekly" if m.group("window").lower() == "weekly" else "five_hour"
        reset_utc = m.group("reset_utc").strip()
        groups[grp_key]["raw_name"] = grp_name
        groups[grp_key][win_key] = {
            "remaining_pct": int(m.group("remaining")),
            "reset_utc": reset_utc,
            "reset_iso": _parse_utc_to_iso(reset_utc),
        }
    return groups


def _atomic_write_json(path: Path, payload: object):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = path.with_name(f".{path.name}.{uuid.uuid4().hex[:6]}.tmp")
    with open(tmp_path, "w", encoding="utf-8") as f:
        f.write(json.dumps(payload, ensure_ascii=False, indent=2))
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp_path, path)


def _make_conversation(title: str = "محادثة جديدة") -> dict:
    now = time.time()
    return {
        "id": f"conv_{int(now * 1000)}_{uuid.uuid4().hex[:5]}",
        "title": title,
        "session_id": None,
        "session_started": False,
        "created_at": now,
        "updated_at": now,
        "messages": [],
    }


def _clean_messages_list(raw_msgs: object) -> Tuple[List[dict], bool]:
    if not isinstance(raw_msgs, list):
        return [], False
    cleaned: List[dict] = []
    changed = False
    for item in raw_msgs[-MAX_CHAT_HISTORY:]:
        if not isinstance(item, dict):
            continue
        copy_item = dict(item)
        if copy_item.get("status") == "running":
            copy_item["status"] = "error" if not copy_item.get("text") else "done"
            changed = True
        cleaned.append(copy_item)
    return cleaned, changed


def _derive_conv_title(text: str) -> str:
    single = " ".join((text or "").strip().split())
    if not single:
        return "محادثة جديدة"
    return (single[:42] + "…") if len(single) > 42 else single


def _get_active_conv() -> dict:
    global active_conv_id
    for c in conversations:
        if c.get("id") == active_conv_id:
            return c
    if not conversations:
        conv = _make_conversation()
        conversations.append(conv)
    active_conv_id = str(conversations[0]["id"])
    return conversations[0]


def _sync_active_conv():
    conv = _get_active_conv()
    conv["session_id"] = current_session_id
    conv["session_started"] = session_started
    conv["messages"] = chat_history[-MAX_CHAT_HISTORY:]


def _trim_conversations():
    global conversations
    if len(conversations) <= MAX_CONVERSATIONS:
        return
    conversations.sort(key=lambda c: float(c.get("updated_at") or 0), reverse=True)
    kept = conversations[:MAX_CONVERSATIONS]
    if active_conv_id and not any(c.get("id") == active_conv_id for c in kept):
        active_conv = next((c for c in conversations if c.get("id") == active_conv_id), None)
        if active_conv:
            kept[-1] = active_conv
    conversations = kept


def _save_conversations():
    try:
        _sync_active_conv()
        _trim_conversations()
        _atomic_write_json(
            CONVERSATIONS_PATH,
            {
                "active_id": active_conv_id,
                "conversations": conversations,
            },
        )
    except Exception:
        pass


def _load_conversations():
    global conversations, active_conv_id, chat_history, current_session_id, session_started
    loaded_convs: List[dict] = []
    loaded_active = ""
    changed = False

    if CONVERSATIONS_PATH.is_file():
        try:
            raw = json.loads(CONVERSATIONS_PATH.read_text(encoding="utf-8"))
            if isinstance(raw, dict) and isinstance(raw.get("conversations"), list):
                loaded_active = str(raw.get("active_id") or "")
                for c in raw["conversations"]:
                    if not isinstance(c, dict) or not c.get("id"):
                        continue
                    msgs, m_changed = _clean_messages_list(c.get("messages"))
                    if m_changed:
                        changed = True
                    loaded_convs.append({
                        "id": str(c["id"]),
                        "title": str(c.get("title") or "محادثة جديدة"),
                        "session_id": c.get("session_id") or None,
                        "session_started": bool(c.get("session_started", False)),
                        "created_at": float(c.get("created_at") or time.time()),
                        "updated_at": float(c.get("updated_at") or time.time()),
                        "messages": msgs,
                    })
        except Exception:
            loaded_convs = []
    elif LEGACY_CHAT_HISTORY_PATH.is_file():
        try:
            legacy = json.loads(LEGACY_CHAT_HISTORY_PATH.read_text(encoding="utf-8"))
            msgs, _ = _clean_messages_list(legacy)
            if msgs:
                first_user = next((m.get("text", "") for m in msgs if m.get("role") == "user"), "")
                conv = _make_conversation(_derive_conv_title(first_user))
                conv["messages"] = msgs
                loaded_convs.append(conv)
                loaded_active = conv["id"]
                changed = True
        except Exception:
            loaded_convs = []

    if not loaded_convs:
        conv = _make_conversation()
        loaded_convs = [conv]
        loaded_active = conv["id"]
        changed = True

    conversations = loaded_convs[:MAX_CONVERSATIONS]
    active = next((c for c in conversations if c["id"] == loaded_active), conversations[0])
    active_conv_id = active["id"]
    chat_history = list(active["messages"])
    current_session_id = active.get("session_id") or None
    session_started = bool(active.get("session_started", False))

    if changed:
        _save_conversations()


def _get_conversations_summary() -> List[dict]:
    ordered = sorted(conversations, key=lambda c: float(c.get("updated_at") or 0), reverse=True)
    out = []
    for c in ordered:
        msgs = c.get("messages") or []
        preview = ""
        for m in reversed(msgs):
            if m.get("role") in ("user", "assistant") and m.get("text"):
                preview = " ".join(str(m["text"]).split())[:60]
                break
        out.append({
            "id": c["id"],
            "title": c.get("title") or "محادثة جديدة",
            "created_at": c.get("created_at", 0),
            "updated_at": c.get("updated_at", 0),
            "message_count": len(msgs),
            "preview": preview,
            "active": (c["id"] == active_conv_id),
        })
    return out


def _upsert_chat_message(
    role: str,
    text: str,
    msg_id: str = "",
    status: str = "done",
    screenshot: str = "",
    error_code: str = "",
    retryable: bool = False,
    steps: Optional[List[dict]] = None,
    duration_sec: Optional[int] = None,
) -> str:
    global chat_history
    conv = _get_active_conv()
    conv["updated_at"] = time.time()
    if role == "user" and (conv.get("title") in ("", "محادثة جديدة")):
        conv["title"] = _derive_conv_title(text)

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
                if steps is not None:
                    item["steps"] = list(steps)
                if duration_sec is not None:
                    item["duration_sec"] = int(duration_sec)
                item["ts"] = time.strftime("%H:%M:%S")
                _save_conversations()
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
    if steps is not None:
        entry["steps"] = list(steps)
    if duration_sec is not None:
        entry["duration_sec"] = int(duration_sec)
    chat_history.append(entry)
    if len(chat_history) > MAX_CHAT_HISTORY:
        del chat_history[: len(chat_history) - MAX_CHAT_HISTORY]
    _save_conversations()
    return entry_id


_load_conversations()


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


def _dir_size_bytes(path: Path) -> int:
    if not path.exists():
        return 0
    total = 0
    for root, _dirs, files in os.walk(path):
        for fn in files:
            fp = os.path.join(root, fn)
            try:
                total += os.path.getsize(fp)
            except OSError:
                pass
    return total


def _remove_path_safe(path: Path) -> int:
    if not path.exists():
        return 0
    sz = _dir_size_bytes(path) if path.is_dir() else (path.stat().st_size if path.is_file() else 0)
    try:
        if path.is_dir():
            shutil.rmtree(path, ignore_errors=True)
        else:
            path.unlink(missing_ok=True)
    except Exception:
        return 0
    return sz


def get_bore_info() -> Tuple[str, Optional[int]]:
    log_file = Path("/tmp/bore_tunnel.log")
    if not log_file.exists():
        return "", None
    txt = log_file.read_text(errors="ignore")
    matches = re.findall(r"listening at ([A-Za-z0-9.-]+:(\d+))", txt)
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


def _get_system_metrics() -> dict:
    target = "/workspaces" if os.path.exists("/workspaces") else str(REPO_ROOT)
    du = shutil.disk_usage(target)
    disk_total_gb = round(du.total / (1024 ** 3), 1)
    disk_used_gb = round(du.used / (1024 ** 3), 1)
    disk_free_gb = round(du.free / (1024 ** 3), 1)
    disk_pct = round((du.used / du.total) * 100, 1) if du.total else 0.0

    mem_total, mem_avail = 0, 0
    if os.path.exists("/proc/meminfo"):
        try:
            with open("/proc/meminfo", "r", encoding="utf-8") as f:
                for line in f:
                    parts = line.split(":")
                    if len(parts) == 2:
                        k = parts[0].strip()
                        v = parts[1].strip().split()[0]
                        if k == "MemTotal":
                            mem_total = int(v) * 1024
                        elif k == "MemAvailable":
                            mem_avail = int(v) * 1024
        except Exception:
            pass
    mem_used = max(0, mem_total - mem_avail)
    ram_total_gb = round(mem_total / (1024 ** 3), 1)
    ram_used_gb = round(mem_used / (1024 ** 3), 1)
    ram_pct = round((mem_used / mem_total) * 100, 1) if mem_total else 0.0

    cpu_count = os.cpu_count() or 1
    load1, load5, load15 = (0.0, 0.0, 0.0)
    if hasattr(os, "getloadavg"):
        try:
            load1, load5, load15 = os.getloadavg()
        except Exception:
            pass

    uptime_sec = 0.0
    if os.path.exists("/proc/uptime"):
        try:
            with open("/proc/uptime", "r", encoding="utf-8") as f:
                uptime_sec = float(f.read().split()[0])
        except Exception:
            pass

    tmp_bytes = 0
    try:
        for entry in os.scandir("/tmp"):
            try:
                if entry.is_file(follow_symlinks=False):
                    tmp_bytes += entry.stat().st_size
                elif entry.is_dir(follow_symlinks=False):
                    for sub in os.scandir(entry.path):
                        try:
                            if sub.is_file(follow_symlinks=False):
                                tmp_bytes += sub.stat().st_size
                        except OSError:
                            pass
            except OSError:
                pass
    except Exception:
        pass
    tmp_mb = round(tmp_bytes / (1024 * 1024), 1)
    cache_bytes = _dir_size_bytes(Path(CACHE_ROOT))
    cache_mb = round(cache_bytes / (1024 * 1024), 1)

    return {
        "disk": {
            "total_gb": disk_total_gb,
            "used_gb": disk_used_gb,
            "free_gb": disk_free_gb,
            "used_pct": disk_pct,
        },
        "ram": {
            "total_gb": ram_total_gb,
            "used_gb": ram_used_gb,
            "used_pct": ram_pct,
        },
        "cpu": {
            "count": cpu_count,
            "load_1m": round(load1, 2),
            "load_5m": round(load5, 2),
            "load_15m": round(load15, 2),
        },
        "uptime_sec": int(uptime_sec),
        "tmp_mb": tmp_mb,
        "cache_mb": cache_mb,
    }


def _fetch_gh_billing_sync(token: str) -> Optional[dict]:
    try:
        req = urllib.request.Request(
            "https://api.github.com/user/billing/codespaces",
            headers={
                "Authorization": f"Bearer {token}",
                "Accept": "application/vnd.github+json",
                "User-Agent": "ps5-arabi-studio",
            },
        )
        with urllib.request.urlopen(req, timeout=3.0) as resp:
            if resp.status == 200:
                return json.loads(resp.read().decode("utf-8"))
    except Exception:
        pass
    return None


async def _fetch_gh_billing() -> Optional[dict]:
    token = os.environ.get("GH_BILLING_TOKEN", "").strip()
    if not token:
        return None
    loop = asyncio.get_running_loop()
    return await loop.run_in_executor(None, _fetch_gh_billing_sync, token)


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


def _build_sync_state_payload() -> dict:
    is_running = active_job_running or (active_proc is not None and active_proc.returncode is None)
    return {
        "type": "sync_state",
        "boot_id": SERVER_BOOT_ID,
        "seq": event_seq,
        "running": is_running,
        "msg_id": current_msg_id if is_running else None,
        "started_at": current_run_started_at if is_running else None,
        "activity": current_activity if is_running else "",
        "conversation_id": active_conv_id,
        "conversations": _get_conversations_summary(),
        "messages": chat_history[-MAX_CHAT_HISTORY:],
        "ts": time.strftime("%H:%M:%S"),
    }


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
    """Detect real Gemini filter block messages only on standalone non-fenced lines."""
    if not text:
        return False
    in_fence = False
    for raw_line in text.replace("\r\n", "\n").split("\n"):
        stripped = raw_line.strip()
        if stripped.startswith("```"):
            in_fence = not in_fence
            continue
        if in_fence or not stripped:
            continue
        if _FILTER_LINE_RE.match(stripped):
            return True
    return False


def _classify_agy_error(text: str) -> Optional[Tuple[str, str, bool]]:
    if not text or not text.strip():
        return None
    if _is_filter_blocked(text):
        return (
            "filter_blocked",
            "🛡️ تم حظر الرد بواسطة فلتر أمان Gemini — أُعيد ضبط الجلسة تلقائياً لبدء جلسة جديدة نظيفة.",
            True,
        )
    low = text.lower()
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


def _extract_step_info(obj: dict) -> Optional[dict]:
    if not isinstance(obj, dict):
        return None
    ev_type = str(obj.get("type", "")).lower()
    su = obj.get("step_update") if isinstance(obj.get("step_update"), dict) else {}
    step_type = str(su.get("step_type", "")).lower()

    is_tool_call = (
        ev_type in ("tool_use", "tool_call", "function_call")
        or step_type in ("tool_call", "tool_use", "function_call", "tool_execution", "command_execution")
        or "tool_name" in obj
        or "tool_name" in su
    )
    if is_tool_call:
        tool_name = str(obj.get("tool_name") or su.get("tool_name") or obj.get("name") or su.get("name") or "").strip()
        detail = str(su.get("tool_summary") or obj.get("tool_summary") or su.get("title") or obj.get("title") or "").strip()
        if not detail:
            args = obj.get("input") or su.get("input") or obj.get("arguments") or su.get("arguments") or {}
            if isinstance(args, dict):
                for key in ("toolSummary", "CommandLine", "command", "Path", "path", "query", "Description"):
                    val = args.get(key)
                    if isinstance(val, str) and val.strip():
                        detail = val.strip()
                        break
        if detail and len(detail) > 64:
            detail = detail[:61] + "..."
        if tool_name and detail:
            label = f"⚙️ {tool_name}: {detail}"
        elif tool_name:
            label = f"⚙️ {tool_name}"
        elif detail:
            label = f"⚙️ {detail}"
        else:
            label = "⚙️ تنفيذ أداة"
        return {"kind": "tool", "label": label}

    if ev_type in ("thinking", "thought", "reasoning") or step_type in ("thinking", "thought", "reasoning"):
        return {"kind": "thinking", "label": "⏳ التفكير والتحليل"}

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


@app.get("/manifest.json")
async def pwa_manifest():
    manifest_path = STATIC_DIR / "manifest.json"
    if not manifest_path.is_file():
        raise HTTPException(status_code=404, detail="manifest.json not found")
    return FileResponse(manifest_path, media_type="application/manifest+json")


@app.get("/icon.svg")
async def pwa_icon():
    icon_path = STATIC_DIR / "icon.svg"
    if not icon_path.is_file():
        raise HTTPException(status_code=404, detail="icon.svg not found")
    return FileResponse(icon_path, media_type="image/svg+xml")


@app.get("/health")
async def health():
    return {"ok": True, "free_gb": _get_free_gb()}


@app.get("/api/usage")
async def api_usage():
    agy_info = check_agy_installed()
    groups = {
        "gemini": {"label": "مجموعة Gemini", "raw_name": "Gemini Models", "five_hour": None, "weekly": None},
        "claude": {"label": "مجموعة Claude و GPT", "raw_name": "Claude and GPT models", "five_hour": None, "weekly": None},
    }
    raw_out = ""
    agy_error = None
    if not agy_info["installed"]:
        agy_error = "أداة Antigravity CLI (agy) غير مثبتة بعد."
    else:
        env = os.environ.copy()
        env["PATH"] = f"{Path.home() / '.local/bin'}:{REPO_ROOT / '.venv/bin'}:{env.get('PATH', '')}"
        try:
            proc = await asyncio.create_subprocess_exec(
                agy_info["path"],
                "-p",
                "/usage",
                cwd=str(REPO_ROOT),
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
                env=env,
            )
            stdout_b, stderr_b = await asyncio.wait_for(proc.communicate(), timeout=20.0)
            raw_out = stdout_b.decode("utf-8", errors="replace").strip()
            raw_err = stderr_b.decode("utf-8", errors="replace").strip()
            if proc.returncode != 0 and not raw_out:
                agy_error = raw_err or f"فشل agy /usage برمز {proc.returncode}"
            else:
                groups = _parse_agy_usage(raw_out)
        except asyncio.TimeoutError:
            agy_error = "انتهت مهلة قراءة الرصيد من agy (20 ثانية)."
        except Exception as e:
            agy_error = f"تعذر تشغيل agy /usage: {e}"

    system_metrics = _get_system_metrics()
    tunnel_ep, tunnel_port = get_bore_info()
    ps5_stat = bridge.status()
    ps5_info = {
        "connected": bool(ps5_stat.get("connected")),
        "title_id": ps5_stat.get("title_id") or "",
        "ps5_ip": ps5_stat.get("ps5_ip") or "",
        "files_indexed": ps5_stat.get("files_indexed", 0),
        "tunnel": tunnel_ep or "",
        "tunnel_port": tunnel_port or 0,
        "tunnel_addr": tunnel_ep or "غير متصل",
        "telegram_configured": bool(os.environ.get("TG_BOT_TOKEN") and os.environ.get("TG_CHAT_ID")),
    }
    gh_billing = await _fetch_gh_billing()

    return {
        "ok": True,
        "raw": raw_out,
        "agy_error": agy_error,
        "fetched_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "groups": groups,
        "system": system_metrics,
        "ps5": ps5_info,
        "github": {
            "billing": gh_billing,
            "actions_url": "https://github.com/yassrrrt7-lgtm/ps5-arabi-poc/actions",
            "billing_url": "https://github.com/settings/billing/summary",
        },
    }


@app.get("/api/status")
async def api_status():
    is_running = active_job_running or (active_proc is not None and active_proc.returncode is None)
    tunnel_ep, tunnel_port = get_bore_info()
    cache_bytes = _dir_size_bytes(Path(CACHE_ROOT))
    ps5_st = bridge.status()
    return {
        "ps5": ps5_st,
        "transfer": ps5_st.get("transfer", {}),
        "tunnel": tunnel_ep,
        "tunnel_port": tunnel_port,
        "free_gb": _get_free_gb(),
        "cache_mb": round(cache_bytes / (1024 * 1024), 1),
        "agy": check_agy_installed(),
        "running": is_running,
        "msg_id": current_msg_id if is_running else None,
        "started_at": current_run_started_at if is_running else None,
        "activity": current_activity if is_running else "",
        "session_id": current_session_id,
        "conversation_id": active_conv_id,
        "boot_id": SERVER_BOOT_ID,
        "telegram_configured": bool(os.environ.get("TG_BOT_TOKEN") and os.environ.get("TG_CHAT_ID")),
    }


@app.post("/api/cleanup_cache")
async def cleanup_cache():
    """Safely clears temporary PS5 block cache and temp artifacts without touching active sessions or workspace."""
    freed = 0
    cache_root = Path(CACHE_ROOT)
    if cache_root.exists():
        active_tid = bridge.title_id if bridge.connected else ""
        for entry in list(cache_root.iterdir()):
            if active_tid and entry.name == active_tid and entry.is_dir():
                blocks_dir = entry / "blocks"
                freed += _remove_path_safe(blocks_dir)
                blocks_dir.mkdir(parents=True, exist_ok=True)
            else:
                freed += _remove_path_safe(entry)
    cache_root.mkdir(parents=True, exist_ok=True)

    with bridge._pkg_cache_lock:
        bridge._pkg_cache.clear()
    bridge.bytes_pulled = 0

    for raw_shot in SCREENSHOTS_DIR.glob("raw_*"):
        freed += _remove_path_safe(raw_shot)

    for pattern in ("agy_auth_restore*", "raw_*", "*.blk.tmp"):
        for tmp_item in Path("/tmp").glob(pattern):
            freed += _remove_path_safe(tmp_item)

    pip_cache = Path.home() / ".cache/pip"
    if pip_cache.exists():
        freed += _remove_path_safe(pip_cache)

    freed_mb = round(freed / (1024 * 1024), 2)
    free_gb = _get_free_gb()
    msg = f"🧹 تم تنظيف الكاش المؤقت ({freed_mb} MB) — المساحة الحرة الآن: {free_gb} GB"
    cid = _upsert_chat_message("notify", msg, status="done")
    await broadcast({"type": "notify", "chat_id": cid, "text": msg})
    return {
        "ok": True,
        "freed_bytes": freed,
        "freed_mb": freed_mb,
        "free_gb": free_gb,
        "cache_mb": round(_dir_size_bytes(cache_root) / (1024 * 1024), 1),
    }


@app.get("/api/conversations")
async def list_conversations():
    return {
        "active_id": active_conv_id,
        "conversations": _get_conversations_summary(),
    }


@app.post("/api/conversations/new")
async def create_conversation():
    global session_started, current_session_id, current_msg_id, current_run_started_at, current_activity, stop_requested_msg_id
    global active_conv_id, chat_history
    if active_job_running or (active_proc is not None and active_proc.returncode is None):
        await stop_agent()
    _sync_active_conv()
    cur_conv = _get_active_conv()
    if cur_conv.get("messages"):
        new_conv = _make_conversation()
        conversations.insert(0, new_conv)
        active_conv_id = new_conv["id"]
    else:
        cur_conv["title"] = "محادثة جديدة"
        cur_conv["updated_at"] = time.time()
    chat_history = []
    session_started = False
    current_session_id = None
    current_msg_id = None
    current_run_started_at = None
    current_activity = ""
    stop_requested_msg_id = None
    turn_texts.clear()
    turn_steps.clear()
    event_history.clear()
    _save_conversations()
    await broadcast(_build_sync_state_payload())
    return {
        "ok": True,
        "active_id": active_conv_id,
        "conversations": _get_conversations_summary(),
    }


@app.post("/api/conversations/{conv_id}/select")
async def select_conversation(conv_id: str):
    global active_conv_id, chat_history, session_started, current_session_id, current_msg_id, current_run_started_at, current_activity, stop_requested_msg_id
    if active_job_running or (active_proc is not None and active_proc.returncode is None):
        raise HTTPException(status_code=409, detail="أوقف المهمة الحالية قبل تبديل المحادثة.")
    target = next((c for c in conversations if c.get("id") == conv_id), None)
    if not target:
        raise HTTPException(status_code=404, detail="المحادثة غير موجودة.")
    _sync_active_conv()
    active_conv_id = target["id"]
    chat_history = list(target.get("messages") or [])
    current_session_id = target.get("session_id") or None
    session_started = bool(target.get("session_started", False))
    current_msg_id = None
    current_run_started_at = None
    current_activity = ""
    stop_requested_msg_id = None
    turn_texts.clear()
    turn_steps.clear()
    event_history.clear()
    _save_conversations()
    await broadcast(_build_sync_state_payload())
    return {
        "ok": True,
        "active_id": active_conv_id,
        "conversations": _get_conversations_summary(),
    }


@app.delete("/api/conversations/{conv_id}")
async def delete_conversation(conv_id: str):
    global active_conv_id, chat_history, session_started, current_session_id, current_msg_id, current_run_started_at, current_activity, stop_requested_msg_id
    is_running = active_job_running or (active_proc is not None and active_proc.returncode is None)
    if conv_id == active_conv_id and is_running:
        raise HTTPException(status_code=409, detail="أوقف المهمة الحالية قبل حذف هذه المحادثة.")
    idx = next((i for i, c in enumerate(conversations) if c.get("id") == conv_id), -1)
    if idx < 0:
        raise HTTPException(status_code=404, detail="المحادثة غير موجودة.")
    conversations.pop(idx)
    if not conversations:
        fresh = _make_conversation()
        conversations.append(fresh)
    switched = False
    if conv_id == active_conv_id:
        switched = True
        next_conv = conversations[0]
        active_conv_id = next_conv["id"]
        chat_history = list(next_conv.get("messages") or [])
        current_session_id = next_conv.get("session_id") or None
        session_started = bool(next_conv.get("session_started", False))
        current_msg_id = None
        current_run_started_at = None
        current_activity = ""
        stop_requested_msg_id = None
        turn_texts.clear()
        turn_steps.clear()
        event_history.clear()
    _save_conversations()
    if switched:
        await broadcast(_build_sync_state_payload())
    else:
        await broadcast({"type": "conversations", "active_id": active_conv_id, "conversations": _get_conversations_summary()})
    return {
        "ok": True,
        "active_id": active_conv_id,
        "conversations": _get_conversations_summary(),
    }


@app.post("/api/internal/notify")
async def internal_notify(body: dict):
    msg = body.get("message", "")
    cid = _upsert_chat_message("notify", msg, status="done")
    await broadcast({"type": "notify", "chat_id": cid, "text": msg})
    return {"ok": True}


def _send_tg_sync(text: str):
    tok = os.environ.get("TG_BOT_TOKEN", "")
    cid = os.environ.get("TG_CHAT_ID", "")
    if tok and cid:
        try:
            import requests
            requests.post(
                f"https://api.telegram.org/bot{tok}/sendMessage",
                json={"chat_id": cid, "text": text, "parse_mode": "HTML"},
                timeout=10,
            )
        except Exception:
            pass


@app.post("/api/ps5/push")
async def api_ps5_push(body: dict):
    try:
        target = (body.get("target") or "backport").strip() or "backport"
        res = await asyncio.to_thread(bridge.push_backport, body["title_id"], body["local_file"], body["rel_dest"], target)
        mb = res["bytes"] / (1024 * 1024)
        spd = res.get("speed_mbps", 0.0)
        txt = f"🚀 تم دفع الباتش إلى {body['title_id']}: {body['rel_dest']} ({mb:.2f} MB — {spd:.2f} MB/s)"
        cid = _upsert_chat_message("notify", txt, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": txt})
        asyncio.create_task(asyncio.to_thread(_send_tg_sync, txt))
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/backports/{title_id}")
async def api_backports_list(title_id: str, target: str = "backport"):
    try:
        tgt = (target or "backport").strip() or "backport"
        items = await asyncio.to_thread(bridge.list_backport, title_id, tgt)
        return {"ok": True, "title_id": title_id, "target": tgt, "files": items}
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/backports/delete")
async def api_backports_delete(body: dict):
    title_id = (body.get("title_id") or "").strip()
    rel_path = (body.get("rel_path") or "").strip()
    target = (body.get("target") or "backport").strip() or "backport"
    if not title_id:
        raise HTTPException(status_code=400, detail="title_id is required")
    try:
        res = await asyncio.to_thread(bridge.delete_backport, title_id, rel_path, target)
        target_lbl = rel_path if rel_path and rel_path != "*" else "كامل باكبورت اللعبة"
        txt = f"🗑️ تم حذف {target_lbl} من {title_id}"
        cid = _upsert_chat_message("notify", txt, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": txt})
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/workspace/usage")
async def api_workspace_usage():
    items = []
    if WORKSPACE_DIR.exists():
        for entry in sorted(WORKSPACE_DIR.iterdir(), key=lambda p: p.name):
            if not entry.is_dir():
                continue
            if entry.name in ("exchange", "screenshots"):
                continue
            sz = _dir_size_bytes(entry)
            items.append({
                "name": entry.name,
                "bytes": sz,
                "mb": round(sz / (1024 * 1024), 2),
            })
    total_bytes = sum(x["bytes"] for x in items)
    return {"ok": True, "folders": items, "total_bytes": total_bytes, "total_mb": round(total_bytes / (1024 * 1024), 2)}


@app.post("/api/workspace/clean")
async def api_workspace_clean(body: dict):
    folder = (body.get("folder") or "").strip()
    if not folder or "/" in folder or "\\" in folder or ".." in folder or folder in ("exchange", "screenshots", "studio", ".agents", "ps5_hub"):
        raise HTTPException(status_code=400, detail="اسم مجلد غير صالح أو محمي")
    target = (WORKSPACE_DIR / folder).resolve()
    ws_root = WORKSPACE_DIR.resolve()
    if target.parent != ws_root or not target.exists() or not target.is_dir():
        raise HTTPException(status_code=404, detail="المجلد غير موجود في workspace/")
    freed = _remove_path_safe(target)
    return {"ok": True, "folder": folder, "freed_bytes": freed, "freed_mb": round(freed / (1024 * 1024), 2)}


@app.post("/api/ps5/pull_file")
async def api_ps5_pull_file(body: dict):
    rel_path = (body.get("rel_path") or "").strip()
    local_out = (body.get("local_out_path") or "").strip()
    if not rel_path or not local_out:
        raise HTTPException(status_code=400, detail="rel_path and local_out_path are required")
    loop = asyncio.get_running_loop()
    cid = _upsert_chat_message("notify", f"⬇️ جاري سحب الملف بسرعة عالية: {rel_path} ...", status="running")
    await broadcast({"type": "notify", "chat_id": cid, "text": f"⬇️ جاري سحب الملف بسرعة عالية: {rel_path} ..."})
    last_pct = [-1]
    t0 = time.time()

    def _on_progress(done: int, total: int):
        if total <= 0:
            return
        pct = int(done * 100 // total)
        if pct == last_pct[0] and done < total:
            return
        last_pct[0] = pct
        elapsed = max(0.01, time.time() - t0)
        mb_s = (done / (1024 * 1024)) / elapsed
        bar_fill = pct // 10
        bar = "█" * bar_fill + "░" * (10 - bar_fill)
        txt = f"⬇️ سحب {rel_path}: [{bar}] {pct}% ({done / (1024 * 1024):.1f}/{total / (1024 * 1024):.1f} MB — {mb_s:.1f} MB/s)"
        _upsert_chat_message("notify", txt, msg_id=cid, status="running")
        loop.call_soon_threadsafe(
            lambda t=txt: asyncio.create_task(broadcast({"type": "notify", "chat_id": cid, "text": t}))
        )

    try:
        res = await asyncio.to_thread(bridge.ps5_pull_file, rel_path, local_out, _on_progress)
        elapsed = max(0.01, time.time() - t0)
        mb_s = (res["pulled"] / (1024 * 1024)) / elapsed if res["pulled"] > 0 else 0.0
        done_txt = f"✅ تم سحب الملف: {rel_path} ({res['bytes']:,} بايت — {mb_s:.1f} MB/s)"
        _upsert_chat_message("notify", done_txt, msg_id=cid, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": done_txt})
        return res
    except Exception as e:
        err_txt = f"❌ تعذر سحب الملف {rel_path}: {e}"
        _upsert_chat_message("notify", err_txt, msg_id=cid, status="error")
        await broadcast({"type": "notify", "chat_id": cid, "text": err_txt})
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/push_pkg")
async def api_ps5_push_pkg(body: dict):
    try:
        res = await asyncio.to_thread(bridge.push_pkg, body["local_file"], body.get("filename", ""))
        txt = f"📦 تم دفع الحزمة إلى السوني: {res['remote_path']} ({res['bytes']:,} بايت)"
        cid = _upsert_chat_message("notify", txt, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": txt})
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/update_hub")
async def api_ps5_update_hub(body: dict = None):
    try:
        local_elf = (body or {}).get("local_elf", "") if isinstance(body, dict) else ""
        res = await asyncio.to_thread(bridge.self_update_hub, local_elf)
        txt = f"🔄 تم إرسال التحديث الذاتي لـ arabi_hub.elf ({res['bytes']:,} بايت) — جاري إعادة التشغيل التلقائي على السوني..."
        cid = _upsert_chat_message("notify", txt, status="done")
        await broadcast({"type": "notify", "chat_id": cid, "text": txt})
        asyncio.create_task(asyncio.to_thread(_send_tg_sync, txt))
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/overlay_log")
async def api_ps5_overlay_log():
    try:
        log_text = await asyncio.to_thread(bridge.read_overlay_log)
        return {"ok": True, "log": log_text}
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/pull_target")
async def api_ps5_pull_target(body: dict):
    try:
        res = await asyncio.to_thread(
            bridge.pull_target_file,
            body["title_id"],
            body["rel_path"],
            body["local_out_path"],
            body.get("target", "kraken"),
        )
        return res
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/afr_probe")
async def api_ps5_afr_probe(title_id: str = ""):
    try:
        return await asyncio.to_thread(bridge.afr_probe, title_id)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/ram_scan_gxt2")
async def api_ps5_ram_scan_gxt2(title_id: str = ""):
    try:
        return await asyncio.to_thread(bridge.ram_scan_gxt2, title_id)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/vision_probe")
async def api_ps5_vision_probe(title_id: str = ""):
    try:
        return await asyncio.to_thread(bridge.vision_probe, title_id)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/vision_show")
async def api_ps5_vision_show(body: dict = None):
    try:
        b = body if isinstance(body, dict) else {}
        text = str(b.get("text", ""))
        host = str(b.get("host", ""))
        return await asyncio.to_thread(bridge.vision_show, text, host)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/afr_hook")
async def api_ps5_afr_hook(body: dict = None):
    try:
        tid = (body or {}).get("title_id", "") if isinstance(body, dict) else ""
        return await asyncio.to_thread(bridge.afr_hook, tid)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/dump_eboot")
async def api_ps5_dump_eboot(body: dict = None):
    try:
        tid = (body or {}).get("title_id", "") if isinstance(body, dict) else ""
        return await asyncio.to_thread(bridge.dump_eboot_mem, tid)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.post("/api/ps5/synapse_arena_test")
async def api_ps5_synapse_arena_test(body: dict = None):
    try:
        tid = (body or {}).get("title_id", "") if isinstance(body, dict) else ""
        return await asyncio.to_thread(bridge.synapse_arena_test, tid)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/xray_probe")
async def api_ps5_xray_probe(title_id: str = ""):
    try:
        return await asyncio.to_thread(bridge.xray_probe, title_id)
    except Exception as e:
        raise HTTPException(status_code=400, detail=str(e))


@app.get("/api/ps5/pkg_stat")
async def api_ps5_pkg_stat(title_id: str = ""):
    try:
        return await asyncio.to_thread(bridge.refresh_pkg_stat, title_id)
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


UPLOAD_CHUNKS_ROOT = Path("/tmp/ps5_upload_chunks")
UPLOAD_CHUNKS_ROOT.mkdir(parents=True, exist_ok=True)


@app.post("/api/upload_chunk")
async def upload_chunk(
    file: UploadFile = File(...),
    upload_id: str = Form(...),
    chunk_index: int = Form(...),
    total_chunks: int = Form(...),
    filename: str = Form(...),
):
    """Receive 4 MB file chunks and merge atomically into workspace/exchange/."""
    clean_id = re.sub(r"[^a-zA-Z0-9_-]", "", upload_id or "")
    safe_name = os.path.basename(filename or "").strip()
    if not clean_id or not safe_name or ".." in safe_name or total_chunks < 1 or chunk_index < 0 or chunk_index >= total_chunks:
        raise HTTPException(status_code=400, detail="معاملات رفع القطعة غير صالحة")

    chunk_dir = UPLOAD_CHUNKS_ROOT / clean_id
    chunk_dir.mkdir(parents=True, exist_ok=True)
    part_path = chunk_dir / f"{chunk_index:06d}.part"
    part_path.write_bytes(await file.read())

    received = sum(1 for i in range(total_chunks) if (chunk_dir / f"{i:06d}.part").is_file())
    if received < total_chunks:
        return {
            "ok": True,
            "merged": False,
            "chunk_index": chunk_index,
            "received": received,
            "total_chunks": total_chunks,
        }

    EXCHANGE_DIR.mkdir(parents=True, exist_ok=True)
    final_path = EXCHANGE_DIR / safe_name
    tmp_out = EXCHANGE_DIR / f".{safe_name}.{clean_id}.tmp"
    try:
        with open(tmp_out, "wb") as out_f:
            for i in range(total_chunks):
                p = chunk_dir / f"{i:06d}.part"
                with open(p, "rb") as in_f:
                    shutil.copyfileobj(in_f, out_f, length=1024 * 1024)
        os.replace(tmp_out, final_path)
    finally:
        shutil.rmtree(chunk_dir, ignore_errors=True)
        if tmp_out.exists():
            tmp_out.unlink(missing_ok=True)

    rel_path = f"workspace/exchange/{safe_name}"
    msg = f"📥 تم رفع الملف الكبير بنجاح: {rel_path}"
    cid = _upsert_chat_message("notify", msg, status="done")
    await broadcast({"type": "notify", "chat_id": cid, "text": msg})
    return {"ok": True, "merged": True, "path": rel_path, "name": safe_name, "size": final_path.stat().st_size}


@app.get("/api/download_workspace")
async def download_workspace_file(path: str):
    """Fast direct download for any file inside workspace/."""
    rel = (path or "").strip().lstrip("/")
    if rel.startswith("workspace/"):
        rel = rel[len("workspace/"):]
    if not rel or ".." in rel:
        raise HTTPException(status_code=400, detail="مسار غير صالح")
    ws_root = WORKSPACE_DIR.resolve()
    target = (ws_root / rel).resolve()
    if not target.is_relative_to(ws_root) or not target.is_file():
        raise HTTPException(status_code=404, detail="الملف غير موجود")
    return FileResponse(target, filename=target.name)


@app.post("/api/agent/run")
async def run_agent(
    prompt: str = Form(...),
    model: str = Form("auto"),
    effort: str = Form(""),
    mode: str = Form("auto"),
    screenshot_path: str = Form(""),
    continue_session: bool = Form(True),
):
    global active_proc, active_job_running, session_started, current_session_id
    global current_msg_id, current_run_started_at, current_activity, stop_requested_msg_id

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
        stop_requested_msg_id = None
        current_msg_id = msg_id
        current_run_started_at = started_at
        current_activity = "⏳ جاري التفكير..."
        turn_texts[msg_id] = ""
        turn_steps[msg_id] = []
        if len(turn_texts) > 80:
            for old_key in list(turn_texts.keys())[:-40]:
                turn_texts.pop(old_key, None)
                turn_steps.pop(old_key, None)

        _upsert_chat_message("user", prompt, msg_id=msg_id, status="done", screenshot=screenshot_path)
        _upsert_chat_message("assistant", "", msg_id=msg_id, status="running", steps=[], duration_sec=0)
        await broadcast({
            "type": "user",
            "msg_id": msg_id,
            "text": prompt,
            "screenshot": screenshot_path,
            "conversations": _get_conversations_summary(),
        })

        cmd = [agy_info["path"], "-p", full_prompt, "--output-format", "stream-json"] + (
            ["--dangerously-skip-permissions"] if mode == "auto" else ["--mode", mode]
        )
        resolved_model, resolved_effort = _resolve_model_args(model, effort)
        if resolved_model:
            cmd.extend(["--model", resolved_model])
        if resolved_effort:
            cmd.extend(["--effort", resolved_effort])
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
        global active_proc, active_job_running, session_started, current_session_id
        global current_msg_id, current_run_started_at, current_activity, stop_requested_msg_id
        done_sent = False
        classified_emitted = False
        timed_out = False
        last_err_text = ""
        last_output_at = time.monotonic()

        def _elapsed_sec() -> int:
            return max(0, int(round(time.time() - started_at)))

        async def _emit_classified_error(code: str, msg_text: str, retryable: bool):
            global session_started, current_session_id
            nonlocal classified_emitted
            if code == "filter_blocked":
                session_started = False
                current_session_id = None
            if not classified_emitted:
                classified_emitted = True
                steps_now = turn_steps.get(msg_id, [])
                elapsed_now = _elapsed_sec()
                _upsert_chat_message(
                    "assistant",
                    turn_texts.get(msg_id, ""),
                    msg_id=msg_id,
                    status="error",
                    error_code=code,
                    retryable=retryable,
                    steps=steps_now,
                    duration_sec=elapsed_now,
                )
                err_cid = _upsert_chat_message("error", msg_text, msg_id=msg_id, status="error", error_code=code, retryable=retryable)
                await broadcast({
                    "type": "error",
                    "chat_id": err_cid,
                    "msg_id": msg_id,
                    "error_code": code,
                    "filter_blocked": (code == "filter_blocked"),
                    "retryable": retryable,
                    "steps_count": len(steps_now),
                    "duration_sec": elapsed_now,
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

        async def _record_step(step: dict):
            steps_list = turn_steps.setdefault(msg_id, [])
            if len(steps_list) >= MAX_STEPS_PER_TURN:
                return
            if step["kind"] == "thinking" and steps_list and steps_list[-1].get("kind") == "thinking":
                return
            entry = {
                "kind": step["kind"],
                "label": step["label"],
                "ts": time.strftime("%H:%M:%S"),
            }
            steps_list.append(entry)
            _upsert_chat_message(
                "assistant",
                turn_texts.get(msg_id, ""),
                msg_id=msg_id,
                status="running",
                steps=steps_list,
                duration_sec=_elapsed_sec(),
            )
            await broadcast({
                "type": "step",
                "msg_id": msg_id,
                "step": entry,
                "steps_count": len(steps_list),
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

                            step_info = _extract_step_info(obj)
                            if step_info:
                                await _record_step(step_info)

                            resp = _extract_response_text(obj)
                            if resp:
                                cls = _classify_agy_error(resp)
                                if cls:
                                    await _emit_classified_error(*cls)
                                    continue
                                turn_texts[msg_id] = resp
                                _upsert_chat_message(
                                    "assistant",
                                    resp,
                                    msg_id=msg_id,
                                    status="running",
                                    steps=turn_steps.get(msg_id, []),
                                    duration_sec=_elapsed_sec(),
                                )

                            su = obj.get("step_update")
                            if isinstance(su, dict) and su.get("step_type") == "agent_response" and isinstance(su.get("text_delta"), str):
                                candidate = turn_texts.get(msg_id, "") + su["text_delta"]
                                cls = _classify_agy_error(candidate)
                                if cls:
                                    await _emit_classified_error(*cls)
                                    continue
                                turn_texts[msg_id] = candidate
                                _upsert_chat_message(
                                    "assistant",
                                    candidate,
                                    msg_id=msg_id,
                                    status="running",
                                    steps=turn_steps.get(msg_id, []),
                                    duration_sec=_elapsed_sec(),
                                )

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
                        _upsert_chat_message(
                            "assistant",
                            turn_texts[msg_id],
                            msg_id=msg_id,
                            status="running",
                            steps=turn_steps.get(msg_id, []),
                            duration_sec=_elapsed_sec(),
                        )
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

            def _sample_active_cpu_ticks(root_pid: int) -> int:
                """Sum CPU jiffies (utime+stime) of active worker subprocesses via /proc."""
                total = 0
                worker_comms = ("cp", "wine", "wine64", "wineserver", "python", "python3", "fpkg-cli", "orbis-pub-cmd", "curl", "rsync")
                try:
                    for entry in os.scandir("/proc"):
                        if not entry.name.isdigit():
                            continue
                        try:
                            with open(f"/proc/{entry.name}/stat", "r", encoding="utf-8", errors="ignore") as f:
                                stat_line = f.read()
                            rparen = stat_line.rfind(")")
                            if rparen < 0:
                                continue
                            comm = stat_line[stat_line.find("(") + 1:rparen].lower()
                            fields = stat_line[rparen + 2:].split()
                            ppid = int(fields[1])
                            pid = int(entry.name)
                            if pid == root_pid or ppid == root_pid or any(w in comm for w in worker_comms):
                                total += int(fields[11]) + int(fields[12])
                        except Exception:
                            continue
                except Exception:
                    pass
                return total

            async def _idle_watchdog():
                nonlocal timed_out, last_output_at
                proc = active_proc
                last_cache_bytes = _dir_size_bytes(Path(CACHE_ROOT))
                last_cpu_ticks = _sample_active_cpu_ticks(proc.pid) if proc else 0
                while proc and proc.returncode is None:
                    await asyncio.sleep(5)
                    if proc.returncode is not None:
                        break
                    cur_cache_bytes = _dir_size_bytes(Path(CACHE_ROOT))
                    cur_cpu_ticks = _sample_active_cpu_ticks(proc.pid)
                    if cur_cache_bytes != last_cache_bytes or cur_cpu_ticks > last_cpu_ticks:
                        last_cache_bytes = cur_cache_bytes
                        last_cpu_ticks = cur_cpu_ticks
                        last_output_at = time.monotonic()
                        continue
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
            steps_final = turn_steps.get(msg_id, [])
            elapsed_final = _elapsed_sec()

            if rc != 0 and not classified_emitted and not was_stopped and not timed_out:
                if used_continue and not turn_texts.get(msg_id):
                    session_started = False
                    current_session_id = None
                err_detail = last_err_text or f"انتهت عملية agy برمز خطأ ({rc})"
                cls = _classify_agy_error(err_detail)
                if cls:
                    await _emit_classified_error(*cls)
                else:
                    _upsert_chat_message(
                        "assistant",
                        turn_texts.get(msg_id, ""),
                        msg_id=msg_id,
                        status="error",
                        retryable=True,
                        steps=steps_final,
                        duration_sec=elapsed_final,
                    )
                    err_cid = _upsert_chat_message("error", err_detail, msg_id=msg_id, status="error", retryable=True)
                    await broadcast({
                        "type": "error",
                        "chat_id": err_cid,
                        "msg_id": msg_id,
                        "exit_code": rc,
                        "retryable": True,
                        "steps_count": len(steps_final),
                        "duration_sec": elapsed_final,
                        "text": err_detail,
                    })
            else:
                final_status = "error" if classified_emitted else "done"
                _upsert_chat_message(
                    "assistant",
                    turn_texts.get(msg_id, ""),
                    msg_id=msg_id,
                    status=final_status,
                    steps=steps_final,
                    duration_sec=elapsed_final,
                )
            await broadcast({
                "type": "done",
                "msg_id": msg_id,
                "exit_code": rc,
                "steps_count": len(steps_final),
                "duration_sec": elapsed_final,
            })
            done_sent = True
        except Exception as e:
            steps_err = turn_steps.get(msg_id, [])
            elapsed_err = _elapsed_sec()
            _upsert_chat_message(
                "assistant",
                turn_texts.get(msg_id, ""),
                msg_id=msg_id,
                status="error",
                retryable=True,
                steps=steps_err,
                duration_sec=elapsed_err,
            )
            err_cid = _upsert_chat_message("error", str(e), msg_id=msg_id, status="error", retryable=True)
            await broadcast({
                "type": "error",
                "chat_id": err_cid,
                "msg_id": msg_id,
                "retryable": True,
                "steps_count": len(steps_err),
                "duration_sec": elapsed_err,
                "text": str(e),
            })
        finally:
            active_proc = None
            active_job_running = False
            current_msg_id = None
            current_run_started_at = None
            current_activity = ""
            if stop_requested_msg_id == msg_id:
                stop_requested_msg_id = None
            if not done_sent:
                await broadcast({
                    "type": "done",
                    "msg_id": msg_id,
                    "exit_code": -1,
                    "steps_count": len(turn_steps.get(msg_id, [])),
                    "duration_sec": max(0, int(round(time.time() - started_at))),
                })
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
    return await create_conversation()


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

    async def _ws_pinger():
        while True:
            await asyncio.sleep(WS_HEARTBEAT_SECONDS)
            await ws.send_json({"type": "ping", "ts": int(time.time())})

    async def _ws_reader():
        while True:
            raw = await ws.receive_text()
            if not raw:
                continue
            try:
                data = json.loads(raw)
                if isinstance(data, dict) and data.get("type") == "ping":
                    await ws.send_json({"type": "pong", "ts": data.get("ts") or int(time.time())})
            except Exception:
                pass

    pinger_task: Optional[asyncio.Task] = None
    reader_task: Optional[asyncio.Task] = None
    try:
        await ws.send_json(_build_sync_state_payload())
        pinger_task = asyncio.create_task(_ws_pinger())
        reader_task = asyncio.create_task(_ws_reader())
        done, pending = await asyncio.wait(
            {pinger_task, reader_task},
            return_when=asyncio.FIRST_COMPLETED,
        )
        for task in pending:
            task.cancel()
            try:
                await task
            except asyncio.CancelledError:
                pass
        for task in done:
            exc = task.exception()
            if exc and not isinstance(exc, (WebSocketDisconnect, asyncio.CancelledError)):
                raise exc
    except WebSocketDisconnect:
        pass
    except Exception:
        pass
    finally:
        for task in (pinger_task, reader_task):
            if task and not task.done():
                task.cancel()
                try:
                    await task
                except Exception:
                    pass
        if ws in ws_clients:
            ws_clients.remove(ws)


if __name__ == "__main__":
    import uvicorn
    uvicorn.run(
        app,
        host="0.0.0.0",
        port=3000,
        log_level="warning",
        ws_ping_interval=WS_HEARTBEAT_SECONDS,
        ws_ping_timeout=WS_HEARTBEAT_SECONDS,
    )
