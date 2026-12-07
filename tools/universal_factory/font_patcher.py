"""Modular Live-Template Font Patcher Core (Plugin Architecture)."""

from __future__ import annotations

from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from typing import Any

from .validator import ValidationError, ValidationReport, validate_patched, verify_round_trip


@dataclass
class GlyphSpec:
    """Engine-agnostic vector glyph specification."""

    codepoint: int
    advance: int
    bounds: tuple[int, int, int, int] = (0, 0, 0, 0)
    # List of contours; each contour is a list of (x, y, on_curve) in EM units
    contours: list[list[tuple[int, int, bool]]] = field(default_factory=list)


class FontPlugin(ABC):
    """Abstract base interface for all font/container format plugins (GFX, TTF/OTF, SDF Atlas)."""

    name: str = "base"
    magic_headers: tuple[bytes, ...] = ()

    @abstractmethod
    def unpack(self, raw: bytes) -> Any:
        """Parse raw binary into a lossless container representation."""

    @abstractmethod
    def repack(self, container: Any) -> bytes:
        """Serialize container back to binary bytes."""

    @abstractmethod
    def inject_glyphs(
        self,
        container: Any,
        glyphs: dict[int, GlyphSpec],
        codepoint_range: tuple[int, int] = (0x0600, 0x077F),
    ) -> Any:
        """Inject glyphs into the live template container without corrupting metadata."""

    @abstractmethod
    def validate_structure(self, raw: bytes, orig_raw: bytes | None = None) -> list[str]:
        """Return list of structural error strings (empty if valid)."""


class FontPatcher:
    """Central orchestrator that enforces round-trip & pre-flight invariants across plugins."""

    def __init__(self) -> None:
        self._plugins: dict[str, FontPlugin] = {}

    def register(self, plugin: FontPlugin) -> None:
        self._plugins[plugin.name] = plugin

    def get(self, name: str) -> FontPlugin:
        if name not in self._plugins:
            raise KeyError(f"Unknown font plugin: {name!r}")
        return self._plugins[name]

    def detect(self, raw: bytes) -> FontPlugin | None:
        for plugin in self._plugins.values():
            if any(raw.startswith(m) for m in plugin.magic_headers):
                return plugin
        return None

    def patch(
        self,
        plugin_name: str,
        orig_bytes: bytes,
        glyphs: dict[int, GlyphSpec],
        orig_dst_size: int | None = None,
        codepoint_range: tuple[int, int] = (0x0600, 0x077F),
    ) -> tuple[bytes, ValidationReport]:
        """Verify byte-exact round-trip, inject glyphs into live template, and validate output."""
        plugin = self.get(plugin_name)

        rt_report = verify_round_trip(plugin, orig_bytes)
        if not rt_report.ok:
            raise ValidationError("; ".join(rt_report.errors))

        container = plugin.unpack(orig_bytes)
        container = plugin.inject_glyphs(container, glyphs, codepoint_range=codepoint_range)
        patched_bytes = plugin.repack(container)

        val_report = validate_patched(plugin, orig_bytes, patched_bytes, orig_dst_size=orig_dst_size)
        if not val_report.ok:
            raise ValidationError("; ".join(val_report.errors))

        return patched_bytes, val_report
