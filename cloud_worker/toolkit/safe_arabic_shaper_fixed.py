"""
Backward-compatible wrapper over `studio/arabi_shaper.py`.
Kept so existing imports of `cloud_worker.toolkit.safe_arabic_shaper_fixed` continue to work
while using the single unified shaping & BiDi engine.

Credit: Based on safe_arabic_shaper.py by V7dt1 / axxx503 (non-commercial attribution).
"""
from __future__ import annotations

import sys
from pathlib import Path

_STUDIO_DIR = str(Path(__file__).resolve().parents[2] / "studio")
if _STUDIO_DIR not in sys.path:
    sys.path.insert(0, _STUDIO_DIR)

from arabi_shaper import (  # noqa: E402,F401
    ARABIC_RE,
    HAS_SHAPING_LIBS,
    PLURAL_RE,
    TOKEN_RE,
    INVISIBLE_TAG_RE as TAG_ONLY_RE,
    shape_arabic_text as _unified_shape_arabic_text,
    shape_line as _unified_shape_line,
    visible_length,
)


def shape_token_if_plural(tok: str) -> str:
    from arabi_shaper import _shape_token_if_plural, resolve_config
    return _shape_token_if_plural(tok, resolve_config("generic"))


def shape_line(line: str) -> str:
    return _unified_shape_line(line, engine_profile="generic")


def shape_arabic_text(logical_text: str, wrap_width: int = 58) -> str:
    return _unified_shape_arabic_text(
        logical_text,
        engine_profile="generic",
        wrap_width=wrap_width,
        nl_token="\n",
    )
