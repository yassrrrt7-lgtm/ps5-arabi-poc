"""Tests for tools/universal_factory (Pre-Flight Validator + Scaleform GFX Plugin)."""

from __future__ import annotations

import os
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tools.universal_factory import (
    FontPatcher,
    GlyphSpec,
    ValidationError,
    sha256_bytes,
    validate_patched,
    verify_round_trip,
)
from tools.universal_factory.plugins import ScaleformGFXPlugin


def _make_sample_arabic_glyphs() -> dict[int, GlyphSpec]:
    square = [(100, -700, True), (600, -700, True), (600, 0, True), (100, 0, True)]
    return {
        0x0627: GlyphSpec(codepoint=0x0627, advance=700, bounds=(100, 600, -700, 0), contours=[square]),  # Alef
        0x0628: GlyphSpec(codepoint=0x0628, advance=700, bounds=(100, 600, -700, 0), contours=[square]),  # Beh
        0x0645: GlyphSpec(codepoint=0x0645, advance=700, bounds=(100, 600, -700, 0), contours=[square]),  # Meem
    }


class TestUniversalFactory(unittest.TestCase):
    def setUp(self) -> None:
        self.plugin = ScaleformGFXPlugin()
        self.patcher = FontPatcher()
        self.patcher.register(self.plugin)

    def test_byte_exact_round_trip_captured_orig_gfx(self) -> None:
        gfx_path = ROOT / "workspace" / "CUSA08519_synapse" / "captured_orig.gfx"
        self.assertTrue(gfx_path.exists(), f"Missing {gfx_path}")
        raw = gfx_path.read_bytes()
        report = verify_round_trip(self.plugin, raw)
        self.assertTrue(report.ok, report.errors)
        self.assertEqual(report.sha256_before, report.sha256_after)
        self.assertEqual(report.orig_size, len(raw))
        self.assertEqual(report.final_size, len(raw))

    def test_byte_exact_round_trip_font_lib_efigs_ar_gfx(self) -> None:
        gfx_path = ROOT / "workspace" / "CUSA08519_synapse" / "font_lib_efigs_ar.gfx"
        if not gfx_path.exists():
            self.skipTest("font_lib_efigs_ar.gfx not present")
        raw = gfx_path.read_bytes()
        report = verify_round_trip(self.plugin, raw)
        self.assertTrue(report.ok, report.errors)
        self.assertEqual(report.sha256_before, report.sha256_after)

    def test_inject_arabic_glyphs_into_define_font3_preserves_metadata(self) -> None:
        gfx_path = ROOT / "workspace" / "CUSA08519_synapse" / "font_lib_efigs_ar.gfx"
        if not gfx_path.exists():
            self.skipTest("font_lib_efigs_ar.gfx not present")
        raw = gfx_path.read_bytes()
        glyphs = _make_sample_arabic_glyphs()

        # Allow generous ceiling for unit test injection on already-packed AR font
        patched, report = self.patcher.patch(
            "scaleform_gfx",
            raw,
            glyphs,
            orig_dst_size=len(raw) + 4096,
            codepoint_range=(0x0600, 0x077F),
        )
        self.assertTrue(report.ok, report.errors)
        self.assertEqual(struct.unpack_from("<I", patched, 4)[0], len(patched))

        # Verify injected 2-byte UTF-16LE codepoints exist in DefineFont3 tags
        container = self.plugin.unpack(patched)
        font3_tags = [t for t in container.tags if t.code == 75]
        self.assertTrue(len(font3_tags) > 0)
        for cp in glyphs:
            self.assertIn(struct.pack("<H", cp), font3_tags[0].raw_payload)

    def test_validator_rejects_size_ceiling_and_bad_magic(self) -> None:
        gfx_path = ROOT / "workspace" / "CUSA08519_synapse" / "captured_orig.gfx"
        raw = gfx_path.read_bytes()

        bad_magic = b"BAD" + raw[3:]
        rep_magic = validate_patched(self.plugin, raw, bad_magic, orig_dst_size=len(raw))
        self.assertFalse(rep_magic.ok)
        self.assertFalse(rep_magic.checks["magic_valid"])

        oversized = raw + b"\x00"
        rep_size = validate_patched(self.plugin, raw, oversized, orig_dst_size=len(raw))
        self.assertFalse(rep_size.ok)
        self.assertFalse(rep_size.checks["size_ceiling"])


if __name__ == "__main__":
    unittest.main()
