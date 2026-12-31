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
ICON_TAG_RE = re.compile(r"~(?:INPUT(?:GROUP)?|BLIP)_[^~\r\n]+~")
NEWLINE_DETECT_CANDIDATES: Tuple[str, ...] = ("~n~", "<br>", "<br/>", "\r\n", "\n")

# Line break splitter: matches ~n~/~N~, <br>/<br/>/<BR ...>, CRLF, LF
LINE_BREAK_RE = re.compile(r"(~[nN]~|<[bB][rR]\s*/?>|\r\n|\n)")

# Paired XML / Rich Text open & close tags (self-closing <tag/> excluded)
OPEN_TAG_RE = re.compile(r"^<([A-Za-z][A-Za-z0-9_-]*)(?:[=\s][^>]*)?(?<!/)>$")
CLOSE_TAG_RE = re.compile(r"^</([A-Za-z][A-Za-z0-9_-]*)\s*>$")
# Void tags (self-closing or non-paired) never pushed onto the open-tag stack
VOID_TAGS = frozenset({"br", "sprite", "space", "page", "pos", "indent", "margin", "line-height", "line-indent", "width"})

# Strictly joining/base Arabic letters (excludes punctuation U+060C/061B/061F, tatweel, harakat, digits)
UNSHAPED_ARABIC_LETTER_RE = re.compile(r"[\u0621-\u063A\u0641-\u064A\u066E-\u06D3]")

# Visual-width glyph weight classes (base Arabic AND Presentation Forms-B so
# weighted_visual_width() stays invariant before and after reshaping!)
_NARROW_ARABIC_CHARS = frozenset(
    "اأإآىلرزودذءؤئ"
    "\uFE80\uFE81\uFE82\uFE83\uFE84\uFE85\uFE86\uFE87\uFE88\uFE89\uFE8A\uFE8B\uFE8C\uFE8D\uFE8E"  # ءآأؤإئا
    "\uFEA9\uFEAA\uFEAB\uFEAC\uFEAD\uFEAE\uFEAF\uFEB0"  # دذرز
    "\uFEDD\uFEDE\uFEDF\uFEE0"  # ل
    "\uFEED\uFEEE\uFEEF\uFEF0"  # وى
)
_WIDE_ARABIC_CHARS = frozenset(
    "سشصضطظم"
    "\uFEB1\uFEB2\uFEB3\uFEB4\uFEB5\uFEB6\uFEB7\uFEB8"  # سش
    "\uFEB9\uFEBA\uFEBB\uFEBC\uFEBD\uFEBE\uFEBF\uFEC0"  # صض
    "\uFEC1\uFEC2\uFEC3\uFEC4\uFEC5\uFEC6\uFEC7\uFEC8"  # طظ
    "\uFEE1\uFEE2\uFEE3\uFEE4"  # م
)
_WIDE_LATIN_CHARS = frozenset("WMwm")
_PUNCT_NARROW_CHARS = frozenset(".,،؛:!'’\"()[]{}|/-_·")
_DIACRITIC_RANGE = re.compile(r"[\u064B-\u065F\u0670\u0640]")

# Standard context layout profiles (weighted visual units; 0 = never wrap)
LAYOUT_PROFILES: Dict[str, float] = {
    "ui_button": 0.0,
    "button": 0.0,
    "title": 0.0,
    "label": 0.0,
    "tooltip_desc": 36.0,
    "tooltip": 36.0,
    "description": 36.0,
    "desc": 36.0,
    "subtitle_dialogue": 50.0,
    "subtitle": 50.0,
    "dialogue": 50.0,
}

# Engines with built-in HarfBuzz/ICU/RTLTMP shaping default to native_rtl when selected explicitly
NATIVE_RTL_PROFILES = frozenset({
    "unreal_rtl", "ue5_rtl", "ue4_rtl", "unity_rtltmp", "rtltmp", "godot_rtl", "native_rtl",
})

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
    "mode": "visual_rtl",  # "visual_rtl" | "native_rtl"
    "layout_profile": "",  # "", "ui_button", "tooltip_desc", "subtitle_dialogue"
    "reshape": True,
    "bidi": True,
    "base_dir": "R",
    "use_lro": False,
    "strip_bidi": True,
    "convert_nl_to_br": False,
    "wrap_width": 0,
    "weighted_wrap": True,
    "balance_lines": True,
    "arabic_scale": 1.0,
    "line_break_token": "\n",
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
        "line_break_token": "~n~",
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
        "strip_bidi": True,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": True,
        "cspace_mode": "off",
    },
    "native_rtl": {
        "mode": "native_rtl",
        "reshape": False,
        "bidi": False,
        "use_lro": False,
        "strip_bidi": True,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": False,
        "cspace_mode": "off",
    },
    "unity_rtltmp": {
        "mode": "native_rtl",
        "reshape": False,
        "bidi": False,
        "use_lro": False,
        "strip_bidi": True,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": False,
        "cspace_mode": "off",
    },
    "unreal_rtl": {
        "mode": "native_rtl",
        "reshape": False,
        "bidi": False,
        "use_lro": False,
        "strip_bidi": True,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": False,
        "cspace_mode": "off",
    },
    "godot_rtl": {
        "mode": "native_rtl",
        "reshape": False,
        "bidi": False,
        "use_lro": False,
        "strip_bidi": True,
        "convert_nl_to_br": False,
        "wrap_width": 0,
        "fix_paired_tags": False,
        "cspace_mode": "off",
    },
}


def resolve_rtl_mode(engine_profile: str = "generic", mode: Optional[str] = None) -> str:
    """Resolve effective RTL mode: 'native_rtl' or 'visual_rtl'."""
    if mode:
        m = str(mode).strip().lower()
        if m in ("native_rtl", "native", "logical"):
            return "native_rtl"
        if m in ("visual_rtl", "visual"):
            return "visual_rtl"
    prof_key = (engine_profile or "generic").strip().lower()
    if prof_key in NATIVE_RTL_PROFILES:
        return "native_rtl"
    return "visual_rtl"


def resolve_layout_width(layout_profile: str = "", explicit_width: Optional[float] = None) -> float:
    """Resolve wrap width (in weighted visual units) from explicit width or context profile."""
    if explicit_width is not None and float(explicit_width) > 0:
        return float(explicit_width)
    key = (layout_profile or "").strip().lower()
    return float(LAYOUT_PROFILES.get(key, 0.0))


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

    eff_mode = resolve_rtl_mode(prof_key, resolved.get("mode"))
    resolved["mode"] = eff_mode
    if eff_mode == "native_rtl":
        resolved["reshape"] = False
        resolved["bidi"] = False
        resolved["use_lro"] = False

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


def visible_length(text: str, *, input_icon_width: int = 0) -> int:
    """Length of text excluding invisible rich-text / control tags (<...>, ~...~) and BiDi controls.

    When `input_icon_width > 0` (e.g. 3 for dialogue/tip pre-wrap), inline icon tokens like
    `~INPUT_...~`, `~INPUTGROUP_...~`, and `~BLIP_...~` count as `input_icon_width` visible chars.
    """
    if not text:
        return 0
    s = text
    extra = 0
    if input_icon_width > 0:
        icons = ICON_TAG_RE.findall(s)
        if icons:
            extra = len(icons) * input_icon_width
            s = ICON_TAG_RE.sub("", s)
    return len(BIDI_CTRL_RE.sub("", INVISIBLE_TAG_RE.sub("", s))) + extra


def detect_newline_token(source_texts: List[str], default: str = "\n") -> str:
    """Dynamically detect the dominant newline token actually used by a game's text corpus."""
    counts = {tok: 0 for tok in NEWLINE_DETECT_CANDIDATES}
    for raw in source_texts:
        s = str(raw or "")
        for tok in NEWLINE_DETECT_CANDIDATES:
            if tok in s:
                counts[tok] += 1
    best_tok = max(counts, key=lambda t: counts[t])
    return best_tok if counts[best_tok] > 0 else default


def select_prewrap_width(
    text: str,
    *,
    dialogue_width: int = 36,
    tip_width: int = 28,
    tip_min_words: int = 4,
    dialogue_prefix: str = "~z~",
) -> int:
    """Generically choose safe pre-wrap width for dialogue vs narrow tip/help/UI boxes.

    Never wraps short UI titles/buttons (< `tip_min_words` words) or URLs/emails.
    Returns 0 if no wrapping should be applied.
    """
    if not text or not HAS_ARABIC_LETTERS_RE.search(text):
        return 0
    if "http://" in text or "https://" in text or "@" in text:
        return 0
    if dialogue_prefix and dialogue_prefix in text:
        return max(0, int(dialogue_width))
    # For non-dialogue UI/tips/tutorials: only wrap genuinely long multi-word sentences
    if tip_width <= 0:
        return 0
    clean_vis = BIDI_CTRL_RE.sub("", INVISIBLE_TAG_RE.sub(" ", text)).strip()
    if len(clean_vis.split()) < tip_min_words:
        return 0
    if visible_length(text, input_icon_width=3) <= tip_width:
        return 0
    return int(tip_width)


def compute_safe_line_width(
    source_texts: List[str],
    *,
    arabic_scale: float = 1.18,
    percentile: float = 0.70,
    directive_filter: Optional[str] = "~z~",
    font_width_ratio: float = 1.0,
    min_chars: int = 28,
    max_chars: int = 52,
) -> int:
    """Dynamically compute a safe visible Arabic wrap width from source line lengths.

    Zero hardcoded game IDs. Computes the requested percentile of visible segment lengths
    (splitting on existing `~n~`, `~sl:...~`, newlines) and divides by `arabic_scale` and
    optional `font_width_ratio` (e.g. Arabic/Latin glyph advance ratio).
    """
    lens: List[int] = []
    for raw in source_texts:
        s = str(raw or "")
        if directive_filter and directive_filter not in s:
            continue
        for seg in re.split(r"~[nN]~|~sl:[^~\r\n]+~|\r\n|\n", s):
            vl = visible_length(seg, input_icon_width=3)
            if vl > 0:
                lens.append(vl)
    if not lens:
        return max(min_chars, min(max_chars, int(round(44.0 / max(0.5, arabic_scale * font_width_ratio)))))
    lens.sort()
    idx = min(len(lens) - 1, max(0, int(len(lens) * percentile)))
    raw_width = lens[idx] / max(0.5, float(arabic_scale) * max(0.5, float(font_width_ratio)))
    return max(min_chars, min(max_chars, int(round(raw_width))))


def weighted_visual_width(text: str, *, input_icon_width: float = 3.0) -> float:
    """Weighted visual width of a line accounting for proportional Arabic/Latin glyphs.

    - Rich-text/control tags (<...>, ~...~), BiDi controls, and diacritics count as 0.0.
    - Icon tokens (~INPUT_...~, ~BLIP_...~) count as `input_icon_width`.
    - Narrow Arabic letters (ا/أ/إ/آ/ى/ل/ر/ز/و/د/ذ) count as 0.62; wide (س/ش/ص/ض/ط/ظ/م) as 1.28.
    - Spaces count as 0.45; narrow punctuation as 0.48; wide Latin (W/M) as 1.25.
    - All other visible characters count as 0.96 (and digits/placeholders as ~0.92).
    """
    if not text:
        return 0.0
    s = text
    total = 0.0
    if input_icon_width > 0:
        icons = ICON_TAG_RE.findall(s)
        if icons:
            total += len(icons) * float(input_icon_width)
            s = ICON_TAG_RE.sub("", s)
    s = _DIACRITIC_RANGE.sub("", BIDI_CTRL_RE.sub("", INVISIBLE_TAG_RE.sub("", s)))
    for ch in s:
        if ch.isspace():
            total += 0.45
        elif ch in _NARROW_ARABIC_CHARS:
            total += 0.62
        elif ch in _WIDE_ARABIC_CHARS:
            total += 1.28
        elif ch in _WIDE_LATIN_CHARS:
            total += 1.25
        elif ch in _PUNCT_NARROW_CHARS:
            total += 0.48
        else:
            total += 0.96
    return round(total, 3)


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


def _balance_rich_and_inline_tags(lines: List[str]) -> List[str]:
    """Auto-close open Rich Text (<color=...>, <b>, <i>, <size=...>) and inline (~o~...~s~) tags
    at the end of a wrapped line, and re-open them at the start of the next line."""
    if len(lines) <= 1:
        return lines
    out: List[str] = []
    # Each entry is ("rich", tag_name_lower, full_open_tag) or ("inline", "", full_open_tag)
    active_stack: List[Tuple[str, str, str]] = []
    for idx, seg in enumerate(lines):
        reopen_prefix = "".join(item[2] for item in active_stack)
        for m in TOKEN_RE.finditer(seg):
            tok = m.group(0)
            if tok == INLINE_COLOR_CLOSE_TAG:
                for si in range(len(active_stack) - 1, -1, -1):
                    if active_stack[si][0] == "inline":
                        active_stack.pop(si)
                        break
                continue
            if INLINE_COLOR_OPEN_RE.match(tok):
                active_stack.append(("inline", "", tok))
                continue
            cm = CLOSE_TAG_RE.match(tok)
            if cm:
                name = cm.group(1).lower()
                for si in range(len(active_stack) - 1, -1, -1):
                    if active_stack[si][0] == "rich" and active_stack[si][1] == name:
                        active_stack.pop(si)
                        break
                continue
            om = OPEN_TAG_RE.match(tok)
            if om:
                name = om.group(1).lower()
                if name not in VOID_TAGS:
                    active_stack.append(("rich", name, tok))
        close_suffix = ""
        if idx < len(lines) - 1 and active_stack:
            closers: List[str] = []
            for kind, name, _ in reversed(active_stack):
                closers.append(INLINE_COLOR_CLOSE_TAG if kind == "inline" else f"</{name}>")
            close_suffix = "".join(closers)
        out.append(reopen_prefix + seg + close_suffix)
    return out


def _rebalance_orphan_lines(
    words: List[str],
    widths: List[float],
    limit: float,
    space_w: float,
) -> List[List[str]]:
    """Greedy wrap followed by balanced DP/orphan elimination so lines have even width
    and avoid single-word dangling tails whenever possible."""
    greedy: List[List[str]] = []
    cur: List[str] = []
    cur_w = 0.0
    for w, ww in zip(words, widths):
        if not cur:
            cur = [w]
            cur_w = ww
        elif cur_w + space_w + ww <= limit:
            cur.append(w)
            cur_w += space_w + ww
        else:
            greedy.append(cur)
            cur = [w]
            cur_w = ww
    if cur:
        greedy.append(cur)

    n_lines = len(greedy)
    if n_lines <= 1:
        return greedy

    # Optimal raggedness DP with exact line count `n_lines` to prevent orphans and balance lines.
    n = len(words)
    prefix_w = [0.0] * (n + 1)
    for i in range(n):
        prefix_w[i + 1] = prefix_w[i] + widths[i]

    def seg_w(i: int, j: int) -> float:
        return (prefix_w[j] - prefix_w[i]) + max(0, j - i - 1) * space_w

    INF = float("inf")
    dp: List[List[float]] = [[INF] * (n + 1) for _ in range(n_lines + 1)]
    split_pt: List[List[int]] = [[0] * (n + 1) for _ in range(n_lines + 1)]
    dp[0][0] = 0.0

    for k in range(1, n_lines + 1):
        for j in range(k, n + 1):
            for i in range(k - 1, j):
                if dp[k - 1][i] == INF:
                    continue
                lw = seg_w(i, j)
                # Allow slight slack only if a single atomic word exceeds limit
                if lw > limit and (j - i) > 1:
                    continue
                slack = max(0.0, limit - lw)
                cost = slack * slack
                # Heavy penalty for single-word orphan on last line when avoidable
                if k == n_lines and (j - i) == 1 and n >= 4:
                    cost += (limit * 1.5) ** 2
                total = dp[k - 1][i] + cost
                if total < dp[k][j]:
                    dp[k][j] = total
                    split_pt[k][j] = i

    if dp[n_lines][n] == INF:
        return greedy

    balanced: List[List[str]] = []
    cur_j = n
    for k in range(n_lines, 0, -1):
        i = split_pt[k][cur_j]
        balanced.append(words[i:cur_j])
        cur_j = i
    balanced.reverse()
    return balanced


def wrap_visible_words(
    line: str,
    wrap_width: float,
    *,
    preserve_inline_prefixes: bool = False,
    input_icon_width: int = 3,
    balance_inline_colors: bool = True,
    weighted: bool = False,
    balance_lines: bool = True,
) -> List[str]:
    """
    Word-wrap measured STRICTLY on visible characters (control/color tags count as 0;
    `~INPUT_...~` button tags count as `input_icon_width`).
    - When `weighted=True`, uses proportional glyph widths (`weighted_visual_width`).
    - When `balance_lines=True`, eliminates single-word orphan lines via balanced DP.
    - Keeps leading inline directive prefix (e.g. `~z~`, `~m~`) on the FIRST line only.
    - Never splits inside a protected token or mid-word.
    - Balances split Rich Text (`<color=...>...</color>`, `<b>...</b>`, etc.) and inline
      color pairs (`~o~...~s~`) across line breaks.
    """
    if not line:
        return [""]
    limit = float(wrap_width)
    if limit <= 0:
        return [line]

    prefix = ""
    body = line
    if preserve_inline_prefixes:
        pm = INLINE_PREFIX_RE.match(line)
        if pm:
            prefix = pm.group(0)
            body = line[len(prefix):]

    def _measure(s: str) -> float:
        if weighted:
            return weighted_visual_width(s, input_icon_width=float(input_icon_width))
        return float(visible_length(s, input_icon_width=input_icon_width))

    if _measure(body) <= limit:
        return [line]

    words = _split_atomic_chunks(body.strip())
    if len(words) <= 1:
        return [line]

    widths = [_measure(w) for w in words]
    space_w = 0.45 if weighted else 1.0

    if balance_lines:
        groups = _rebalance_orphan_lines(words, widths, limit, space_w)
        wrapped = [" ".join(g) for g in groups if g]
    else:
        wrapped = []
        cur_words: List[str] = []
        cur_len = 0.0
        for w, w_len in zip(words, widths):
            if not cur_words:
                cur_words.append(w)
                cur_len = w_len
            elif cur_len + space_w + w_len <= limit:
                cur_words.append(w)
                cur_len += space_w + w_len
            else:
                wrapped.append(" ".join(cur_words))
                cur_words = [w]
                cur_len = w_len
        if cur_words:
            wrapped.append(" ".join(cur_words))

    if len(wrapped) > 1 and balance_inline_colors:
        wrapped = _balance_rich_and_inline_tags(wrapped)

    if prefix and wrapped:
        wrapped[0] = prefix + wrapped[0]
    return wrapped


def normalize_terminal_punctuation(text: str) -> str:
    """Clean stray whitespace around Arabic/visual punctuation without altering tokens or Latin."""
    if not text:
        return text
    # Collapse double spaces outside tags while preserving line breaks
    return re.sub(r"[ \t]{2,}", " ", text)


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
    eff = resolve_config(engine_profile=engine_profile, cfg=cfg, **overrides)
    if eff.get("mode") == "native_rtl":
        out = line.translate(ALEF_WASLA_MAP)
        if eff.get("strip_bidi", True):
            out = strip_bidi_controls(out)
        return out

    if not HAS_SHAPING_LIBS:
        raise RuntimeError("Install arabic-reshaper and python-bidi before shaping.")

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
    mode: Optional[str] = None,
    layout_profile: Optional[str] = None,
    nl_token: Optional[str] = None,
    wrap_width: Optional[float] = None,
    max_line_chars: Optional[int] = None,
    arabic_scale: Optional[float] = None,
    use_lro: Optional[bool] = None,
    base_dir: Optional[str] = None,
    cspace_mode: Optional[str] = None,
    rich_text_enabled: Optional[bool] = None,
    weighted_wrap: Optional[bool] = None,
    balance_lines: Optional[bool] = None,
    unescape_html: bool = False,
) -> str:
    """
    Universal 5-stage Arabic RTL Engine:
      - `mode="native_rtl"`: keeps clean logical Arabic (for HarfBuzz/ICU/RTLTMP engines)
        with Alef Wasla normalization, optional BiDi control cleanup, and full tag/token safety.
      - `mode="visual_rtl"`: applies:
          (a) Token & tag isolation (%s, %keyCost%, {0}, $1, <color=...>, [icon], \\n).
          (b) Smart proportional visual-width wrapping (ui_button=0, tooltip_desc=36,
              subtitle_dialogue=50, or custom width) with anti-orphan line balancing.
          (c) Auto-close & re-open nested Rich Text / inline color tags across line breaks.
          (d) Per-line Arabic Reshaper + UAX #9 BiDi (base_dir='R'), top-to-bottom vertical order.
          (e) Punctuation whitespace normalization & full BiDi control char stripping.
    """
    if not logical_text or not ARABIC_RE.search(logical_text):
        return logical_text

    eff = resolve_config(
        engine_profile=engine_profile,
        cfg=cfg,
        mode=mode,
        layout_profile=layout_profile,
        wrap_width=wrap_width,
        arabic_scale=arabic_scale,
        use_lro=use_lro,
        base_dir=base_dir,
        cspace_mode=cspace_mode,
        weighted_wrap=weighted_wrap,
        balance_lines=balance_lines,
    )

    text = html.unescape(logical_text) if unescape_html else logical_text

    # Fast path for native RTL engines (HarfBuzz / ICU / RTLTMP)
    if eff.get("mode") == "native_rtl":
        out = text.translate(ALEF_WASLA_MAP)
        if eff.get("strip_bidi", True):
            out = strip_bidi_controls(out)
        if nl_token is not None:
            out = LINE_BREAK_RE.sub(nl_token, out)
        return out

    # Normalize literal "\r\n" / "\n" when caller requested convert_nl_to_br (e.g. unity_tmp)
    if eff.get("convert_nl_to_br", False):
        text = text.replace("\\r\\n", "<br>").replace("\\n", "<br>")

    if nl_token is not None:
        join_br = nl_token
    elif eff.get("convert_nl_to_br", False):
        join_br = "<br>"
    else:
        join_br = None

    default_sep = str(eff.get("line_break_token") or "\n")
    line_sep = join_br if join_br is not None else default_sep
    preserve_pfx = bool(eff.get("preserve_inline_prefixes", False))
    use_weighted = bool(eff.get("weighted_wrap", True))
    use_balance = bool(eff.get("balance_lines", True))

    eff_scale = max(0.5, float(eff.get("arabic_scale") or 1.0))
    if max_line_chars is not None and max_line_chars > 0:
        wrap_w = float(max(16, int(round(max_line_chars / eff_scale)))) if arabic_scale is not None else float(max_line_chars)
    else:
        raw_w = float(eff.get("wrap_width") or 0.0)
        if raw_w <= 0.0:
            raw_w = resolve_layout_width(str(eff.get("layout_profile") or ""))
        wrap_w = max(16.0, round(raw_w / eff_scale, 2)) if (raw_w > 0 and arabic_scale is not None) else raw_w

    def _measure(chunk: str) -> float:
        if use_weighted:
            return weighted_visual_width(chunk, input_icon_width=3.0)
        return float(visible_length(chunk, input_icon_width=3))

    def _wrap_and_shape_chunk(chunk: str) -> str:
        if not chunk or not HAS_ARABIC_LETTERS_RE.search(chunk):
            return chunk
        if wrap_w > 0 and _measure(chunk) > wrap_w:
            wrapped = wrap_visible_words(
                chunk,
                wrap_w,
                preserve_inline_prefixes=preserve_pfx,
                input_icon_width=3,
                balance_inline_colors=True,
                weighted=use_weighted,
                balance_lines=use_balance,
            )
            if len(wrapped) > 1:
                return line_sep.join(normalize_terminal_punctuation(shape_line(wl, cfg=eff)) for wl in wrapped)
        return normalize_terminal_punctuation(shape_line(chunk, cfg=eff))

    parts = LINE_BREAK_RE.split(text)
    out_parts: List[str] = []

    for part in parts:
        if not part:
            continue
        if LINE_BREAK_RE.fullmatch(part):
            out_parts.append(join_br if join_br is not None else part)
            continue

        # Never merge across existing ~sl:...~ timed segments when preserving inline prefixes
        if preserve_pfx and "~sl:" in part:
            pm = INLINE_PREFIX_RE.match(part)
            lead_pfx = pm.group(0) if pm else ""
            body = part[len(lead_pfx):] if lead_pfx else part
            segs = INLINE_TIMING_SPLIT_RE.split(body)
            shaped_segs: List[str] = []
            for seg in segs:
                if not seg:
                    continue
                if INLINE_TIMING_SPLIT_RE.fullmatch(seg):
                    shaped_segs.append(seg)
                else:
                    shaped_segs.append(_wrap_and_shape_chunk(seg))
            out_parts.append(lead_pfx + "".join(shaped_segs))
        else:
            out_parts.append(_wrap_and_shape_chunk(part))

    result = "".join(out_parts)
    if eff.get("strip_bidi", True) and not eff.get("use_lro", False):
        result = strip_bidi_controls(result)
    result = _wrap_cspace_zero(result, eff, rich_text_enabled=rich_text_enabled)
    return result
