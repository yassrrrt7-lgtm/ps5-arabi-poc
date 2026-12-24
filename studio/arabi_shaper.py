#!/usr/bin/env python3
"""
PS5 Arabi Studio — Universal Unified Arabic Shaper & BiDi Engine (`studio/arabi_shaper.py`)

Single source of truth for Arabic reshaping, BiDi visual ordering, token protection,
tag-aware word wrapping, Rich Text paired-tag order restoration, and safe cspace handling
across all game engines (Unity TMP, Unreal Engine, Godot, Scaleform, Ren'Py, Generic).

100% game-agnostic: no Title IDs, game names, or fixed game paths.
Credit: Builds on safe_arabic_shaper.py by V7dt1 / axxx503 (non-commercial attribution).
"""
from __future__ import annotations

import html
import re
from typing import Any, Dict, List, Optional, Tuple

try:
    import arabic_reshaper
    from bidi.algorithm import get_display
    HAS_SHAPING_LIBS = True
    _DEFAULT_RESHAPER = arabic_reshaper.ArabicReshaper(configuration={
        "delete_harakat": False,
        "support_ligatures": True,
    })
    _NO_LIG_RESHAPER = arabic_reshaper.ArabicReshaper(configuration={
        "delete_harakat": False,
        "support_ligatures": False,
    })
except ImportError:
    HAS_SHAPING_LIBS = False
    _DEFAULT_RESHAPER = None
    _NO_LIG_RESHAPER = None

# ─────────────────────────── REGEXES ───────────────────────────

ARABIC_RE = re.compile(r"[\u0600-\u06FF\u0750-\u077F\u08A0-\u08FF\uFB50-\uFDFF\uFE70-\uFEFF]")
# Strictly Arabic letters/block check (U+0600..U+06FF + extended/presentation forms) for skipping non-Arabic lines
HAS_ARABIC_LETTERS_RE = re.compile(r"[\u0600-\u06FF\u0750-\u077F\u08A0-\u08FF\uFB50-\uFDFF\uFE70-\uFEFF]")
BIDI_CTRL_RE = re.compile(r"[\u200E\u200F\u202A-\u202E\u2066-\u2069\uFEFF]")
# Optional Arabic diacritics (tashkeel), superscript alef, and tatweel.
# Never touches hamzas (أإآؤئء), lam-alef, or non-Arabic scripts.
ARABIC_DIACRITICS_RE = re.compile(r"[\u064B-\u065F\u0670\u0640]")

# Unified token protector across all engines:
#   - ~...~ (RAGE / Rockstar style inline tags)
#   - {var}, {0}, {var:plural:a|b} (nested single-brace placeholders)
#   - <...> (Rich Text / HTML / XML / TMP tags including <color=...>, </color>, <sprite=...>, <br>)
#   - %VAR% (named percent-wrapped tokens like %Player%, %Number2%, %COUNT%)
#   - printf specifiers (%s, %d, %1$d, %.2f, %%)
#   - $1..$9 positional vars (excludes currency prices like $49.95, $5.00, $10)
#   - [BTN] / [ICON] bracket tags
TOKEN_RE = re.compile(
    r"(~[^~\r\n]{1,120}~"
    r"|\{[^{}]*(?:\{[^{}]*\}[^{}]*)*\}"
    r"|<[^>]+>"
    r"|%[A-Za-z_][A-Za-z0-9_]*%"
    r"|%(?:\d+\$)?[+-]?(?:\d+)?(?:\.\d+)?[diuoxXfFeEgGaAcspn%]"
    r"|\$[1-9](?!\d|\.\d)"
    r"|\[[A-Za-z0-9_:\-]+\])"
)
CRITICAL_PRINTF_RE = re.compile(r"%(?:\d+\$)?[+-]?(?:\d+)?(?:\.\d+)?[diuoxXfFeEgGaAcspn]")
PLURAL_RE = re.compile(r"^\{([a-zA-Z0-9_]+):plural:([^|{}]+)\|([^{}]+)\}$")

# Rich-text / invisible formatting tags (excluded from visible wrap width)
INVISIBLE_TAG_RE = re.compile(r"<[^>]+>|~[^~\r\n]{1,120}~")

# Line break splitter: matches ~n~/~N~, <br>/<br/>/<BR ...>, CRLF, LF
LINE_BREAK_RE = re.compile(r"(~[nN]~|<[bB][rR]\s*/?>|\r\n|\n)")

# Paired XML / Rich Text open & close tags (self-closing <tag/> excluded)
OPEN_TAG_RE = re.compile(r"^<([A-Za-z][A-Za-z0-9_-]*)(?:[=\s][^>]*)?(?<!/)>$")
CLOSE_TAG_RE = re.compile(r"^</([A-Za-z][A-Za-z0-9_-]*)\s*>$")
VOID_TAGS = frozenset({"br", "sprite", "space", "page", "pos", "indent", "margin", "line-height", "line-indent", "width"})

# Inline engine directive / timing prefixes (RAGE / Scaleform style) that must stay at logical position before BiDi
INLINE_PREFIX_RE = re.compile(r"^(?:~(?:[zmtdfqpr]|sl:[^~\r\n]+)~)+")
INLINE_TIMING_SPLIT_RE = re.compile(r"(~sl:[^~\r\n]+~)")
# Paired inline color/highlight tags: ~o~..~s~, ~e~..~s~, ~COLOR_RED~..~s~
INLINE_COLOR_OPEN_RE = re.compile(r"^~(?:[oebyrgpquhw]|COLOR_[A-Z0-9_]+)~$")
INLINE_COLOR_CLOSE_TAG = "~s~"

# Alef Wasla normalization so shaped Arabic stays inside standard Presentation Forms-B fonts
ALEF_WASLA_MAP = str.maketrans({
    "\u0671": "\u0627",  # ٱ -> ا
    "\uFB50": "\uFE8D",  # ﭐ -> ﺍ
    "\uFB51": "\uFE8E",  # ﭑ -> ﺎ
})

# ─────────────────────────── ENGINE PROFILES ───────────────────────────

DEFAULT_PROFILE_CONFIG: Dict[str, Any] = {
    "reshape": True,
    "bidi": True,
    "base_dir": "R",
    "use_lro": False,
    "strip_bidi": False,
    "convert_nl_to_br": False,
    "wrap_width": 0,
    "support_ligatures": True,
    "strip_diacritics": True,
    "fix_paired_tags": True,
    "preserve_inline_prefixes": False,
    "cspace_mode": "off",  # "off" | "auto_richtext" | "always"
}

ENGINE_PROFILES: Dict[str, Dict[str, Any]] = {
    "unity_tmp": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": True,
        "convert_nl_to_br": True,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "unity": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": True,
        "convert_nl_to_br": True,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "tmp": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": True,
        "convert_nl_to_br": True,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "unreal": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "ue4": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "ue5": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "locres": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "scaleform": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "preserve_inline_prefixes": True,
        "cspace_mode": "off",
    },
    "godot": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "renpy": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "generic": {
        "reshape": True,
        "bidi": True,
        "base_dir": "R",
        "use_lro": False,
        "strip_bidi": False,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
}


def resolve_config(
    engine_profile: str = "generic",
    cfg: Optional[Dict[str, Any]] = None,
    **overrides: Any,
) -> Dict[str, Any]:
    """Merge default config <- engine profile <- cfg dict <- explicit keyword overrides."""
    resolved = dict(DEFAULT_PROFILE_CONFIG)
    prof_key = (engine_profile or "generic").strip().lower()
    if prof_key in ENGINE_PROFILES:
        resolved.update(ENGINE_PROFILES[prof_key])
    if cfg:
        for k, v in cfg.items():
            if v is not None:
                resolved[k] = v
    for k, v in overrides.items():
        if v is not None:
            resolved[k] = v
    # Unity TMP hard safety: if strip_bidi is enabled and caller did not explicitly ask for LRO, disable it.
    if prof_key in ("unity_tmp", "unity", "tmp") and "use_lro" not in overrides and (not cfg or "use_lro" not in cfg):
        resolved["use_lro"] = False
    if resolved.get("use_lro") and resolved.get("strip_bidi"):
        # Avoid silent contradiction: strip_bidi only strips stray BiDi marks if use_lro is False.
        if prof_key in ("unity_tmp", "unity", "tmp"):
            resolved["use_lro"] = False
    return resolved


# ─────────────────────────── HELPERS ───────────────────────────

def _sentinel(idx: int) -> str:
    """Unicode Private Use Area sentinel (6,400 slots) wrapped with RLM for BiDi order preservation."""
    if idx >= 6400:
        raise ValueError("Exceeded 6,400 protected tokens in a single line")
    return "\u200F" + chr(0xE000 + idx) + "\u200F"


def visible_length(text: str) -> int:
    """Length of text excluding invisible rich-text / control tags (<...>, ~...~) and BiDi controls."""
    if not text:
        return 0
    return len(BIDI_CTRL_RE.sub("", INVISIBLE_TAG_RE.sub("", text)))


def strip_bidi_controls(text: str) -> str:
    """Remove all invisible BiDi control characters (U+200E/200F/202A..202E/2066..2069/FEFF)."""
    return BIDI_CTRL_RE.sub("", text)


def _split_atomic_chunks(text: str) -> List[str]:
    """
    Split text into non-breaking display words while keeping any TOKEN_RE match
    (e.g. `<color=#fff>...</color>` attributes or `{var:plural:a|b}`) strictly atomic.
    """
    words: List[str] = []
    cur: List[str] = []
    pos = 0
    for m in TOKEN_RE.finditer(text):
        before = text[pos:m.start()]
        if before:
            parts = re.split(r"(\s+)", before)
            for p in parts:
                if not p:
                    continue
                if p.isspace():
                    if cur:
                        words.append("".join(cur))
                        cur = []
                else:
                    cur.append(p)
        cur.append(m.group(0))
        pos = m.end()
    tail = text[pos:]
    if tail:
        parts = re.split(r"(\s+)", tail)
        for p in parts:
            if not p:
                continue
            if p.isspace():
                if cur:
                    words.append("".join(cur))
                    cur = []
            else:
                cur.append(p)
    if cur:
        words.append("".join(cur))
    return words


def wrap_visible_words(line: str, wrap_width: int) -> List[str]:
    """
    Greedy word-wrap measured STRICTLY on visible characters (rich-text tags count as 0).
    Never splits inside a protected token or mid-word.
    """
    if not line:
        return [""]
    if wrap_width <= 0 or visible_length(line) <= wrap_width:
        return [line]

    words = _split_atomic_chunks(line.strip())
    if not words:
        return [""]

    wrapped: List[str] = []
    cur_words: List[str] = []
    cur_len = 0

    for w in words:
        w_len = visible_length(w)
        if not cur_words:
            cur_words.append(w)
            cur_len = w_len
        elif cur_len + 1 + w_len <= wrap_width:
            cur_words.append(w)
            cur_len += 1 + w_len
        else:
            wrapped.append(" ".join(cur_words))
            cur_words = [w]
            cur_len = w_len
    if cur_words:
        wrapped.append(" ".join(cur_words))
    return wrapped


def _find_paired_tag_indices(tokens: List[str]) -> List[Tuple[int, int]]:
    """
    Identify matched (open_idx, close_idx) pairs for:
      - Rich Text tags such as `<color=#FF0000>...</color>`, `<b>...</b>`, `<i>...</i>`, `<size=...>...</size>`.
      - Inline color/highlight tags such as `~o~...~s~`, `~e~...~s~`, `~COLOR_RED~...~s~`.
    """
    stacks: Dict[str, List[int]] = {}
    inline_color_stack: List[int] = []
    pairs: List[Tuple[int, int]] = []

    for idx, tok in enumerate(tokens):
        if tok == INLINE_COLOR_CLOSE_TAG:
            if inline_color_stack:
                open_idx = inline_color_stack.pop()
                pairs.append((open_idx, idx))
            continue
        if INLINE_COLOR_OPEN_RE.match(tok):
            inline_color_stack.append(idx)
            continue

        cm = CLOSE_TAG_RE.match(tok)
        if cm:
            name = cm.group(1).lower()
            st = stacks.get(name)
            if st:
                open_idx = st.pop()
                pairs.append((open_idx, idx))
            continue

        om = OPEN_TAG_RE.match(tok)
        if om:
            name = om.group(1).lower()
            if name not in VOID_TAGS:
                stacks.setdefault(name, []).append(idx)

    return pairs


def _restore_tokens_with_paired_tags(
    vis: str,
    tokens: List[str],
    fix_paired_tags: bool = True,
) -> str:
    """
    Replace PUA sentinels back with their original tokens.
    When `fix_paired_tags=True`, ensures that for every matched open/close Rich Text tag pair
    (e.g. `<color=...>` / `</color>`, `<b>` / `</b>`, `<i>` / `</i>`, `<size=...>` / `</size>`),
    the opening tag appears to the LEFT of the closing tag in visual LTR order so Unity TMP
    never renders inverted tags.
    """
    # Map each token index -> (start_pos, matched_str) in `vis`
    sent_positions: Dict[int, Tuple[int, str]] = {}
    for idx in range(len(tokens)):
        full_s = _sentinel(idx)
        pos = vis.find(full_s)
        if pos != -1:
            sent_positions[idx] = (pos, full_s)
        else:
            bare_s = chr(0xE000 + idx)
            pos = vis.find(bare_s)
            if pos != -1:
                sent_positions[idx] = (pos, bare_s)

    # Decide which token string goes into which sentinel slot
    slot_replacement: Dict[int, str] = {idx: tokens[idx] for idx in range(len(tokens))}

    if fix_paired_tags and tokens:
        pairs = _find_paired_tag_indices(tokens)
        # Process outer pairs first, then inner pairs (deterministic order by open_idx)
        for open_idx, close_idx in sorted(pairs, key=lambda p: (p[0], -p[1])):
            op_info = sent_positions.get(open_idx)
            cl_info = sent_positions.get(close_idx)
            if op_info is None or cl_info is None:
                continue
            if op_info[0] > cl_info[0]:
                # BiDi reversed closing tag before opening tag -> swap token payloads at those positions
                slot_replacement[open_idx], slot_replacement[close_idx] = (
                    slot_replacement[close_idx],
                    slot_replacement[open_idx],
                )

    out = vis
    for idx in range(len(tokens)):
        rep = slot_replacement[idx]
        out = out.replace(_sentinel(idx), rep)
        out = out.replace(chr(0xE000 + idx), rep)
    return out


def _shape_token_if_plural(tok: str, cfg: Dict[str, Any]) -> str:
    m = PLURAL_RE.match(tok)
    if not m:
        return tok
    var_name, c1, c2 = m.group(1), m.group(2), m.group(3)
    return f"{{{var_name}:plural:{shape_line(c1, cfg=cfg)}|{shape_line(c2, cfg=cfg)}}}"


def _wrap_cspace_zero(text: str, cfg: Dict[str, Any], rich_text_enabled: Optional[bool]) -> str:
    """
    Safely apply `<cspace=0>...</cspace>` ONLY when explicitly opted in:
      - cspace_mode == "off": never wrap (default for StringTable)
      - cspace_mode == "auto_richtext": wrap ONLY when rich_text_enabled is True
      - cspace_mode == "always": always wrap Arabic-containing text
    Avoids double-wrapping if already wrapped in `<cspace=...>...</cspace>`.
    """
    mode = str(cfg.get("cspace_mode") or "off").strip().lower()
    if mode == "off" or not text or not ARABIC_RE.search(text):
        return text
    if mode == "auto_richtext" and not bool(rich_text_enabled):
        return text
    if text.startswith("<cspace=") and text.endswith("</cspace>"):
        return text
    return f"<cspace=0>{text}</cspace>"


# ─────────────────────────── PUBLIC API ───────────────────────────

def _shape_core_line(line: str, eff: Dict[str, Any]) -> str:
    """Core single-segment Arabic reshape + BiDi with token & paired-tag protection.

    Strictly skips shaping and BiDi for any segment lacking Arabic letters so English/Latin
    punctuation never gets flipped.
    """
    if not line or not HAS_ARABIC_LETTERS_RE.search(line):
        return line
    reshaper = _DEFAULT_RESHAPER if eff.get("support_ligatures", True) else _NO_LIG_RESHAPER

    line = line.translate(ALEF_WASLA_MAP)
    tokens: List[str] = []

    def _repl(m: re.Match[str]) -> str:
        idx = len(tokens)
        tokens.append(_shape_token_if_plural(m.group(0), eff))
        return _sentinel(idx)

    protected = TOKEN_RE.sub(_repl, line)
    if eff.get("strip_diacritics", True):
        protected = ARABIC_DIACRITICS_RE.sub("", protected)
    out = reshaper.reshape(protected) if eff.get("reshape", True) else protected
    out = out.translate(ALEF_WASLA_MAP)
    if eff.get("bidi", True):
        out = get_display(out, base_dir=str(eff.get("base_dir", "R") or "R"))

    out = _restore_tokens_with_paired_tags(
        out,
        tokens,
        fix_paired_tags=bool(eff.get("fix_paired_tags", True)),
    )

    if eff.get("strip_bidi", False) and not eff.get("use_lro", False):
        out = strip_bidi_controls(out)

    if eff.get("use_lro", False) and eff.get("bidi", True):
        out = "\u202D" + out + "\u202C"

    return out


def shape_line(
    line: str,
    engine_profile: str = "generic",
    cfg: Optional[Dict[str, Any]] = None,
    **overrides: Any,
) -> str:
    """Shape a single logical line (no line breaks) with token, inline-prefix & paired-tag protection."""
    if not line or not HAS_ARABIC_LETTERS_RE.search(line):
        return line
    if not HAS_SHAPING_LIBS:
        raise RuntimeError("Install arabic-reshaper and python-bidi before shaping.")

    eff = resolve_config(engine_profile=engine_profile, cfg=cfg, **overrides)
    if eff.get("preserve_inline_prefixes", False):
        # Preserve leading inline directives (e.g. ~z~, ~t~, ~m~, ~sl:...~) at index 0
        pm = INLINE_PREFIX_RE.match(line)
        prefix = pm.group(0) if pm else ""
        body = line[len(prefix) :] if prefix else line
        # Split timed inline subtitle chunks (~sl:...~) so chronological order never reverses
        if "~sl:" in body:
            segs = INLINE_TIMING_SPLIT_RE.split(body)
            shaped_segs = [
                seg if INLINE_TIMING_SPLIT_RE.fullmatch(seg) else _shape_core_line(seg, eff)
                for seg in segs
            ]
            return prefix + "".join(shaped_segs)
        return prefix + _shape_core_line(body, eff)

    return _shape_core_line(line, eff)


def shape_arabic_text(
    logical_text: str,
    engine_profile: str = "generic",
    cfg: Optional[Dict[str, Any]] = None,
    *,
    nl_token: Optional[str] = None,
    wrap_width: Optional[int] = None,
    use_lro: Optional[bool] = None,
    base_dir: Optional[str] = None,
    cspace_mode: Optional[str] = None,
    rich_text_enabled: Optional[bool] = None,
    unescape_html: bool = False,
) -> str:
    """
    Full multi-line Arabic shaping pipeline:
      1. Optionally unescape HTML entities.
      2. Split on `\\r\\n`, `\\n`, `<br>`, `<br/>`, `~n~`, `~N~` BEFORE BiDi.
      3. Wrap each logical segment strictly by visible character width (tags = 0).
      4. Reshape + BiDi (`base_dir="R"`) with unlimited PUA token guards.
      5. Restore paired Rich Text tags so `<open>` stays LEFT of `</close>` for Unity TMP.
      6. Strip invisible BiDi control chars when `use_lro=False` & `strip_bidi=True`.
      7. Optionally apply `<cspace=0>...</cspace>` ONLY per explicit `cspace_mode`.
    """
    if not logical_text or not ARABIC_RE.search(logical_text):
        return logical_text

    eff = resolve_config(
        engine_profile=engine_profile,
        cfg=cfg,
        wrap_width=wrap_width,
        use_lro=use_lro,
        base_dir=base_dir,
        cspace_mode=cspace_mode,
    )

    text = html.unescape(logical_text) if unescape_html else logical_text
    # Normalize literal "\r\n" / "\n" when caller requested convert_nl_to_br (e.g. unity_tmp)
    if eff.get("convert_nl_to_br", False):
        text = text.replace("\\r\\n", "<br>").replace("\\n", "<br>")

    if nl_token is not None:
        join_br = nl_token
    elif eff.get("convert_nl_to_br", False):
        join_br = "<br>"
    else:
        join_br = None

    wrap_w = int(eff.get("wrap_width") or 0)
    parts = LINE_BREAK_RE.split(text)
    out_parts: List[str] = []

    for part in parts:
        if not part:
            continue
        if LINE_BREAK_RE.fullmatch(part):
            out_parts.append(join_br if join_br is not None else part)
            continue

        line_sep = join_br if join_br is not None else "\n"
        if wrap_w > 0 and visible_length(part) > wrap_w:
            wrapped = wrap_visible_words(part, wrap_w)
            shaped_lines = [shape_line(wl, cfg=eff) for wl in wrapped]
            out_parts.append(line_sep.join(shaped_lines))
        else:
            out_parts.append(shape_line(part, cfg=eff))

    result = "".join(out_parts)
    if eff.get("strip_bidi", False) and not eff.get("use_lro", False):
        result = strip_bidi_controls(result)
    result = _wrap_cspace_zero(result, eff, rich_text_enabled=rich_text_enabled)
    return result
