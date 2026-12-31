#!/usr/bin/env python3
"""
Automated test suite for Universal RTL Engine (`studio/arabi_shaper.py`),
strict validator (`studio/arabi_validator.py`), and `studio/pre_push_gate.py`.
"""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
STUDIO_DIR = ROOT / "studio"
if str(STUDIO_DIR) not in sys.path:
    sys.path.insert(0, str(STUDIO_DIR))

import arabi_shaper  # noqa: E402
import arabi_validator  # noqa: E402
import pre_push_gate  # noqa: E402


class TestUniversalRTLEngine(unittest.TestCase):
    def test_01_long_dialogue_with_numbers_and_latin(self) -> None:
        src = "مرحباً بكم في لعبة Pummel Party الإصدار 1.13.4e مع ما يصل إلى 8 لاعبين عبر اتصال NAT المستقر."
        out = arabi_shaper.shape_arabic_text(
            src,
            engine_profile="generic",
            mode="visual_rtl",
            layout_profile="subtitle_dialogue",
        )
        lines = out.split("\n")
        self.assertGreaterEqual(len(lines), 2, f"Expected wrapping, got: {out!r}")
        for idx, line in enumerate(lines, 1):
            w = arabi_shaper.weighted_visual_width(line)
            self.assertLessEqual(w, 50.0, f"Line {idx} exceeds 50.0 ({w}): {line!r}")
            self.assertIsNone(arabi_shaper.BIDI_CTRL_RE.search(line), f"Hidden BiDi ctrl in line {idx}")
            self.assertIsNone(arabi_shaper.UNSHAPED_ARABIC_LETTER_RE.search(line), f"Unshaped Arabic in line {idx}")
        self.assertIn("Pummel Party", out)
        self.assertIn("1.13.4e", out)
        self.assertIn("NAT", out)
        # Anti-orphan: last line should have at least 2 words
        self.assertGreaterEqual(len(lines[-1].split()), 2, f"Orphan word on last line: {lines[-1]!r}")
        print("\n[PREVIEW 01] subtitle_dialogue (<=50w):")
        for i, l in enumerate(lines, 1):
            print(f"  L{i} (w={arabi_shaper.weighted_visual_width(l):.1f}): {l}")

    def test_02_tooltip_desc_top_to_bottom_no_orphan(self) -> None:
        src = "تجنب قذائف المدفع القادمة من خارج الدائرة. آخر لاعب يبقى على قيد الحياة يفوز بالمباراة."
        out = arabi_shaper.shape_arabic_text(
            src,
            engine_profile="unity_tmp",
            mode="visual_rtl",
            layout_profile="tooltip_desc",
        )
        lines = out.split("<br>")
        self.assertGreaterEqual(len(lines), 2, f"Expected wrap: {out!r}")
        # Top-to-bottom check: first line contains shaped "تجنب", last line contains shaped "يفوز"
        self.assertIn(arabi_shaper._DEFAULT_RESHAPER.reshape("تجنب")[::-1], lines[0])
        self.assertIn(arabi_shaper._DEFAULT_RESHAPER.reshape("بالمباراة")[::-1], lines[-1])
        self.assertGreaterEqual(len(lines[-1].split()), 2, f"Orphan word on last line: {lines[-1]!r}")
        for idx, line in enumerate(lines, 1):
            self.assertLessEqual(arabi_shaper.weighted_visual_width(line), 36.0)
            self.assertIsNone(arabi_shaper.BIDI_CTRL_RE.search(line))
        print("\n[PREVIEW 02] tooltip_desc (<=36w, unity_tmp <br>):")
        for i, l in enumerate(lines, 1):
            print(f"  L{i} (w={arabi_shaper.weighted_visual_width(l):.1f}): {l}")

    def test_03_multiline_color_tag_reopen(self) -> None:
        src = "احذر من <color=#ff0000>الفخاخ الخطيرة المنتشرة في وسط الحلبة المظلمة الآن</color> قبل أن تخسر الجولة."
        out = arabi_shaper.shape_arabic_text(
            src,
            engine_profile="unity_tmp",
            mode="visual_rtl",
            layout_profile="tooltip_desc",
        )
        lines = out.split("<br>")
        self.assertGreaterEqual(len(lines), 2)
        for idx, line in enumerate(lines, 1):
            self.assertEqual(line.count("<color=#ff0000>"), line.count("</color>"), f"Unbalanced color on L{idx}: {line!r}")
            if "<color=#ff0000>" in line:
                self.assertLess(line.find("<color=#ff0000>"), line.find("</color>"), f"Inverted color tags on L{idx}: {line!r}")
        errs = arabi_validator.audit_visual_rtl_entry("color_test", out, max_line_width=36.0)
        self.assertEqual(errs, [], f"Validator rejected valid wrapped color text: {errs}")
        print("\n[PREVIEW 03] <color=#ff0000> spanning multiple lines:")
        for i, l in enumerate(lines, 1):
            print(f"  L{i} (w={arabi_shaper.weighted_visual_width(l):.1f}): {l}")

    def test_04_nested_color_and_bold_tags(self) -> None:
        src = "اضغط على <color=#00ff00><b>الزر الأخضر الكبير المضيء في منتصف الشاشة بسرعة</b></color> لتفادي الخطر."
        out = arabi_shaper.shape_arabic_text(
            src,
            engine_profile="generic",
            mode="visual_rtl",
            layout_profile="tooltip_desc",
        )
        lines = out.split("\n")
        self.assertGreaterEqual(len(lines), 2)
        errs = arabi_validator.audit_visual_rtl_entry("nested_test", out, max_line_width=36.0)
        self.assertEqual(errs, [], f"Nested tag errors: {errs}")
        print("\n[PREVIEW 04] nested <color><b> spanning multiple lines:")
        for i, l in enumerate(lines, 1):
            print(f"  L{i}: {l}")

    def test_05_variables_preserved_intact(self) -> None:
        src = "استخدم %keyCost% من المفاتيح لفتح صندوق {0} واستلام مكافأة {1} فوراً."
        out = arabi_shaper.shape_arabic_text(
            src,
            engine_profile="generic",
            mode="visual_rtl",
            layout_profile="tooltip_desc",
        )
        for tok in ("%keyCost%", "{0}", "{1}"):
            self.assertIn(tok, out, f"Token {tok} lost or broken in {out!r}")
        ok, _, errs = arabi_validator.validate_pair(
            {"k": src},
            {"k": out},
            rtl_mode="visual_rtl",
            max_line_width=36.0,
        )
        self.assertTrue(ok, f"Expected pass, got: {errs}")
        print("\n[PREVIEW 05] variables (%keyCost%, {0}, {1}):")
        for i, l in enumerate(out.split("\n"), 1):
            print(f"  L{i}: {l}")

    def test_06_existing_newlines_preserved(self) -> None:
        src = "السطر الأول من التعليمات هنا\nالسطر الثاني يحتوي الرقم 5 فقط"
        out = arabi_shaper.shape_arabic_text(src, engine_profile="generic", mode="visual_rtl", layout_profile="subtitle_dialogue")
        lines = out.split("\n")
        self.assertEqual(len(lines), 2)
        self.assertIn(arabi_shaper._DEFAULT_RESHAPER.reshape("الأول")[::-1], lines[0])
        self.assertIn("5", lines[1])
        self.assertIn(arabi_shaper._DEFAULT_RESHAPER.reshape("الثاني")[::-1], lines[1])
        print("\n[PREVIEW 06] pre-existing \\n preserved vertically:")
        for i, l in enumerate(lines, 1):
            print(f"  L{i}: {l}")

    def test_07_ui_button_no_wrap(self) -> None:
        src = "بدء اللعب المحلي"
        out = arabi_shaper.shape_arabic_text(src, engine_profile="unity_tmp", mode="visual_rtl", layout_profile="ui_button")
        self.assertNotIn("\n", out)
        self.assertNotIn("<br>", out)
        self.assertIsNone(arabi_shaper.UNSHAPED_ARABIC_LETTER_RE.search(out))

    def test_08_native_rtl_vs_visual_rtl(self) -> None:
        src = "استخدم %keyCost% من المفاتيح مع <color=#fff>القائمة</color>."
        nat = arabi_shaper.shape_arabic_text(src, engine_profile="unreal_rtl")
        vis = arabi_shaper.shape_arabic_text(src, engine_profile="unity_tmp", mode="visual_rtl")
        # native_rtl preserves logical unshaped Arabic untouched
        self.assertEqual(nat, src)
        # visual_rtl reshapes and strips BiDi controls
        self.assertNotEqual(vis, src)
        self.assertIsNone(arabi_shaper.UNSHAPED_ARABIC_LETTER_RE.search(vis))
        self.assertIsNone(arabi_shaper.BIDI_CTRL_RE.search(vis))

    def test_09_validator_rejects_bad_visual_rtl(self) -> None:
        orig_long = "استخدم %keyCost% من المفاتيح لفتح صندوق الكنز الذهبي الكبير في وسط الخريطة السحرية."
        # 1) Unwrapped overlong shaped line
        bad_long = arabi_shaper.shape_arabic_text(orig_long, mode="visual_rtl", wrap_width=0)
        ok, _, errs = arabi_validator.validate_pair({"k": orig_long}, {"k": bad_long}, rtl_mode="visual_rtl", max_line_width=36.0)
        self.assertFalse(ok)
        self.assertTrue(any("OVERLONG_LINE" in e for e in errs), f"Expected OVERLONG_LINE: {errs}")

        # 2) Hidden BiDi control char
        ok, _, errs = arabi_validator.validate_pair({"k": "مرحبا"}, {"k": "\u200Fﺎﺒﺣﺮﻣ"}, rtl_mode="visual_rtl")
        self.assertFalse(ok)
        self.assertTrue(any("HIDDEN_BIDI_CTRL" in e for e in errs), f"Expected HIDDEN_BIDI_CTRL: {errs}")

        # 3) Unshaped Arabic letters
        ok, _, errs = arabi_validator.validate_pair({"k": "مرحبا"}, {"k": "مرحبا"}, rtl_mode="visual_rtl")
        self.assertFalse(ok)
        self.assertTrue(any("UNSHAPED_ARABIC" in e for e in errs), f"Expected UNSHAPED_ARABIC: {errs}")

        # 4) Unbalanced / reversed tag on single line
        ok, _, errs = arabi_validator.validate_pair(
            {"k": "<color=#fff>مرحبا</color>"},
            {"k": "</color>ﺎﺒﺣﺮﻣ<color=#fff>"},
            rtl_mode="visual_rtl",
        )
        self.assertFalse(ok)
        self.assertTrue(any("TAG_ORDER_OR_UNBALANCED" in e for e in errs), f"Expected TAG_ORDER_OR_UNBALANCED: {errs}")

        # 5) Missing variable
        ok, _, errs = arabi_validator.validate_pair(
            {"k": "تكلفة %keyCost% مفتاح"},
            {"k": arabi_shaper.shape_arabic_text("تكلفة مفتاح", mode="visual_rtl")},
            rtl_mode="visual_rtl",
        )
        self.assertFalse(ok)
        self.assertTrue(any("TOKEN_MISMATCH" in e for e in errs), f"Expected TOKEN_MISMATCH: {errs}")

    def test_10_pre_push_gate_integration(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            orig_j = root / "orig.json"
            good_j = root / "good.json"
            bad_j = root / "bad.json"
            src = "تجنب قذائف المدفع القادمة من خارج الدائرة. آخر لاعب يبقى على قيد الحياة يفوز بالمباراة."
            orig_j.write_text(json.dumps({"d": src}, ensure_ascii=False), encoding="utf-8")
            good_j.write_text(
                json.dumps({"d": arabi_shaper.shape_arabic_text(src, mode="visual_rtl", layout_profile="tooltip_desc")}, ensure_ascii=False),
                encoding="utf-8",
            )
            bad_j.write_text(
                json.dumps({"d": arabi_shaper.shape_arabic_text(src, mode="visual_rtl", wrap_width=0)}, ensure_ascii=False),
                encoding="utf-8",
            )
            res_good = pre_push_gate.run_pre_push_gate(
                "TEST00001", str(good_j), "strings/good.json",
                orig_text_path=str(orig_j), translated_text_path=str(good_j),
                engine_profile="generic", rtl_mode="visual_rtl", max_line_width=36.0,
                hub_games_root=root / "hub_games",
            )
            self.assertTrue(res_good["ok"], f"Expected gate pass: {res_good}")

            res_bad = pre_push_gate.run_pre_push_gate(
                "TEST00001", str(bad_j), "strings/bad.json",
                orig_text_path=str(orig_j), translated_text_path=str(bad_j),
                engine_profile="generic", rtl_mode="visual_rtl", max_line_width=36.0,
                hub_games_root=root / "hub_games",
            )
            self.assertFalse(res_bad["ok"], "Expected gate rejection on overlong unwrapped line")
            self.assertTrue(any("OVERLONG_LINE" in e for e in res_bad["errors"]), f"Expected OVERLONG_LINE: {res_bad['errors']}")


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(TestUniversalRTLEngine)
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
