#!/usr/bin/env python3
"""
PS5 Arabi Studio — Universal Free-Tier Translation Engine (`cloud_worker/translate_free.py`)

100% game-agnostic across all PS4/PS5 titles (no Title IDs, game names, or fixed paths).
Modes:
  1. --mode split  : Splits a localization JSON into chat-ready chunks
  2. --mode gemini : Translates via Gemini Free Tier API with:
       - Auto-Context & Auto-Glossary inference (1 lightweight pass -> saved to auto_glossary.json)
       - Table-Aware batching & style guidance (MainUI / HUD / Objectives / Dialogue / Tutorial / ...)
       - Full deduplication (translates unique strings once, propagates to all duplicate keys)
       - Atomic per-batch checkpointing & automatic resume
       - Smart 429 / exponential backoff + auto-fallback (gemini-2.5-flash -> gemini-2.5-flash-lite)
       - Immediate Batch QA Auto-Retry using unified `TOKEN_RE` from `studio/arabi_shaper.py`
       - Safe key loading from env `GEMINI_API_KEY` or `~/.arabi_env.json` (never logged or saved)
  3. --dry-run     : Runs full local pipeline analysis (dedup, table grouping, sample selection,
                     optional QA check) without making any network/API calls.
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
import urllib.request
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parents[1]
STUDIO_DIR = REPO_ROOT / "studio"
if str(STUDIO_DIR) not in sys.path:
    sys.path.insert(0, str(STUDIO_DIR))

from arabi_shaper import TOKEN_RE as UNIFIED_TOKEN_RE  # noqa: E402
from arabi_validator import find_foreign_script_leaks, normalize_persian_arabic_chars  # noqa: E402

# Explicit line-break / escape tokens checked alongside unified TOKEN_RE
NEWLINE_TOKEN_RE = re.compile(r"(\\r\\n|\\n|\\r|\r\n|\n)")

# Generic technical identifier guard: single token with underscore and identifier chars only
# (e.g. Boss_Packmore, ID_Name, UI_BTN_CONFIRM) — never translate!
TECH_UNDERSCORE_ID_RE = re.compile(r"^[A-Za-z0-9.\-:/]*_[A-Za-z0-9_.\-:/]*$")


def is_technical_identifier(text: str) -> bool:
    """Return True for technical ASCII identifiers containing `_` with no whitespace."""
    s = str(text or "").strip()
    if not s or any(ch.isspace() for ch in s):
        return False
    # Do not treat pure placeholder tokens like {action_name} as raw text IDs needing skip
    return bool(TECH_UNDERSCORE_ID_RE.match(s))

DEFAULT_MODEL = "gemini-3.5-flash-lite"
DEFAULT_FALLBACK_MODEL = "gemini-3.1-flash-lite-preview"
ARABI_ENV_PATH = Path.home() / ".arabi_env.json"

# Generic table/group semantic style instructions (Arabic localization quality rules)
TABLE_STYLE_RULES: List[Tuple[Tuple[str, ...], str, str]] = [
    (
        ("mainui", "ui", "menu", "menus", "button", "buttons", "option", "options", "setting", "settings", "frontend"),
        "UI/Menu",
        "واجهة وقوائم وأزرار: اجعل الترجمة قصيرة ومباشرة ودقيقة لتناسب مربعات الواجهة دون التفاف غير مرغوب.",
    ),
    (
        ("hud", "announce", "banner", "toast", "alert", "notification", "prompt", "popup"),
        "HUD/Alert",
        "إشعارات ورسائل شاشة اللعب (HUD): اجعلها خاطفة وواضحة ومؤثرة وسريعة القراءة أثناء اللعب.",
    ),
    (
        ("objective", "objectives", "quest", "quests", "mission", "missions", "task", "tasks", "goal", "goals"),
        "Objectives",
        "أهداف ومهام: استخدم صياغة واضحة وموجزة (أسلوب أمر أو مصدر مناسب للبطاقات والأهداف).",
    ),
    (
        ("tutorial", "tutorials", "hint", "hints", "tip", "tips", "help", "guide", "loading", "loadingscreen"),
        "Tutorial/Loading",
        "شاشات تحميل وإرشادات: لغة واضحة وسهلة الفهم وتناسب اللاعب العربي، مع الحفاظ على روح اللعبة.",
    ),
    (
        ("dialogue", "dialog", "subtitle", "subtitles", "voiceover", "voice", "vo", "speech", "chat", "story", "cutscene"),
        "Dialogue/VO",
        "حوارات وتعليق صوتي: ترجمة طبيعية وسلسة وحيوية تعكس النبرة والمشاعر والدعابة (تجنّب الترجمة الحرفية).",
    ),
    (
        ("eula", "legal", "privacy", "terms", "license", "credits"),
        "Legal/Formal",
        "نص رسمي/قانوني: ترجمة فصحى دقيقة ورسمية مع الحفاظ التام على المعنى والأسماء الرسمية.",
    ),
    (
        ("item", "items", "weapon", "weapons", "gear", "character", "characters", "mover", "movers", "level", "levels", "stage", "stages"),
        "Catalog/Entity",
        "أسماء وأوصاف عناصر/شخصيات/مراحل: وحّد المصطلحات والتسميات عبر كامل اللعبة واجعل الأسماء جذابة ومختصرة.",
    ),
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def _atomic_write_json(path: Path, payload: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    tmp.replace(path)


def load_gemini_api_key() -> str:
    """
    Safely read GEMINI_API_KEY from environment first, then `~/.arabi_env.json`.
    Never prints, logs, or writes the key into any repository file.
    """
    env_key = os.environ.get("GEMINI_API_KEY", "").strip()
    if env_key:
        return env_key
    if ARABI_ENV_PATH.is_file():
        try:
            data = json.loads(ARABI_ENV_PATH.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                k = str(data.get("GEMINI_API_KEY") or "").strip()
                if k:
                    return k
        except Exception:
            pass
    return ""


# ─────────────────────────── TOKEN QA (UNIFIED TOKEN_RE) ───────────────────────────

def extract_qa_tokens(text: str) -> Counter:
    """
    Extract all protected tags, variables, placeholders, and line-break tokens
    using unified `TOKEN_RE` from `studio/arabi_shaper.py` + explicit newline tokens.
    """
    s = str(text or "")
    toks = Counter(UNIFIED_TOKEN_RE.findall(s))
    for nl in NEWLINE_TOKEN_RE.findall(s):
        norm = "\\n" if nl in ("\\r\\n", "\\n", "\\r") else "\n"
        toks[norm] += 1
    return toks


def check_token_parity(orig: str, translated: str) -> Tuple[bool, Dict[str, int], Dict[str, int]]:
    """Verify exact parity of all tokens/variables/tags/line-breaks between source and translation."""
    expected = extract_qa_tokens(orig)
    got = extract_qa_tokens(translated)
    return (expected == got), dict(expected), dict(got)


# ─────────────────────────── TABLE & STYLE DETECTION ───────────────────────────

def load_table_map(table_map_path: Optional[Path]) -> Dict[str, str]:
    """
    Optional JSON mapping either:
      - exact key -> table_name, OR
      - path_id (as string) -> table_name
    """
    if not table_map_path or not table_map_path.is_file():
        return {}
    raw = json.loads(table_map_path.read_text(encoding="utf-8"))
    if isinstance(raw, dict):
        return {str(k): str(v) for k, v in raw.items()}
    return {}


def infer_table_name(key: str, table_map: Optional[Dict[str, str]] = None) -> str:
    """Generically infer table/group name from a localization key."""
    ks = str(key or "")
    if table_map:
        if ks in table_map:
            return table_map[ks]
        if "::" in ks:
            parts = ks.split("::")
            if len(parts) >= 2 and parts[1] in table_map:
                return table_map[parts[1]]
            if parts[0] in table_map:
                return table_map[parts[0]]
        elif ":" in ks:
            p0 = ks.split(":", 1)[0]
            if p0 in table_map:
                return table_map[p0]

    # Common key patterns across engines
    if ks.startswith("TextAsset::"):
        parts = ks.split("::")
        if len(parts) >= 3 and parts[2]:
            return parts[2]
    if ks.startswith("ST::"):
        parts = ks.split("::")
        if len(parts) >= 2 and parts[1]:
            return f"StringTable_{parts[1]}"
    if "::" in ks:
        p0, p1 = ks.split("::", 1)[0], ks.split("::", 2)[1]
        if p0.upper() in ("LOCRES", "I2", "FMG", "MSG", "TAJ", "TAL") and p1:
            return p1
        return p0 or "General"
    if ":" in ks:
        p0 = ks.split(":", 1)[0]
        if any(c.isalpha() for c in p0):
            return p0
    if "/" in ks:
        return ks.split("/", 1)[0]
    if "." in ks:
        return ks.split(".", 1)[0]
    return "General"


def get_table_style_hint(table_name: str) -> Tuple[str, str]:
    """Return (category_label, arabic_style_instruction) for a table/group name."""
    low = re.sub(r"[^a-z0-9]+", " ", str(table_name or "").lower()).strip()
    compact = low.replace(" ", "")
    for keywords, label, hint in TABLE_STYLE_RULES:
        for kw in keywords:
            if kw in low.split() or kw in compact:
                return label, hint
    return "General", "ترجمة عربية فصحى طبيعية وسلسة مناسبة لألعاب الفيديو وتلتزم بمعجم اللعبة."


def build_dedup_plan(
    src: Dict[str, str],
    existing: Optional[Dict[str, str]] = None,
    table_map: Optional[Dict[str, str]] = None,
) -> Dict[str, Any]:
    """
    Deduplicate source strings while tracking:
      - `text_to_keys`: source_text -> list of all keys sharing that exact text
      - `merged`: existing translations propagated to all duplicate keys
      - `pending_groups`: table_name -> list of `(canonical_key, source_text)` unique pending items
    """
    existing = existing or {}
    text_to_keys: Dict[str, List[str]] = defaultdict(list)
    for k, v in src.items():
        if isinstance(v, str):
            text_to_keys[v].append(k)

    # First, propagate any already-translated values across duplicate keys
    merged: Dict[str, str] = {}
    text_to_ar: Dict[str, str] = {}
    for k, v in existing.items():
        if k in src and isinstance(v, str) and v.strip():
            merged[k] = v
            text_to_ar.setdefault(src[k], v)

    for text, keys in text_to_keys.items():
        if text in text_to_ar:
            for k in keys:
                if k not in merged:
                    merged[k] = text_to_ar[text]

    pending_groups: Dict[str, List[Tuple[str, str]]] = defaultdict(list)
    skipped_tech_ids = 0
    for text, keys in text_to_keys.items():
        if text in text_to_ar:
            continue
        if not text.strip() or is_technical_identifier(text):
            if is_technical_identifier(text):
                skipped_tech_ids += len(keys)
            for k in keys:
                merged[k] = text
            continue
        canon_key = keys[0]
        tname = infer_table_name(canon_key, table_map=table_map)
        pending_groups[tname].append((canon_key, text))

    total_keys = len(src)
    unique_total = len(text_to_keys)
    pending_unique = sum(len(items) for items in pending_groups.values())
    saved_duplicates = total_keys - unique_total

    return {
        "text_to_keys": dict(text_to_keys),
        "merged": merged,
        "pending_groups": dict(pending_groups),
        "stats": {
            "total_keys": total_keys,
            "unique_strings": unique_total,
            "duplicate_keys_saved": saved_duplicates,
            "already_translated_keys": len(merged),
            "skipped_tech_ids": skipped_tech_ids,
            "pending_unique_strings": pending_unique,
            "table_count": len(pending_groups) if pending_groups else len({infer_table_name(k, table_map) for k in src}),
            "tables": {t: len(items) for t, items in sorted(pending_groups.items())},
        },
    }


def select_context_sample(
    src: Dict[str, str],
    table_map: Optional[Dict[str, str]] = None,
    max_samples: int = 120,
    max_chars: int = 6000,
) -> List[Dict[str, str]]:
    """
    Pick a balanced, representative sample across all tables (UI, Objectives, HUD, Dialogue, etc.)
    for the single-request Auto-Context & Auto-Glossary inference pass.
    """
    by_table: Dict[str, List[str]] = defaultdict(list)
    seen_texts = set()
    for k, v in src.items():
        if not isinstance(v, str):
            continue
        sv = v.strip()
        if len(sv) < 2 or len(sv) > 220 or sv in seen_texts:
            continue
        seen_texts.add(sv)
        tname = infer_table_name(k, table_map=table_map)
        by_table[tname].append(sv)

    sample: List[Dict[str, str]] = []
    char_budget = 0
    table_names = sorted(by_table.keys())
    idx = 0
    while table_names and len(sample) < max_samples and char_budget < max_chars:
        added_any = False
        for tname in table_names:
            bucket = by_table[tname]
            if idx < len(bucket):
                text = bucket[idx]
                if char_budget + len(text) <= max_chars:
                    sample.append({"table": tname, "text": text})
                    char_budget += len(text)
                    added_any = True
                if len(sample) >= max_samples:
                    break
        if not added_any:
            break
        idx += 1
    return sample


# ─────────────────────────── GEMINI API CLIENT ───────────────────────────

def _is_model_switch_error(http_code: int, body_text: str) -> bool:
    low = (body_text or "").lower()
    if http_code == 404 and any(m in low for m in ("no longer available", "not found", "deprecated")):
        return True
    if http_code != 429:
        return False
    return any(
        marker in low
        for marker in (
            "per day",
            "perday",
            "daily",
            "rpd",
            "limit: 0",
            "generate_content_free_tier_requests",
        )
    )


def _is_daily_quota_error(http_code: int, body_text: str) -> bool:
    return _is_model_switch_error(http_code, body_text)


def _call_gemini_json(
    prompt: str,
    api_key: str,
    model: str,
    *,
    system_instruction: str = "",
    temperature: float = 0.2,
    timeout: int = 90,
) -> Dict[str, Any]:
    url = f"https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent"
    payload: Dict[str, Any] = {
        "contents": [{"parts": [{"text": prompt}]}],
        "generationConfig": {
            "responseMimeType": "application/json",
            "temperature": temperature,
        },
    }
    if system_instruction:
        payload["systemInstruction"] = {"parts": [{"text": system_instruction}]}

    req = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers={
            "Content-Type": "application/json",
            "x-goog-api-key": api_key,
        },
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        data = json.loads(resp.read().decode("utf-8"))
        text = data["candidates"][0]["content"]["parts"][0]["text"]
        return json.loads(text)


def call_gemini_with_retry(
    prompt: str,
    api_key: str,
    state: Dict[str, Any],
    *,
    system_instruction: str = "",
    temperature: float = 0.2,
    max_attempts: int = 5,
) -> Dict[str, Any]:
    """
    Execute Gemini JSON request with exponential backoff on 429/5xx and automatic
    fallback from primary `--model` to `--fallback-model` when daily quota is exhausted.
    """
    for attempt in range(max_attempts):
        model = state["active_model"]
        try:
            return _call_gemini_json(
                prompt,
                api_key,
                model,
                system_instruction=system_instruction,
                temperature=temperature,
            )
        except urllib.error.HTTPError as e:
            body_text = ""
            try:
                body_text = e.read().decode("utf-8", errors="replace")
            except Exception:
                pass
            if _is_model_switch_error(e.code, body_text) and state.get("fallback_model") and model != state["fallback_model"]:
                old = model
                state["active_model"] = state["fallback_model"]
                state["switched_to_fallback"] = True
                print(
                    f"[fallback] HTTP {e.code} on {old}; switching automatically to {state['active_model']}...",
                    flush=True,
                )
                continue
            retry_after = 0.0
            if e.headers and e.headers.get("Retry-After"):
                try:
                    retry_after = float(e.headers["Retry-After"])
                except ValueError:
                    retry_after = 0.0
            if e.code in (429, 500, 502, 503, 504) and attempt < max_attempts - 1:
                wait = max(retry_after, min(120.0, (5.0 * (2 ** attempt)) + random.uniform(0.5, 2.5)))
                print(f"[retry] HTTP {e.code} on {model}; sleeping {wait:.1f}s (attempt {attempt + 1}/{max_attempts})...", flush=True)
                time.sleep(wait)
                continue
            raise RuntimeError(f"Gemini API HTTP {e.code} on {model}: {body_text[:400]}") from e
        except (urllib.error.URLError, json.JSONDecodeError, KeyError, IndexError, TimeoutError) as e:
            if attempt < max_attempts - 1:
                wait = min(60.0, (3.0 * (2 ** attempt)) + random.uniform(0.5, 1.5))
                print(f"[retry] Transient error ({type(e).__name__}: {e}); sleeping {wait:.1f}s...", flush=True)
                time.sleep(wait)
                continue
            raise
    raise RuntimeError("Exceeded max Gemini API retry attempts.")


def infer_auto_context_and_glossary(
    sample: List[Dict[str, str]],
    glossary_path: Path,
    api_key: str,
    state: Dict[str, Any],
) -> Dict[str, Any]:
    """
    Single lightweight pass to infer:
      - `game_context`: concise genre, tone, and Arabic localization style guide
      - `glossary`: 20-40 recurring UI/gameplay terms with unified Arabic equivalents
    Cached in `glossary_path` so resumes reuse it with zero extra API calls.
    """
    if glossary_path.is_file():
        try:
            cached = json.loads(glossary_path.read_text(encoding="utf-8"))
            if isinstance(cached, dict) and ("game_context" in cached or "glossary" in cached):
                print(f"[glossary] Reusing cached {glossary_path} ({len(cached.get('glossary') or {})} terms).", flush=True)
                return cached
        except Exception:
            pass

    prompt = (
        "أنت مدير تعريب ألعاب فيديو محترف. حلّل عيّنة النصوص التالية المستخرجة من لعبة مجهولة "
        "(مقسّمة حسب اسم الجدول) وأعد فقط كائن JSON صالحاً بالمفتاحين التاليين:\n"
        '1. "game_context": وصف عربي موجز (3 إلى 5 جمل) يحدّد نوع اللعبة المتوقع، نبرتها '
        "(مرحة/ساخرة/جادّة/تعليمية/درامية...)، وأسلوب الترجمة العربية المثالي للواجهة والحوارات.\n"
        '2. "glossary": قاموس JSON يضم أهم 20 إلى 40 مصطلحاً متكرراً ومهماً من العيّنة '
        "(أسماء أزرار، إعدادات، رتب، أوضاع لعب، شخصيات أو مصطلحات خاصة باللعبة) مع ترجمتها العربية الموحّدة.\n\n"
        "SAMPLE:\n"
        + json.dumps(sample, ensure_ascii=False)
    )
    res = call_gemini_with_retry(
        prompt,
        api_key,
        state,
        system_instruction="Return strictly valid JSON with keys 'game_context' (string) and 'glossary' (object).",
        temperature=0.2,
    )
    out = {
        "game_context": str(res.get("game_context") or "").strip(),
        "glossary": {str(k): str(v) for k, v in (res.get("glossary") or {}).items()} if isinstance(res.get("glossary"), dict) else {},
        "generated_by_model": state["active_model"],
        "sample_size": len(sample),
    }
    _atomic_write_json(glossary_path, out)
    print(f"[glossary] Saved auto-glossary to {glossary_path} ({len(out['glossary'])} terms).", flush=True)
    return out


def build_system_prompt(auto_meta: Dict[str, Any], table_name: str) -> str:
    label, style_hint = get_table_style_hint(table_name)
    ctx = str(auto_meta.get("game_context") or "").strip()
    glossary = auto_meta.get("glossary") or {}
    gloss_lines = "\n".join(f"- {k} => {v}" for k, v in list(glossary.items())[:50]) if glossary else "(none)"
    parts = [
        "أنت كبير معرّبي ألعاب فيديو محترف. ترجم قاموس JSON من الإنجليزية إلى عربية فصحى طبيعية وسلسة ومناسبة للألعاب.",
        "قواعد صارمة لا يُسمح بتجاوزها:",
        "1. أعد فقط كائن JSON صالحاً يحمل نفس المفاتيح حرفياً دون زيادة أو نقصان.",
        "2. احفظ جميع الوسوم والمتغيرات وفواصل السطور حرفياً وبنفس العدد: {0}، {name}، {var:plural:a|b}، <color=...>، </color>، <sprite=...>، <br>، %s، %d، $1، ~...~، [BTN]، \\n.",
        "3. لا تترجم ما داخل الأقواس <> أو {} أو [] أو ~~ إلا النصوص البشرية داخل صيغ plural إن وجدت.",
        "4. تجنّب الترجمة الحرفية الركيكة، والتزم بتوحيد المصطلحات الواردة في المعجم.",
        f"نوع المجموعة الحالية: {table_name} ({label}) — {style_hint}",
    ]
    if ctx:
        parts.append(f"سياق اللعبة العام:\n{ctx}")
    parts.append(f"معجم المصطلحات الموحّد (Glossary):\n{gloss_lines}")
    return "\n".join(parts)


# ─────────────────────────── BATCH TRANSLATION + QA AUTO-RETRY ───────────────────────────

def translate_batch_with_qa(
    batch: Dict[str, str],
    table_name: str,
    auto_meta: Dict[str, Any],
    api_call_fn: Callable[[str, str], Dict[str, Any]],
    *,
    qa_retries: int = 2,
    sleep_fn: Optional[Callable[[float], None]] = None,
    min_delay: float = 0.0,
) -> Tuple[Dict[str, str], List[Dict[str, Any]]]:
    """
    Translate a single table-coherent batch and immediately run `TOKEN_RE` QA parity checks.
    Any string with missing/corrupted tags or empty output is automatically retried up to
    `qa_retries` times with explicit mismatch hints. Remaining failures safely fall back to
    original English and are returned in `failed_items`.
    """
    sys_prompt = build_system_prompt(auto_meta, table_name)
    accepted: Dict[str, str] = {}
    pending_qa: Dict[str, Tuple[str, str]] = {}  # key -> (orig_en, error_hint)

    first_prompt = json.dumps(batch, ensure_ascii=False)
    res = api_call_fn(first_prompt, sys_prompt)
    if sleep_fn and min_delay > 0:
        sleep_fn(min_delay)

    for k, orig_val in batch.items():
        cand = res.get(k)
        if not isinstance(cand, str) or not cand.strip():
            pending_qa[k] = (orig_val, "missing_or_empty")
            continue
        cand = normalize_persian_arabic_chars(cand.strip())
        ok, exp_toks, got_toks = check_token_parity(orig_val, cand)
        leaks = find_foreign_script_leaks(orig_val, cand)
        if ok and not leaks:
            accepted[k] = cand
        elif leaks:
            leak_desc = ",".join(f"U+{ord(c):04X}" for c in leaks[:8])
            pending_qa[k] = (orig_val, f"foreign_script_leak={leak_desc}")
        else:
            pending_qa[k] = (orig_val, f"expected_tokens={exp_toks}, got_tokens={got_toks}")

    # Targeted QA auto-retry for any failed lines only
    for retry_idx in range(qa_retries):
        if not pending_qa:
            break
        retry_payload = {
            k: {"source": orig_v, "fix_hint": hint}
            for k, (orig_v, hint) in pending_qa.items()
        }
        retry_prompt = (
            "الأسطر التالية فشلت في فحص تطابق الوسوم/المتغيرات أو احتوت أحرفاً من لغات أجنبية (عبري/سيريلي/تايلاندي/صيني...). "
            "أعد ترجمتها بعربية فصحى نقية 100% مع الإبقاء الحرفي على كل وسم ومتغير وفاصل سطر كما ورد في source. "
            "أعد كائن JSON بسيط {key: translated_string} فقط:\n"
            + json.dumps(retry_payload, ensure_ascii=False)
        )
        retry_res = api_call_fn(retry_prompt, sys_prompt)
        if sleep_fn and min_delay > 0:
            sleep_fn(min_delay)

        still_bad: Dict[str, Tuple[str, str]] = {}
        for k, (orig_val, _old_hint) in pending_qa.items():
            cand = retry_res.get(k)
            if not isinstance(cand, str) or not cand.strip():
                still_bad[k] = (orig_val, f"retry_{retry_idx + 1}_empty")
                continue
            cand = normalize_persian_arabic_chars(cand.strip())
            ok, exp_toks, got_toks = check_token_parity(orig_val, cand)
            leaks = find_foreign_script_leaks(orig_val, cand)
            if ok and not leaks:
                accepted[k] = cand
            elif leaks:
                leak_desc = ",".join(f"U+{ord(c):04X}" for c in leaks[:8])
                still_bad[k] = (orig_val, f"foreign_script_leak={leak_desc}")
            else:
                still_bad[k] = (orig_val, f"expected_tokens={exp_toks}, got_tokens={got_toks}")
        pending_qa = still_bad

    failed_items: List[Dict[str, Any]] = []
    for k, (orig_val, reason) in pending_qa.items():
        # Zero-crash fallback: preserve original source string instead of broken tags
        accepted[k] = orig_val
        failed_items.append({"key": k, "table": table_name, "source": orig_val, "reason": reason})

    return accepted, failed_items


# ─────────────────────────── MODES ───────────────────────────

def run_split_mode(in_path: Path, out_dir: Path, chunk_size: int = 150) -> None:
    src = json.loads(in_path.read_text(encoding="utf-8-sig"))
    out_dir.mkdir(parents=True, exist_ok=True)
    keys = list(src.keys())
    for idx in range(0, len(keys), chunk_size):
        part = {k: src[k] for k in keys[idx : idx + chunk_size]}
        p = out_dir / f"chunk_{idx // chunk_size + 1:03d}.json"
        _atomic_write_json(p, part)
    print(f"Exported {(len(keys) + chunk_size - 1) // chunk_size} chat-ready chunks to {out_dir}")


def run_gemini_mode(
    in_path: Path,
    out_path: Path,
    *,
    batch_size: int = 40,
    model: str = DEFAULT_MODEL,
    fallback_model: str = DEFAULT_FALLBACK_MODEL,
    rpm: float = 10.0,
    qa_retries: int = 2,
    table_map_path: Optional[Path] = None,
    glossary_path: Optional[Path] = None,
    dry_run: bool = False,
) -> Dict[str, Any]:
    src = json.loads(in_path.read_text(encoding="utf-8-sig"))
    existing = json.loads(out_path.read_text(encoding="utf-8-sig")) if out_path.is_file() else {}
    table_map = load_table_map(table_map_path)
    gloss_file = glossary_path or (out_path.parent / "auto_glossary.json")
    qa_report_file = out_path.with_name(out_path.stem + "_qa_report.json")

    plan = build_dedup_plan(src, existing=existing, table_map=table_map)
    stats = plan["stats"]
    sample = select_context_sample(src, table_map=table_map)

    print(
        f"[plan] keys={stats['total_keys']:,} | unique={stats['unique_strings']:,} "
        f"(saved {stats['duplicate_keys_saved']:,} dupes) | done={stats['already_translated_keys']:,} "
        f"| pending_unique={stats['pending_unique_strings']:,} | tables={stats['table_count']}",
        flush=True,
    )
    est_batches = sum((len(items) + batch_size - 1) // batch_size for items in plan["pending_groups"].values())
    print(f"[plan] table_breakdown={stats['tables']} | est_batches={est_batches} | context_sample={len(sample)}", flush=True)

    if dry_run:
        return {
            "ok": True,
            "dry_run": True,
            "stats": stats,
            "estimated_batches": est_batches,
            "context_sample_count": len(sample),
            "sample_tables": sorted({x["table"] for x in sample}),
            "glossary_path": str(gloss_file),
            "model": model,
            "fallback_model": fallback_model,
        }

    api_key = load_gemini_api_key()
    if not api_key:
        raise RuntimeError("GEMINI_API_KEY is not set in environment or ~/.arabi_env.json.")

    state = {
        "active_model": model,
        "fallback_model": fallback_model,
        "switched_to_fallback": False,
    }
    min_delay = (60.0 / rpm) if rpm > 0 else 0.0

    # Save propagated existing translations immediately
    merged = dict(plan["merged"])
    _atomic_write_json(out_path, merged)

    if stats["pending_unique_strings"] == 0:
        print("[done] All strings are already translated.", flush=True)
        return {"ok": True, "stats": stats, "qa_failed": 0}

    # Step 1: Auto-Context & Auto-Glossary (1 lightweight request, cached on disk)
    auto_meta = infer_auto_context_and_glossary(sample, gloss_file, api_key, state)
    time.sleep(min_delay)

    def _api_call(prompt: str, sys_prompt: str) -> Dict[str, Any]:
        return call_gemini_with_retry(
            prompt,
            api_key,
            state,
            system_instruction=sys_prompt,
            temperature=0.2,
        )

    text_to_keys = plan["text_to_keys"]
    all_qa_failures: List[Dict[str, Any]] = []
    batch_num = 0

    # Step 2: Table-aware batched translation with immediate QA auto-retry & checkpointing
    for tname, items in sorted(plan["pending_groups"].items()):
        for i in range(0, len(items), batch_size):
            batch_num += 1
            chunk = items[i : i + batch_size]
            batch_dict = {ck: text for ck, text in chunk}
            accepted, failed = translate_batch_with_qa(
                batch_dict,
                tname,
                auto_meta,
                _api_call,
                qa_retries=qa_retries,
                sleep_fn=time.sleep,
                min_delay=min_delay,
            )
            # Propagate each translated unique string to ALL duplicate keys
            for ck, orig_text in chunk:
                ar_val = accepted.get(ck, orig_text)
                for dup_k in text_to_keys.get(orig_text, [ck]):
                    merged[dup_k] = ar_val

            all_qa_failures.extend(failed)
            _atomic_write_json(out_path, merged)
            print(
                f"[batch {batch_num}/{est_batches}] table={tname} model={state['active_model']} "
                f"unique={len(chunk)} qa_fallback={len(failed)} total_done={len(merged)}/{len(src)}",
                flush=True,
            )

    if all_qa_failures:
        _atomic_write_json(qa_report_file, {"count": len(all_qa_failures), "items": all_qa_failures})
        print(f"[qa] Wrote {len(all_qa_failures)} fallback items to {qa_report_file}", flush=True)

    return {
        "ok": True,
        "stats": stats,
        "model_final": state["active_model"],
        "switched_to_fallback": state["switched_to_fallback"],
        "qa_failed": len(all_qa_failures),
        "glossary_path": str(gloss_file),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Universal Free-Tier Arabic Game Translator")
    parser.add_argument("--mode", choices=["split", "gemini"], required=True)
    parser.add_argument("--input", required=True, help="Source English JSON {key: value}")
    parser.add_argument("--output", required=True, help="Output Arabic JSON path (or directory in split mode)")
    parser.add_argument("--batch-size", type=int, default=40, help="Unique strings per API batch (default: 40)")
    parser.add_argument("--model", default=DEFAULT_MODEL, help=f"Primary Gemini model (default: {DEFAULT_MODEL})")
    parser.add_argument(
        "--fallback-model",
        default=DEFAULT_FALLBACK_MODEL,
        help=f"Auto-fallback model on daily quota (default: {DEFAULT_FALLBACK_MODEL})",
    )
    parser.add_argument("--rpm", type=float, default=10.0, help="Target requests per minute (default: 10)")
    parser.add_argument("--qa-retries", type=int, default=2, help="Auto-retry count for QA token failures (default: 2)")
    parser.add_argument("--table-map", default=None, help="Optional JSON mapping {key or path_id: table_name}")
    parser.add_argument("--glossary", default=None, help="Optional auto_glossary.json path (cache/override)")
    parser.add_argument("--chunk-size", type=int, default=150, help="Strings per chunk in split mode")
    parser.add_argument("--dry-run", action="store_true", help="Analyze dedup/tables/samples with zero network calls")
    args = parser.parse_args()

    in_path = Path(args.input)
    out_path = Path(args.output)
    print(f"Input SHA-256: {sha256_file(in_path)}")

    if args.mode == "split":
        run_split_mode(in_path, out_path, chunk_size=args.chunk_size)
        return 0

    res = run_gemini_mode(
        in_path,
        out_path,
        batch_size=args.batch_size,
        model=args.model,
        fallback_model=args.fallback_model,
        rpm=args.rpm,
        qa_retries=args.qa_retries,
        table_map_path=Path(args.table_map) if args.table_map else None,
        glossary_path=Path(args.glossary) if args.glossary else None,
        dry_run=args.dry_run,
    )
    if args.dry_run:
        print(json.dumps(res, ensure_ascii=False, indent=2))
    elif out_path.is_file():
        print(f"Output SHA-256: {sha256_file(out_path)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
