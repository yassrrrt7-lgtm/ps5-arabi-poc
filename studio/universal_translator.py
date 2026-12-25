#!/usr/bin/env python3
"""
PS5 Arabi Studio — Universal Gemini Game Translator (`studio/universal_translator.py`)

100% game-agnostic across all PS4/PS5 titles:
  - ZERO hardcoded Title IDs, game names, character names, or fixed game paths.
  - External optional glossary via `--glossary <path.json>`.
  - Safe Gemini API key loading from env (`GEMINI_API_KEY` / `GOOGLE_API_KEY`),
    `.env`, or `~/.arabi_env.json` (never printed, logged, or persisted).
  - Automatic discovery & selection of the best available fast Gemini Flash model
    with lowest-restriction `safetySettings` (`BLOCK_NONE` / `OFF` fallback).
  - Small table/chunk batches (default 36 unique strings) with full deduplication,
    HTTP 429/5xx exponential backoff (+ Retry-After), and auto-fallback model switching.
  - Crash-safe append-only JSONL checkpointing with fsync after EVERY batch for
    seamless automatic resume.
  - Strict automated QA gate inside the translation loop (up to 3 targeted retries):
      1. Exact key match, valid JSON, valid UTF-8.
      2. 100% parity of engine tags (`~...~`, `{...}`, `%s/%d`, XML `<...>`, `$1`, `[BTN]`, newlines)
         plus stray `~` count parity.
      3. Zero foreign-script leaks (CJK, Cyrillic, Japanese, Korean, Hebrew, Thai, Greek, Devanagari).
      4. Persian normalization (`ی`/`ک` -> `ي`/`ك`) and strict rejection of `پ/گ/چ/ژ` (+ Urdu extras).
      5. Zero hybrid Arabic+Latin glued words (e.g. `دutch`, `هذهranch`, `سأdrop`).
      6. Zero leaked English words outside protected tags, acronyms/brands, and `--allow-english`.
  - Optional Telegram milestone notifications (every N%, default 20%) and atomic `--merge-into`.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import random
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from collections import Counter
from pathlib import Path
from typing import Any, Callable, Dict, Iterable, List, Optional, Set, Tuple

STUDIO_DIR = Path(__file__).resolve().parent
if str(STUDIO_DIR) not in sys.path:
    sys.path.insert(0, str(STUDIO_DIR))

from arabi_shaper import TOKEN_RE as UNIFIED_TOKEN_RE  # noqa: E402
from arabi_validator import find_foreign_script_leaks, normalize_persian_arabic_chars  # noqa: E402

ARABI_ENV_PATH = Path.home() / ".arabi_env.json"
REPO_ROOT = STUDIO_DIR.parent

NEWLINE_TOKEN_RE = re.compile(r"(\\r\\n|\\n|\\r|\r\n|\n)")
URL_RE = re.compile(r"https?://\S+", re.IGNORECASE)
EMAIL_RE = re.compile(r"\b[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}\b")
HEX_LITERAL_RE = re.compile(r"\b0x[0-9A-Fa-f]+\b")
FILE_EXT_RE = re.compile(r"\b[A-Za-z0-9_\-]+\.(?:json|xml|txt|ini|cfg|csv|rpf|pak|locres|bundle|assets|ttf|otf|exe|dll|so|elf|pkg|png|jpg|dds|wav|mp3|ogg|mp4|bk2)\b", re.IGNORECASE)
TECH_UNDERSCORE_ID_RE = re.compile(r"^[A-Za-z0-9.\-:/]*_[A-Za-z0-9_.\-:/]*$")

# Arabic letters only (excludes punctuation like ، ؛ ؟ and tatweel/digits)
_AR_LETTER = r"\u0621-\u063A\u0641-\u064A\u066E-\u06D3\u06FA-\u06FC\uFB50-\uFDFF\uFE70-\uFEFF"
HYBRID_WORD_RE = re.compile(rf"[{_AR_LETTER}][A-Za-z]|[A-Za-z][{_AR_LETTER}]")

# Strictly rejected Persian / Urdu letters (when absent in source)
REJECT_PERSIAN_CHARS: Set[str] = {
    "\u067E",  # پ
    "\u0686",  # چ
    "\u0698",  # ژ
    "\u06AF",  # گ
    "\u06A4",  # ڤ
    "\u0679",  # ٹ
    "\u0688",  # ڈ
    "\u0691",  # ڑ
    "\u06BA",  # ں
    "\u06D2",  # ے
}

# Latin words of length >= 2 (supports contractions/hyphenated terms)
LATIN_WORD_RE = re.compile(r"[A-Za-z][A-Za-z'\-]*[A-Za-z]")

# Generic neutral technical acronyms / Roman numerals allowed to remain in Latin
DEFAULT_SAFE_ACRONYMS: Set[str] = {
    "PS", "PS3", "PS4", "PS5", "PSP", "PC", "TV", "HD", "HDR", "SD", "UHD",
    "UI", "UX", "HUD", "FPS", "DLC", "NPC", "AI", "CPU", "GPU", "RAM", "SSD",
    "HDD", "USB", "HDMI", "DNS", "IP", "LAN", "WAN", "URL", "HTTP", "HTTPS",
    "API", "JSON", "XML", "UTF", "PDF", "DVD", "CD", "MP3", "WAV", "VIP",
    "USA", "UK", "EU", "UN", "KG", "KM", "CM", "MM", "LB", "OZ", "FT", "MPH",
    "KPH", "AM", "PM", "ID", "II", "III", "IV", "VI", "VII", "VIII", "IX",
    "XI", "XII", "CMYK", "RGB", "SFX", "VFX", "BGM", "VO", "FOV", "DOF", "AA",
    "FXAA", "MSAA", "TAA", "DLSS", "FSR", "VSYNC", "BIOS", "OS", "NAT", "XP", "HP", "MP",
}

SAFETY_CORE_CATEGORIES = (
    "HARM_CATEGORY_HARASSMENT",
    "HARM_CATEGORY_HATE_SPEECH",
    "HARM_CATEGORY_SEXUALLY_EXPLICIT",
    "HARM_CATEGORY_DANGEROUS_CONTENT",
)
SAFETY_ALL_CATEGORIES = SAFETY_CORE_CATEGORIES + ("HARM_CATEGORY_CIVIC_INTEGRITY",)

SAFETY_PROFILES: List[Tuple[str, List[Dict[str, str]]]] = [
    ("all_off", [{"category": c, "threshold": "OFF"} for c in SAFETY_ALL_CATEGORIES]),
    ("core_off", [{"category": c, "threshold": "OFF"} for c in SAFETY_CORE_CATEGORIES]),
    ("all_block_none", [{"category": c, "threshold": "BLOCK_NONE"} for c in SAFETY_ALL_CATEGORIES]),
    ("core_block_none", [{"category": c, "threshold": "BLOCK_NONE"} for c in SAFETY_CORE_CATEGORIES]),
]

# Endpoint templates supporting both Vertex AI Express (AQ.*) and AI Studio (AIza*)
ENDPOINTS: Dict[str, Dict[str, str]] = {
    "vertex_v1": {
        "label": "Vertex AI Express v1",
        "url_tpl": "https://aiplatform.googleapis.com/v1/publishers/google/models/{model}:generateContent",
        "auth": "query",
    },
    "vertex_v1beta1": {
        "label": "Vertex AI Express v1beta1",
        "url_tpl": "https://aiplatform.googleapis.com/v1beta1/publishers/google/models/{model}:generateContent",
        "auth": "query",
    },
    "aistudio_v1beta": {
        "label": "AI Studio v1beta",
        "url_tpl": "https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent",
        "auth": "header",
    },
}

DEFAULT_PROBE_FLASH_MODELS: Tuple[str, ...] = (
    "gemini-3.5-flash-lite",
    "gemini-3.1-flash-lite",
    "gemini-3.5-flash",
    "gemini-3-flash-preview",
    "gemini-3.1-flash-lite-preview",
    "gemini-flash-lite-latest",
    "gemini-flash-latest",
    "gemini-2.5-flash",
    "gemini-2.5-flash-lite",
    "gemini-2.0-flash",
    "gemini-2.0-flash-lite",
)

# Non-text/specialized Gemini models to ignore during auto-selection
EXCLUDED_MODEL_MARKERS = (
    "embedding", "aqa", "imagen", "veo", "tts", "audio", "image",
    "robotics", "computer-use", "live", "native-audio", "bisect",
    "learnlm", "transcribe", "customtools", "thinking", "exp-03",
)

# Preferred Flash ranking (highest priority first)
PREFERRED_FLASH_PATTERNS: Tuple[str, ...] = (
    "gemini-2.5-flash",
    "gemini-2.5-flash-lite",
    "gemini-2.0-flash",
    "gemini-2.0-flash-lite",
    "gemini-flash-latest",
    "gemini-flash-lite-latest",
    "gemini-3-flash",
    "gemini-3.0-flash",
    "gemini-3.1-flash",
    "gemini-1.5-flash",
)


# ─────────────────────────── HELPERS & CONFIG ───────────────────────────

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def atomic_write_json(path: Path, payload: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    tmp.replace(path)


def _read_dotenv_file(dotenv_path: Path) -> Dict[str, str]:
    out: Dict[str, str] = {}
    if not dotenv_path.is_file():
        return out
    try:
        for raw_line in dotenv_path.read_text(encoding="utf-8", errors="ignore").splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            k = k.strip()
            if k.startswith("export "):
                k = k[7:].strip()
            v = v.strip().strip('"').strip("'")
            if k and v:
                out[k] = v
    except Exception:
        pass
    return out


def _read_arabi_env() -> Dict[str, str]:
    if not ARABI_ENV_PATH.is_file():
        return {}
    try:
        data = json.loads(ARABI_ENV_PATH.read_text(encoding="utf-8"))
        if isinstance(data, dict):
            return {str(k): str(v).strip() for k, v in data.items() if v is not None}
    except Exception:
        pass
    return {}


def load_secret_with_source(names: Tuple[str, ...], extra_dotenv: Optional[Path] = None) -> Tuple[str, str]:
    """Read a secret without printing it. Returns (value, source_label)."""
    for name in names:
        val = os.environ.get(name, "").strip()
        if val:
            return val, f"env:{name}"

    env_paths = [Path.cwd() / ".env", REPO_ROOT / ".env"]
    if extra_dotenv:
        env_paths.insert(0, extra_dotenv)
    for ep in env_paths:
        kv = _read_dotenv_file(ep)
        for name in names:
            if kv.get(name):
                return kv[name], f"{ep}:{name}"

    cfg = _read_arabi_env()
    for name in names:
        if cfg.get(name):
            return cfg[name], f"{ARABI_ENV_PATH}:{name}"

    return "", ""


def load_gemini_api_key(extra_dotenv: Optional[Path] = None) -> Tuple[str, str]:
    return load_secret_with_source(("GEMINI_API_KEY", "GOOGLE_API_KEY"), extra_dotenv=extra_dotenv)


def mask_key(key: str) -> str:
    if not key:
        return "(missing)"
    if len(key) <= 8:
        return f"*** (len={len(key)})"
    return f"{key[:4]}...{key[-4:]} (len={len(key)})"


def redact_secret(text: str, secret: str) -> str:
    s = str(text or "")
    if not secret:
        return s
    s = s.replace(secret, "***")
    enc = urllib.parse.quote(secret, safe="")
    if enc != secret:
        s = s.replace(enc, "***")
    return s


def get_endpoint_order(api_key: str) -> List[str]:
    if str(api_key or "").strip().startswith("AQ."):
        return ["vertex_v1", "vertex_v1beta1", "aistudio_v1beta"]
    return ["aistudio_v1beta", "vertex_v1", "vertex_v1beta1"]


def build_endpoint_request_parts(endpoint_id: str, model: str, api_key: str) -> Tuple[str, Dict[str, str], str]:
    """Return (actual_url, headers, display_url_redacted)."""
    meta = ENDPOINTS[endpoint_id]
    base_url = meta["url_tpl"].format(model=model)
    headers = {"Content-Type": "application/json"}
    if meta["auth"] == "query":
        actual_url = f"{base_url}?key={urllib.parse.quote(api_key, safe='')}"
        display_url = f"{base_url}?key=***"
    else:
        actual_url = base_url
        headers["x-goog-api-key"] = api_key
        display_url = base_url
    return actual_url, headers, display_url


def send_telegram_notify(text: str, enabled: bool = True) -> bool:
    if not enabled:
        return False
    tok, _ = load_secret_with_source(("TG_BOT_TOKEN",))
    cid, _ = load_secret_with_source(("TG_CHAT_ID",))
    if not tok or not cid:
        print(f"[tg-skip] {text}", flush=True)
        return False
    url = f"https://api.telegram.org/bot{tok}/sendMessage"
    data = urllib.parse.urlencode({"chat_id": cid, "text": text}).encode("utf-8")
    try:
        req = urllib.request.Request(url, data=data, method="POST")
        with urllib.request.urlopen(req, timeout=15):
            pass
        print(f"[tg] {text}", flush=True)
        return True
    except Exception as exc:
        print(f"[tg-warn] failed to send notification: {exc}", flush=True)
        return False


def load_glossary(glossary_path: Optional[Path], cli_allow_english: Iterable[str] = ()) -> Dict[str, Any]:
    """
    Load an optional external glossary JSON. Supports:
      - Flat dict: {"Term": "الترجمة", ...}
      - Structured dict:
          {
            "game_context": "...",
            "style_rules": "...",
            "glossary": {"Term": "الترجمة", ...},
            "allow_english": ["BrandName", "StudioXYZ", ...]
          }
    """
    allow_en: Set[str] = set(w.lower() for w in cli_allow_english if w and w.strip())
    result: Dict[str, Any] = {
        "game_context": "",
        "style_rules": "",
        "glossary": {},
        "allow_english": allow_en,
    }
    if not glossary_path or not glossary_path.is_file():
        return result

    raw = json.loads(glossary_path.read_text(encoding="utf-8-sig"))
    if not isinstance(raw, dict):
        raise ValueError(f"Glossary JSON must be an object: {glossary_path}")

    if any(k in raw for k in ("glossary", "game_context", "allow_english", "style_rules")):
        result["game_context"] = str(raw.get("game_context") or "").strip()
        result["style_rules"] = str(raw.get("style_rules") or "").strip()
        terms = raw.get("glossary") or {}
        if isinstance(terms, dict):
            result["glossary"] = {str(k): str(v) for k, v in terms.items() if str(k).strip() and str(v).strip()}
        extra_allow = raw.get("allow_english") or []
        if isinstance(extra_allow, list):
            for w in extra_allow:
                ws = str(w).strip().lower()
                if ws:
                    result["allow_english"].add(ws)
    else:
        result["glossary"] = {str(k): str(v) for k, v in raw.items() if str(k).strip() and str(v).strip()}
    return result


# ─────────────────────────── STRICT QA VALIDATOR ───────────────────────────

def is_technical_identifier(text: str) -> bool:
    s = str(text or "").strip()
    if not s or any(ch.isspace() for ch in s):
        return False
    return bool(TECH_UNDERSCORE_ID_RE.match(s))


def has_translatable_letters(text: str) -> bool:
    """Return True if string contains ASCII Latin letters outside protected tags/URLs/emails."""
    s = UNIFIED_TOKEN_RE.sub(" ", str(text or ""))
    s = URL_RE.sub(" ", s)
    s = EMAIL_RE.sub(" ", s)
    s = HEX_LITERAL_RE.sub(" ", s)
    s = FILE_EXT_RE.sub(" ", s)
    return bool(re.search(r"[A-Za-z]", s))


def extract_qa_tokens(text: str) -> Counter:
    s = str(text or "")
    toks = Counter(UNIFIED_TOKEN_RE.findall(s))
    for nl in NEWLINE_TOKEN_RE.findall(s):
        norm = "\\n" if nl in ("\\r\\n", "\\n", "\\r") else "\n"
        toks[norm] += 1
    return toks


def find_rejected_persian_chars(orig: str, text: str) -> List[str]:
    orig_set = set(str(orig or ""))
    return sorted({ch for ch in str(text or "") if ch in REJECT_PERSIAN_CHARS and ch not in orig_set})


def find_hybrid_words(text: str) -> List[str]:
    """Detect Arabic letters directly glued to Latin letters outside protected tags."""
    stripped = UNIFIED_TOKEN_RE.sub(" ", str(text or ""))
    stripped = URL_RE.sub(" ", stripped)
    stripped = EMAIL_RE.sub(" ", stripped)
    found: List[str] = []
    for tok in stripped.split():
        if HYBRID_WORD_RE.search(tok):
            found.append(tok[:40])
    return found[:8]


def _extract_allowed_english_from_source(
    orig: str,
    allow_english_lower: Set[str],
    glossary_values_lower: Set[str],
) -> Set[str]:
    """Allow neutral acronyms, explicit allowlist, URLs/emails/hex/filenames present in source."""
    allowed: Set[str] = set(allow_english_lower) | set(glossary_values_lower)
    allowed.update(a.lower() for a in DEFAULT_SAFE_ACRONYMS)
    for rx in (URL_RE, EMAIL_RE, HEX_LITERAL_RE, FILE_EXT_RE):
        for m in rx.findall(str(orig or "")):
            for w in LATIN_WORD_RE.findall(m):
                allowed.add(w.lower())
    return allowed


def find_leaked_english_words(
    orig: str,
    cand: str,
    allow_english_lower: Set[str],
    glossary_values_lower: Optional[Set[str]] = None,
) -> List[str]:
    """
    Detect leaked English words outside protected tags, technical tokens, safe acronyms,
    explicit `--allow-english` terms, and exact Latin strings intentionally present in glossary values.
    """
    gvals = glossary_values_lower or set()
    allowed = _extract_allowed_english_from_source(orig, allow_english_lower, gvals)

    stripped = UNIFIED_TOKEN_RE.sub(" ", str(cand or ""))
    stripped = URL_RE.sub(" ", stripped)
    stripped = EMAIL_RE.sub(" ", stripped)
    stripped = HEX_LITERAL_RE.sub(" ", stripped)
    stripped = FILE_EXT_RE.sub(" ", stripped)

    leaks: List[str] = []
    seen: Set[str] = set()
    for word in LATIN_WORD_RE.findall(stripped):
        wl = word.lower()
        # Strip trailing possessive 's for allowlist checking
        base = wl[:-2] if wl.endswith("'s") else wl
        if wl in allowed or base in allowed:
            continue
        # Keep short pure-uppercase acronyms (<=5 chars) only if they actually appear uppercase in source
        if word.isupper() and len(word) <= 5 and word in str(orig or "") and wl not in {
            "the", "and", "for", "but", "not", "you", "all", "can", "had", "her",
            "was", "one", "our", "out", "day", "get", "has", "him", "his", "how",
            "man", "new", "now", "old", "see", "two", "way", "who", "boy", "did",
            "its", "let", "put", "say", "she", "too", "use", "yes", "hey", "run",
            "stop", "help", "back", "down", "left", "dead", "kill", "move", "wait",
            "damn", "hell", "fine", "good", "okay", "sure", "look", "come", "here",
            "what", "when", "why", "will", "with", "that", "this", "from", "have",
            "well", "just", "take", "give", "keep", "tell", "know", "make", "need",
            "want", "like", "more", "very", "only", "even", "into", "over", "then",
            "away", "ever", "next", "last", "turn", "open", "find", "shot", "grab",
            "ride", "walk", "hold", "stay", "save", "gone", "done", "real", "true",
            "life", "work", "home", "town", "camp", "road", "bank", "gun", "guns",
            "boys", "girl", "men", "drop", "god", "lord", "miss", "sir", "ma'am",
        }:
            # Must look like an acronym (e.g. contains digit or isn't an English vowel word)
            if any(ch.isdigit() for ch in word) or len(word) <= 3:
                continue
        if wl not in seen:
            seen.add(wl)
            leaks.append(word)
    return leaks[:10]


def validate_translation_line(
    orig: str,
    cand: Any,
    *,
    allow_english_lower: Optional[Set[str]] = None,
    glossary_values_lower: Optional[Set[str]] = None,
    strict_english: bool = True,
) -> Tuple[bool, str, List[str]]:
    """
    Validate and normalize a single translated line.
    Returns (ok, normalized_text, error_reasons).
    """
    allow_en = allow_english_lower or set()
    gvals = glossary_values_lower or set()

    if not isinstance(cand, str):
        return False, "", ["not_a_string"]

    # UTF-8 roundtrip safety check
    try:
        cand.encode("utf-8", errors="strict").decode("utf-8", errors="strict")
    except UnicodeError:
        return False, "", ["invalid_utf8"]

    s = normalize_persian_arabic_chars(cand.strip())
    if not s:
        return False, "", ["empty"]

    if "\ufffd" in s and "\ufffd" not in str(orig or ""):
        return False, "", ["replacement_char_fffd"]

    reasons: List[str] = []

    # 1. Rejected Persian/Urdu characters (پ/گ/چ/ژ/...)
    persian_bad = find_rejected_persian_chars(orig, s)
    if persian_bad:
        reasons.append("persian_chars=" + ",".join(f"{c}(U+{ord(c):04X})" for c in persian_bad))

    # 2. Foreign scripts (Chinese/Russian/Japanese/Korean/Hebrew/Thai/Greek/Devanagari)
    foreign = find_foreign_script_leaks(orig, s)
    if foreign:
        reasons.append("foreign_script=" + ",".join(f"U+{ord(c):04X}" for c in foreign[:8]))

    # 3. Exact engine tag / placeholder / newline parity + tilde parity
    exp_toks = extract_qa_tokens(orig)
    got_toks = extract_qa_tokens(s)
    if exp_toks != got_toks:
        missing = dict(exp_toks - got_toks)
        extra = dict(got_toks - exp_toks)
        reasons.append(f"tag_mismatch(missing={missing},extra={extra})")
    elif s.count("~") != str(orig or "").count("~"):
        reasons.append(f"tilde_count_mismatch(exp={str(orig).count('~')},got={s.count('~')})")

    # 4. Hybrid Arabic+Latin words (e.g. "دutch", "هذهranch", "سأdrop")
    hybrids = find_hybrid_words(s)
    if hybrids:
        reasons.append("hybrid_words=" + ",".join(hybrids))

    # 5. Leaked English words outside protected tags & allowlist
    if strict_english and has_translatable_letters(orig):
        leaks = find_leaked_english_words(orig, s, allow_en, gvals)
        if leaks:
            reasons.append("english_leak=" + ",".join(leaks))

    return (len(reasons) == 0), s, reasons


# ─────────────────────────── JSONL CHECKPOINT ───────────────────────────

def load_checkpoint(ckpt_path: Path, retry_fallbacks: bool = False) -> Tuple[Dict[str, str], Dict[str, Dict[str, Any]]]:
    """
    Load resume state from JSONL checkpoint.
    Returns (ok_by_key, fallback_by_key). Last entry per key wins.
    """
    records: Dict[str, Dict[str, Any]] = {}
    if not ckpt_path.is_file():
        return {}, {}
    with ckpt_path.open("r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if isinstance(obj, dict) and "k" in obj and isinstance(obj.get("ar"), str):
                records[str(obj["k"])] = obj

    ok_map: Dict[str, str] = {}
    fb_map: Dict[str, Dict[str, Any]] = {}
    for k, rec in records.items():
        if rec.get("status") == "ok":
            ok_map[k] = rec["ar"]
        elif rec.get("status") == "fallback":
            fb_map[k] = rec
            if not retry_fallbacks:
                ok_map[k] = rec["ar"]
    return ok_map, fb_map


def append_checkpoint_batch(ckpt_path: Path, entries: List[Dict[str, Any]]) -> None:
    if not entries:
        return
    ckpt_path.parent.mkdir(parents=True, exist_ok=True)
    with ckpt_path.open("a", encoding="utf-8") as fh:
        for rec in entries:
            fh.write(json.dumps(rec, ensure_ascii=False) + "\n")
        fh.flush()
        os.fsync(fh.fileno())


# ─────────────────────────── GEMINI API CLIENT ───────────────────────────

def list_available_flash_models(api_key: str, timeout: int = 30) -> List[str]:
    """Query Gemini API /v1beta/models and return ranked available fast Flash models."""
    url = "https://generativelanguage.googleapis.com/v1beta/models?pageSize=200"
    req = urllib.request.Request(
        url,
        headers={"x-goog-api-key": api_key},
        method="GET",
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        data = json.loads(resp.read().decode("utf-8"))

    models: List[str] = []
    for item in data.get("models") or []:
        methods = item.get("supportedGenerationMethods") or []
        if "generateContent" not in methods:
            continue
        raw_name = str(item.get("name") or "")
        short = raw_name.split("/", 1)[1] if raw_name.startswith("models/") else raw_name
        low = short.lower()
        if "flash" not in low:
            continue
        if any(marker in low for marker in EXCLUDED_MODEL_MARKERS):
            continue
        models.append(short)

    def _rank(name: str) -> Tuple[int, int, str]:
        low = name.lower()
        for idx, pat in enumerate(PREFERRED_FLASH_PATTERNS):
            if low == pat:
                return (0, idx, low)
        for idx, pat in enumerate(PREFERRED_FLASH_PATTERNS):
            if low.startswith(pat):
                preview_pen = 1 if ("preview" in low or "exp" in low) else 0
                return (1 + preview_pen, idx, low)
        preview_pen = 1 if ("preview" in low or "exp" in low) else 0
        return (5 + preview_pen, 99, low)

    return sorted(set(models), key=_rank)


def _is_model_switch_error(http_code: int, body_text: str) -> bool:
    low = (body_text or "").lower()
    if http_code in (404,) and any(m in low for m in ("no longer available", "not found", "deprecated", "publisher model")):
        return True
    if http_code != 429:
        return False
    return any(
        marker in low
        for marker in (
            "per day", "perday", "daily", "rpd", "limit: 0",
            "generate_content_free_tier_requests",
            "resource_exhausted",
        )
    )


def _is_endpoint_switch_error(http_code: int, body_text: str) -> bool:
    if http_code in (401, 403):
        return True
    if http_code == 404:
        return True
    low = (body_text or "").lower()
    return any(m in low for m in ("api key not valid", "unauthenticated", "permission_denied", "not enabled", "publisher model"))


def _is_safety_schema_error(http_code: int, body_text: str) -> bool:
    if http_code != 400:
        return False
    low = (body_text or "").lower()
    return any(m in low for m in ("safetysettings", "safety_settings", "harm_category", "block_none", "threshold", "civic_integrity", "invalid value"))


def _parse_json_object_text(raw_text: str) -> Dict[str, Any]:
    s = raw_text.strip()
    if s.startswith("```"):
        s = re.sub(r"^```(?:json)?\s*", "", s, flags=re.IGNORECASE)
        s = re.sub(r"\s*```$", "", s)
    obj = json.loads(s)
    if not isinstance(obj, dict):
        raise json.JSONDecodeError("Expected JSON object", s, 0)
    return obj


def _call_gemini_json(
    prompt: str,
    api_key: str,
    model: str,
    *,
    endpoint_id: str = "aistudio_v1beta",
    system_instruction: str = "",
    safety_settings: Optional[List[Dict[str, str]]] = None,
    temperature: float = 0.15,
    timeout: int = 120,
) -> Dict[str, Any]:
    url, headers, _display_url = build_endpoint_request_parts(endpoint_id, model, api_key)
    payload: Dict[str, Any] = {
        "contents": [{"role": "user", "parts": [{"text": prompt}]}],
        "generationConfig": {
            "responseMimeType": "application/json",
            "temperature": temperature,
        },
    }
    if system_instruction:
        payload["systemInstruction"] = {"parts": [{"text": system_instruction}]}
    if safety_settings:
        payload["safetySettings"] = safety_settings

    req = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers=headers,
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        data = json.loads(resp.read().decode("utf-8"))

    candidates = data.get("candidates") or []
    if not candidates:
        pf = data.get("promptFeedback") or {}
        raise RuntimeError(f"Gemini returned no candidates (promptFeedback={pf})")
    cand0 = candidates[0]
    finish_reason = cand0.get("finishReason", "")
    parts = (cand0.get("content") or {}).get("parts") or []
    if not parts or "text" not in parts[0]:
        raise RuntimeError(f"Gemini returned empty parts (finishReason={finish_reason})")
    return _parse_json_object_text(parts[0]["text"])


def probe_best_endpoint_and_model(
    api_key: str,
    *,
    preferred_model: str = "",
    fallback_model: str = "",
    skip_discovery: bool = False,
) -> Dict[str, Any]:
    """
    Live-probe endpoints & Flash models compatible with either Vertex AI Express (AQ.*)
    or AI Studio (AIza*). Returns dict with endpoint_id, model, fallback_models,
    fallback_endpoints, safety_profile_idx, display_url.
    """
    endpoint_order = get_endpoint_order(api_key)
    candidate_models: List[str] = []
    if preferred_model:
        candidate_models.append(preferred_model)
    for m in DEFAULT_PROBE_FLASH_MODELS:
        if m not in candidate_models:
            candidate_models.append(m)
    if fallback_model and fallback_model not in candidate_models:
        candidate_models.append(fallback_model)

    # Enrich fallback model list from AI Studio /v1beta/models so live models are queued ahead of stale names
    discovered_live: List[str] = []
    if not skip_discovery:
        try:
            discovered_live = list_available_flash_models(api_key, timeout=20)
            for m in discovered_live:
                if m not in candidate_models:
                    candidate_models.append(m)
        except Exception as exc:
            if not str(api_key).startswith("AQ."):
                print(f"[models-warn] list_models failed: {redact_secret(str(exc), api_key)[:180]}", flush=True)

    probe_errors: List[str] = []
    for ep_idx, ep_id in enumerate(endpoint_order):
        ep_models = list(candidate_models)
        if ep_id == "aistudio_v1beta" and discovered_live:
            # Prefer explicit user model first, then actually-listed live models before legacy defaults
            ep_models = ([preferred_model] if preferred_model else []) + [
                m for m in discovered_live if m != preferred_model
            ]
            for m in candidate_models:
                if m not in ep_models:
                    ep_models.append(m)
        elif ep_id == "aistudio_v1beta" and not skip_discovery and not discovered_live:
            try:
                for m in list_available_flash_models(api_key, timeout=15):
                    if m not in ep_models:
                        ep_models.append(m)
            except Exception:
                pass

        for model in ep_models:
            for sp_idx, (sp_name, sp_settings) in enumerate(SAFETY_PROFILES):
                try:
                    res = _call_gemini_json(
                        '{"probe": "Hello"}',
                        api_key,
                        model,
                        endpoint_id=ep_id,
                        system_instruction='Translate JSON values to Arabic. Return strictly JSON object {"probe": "..."}.',
                        safety_settings=sp_settings,
                        temperature=0.0,
                        timeout=30,
                    )
                    if isinstance(res, dict) and str(res.get("probe", "")).strip():
                        _, _, display_url = build_endpoint_request_parts(ep_id, model, api_key)
                        return {
                            "endpoint_id": ep_id,
                            "endpoint_label": ENDPOINTS[ep_id]["label"],
                            "display_url": display_url,
                            "model": model,
                            "fallback_models": [m for m in ep_models if m != model],
                            "fallback_endpoints": endpoint_order[ep_idx + 1 :],
                            "safety_profile_idx": sp_idx,
                            "safety_profile_name": sp_name,
                            "probe_errors": probe_errors,
                        }
                except urllib.error.HTTPError as e:
                    body = ""
                    try:
                        body = e.read().decode("utf-8", errors="replace")
                    except Exception:
                        pass
                    safe_body = redact_secret(body, api_key).replace("\n", " ")[:180]
                    probe_errors.append(f"{ep_id}/{model}/{sp_name}: HTTP {e.code} {safe_body}")
                    if _is_safety_schema_error(e.code, body) and sp_idx + 1 < len(SAFETY_PROFILES):
                        continue
                    # Move to next model unless endpoint itself rejects auth completely
                    if e.code in (401, 403) and ("api key not valid" in body.lower() or "unauthenticated" in body.lower()):
                        break
                    break
                except Exception as exc:
                    probe_errors.append(f"{ep_id}/{model}/{sp_name}: {redact_secret(str(exc), api_key)[:160]}")
                    break

    raise RuntimeError(
        "No working Gemini endpoint/model found. Probe errors:\n  - "
        + "\n  - ".join(probe_errors[:12])
    )


def call_gemini_with_retry(
    prompt: str,
    api_key: str,
    state: Dict[str, Any],
    *,
    system_instruction: str = "",
    temperature: float = 0.15,
    max_attempts: int = 6,
) -> Dict[str, Any]:
    """
    Call Gemini JSON API (Vertex AI Express or AI Studio) with:
      - Automatic safety_settings fallback only if API rejects a category/threshold enum
      - Exponential backoff + Retry-After on HTTP 429 / 5xx
      - Automatic fallback across models and endpoints on 404/auth/daily-quota exhaustion
      - Full secret redaction in every log and raised error
    """
    max_loops = max(max_attempts, len(state.get("fallback_models") or []) + len(state.get("fallback_endpoints") or []) + max_attempts + 6)
    transient_attempts = 0
    for _loop in range(max_loops):
        ep_id = state.get("active_endpoint", "aistudio_v1beta")
        model = state["active_model"]
        prof_idx = state.get("safety_profile_idx", 0)
        safety_name, safety_settings = SAFETY_PROFILES[prof_idx]
        try:
            return _call_gemini_json(
                prompt,
                api_key,
                model,
                endpoint_id=ep_id,
                system_instruction=system_instruction,
                safety_settings=safety_settings,
                temperature=temperature,
            )
        except urllib.error.HTTPError as e:
            body_text = ""
            try:
                body_text = e.read().decode("utf-8", errors="replace")
            except Exception:
                pass
            safe_body = redact_secret(body_text, api_key)

            if _is_safety_schema_error(e.code, body_text) and prof_idx + 1 < len(SAFETY_PROFILES):
                state["safety_profile_idx"] = prof_idx + 1
                next_name = SAFETY_PROFILES[prof_idx + 1][0]
                print(
                    f"[safety] API rejected profile '{safety_name}' ({e.code}); switching to '{next_name}'.",
                    flush=True,
                )
                continue

            if _is_model_switch_error(e.code, body_text):
                # Only switch immediately on daily quota / model not found / limit: 0;
                # for transient per-minute 429 fall through to exponential backoff first.
                low = body_text.lower()
                hard_switch = (
                    e.code == 404
                    or "per day" in low
                    or "perday" in low
                    or "daily" in low
                    or "limit: 0" in low
                    or "exceeded your current quota" in low
                    or transient_attempts >= 3
                )
                if hard_switch:
                    fallbacks: List[str] = state.get("fallback_models") or []
                    while fallbacks and fallbacks[0] == model:
                        fallbacks.pop(0)
                    if fallbacks:
                        old = f"{ep_id}/{model}"
                        state["active_model"] = fallbacks.pop(0)
                        transient_attempts = 0
                        state["switched_models"].append((old, f"{ep_id}/{state['active_model']}", e.code))
                        print(
                            f"[fallback] HTTP {e.code} on {old}; switching to {ep_id}/{state['active_model']}...",
                            flush=True,
                        )
                        continue
                    fb_eps: List[str] = state.get("fallback_endpoints") or []
                    if fb_eps:
                        old = f"{ep_id}/{model}"
                        state["active_endpoint"] = fb_eps.pop(0)
                        state["fallback_models"] = [m for m in DEFAULT_PROBE_FLASH_MODELS if m != model]
                        transient_attempts = 0
                        state["switched_models"].append((old, f"{state['active_endpoint']}/{model}", e.code))
                        print(
                            f"[fallback-endpoint] HTTP {e.code} on {old}; switching to {state['active_endpoint']}/{model}...",
                            flush=True,
                        )
                        continue

            if _is_endpoint_switch_error(e.code, body_text):
                fb_eps = state.get("fallback_endpoints") or []
                if fb_eps:
                    old = f"{ep_id}/{model}"
                    state["active_endpoint"] = fb_eps.pop(0)
                    transient_attempts = 0
                    state["switched_models"].append((old, f"{state['active_endpoint']}/{model}", e.code))
                    print(
                        f"[fallback-endpoint] HTTP {e.code} on {old}; switching to {state['active_endpoint']}/{model}...",
                        flush=True,
                    )
                    continue

            retry_after = 0.0
            if e.headers and e.headers.get("Retry-After"):
                try:
                    retry_after = float(e.headers["Retry-After"])
                except ValueError:
                    retry_after = 0.0

            if e.code in (429, 500, 502, 503, 504) and transient_attempts < max_attempts - 1:
                wait = max(retry_after, min(120.0, (4.0 * (2 ** transient_attempts)) + random.uniform(0.5, 2.5)))
                transient_attempts += 1
                print(
                    f"[retry] HTTP {e.code} on {ep_id}/{model}; sleeping {wait:.1f}s (attempt {transient_attempts}/{max_attempts})...",
                    flush=True,
                )
                time.sleep(wait)
                continue
            if e.code in (500, 502, 503, 504):
                fallbacks = state.get("fallback_models") or []
                while fallbacks and fallbacks[0] == model:
                    fallbacks.pop(0)
                if fallbacks:
                    old = f"{ep_id}/{model}"
                    state["active_model"] = fallbacks.pop(0)
                    transient_attempts = 0
                    state["switched_models"].append((old, f"{ep_id}/{state['active_model']}", e.code))
                    print(
                        f"[fallback] HTTP {e.code} overload exhausted on {old}; switching to {ep_id}/{state['active_model']}...",
                        flush=True,
                    )
                    continue
            raise RuntimeError(f"Gemini API HTTP {e.code} on {ep_id}/{model}: {safe_body[:400]}") from None
        except (urllib.error.URLError, json.JSONDecodeError, KeyError, IndexError, TimeoutError, RuntimeError) as e:
            safe_err = redact_secret(str(e), api_key)
            if transient_attempts < max_attempts - 1 and not safe_err.startswith("Gemini API HTTP 400"):
                wait = min(60.0, (3.0 * (2 ** transient_attempts)) + random.uniform(0.5, 1.5))
                transient_attempts += 1
                print(
                    f"[retry] Transient error ({type(e).__name__}: {safe_err[:180]}); sleeping {wait:.1f}s...",
                    flush=True,
                )
                time.sleep(wait)
                continue
            raise RuntimeError(safe_err) from None
    raise RuntimeError("Exceeded max Gemini API retry attempts.")


# ─────────────────────────── PROMPTS & BATCH LOOP ───────────────────────────

def build_system_prompt(glossary_meta: Dict[str, Any]) -> str:
    ctx = str(glossary_meta.get("game_context") or "").strip()
    extra_rules = str(glossary_meta.get("style_rules") or "").strip()
    glossary: Dict[str, str] = glossary_meta.get("glossary") or {}
    allow_en: Set[str] = glossary_meta.get("allow_english") or set()

    parts = [
        "أنت كبير معرّبي ألعاب فيديو محترف. ترجم قاموس JSON التالي من الإنجليزية إلى عربية فصحى طبيعية وسلسة ومناسبة للألعاب.",
        "قواعد صارمة إلزامية (أي مخالفة تؤدي لرفض السطر آلياً):",
        "1. أعد كائن JSON صالحاً فقط يحمل نفس المفاتيح حرفياً دون زيادة أو نقصان أو أي نص خارج JSON.",
        "2. حافظ حرفياً وبنفس العدد والترتيب على جميع وسوم المحرك والمتغيرات وفواصل السطور:",
        "   - وسوم ~...~ (مثل ~z~، ~o~، ~s~، ~sl:0.5~، ~rp~، ~1~، ~INPUT_...~، ~n~)",
        "   - الأقواس المتغيرة {...} و [...] و %s/%d/%f و $1",
        "   - وسوم XML/HTML مثل <br> أو <color=...> أو </color>",
        "3. ممنوع ترك أي كلمة إنجليزية متسرّبة خارج الوسوم (مثل damn, alright, ranch, drop, yeah, okay...). ترجم جميع الكلمات والتعبيرات العامية وألفاظ الغضب بسلاسة إلى العربية الفصحى المناسبة للنبرة.",
        "4. ممنوع التصاق حرف عربي بحرف لاتيني (لا كلمات هجينة مثل دutch أو هذهranch أو سأdrop).",
        "5. عرّب أسماء الشخصيات والأماكن الأجنبية بحروف عربية سليمة والتزم بالمعجم أدناه إن وُجد.",
        "6. استخدم الحروف العربية القياسية فقط (ي/ك وليس ی/ک)، وممنوع تماماً الحروف الفارسية/الأردية (پ، گ، چ، ژ) أو أي أحرف من لغات أجنبية (صيني/روسي/ياباني/كوري/عبري).",
        "7. حافظ على نبرة الحوار الأصلية (حادة، ساخرة، هادئة، أمرية...) دون حجب أو تخفيف مبالغ أو ترجمة حرفية ركيكة.",
    ]
    if allow_en:
        parts.append("رموز/علامات تجارية مسموح إبقاؤها باللاتينية فقط: " + ", ".join(sorted(allow_en)[:40]))
    if ctx:
        parts.append(f"سياق اللعبة العام:\n{ctx}")
    if extra_rules:
        parts.append(f"إرشادات أسلوبية إضافية:\n{extra_rules}")
    if glossary:
        gloss_lines = "\n".join(f"- {k} => {v}" for k, v in list(glossary.items())[:120])
        parts.append(f"معجم المصطلحات والأسماء الموحّد:\n{gloss_lines}")
    return "\n".join(parts)


def translate_batch_strict(
    batch: Dict[str, str],
    glossary_meta: Dict[str, Any],
    api_call_fn: Callable[[str, str], Dict[str, Any]],
    *,
    max_retries: int = 3,
    sleep_fn: Optional[Callable[[float], None]] = None,
    min_delay: float = 0.0,
    strict_english: bool = True,
) -> Tuple[Dict[str, str], Dict[str, Dict[str, Any]]]:
    """
    Translate a batch and run strict validation after every response.
    Failed lines are retried up to `max_retries` times with explicit error hints.
    Returns (accepted_ok_map, failed_fallback_map).
    """
    sys_prompt = build_system_prompt(glossary_meta)
    allow_en: Set[str] = glossary_meta.get("allow_english") or set()
    glossary_vals_lower: Set[str] = {
        w.lower()
        for val in (glossary_meta.get("glossary") or {}).values()
        for w in LATIN_WORD_RE.findall(str(val))
    }

    accepted: Dict[str, str] = {}
    pending: Dict[str, Tuple[str, List[str]]] = {}  # key -> (orig, reasons)

    # Pass 0: initial batch request
    res = api_call_fn(json.dumps(batch, ensure_ascii=False), sys_prompt)
    if sleep_fn and min_delay > 0:
        sleep_fn(min_delay)

    for k, orig_val in batch.items():
        if k not in res:
            pending[k] = (orig_val, ["missing_key"])
            continue
        ok, norm_val, reasons = validate_translation_line(
            orig_val,
            res.get(k),
            allow_english_lower=allow_en,
            glossary_values_lower=glossary_vals_lower,
            strict_english=strict_english,
        )
        if ok:
            accepted[k] = norm_val
        else:
            pending[k] = (orig_val, reasons)

    # Targeted retries for failing lines only
    for retry_idx in range(1, max_retries + 1):
        if not pending:
            break
        retry_payload = {
            k: {"source": orig_v, "errors_to_fix": reasons}
            for k, (orig_v, reasons) in pending.items()
        }
        retry_prompt = (
            f"إعادة محاولة ({retry_idx}/{max_retries}): الأسطر التالية فشلت في فحص الجودة الصارم.\n"
            "أصلح كل خطأ مذكور في errors_to_fix وأعد ترجمة عربية فصحى نقية 100% خالية من أي كلمة إنجليزية متسرّبة "
            "أو حرف فارسي/أجنبي أو كلمة هجينة، مع تطابق حرفي 100% لجميع وسوم ~...~ و {...} و %s/%d و <...>.\n"
            "أعد كائن JSON بسيط فقط بصيغة {\"key\": \"الترجمة\"}:\n"
            + json.dumps(retry_payload, ensure_ascii=False)
        )
        retry_res = api_call_fn(retry_prompt, sys_prompt)
        if sleep_fn and min_delay > 0:
            sleep_fn(min_delay)

        still_bad: Dict[str, Tuple[str, List[str]]] = {}
        for k, (orig_val, _old_reasons) in pending.items():
            if k not in retry_res:
                still_bad[k] = (orig_val, [f"retry_{retry_idx}_missing_key"])
                continue
            ok, norm_val, reasons = validate_translation_line(
                orig_val,
                retry_res.get(k),
                allow_english_lower=allow_en,
                glossary_values_lower=glossary_vals_lower,
                strict_english=strict_english,
            )
            if ok:
                accepted[k] = norm_val
            else:
                still_bad[k] = (orig_val, reasons)
        pending = still_bad

    failed: Dict[str, Dict[str, Any]] = {}
    for k, (orig_val, reasons) in pending.items():
        failed[k] = {"source": orig_val, "reasons": reasons}

    return accepted, failed


# ─────────────────────────── MERGE & RUNNER ───────────────────────────

def merge_into_master(master_path: Path, updates: Dict[str, str], make_backup: bool = True) -> int:
    if not master_path.is_file():
        atomic_write_json(master_path, updates)
        return len(updates)
    if make_backup:
        bak = master_path.with_suffix(master_path.suffix + ".pre_universal_merge.bak")
        if not bak.is_file():
            bak.write_bytes(master_path.read_bytes())
    master = json.loads(master_path.read_text(encoding="utf-8-sig"))
    changed = 0
    for k, v in updates.items():
        if master.get(k) != v:
            master[k] = v
            changed += 1
    atomic_write_json(master_path, master)
    return changed


def build_dedup_plan(
    src: Dict[str, str],
    done_by_key: Dict[str, str],
    keys_filter: Optional[List[str]] = None,
) -> Dict[str, Any]:
    target_keys = keys_filter if keys_filter is not None else list(src.keys())
    text_to_keys: Dict[str, List[str]] = {}
    for k in target_keys:
        if k not in src:
            continue
        v = str(src[k])
        text_to_keys.setdefault(v, []).append(k)

    done_by_text: Dict[str, str] = {}
    merged: Dict[str, str] = {}
    for k, ar_val in done_by_key.items():
        if k in src and isinstance(ar_val, str) and ar_val.strip():
            merged[k] = ar_val
            done_by_text.setdefault(str(src[k]), ar_val)

    pending: List[Tuple[str, str]] = []
    auto_passthrough = 0
    for text, keys in text_to_keys.items():
        if text in done_by_text:
            for k in keys:
                if k not in merged:
                    merged[k] = done_by_text[text]
            continue
        if not text.strip() or is_technical_identifier(text) or not has_translatable_letters(text):
            for k in keys:
                merged[k] = text
            auto_passthrough += len(keys)
            continue
        pending.append((keys[0], text))

    return {
        "target_keys": [k for k in target_keys if k in src],
        "text_to_keys": text_to_keys,
        "merged": merged,
        "pending": pending,
        "stats": {
            "total_keys": sum(len(ks) for ks in text_to_keys.values()),
            "unique_strings": len(text_to_keys),
            "duplicates_saved": sum(len(ks) - 1 for ks in text_to_keys.values()),
            "already_done_keys": len(merged),
            "auto_passthrough_keys": auto_passthrough,
            "pending_unique": len(pending),
        },
    }


def run_translator(args: argparse.Namespace) -> int:
    in_path = Path(args.input)
    out_path = Path(args.output)
    ckpt_path = Path(args.checkpoint) if args.checkpoint else out_path.with_suffix(".checkpoint.jsonl")
    qa_report_path = Path(args.qa_report) if args.qa_report else out_path.with_name(out_path.stem + "_qa_report.json")
    glossary_path = Path(args.glossary) if args.glossary else None

    src_raw = json.loads(in_path.read_text(encoding="utf-8-sig"))
    if not isinstance(src_raw, dict):
        raise ValueError(f"Input JSON must be a flat object {{key: text}}: {in_path}")
    src = {str(k): str(v) for k, v in src_raw.items()}

    keys_filter: Optional[List[str]] = None
    if args.keys_file:
        kf = json.loads(Path(args.keys_file).read_text(encoding="utf-8-sig"))
        keys_filter = [str(k) for k in kf] if isinstance(kf, list) else [str(k) for k in kf.keys()]
    elif args.limit and args.limit > 0:
        keys_filter = list(src.keys())[: args.limit]

    allow_cli = [x.strip() for x in (args.allow_english or "").split(",") if x.strip()]
    glossary_meta = load_glossary(glossary_path, cli_allow_english=allow_cli)

    done_map, prev_fb = load_checkpoint(ckpt_path, retry_fallbacks=args.retry_fallbacks)
    if args.resume and out_path.is_file() and not done_map:
        try:
            existing = json.loads(out_path.read_text(encoding="utf-8-sig"))
            if isinstance(existing, dict):
                done_map = {str(k): str(v) for k, v in existing.items() if str(v).strip()}
        except Exception:
            pass

    plan = build_dedup_plan(src, done_map, keys_filter=keys_filter)
    stats = plan["stats"]
    est_batches = (stats["pending_unique"] + args.batch_size - 1) // args.batch_size

    print(
        f"[plan] input={in_path} | keys={stats['total_keys']:,} | unique={stats['unique_strings']:,} "
        f"(saved {stats['duplicates_saved']:,} dupes) | already_done={stats['already_done_keys']:,} "
        f"| passthrough={stats['auto_passthrough_keys']:,} | pending_unique={stats['pending_unique']:,} "
        f"| batch_size={args.batch_size} | est_batches={est_batches} | glossary_terms={len(glossary_meta['glossary'])}",
        flush=True,
    )

    if args.dry_run:
        api_key, key_src = load_gemini_api_key(extra_dotenv=Path(args.env_file) if args.env_file else None)
        print(json.dumps({
            "ok": True,
            "dry_run": True,
            "key_configured": bool(api_key),
            "key_source": key_src or None,
            "key_masked": mask_key(api_key),
            "stats": stats,
            "estimated_batches": est_batches,
            "checkpoint": str(ckpt_path),
            "glossary_terms": len(glossary_meta["glossary"]),
            "allow_english_count": len(glossary_meta["allow_english"]),
            "safety_profile_default": SAFETY_PROFILES[0][0],
        }, ensure_ascii=False, indent=2))
        return 0

    api_key, key_src = load_gemini_api_key(extra_dotenv=Path(args.env_file) if args.env_file else None)
    if not api_key:
        print(
            "ERROR: GEMINI_API_KEY is not configured in env, .env, or ~/.arabi_env.json.",
            file=sys.stderr,
        )
        return 2

    print(f"[key] Loaded from {key_src} -> {mask_key(api_key)}", flush=True)

    probe = probe_best_endpoint_and_model(
        api_key,
        preferred_model=args.model,
        fallback_model=args.fallback_model,
        skip_discovery=args.no_auto_model,
    )
    active_endpoint = probe["endpoint_id"]
    active_model = probe["model"]
    fallbacks = probe["fallback_models"]
    fallback_endpoints = probe["fallback_endpoints"]
    safety_idx = probe["safety_profile_idx"]

    state: Dict[str, Any] = {
        "active_endpoint": active_endpoint,
        "fallback_endpoints": fallback_endpoints,
        "active_model": active_model,
        "fallback_models": fallbacks,
        "switched_models": [],
        "safety_profile_idx": safety_idx,
    }
    print(
        f"[init] endpoint={probe['endpoint_label']} ({probe['display_url']}) | "
        f"model={active_model} | fallbacks={fallbacks[:4]} | "
        f"safety={SAFETY_PROFILES[safety_idx][0]} | rpm={args.rpm} | max_retries={args.max_retries}",
        flush=True,
    )

    if args.check_only:
        return 0

    merged: Dict[str, str] = dict(plan["merged"])
    text_to_keys: Dict[str, List[str]] = plan["text_to_keys"]
    pending: List[Tuple[str, str]] = plan["pending"]
    all_failures: List[Dict[str, Any]] = []
    total_target = stats["total_keys"]
    min_delay = (60.0 / args.rpm) if args.rpm > 0 else 0.0

    # Save initial merged state (already-done + passthrough)
    if pending:
        send_telegram_notify(
            f"🌐 بدء الترجمة الشاملة: {stats['pending_unique']:,} نص فريد ({total_target:,} مفتاح) "
            f"| النموذج: {active_model} | دفعة: {args.batch_size}",
            enabled=args.tg_notify,
        )

    def _api_call(prompt: str, sys_prompt: str) -> Dict[str, Any]:
        return call_gemini_with_retry(
            prompt,
            api_key,
            state,
            system_instruction=sys_prompt,
            temperature=args.temperature,
        )

    started_at = time.time()
    last_milestone = int((len(merged) / max(1, total_target)) * 100) // max(1, args.tg_step) * max(1, args.tg_step)
    total_batches = (len(pending) + args.batch_size - 1) // args.batch_size
    done_unique = 0

    for b_idx in range(total_batches):
        chunk = pending[b_idx * args.batch_size : (b_idx + 1) * args.batch_size]
        batch_dict = {ck: orig_txt for ck, orig_txt in chunk}
        t0 = time.time()
        try:
            accepted, failed = translate_batch_strict(
                batch_dict,
                glossary_meta,
                _api_call,
                max_retries=args.max_retries,
                sleep_fn=time.sleep,
                min_delay=min_delay,
                strict_english=not args.allow_leaked_english,
            )
        except Exception as exc:
            safe_exc = redact_secret(str(exc), api_key)
            ordered_partial = {k: merged[k] for k in plan["target_keys"] if k in merged}
            atomic_write_json(out_path, ordered_partial)
            send_telegram_notify(
                f"⚠️ توقّفت الترجمة مؤقتاً (يمكن الاستكمال بـ --resume من checkpoint):\n"
                f"التقدم: {len(merged):,}/{total_target:,} | السبب: {safe_exc[:220]}",
                enabled=args.tg_notify,
            )
            print(f"[fatal] {safe_exc}", file=sys.stderr, flush=True)
            return 3
        now_ts = int(time.time())
        ckpt_entries: List[Dict[str, Any]] = []

        for ck, orig_txt in chunk:
            dup_keys = text_to_keys.get(orig_txt, [ck])
            if ck in accepted:
                ar_val = accepted[ck]
                for dk in dup_keys:
                    merged[dk] = ar_val
                    ckpt_entries.append({"k": dk, "ar": ar_val, "status": "ok", "ts": now_ts})
            else:
                reasons = failed.get(ck, {}).get("reasons", ["unknown"])
                all_failures.append({"key": ck, "source": orig_txt, "reasons": reasons, "duplicates": len(dup_keys)})
                # Safe fallback: keep original English so tags/UI never crash
                for dk in dup_keys:
                    merged[dk] = orig_txt
                    ckpt_entries.append({"k": dk, "ar": orig_txt, "status": "fallback", "reasons": reasons, "ts": now_ts})

        append_checkpoint_batch(ckpt_path, ckpt_entries)
        done_unique += len(chunk)
        elapsed = max(0.001, time.time() - started_at)
        rate_u_per_min = (done_unique / elapsed) * 60.0
        rem_unique = max(0, len(pending) - done_unique)
        eta_min = (rem_unique / rate_u_per_min) if rate_u_per_min > 0 else 0.0
        pct = (len(merged) / max(1, total_target)) * 100.0

        print(
            f"[batch {b_idx + 1}/{total_batches}] model={state['active_model']} "
            f"ok={len(accepted)}/{len(chunk)} fail={len(failed)} dt={time.time() - t0:.1f}s "
            f"total={len(merged):,}/{total_target:,} ({pct:.1f}%) "
            f"rate={rate_u_per_min:.0f} uniq/min ETA={eta_min:.1f}m",
            flush=True,
        )

        # Periodic output snapshot every 10 batches or on last batch
        if (b_idx + 1) % 10 == 0 or (b_idx + 1) == total_batches:
            ordered_out = {k: merged[k] for k in plan["target_keys"] if k in merged}
            atomic_write_json(out_path, ordered_out)

        if args.tg_notify and args.tg_step > 0:
            milestone = (int(pct) // args.tg_step) * args.tg_step
            if milestone >= last_milestone + args.tg_step and milestone < 100:
                last_milestone = milestone
                send_telegram_notify(
                    f"⏳ تقدم الترجمة: {milestone}% ({len(merged):,}/{total_target:,}) | "
                    f"السرعة: {rate_u_per_min:.0f} نص/دقيقة | المتبقي: ~{eta_min:.0f} دقيقة | "
                    f"أخطاء مؤقتة: {len(all_failures)}",
                    enabled=True,
                )

    ordered_final = {k: merged[k] for k in plan["target_keys"] if k in merged}
    atomic_write_json(out_path, ordered_final)

    elapsed_total = time.time() - started_at
    report = {
        "input": str(in_path),
        "output": str(out_path),
        "checkpoint": str(ckpt_path),
        "endpoint_final": state.get("active_endpoint"),
        "model_final": state["active_model"],
        "switched_models": state["switched_models"],
        "safety_profile": SAFETY_PROFILES[state.get("safety_profile_idx", 0)][0],
        "stats": stats,
        "elapsed_seconds": round(elapsed_total, 2),
        "failed_unique_count": len(all_failures),
        "failed_items": all_failures,
    }
    atomic_write_json(qa_report_path, report)

    print(
        f"[done] translated={len(ordered_final):,}/{total_target:,} | "
        f"failed_unique={len(all_failures)} | model={state['active_model']} | "
        f"safety={report['safety_profile']} | elapsed={elapsed_total:.1f}s | report={qa_report_path}",
        flush=True,
    )

    if args.merge_into:
        changed = merge_into_master(Path(args.merge_into), ordered_final, make_backup=True)
        print(f"[merge] Updated {changed:,} entries in {args.merge_into}", flush=True)

    send_telegram_notify(
        f"✅ اكتملت الترجمة الشاملة!\n"
        f"الإجمالي: {len(ordered_final):,}/{total_target:,}\n"
        f"أخطاء متبقية (fallback): {len(all_failures)}\n"
        f"النموذج: {state['active_model']} | الوقت: {elapsed_total / 60:.1f} دقيقة",
        enabled=args.tg_notify,
    )
    return 0 if len(all_failures) == 0 else 1


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Universal Gemini Arabic Game Translator with Strict QA Gate")
    p.add_argument("--input", required=True, help="Source English JSON {key: text}")
    p.add_argument("--output", required=True, help="Output translated Arabic JSON path")
    p.add_argument("--checkpoint", default="", help="JSONL checkpoint file path (default: <output>.checkpoint.jsonl)")
    p.add_argument("--qa-report", default="", help="QA report JSON path (default: <output>_qa_report.json)")
    p.add_argument("--glossary", default="", help="Optional external glossary JSON path")
    p.add_argument("--allow-english", default="", help="Comma-separated extra allowed Latin words/brands")
    p.add_argument("--keys-file", default="", help="Optional JSON list/object of specific keys to translate")
    p.add_argument("--limit", type=int, default=0, help="Translate only first N keys (testing)")
    p.add_argument("--batch-size", type=int, default=36, help="Unique strings per API request (default: 36)")
    p.add_argument("--max-retries", type=int, default=3, help="QA retry attempts per failing line (default: 3)")
    p.add_argument("--rpm", type=float, default=15.0, help="Target requests per minute (default: 15)")
    p.add_argument("--temperature", type=float, default=0.15, help="Sampling temperature (default: 0.15)")
    p.add_argument("--model", default="", help="Explicit Gemini model name (auto-discovers best Flash if omitted)")
    p.add_argument("--fallback-model", default="", help="Optional preferred fallback model")
    p.add_argument("--no-auto-model", action="store_true", help="Skip /v1beta/models discovery")
    p.add_argument("--env-file", default="", help="Optional explicit .env file path")
    p.add_argument("--resume", action="store_true", help="Resume from checkpoint / existing output")
    p.add_argument("--retry-fallbacks", action="store_true", help="Retry previously failed fallback items in checkpoint")
    p.add_argument("--allow-leaked-english", action="store_true", help="Disable strict leaked-English check")
    p.add_argument("--merge-into", default="", help="Optional master JSON to merge finished translations into")
    p.add_argument("--tg-notify", action="store_true", help="Send Telegram progress notifications")
    p.add_argument("--tg-step", type=int, default=20, help="Telegram notification milestone percentage step (default: 20)")
    p.add_argument("--dry-run", action="store_true", help="Analyze plan & key status with zero API calls")
    p.add_argument("--check-only", action="store_true", help="Verify key & available Flash models then exit")
    return p


def main() -> int:
    args = build_parser().parse_args()
    return run_translator(args)


if __name__ == "__main__":
    sys.exit(main())
