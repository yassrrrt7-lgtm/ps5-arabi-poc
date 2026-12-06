#!/usr/bin/env python3
"""
Build a Scaleform GFx (CFX/GFX) font library containing DefineFont3 (Tag 75)
and ExportAssets (Tag 56) from a TrueType (.ttf) Arabic font.

Covers:
  - Basic Latin: U+0020..U+007E
  - Arabic Block: U+0600..U+06FF
  - Arabic Presentation Forms-B: U+FE70..U+FEFC (incl. U+FEFB, U+FEFC)
"""

import argparse
import os
import struct
import zlib
from typing import Dict, List, Sequence, Tuple

from fontTools.pens.basePen import BasePen
from fontTools.ttLib import TTFont

DEFAULT_FONT_PATH = os.path.join("assets", "fonts", "ArabiUniversal-GameMaster.ttf")
DEFAULT_EXPORT_NAMES = [
    "$body",
    "$body1",
    "$body2",
    "$title",
    "$Font5",
    "$Font5_limited",
    "$util",
    "$chalk",
    "$catalog1",
    "$catalog2",
    "$catalog3",
    "$catalog4",
    "$wantedPostersGeneric",
    "$SOCIAL_CLUB_COND_REG",
    "$gamername",
    "$FixedWidthNumbers",
    "$handwritten",
    "$RockstarTAG",
]
SWF_EM_SQUARE = 20480  # DefineFont3 uses 1024 * 20 twips


class BitWriter:
    """MSB-first bit stream writer for SWF RECT and SHAPE records."""

    def __init__(self) -> None:
        self.buf = bytearray()
        self.cur = 0
        self.bit_pos = 0  # 0..7 bits filled in self.cur

    def write_bits(self, value: int, nbits: int) -> None:
        if nbits == 0:
            return
        mask = (1 << nbits) - 1
        v = value & mask
        for shift in range(nbits - 1, -1, -1):
            self.cur = (self.cur << 1) | ((v >> shift) & 1)
            self.bit_pos += 1
            if self.bit_pos == 8:
                self.buf.append(self.cur)
                self.cur = 0
                self.bit_pos = 0

    def write_sb(self, value: int, nbits: int) -> None:
        self.write_bits(value, nbits)

    def align(self) -> None:
        if self.bit_pos > 0:
            self.cur <<= 8 - self.bit_pos
            self.buf.append(self.cur)
            self.cur = 0
            self.bit_pos = 0

    def to_bytes(self) -> bytes:
        self.align()
        return bytes(self.buf)


def signed_bits_needed(values: Sequence[int]) -> int:
    max_b = 1
    for v in values:
        if v == 0:
            b = 1
        elif v > 0:
            b = v.bit_length() + 1
        else:
            b = (-v - 1).bit_length() + 1
        if b > max_b:
            max_b = b
    return max_b


def encode_rect(xmin: int, xmax: int, ymin: int, ymax: int) -> bytes:
    bw = BitWriter()
    if xmin == 0 and xmax == 0 and ymin == 0 and ymax == 0:
        bw.write_bits(0, 5)
        return bw.to_bytes()
    nbits = signed_bits_needed((xmin, xmax, ymin, ymax))
    bw.write_bits(nbits, 5)
    bw.write_sb(xmin, nbits)
    bw.write_sb(xmax, nbits)
    bw.write_sb(ymin, nbits)
    bw.write_sb(ymax, nbits)
    return bw.to_bytes()


class SwfShapePen(BasePen):
    """Converts TrueType glyph outlines into SWF DefineFont3 SHAPE bytes."""

    def __init__(self, glyph_set, scale: float) -> None:
        super().__init__(glyph_set)
        self.scale = scale
        self.bw = BitWriter()
        # NumFillBits=1, NumLineBits=0
        self.bw.write_bits(1, 4)
        self.bw.write_bits(0, 4)
        self.cur_x = 0
        self.cur_y = 0
        self.start_x = 0
        self.start_y = 0
        self.has_fill = False
        self.xmin = 0
        self.xmax = 0
        self.ymin = 0
        self.ymax = 0
        self.has_pts = False

    def _to_swf(self, pt: Tuple[float, float]) -> Tuple[int, int]:
        x = int(round(pt[0] * self.scale))
        y = int(round(-pt[1] * self.scale))
        if not self.has_pts:
            self.xmin = self.xmax = x
            self.ymin = self.ymax = y
            self.has_pts = True
        else:
            if x < self.xmin: self.xmin = x
            if x > self.xmax: self.xmax = x
            if y < self.ymin: self.ymin = y
            if y > self.ymax: self.ymax = y
        return x, y

    def _moveTo(self, pt: Tuple[float, float]) -> None:
        x, y = self._to_swf(pt)
        self.start_x, self.start_y = x, y
        self.cur_x, self.cur_y = x, y

        # StyleChangeRecord: TypeFlag=0, StateNewStyles=0, StateLineStyle=0,
        # StateFillStyle1=0, StateFillStyle0=(0 if self.has_fill else 1), StateMoveTo=1
        state_fill0 = 0 if self.has_fill else 1
        self.bw.write_bits(0, 1)          # TypeFlag = 0 (non-edge)
        self.bw.write_bits(0, 1)          # StateNewStyles
        self.bw.write_bits(0, 1)          # StateLineStyle
        self.bw.write_bits(0, 1)          # StateFillStyle1
        self.bw.write_bits(state_fill0, 1)  # StateFillStyle0
        self.bw.write_bits(1, 1)          # StateMoveTo
        mbits = signed_bits_needed((x, y))
        self.bw.write_bits(mbits, 5)
        self.bw.write_sb(x, mbits)
        self.bw.write_sb(y, mbits)
        if state_fill0:
            self.bw.write_bits(1, 1)      # FillStyle0 = 1 (1 bit since NumFillBits=1)
            self.has_fill = True

    def _lineTo(self, pt: Tuple[float, float]) -> None:
        x, y = self._to_swf(pt)
        dx = x - self.cur_x
        dy = y - self.cur_y
        if dx == 0 and dy == 0:
            return
        self.cur_x, self.cur_y = x, y
        nbits = max(2, signed_bits_needed((dx, dy)))
        self.bw.write_bits(1, 1)          # TypeFlag = 1 (edge)
        self.bw.write_bits(1, 1)          # StraightFlag = 1
        self.bw.write_bits(nbits - 2, 4)  # NumBits
        if dx != 0 and dy != 0:
            self.bw.write_bits(1, 1)      # GeneralLineFlag = 1
            self.bw.write_sb(dx, nbits)
            self.bw.write_sb(dy, nbits)
        elif dy == 0:
            self.bw.write_bits(0, 1)      # GeneralLineFlag = 0
            self.bw.write_bits(0, 1)      # VertLineFlag = 0 (horizontal)
            self.bw.write_sb(dx, nbits)
        else:
            self.bw.write_bits(0, 1)      # GeneralLineFlag = 0
            self.bw.write_bits(1, 1)      # VertLineFlag = 1 (vertical)
            self.bw.write_sb(dy, nbits)

    def _emit_quad(self, ctrl: Tuple[float, float], anchor: Tuple[float, float]) -> None:
        cx, cy = self._to_swf(ctrl)
        ax, ay = self._to_swf(anchor)
        cdx = cx - self.cur_x
        cdy = cy - self.cur_y
        adx = ax - cx
        ady = ay - cy
        if cdx == 0 and cdy == 0 and adx == 0 and ady == 0:
            return
        self.cur_x, self.cur_y = ax, ay
        nbits = max(2, signed_bits_needed((cdx, cdy, adx, ady)))
        self.bw.write_bits(1, 1)          # TypeFlag = 1 (edge)
        self.bw.write_bits(0, 1)          # StraightFlag = 0 (curved)
        self.bw.write_bits(nbits - 2, 4)  # NumBits
        self.bw.write_sb(cdx, nbits)
        self.bw.write_sb(cdy, nbits)
        self.bw.write_sb(adx, nbits)
        self.bw.write_sb(ady, nbits)

    def _qCurveToOne(self, pt1: Tuple[float, float], pt2: Tuple[float, float]) -> None:
        self._emit_quad(pt1, pt2)

    def _closePath(self) -> None:
        if self.cur_x != self.start_x or self.cur_y != self.start_y:
            dx = self.start_x - self.cur_x
            dy = self.start_y - self.cur_y
            self.cur_x, self.cur_y = self.start_x, self.start_y
            nbits = max(2, signed_bits_needed((dx, dy)))
            self.bw.write_bits(1, 1)
            self.bw.write_bits(1, 1)
            self.bw.write_bits(nbits - 2, 4)
            if dx != 0 and dy != 0:
                self.bw.write_bits(1, 1)
                self.bw.write_sb(dx, nbits)
                self.bw.write_sb(dy, nbits)
            elif dy == 0:
                self.bw.write_bits(0, 1)
                self.bw.write_bits(0, 1)
                self.bw.write_sb(dx, nbits)
            else:
                self.bw.write_bits(0, 1)
                self.bw.write_bits(1, 1)
                self.bw.write_sb(dy, nbits)

    def finish(self) -> Tuple[bytes, Tuple[int, int, int, int]]:
        self.bw.write_bits(0, 6)  # EndShapeRecord
        return self.bw.to_bytes(), (self.xmin, self.xmax, self.ymin, self.ymax)


def make_swf_tag(tag_code: int, payload: bytes) -> bytes:
    length = len(payload)
    if length < 0x3F and tag_code not in (75,):
        return struct.pack("<H", (tag_code << 6) | length) + payload
    return struct.pack("<HI", (tag_code << 6) | 0x3F, length) + payload


def collect_codepoints(cmap: Dict[int, str]) -> List[int]:
    cps = []
    for cp in range(0x0020, 0x007F):
        if cp in cmap:
            cps.append(cp)
    for cp in range(0x0600, 0x0700):
        if cp in cmap:
            cps.append(cp)
    for cp in range(0xFE70, 0xFEFD):
        if cp in cmap:
            cps.append(cp)
    return sorted(set(cps))


def build_define_font3_payload(tt: TTFont, font_id: int, font_name: str) -> Tuple[bytes, List[int]]:
    upem = tt["head"].unitsPerEm
    scale = SWF_EM_SQUARE / float(upem)
    cmap = tt.getBestCmap() or {}
    hmtx = tt["hmtx"]
    glyph_set = tt.getGlyphSet()
    codepoints = collect_codepoints(cmap)

    shapes: List[bytes] = []
    advances: List[int] = []
    bounds_list: List[bytes] = []

    for cp in codepoints:
        gname = cmap[cp]
        pen = SwfShapePen(glyph_set, scale)
        glyph_set[gname].draw(pen)
        shape_bytes, bbox = pen.finish()
        shapes.append(shape_bytes)
        adv_w, _ = hmtx[gname]
        advances.append(int(round(adv_w * scale)))
        bounds_list.append(encode_rect(*bbox))

    num_glyphs = len(codepoints)
    fname_bytes = font_name.encode("utf-8")

    # Header before OffsetTable
    # Flags: HasLayout(0x80) | WideOffsets(0x08) | WideCodes(0x04) = 0x8C
    out = bytearray()
    out += struct.pack("<HBBB", font_id, 0x8C, 0, len(fname_bytes))
    out += fname_bytes
    out += struct.pack("<H", num_glyphs)

    # OffsetTable (num_glyphs * uint32) + CodeTableOffset (uint32)
    # All offsets are relative to the start of OffsetTable.
    table_header_size = (num_glyphs + 1) * 4
    cur_off = table_header_size
    offsets = []
    for sb in shapes:
        offsets.append(cur_off)
        cur_off += len(sb)
    code_table_offset = cur_off

    for off in offsets:
        out += struct.pack("<I", off)
    out += struct.pack("<I", code_table_offset)

    for sb in shapes:
        out += sb

    for cp in codepoints:
        out += struct.pack("<H", cp)

    hhea = tt["hhea"]
    ascent = max(0, int(round(hhea.ascent * scale)))
    descent = max(0, int(round(-hhea.descent * scale)))
    leading = max(0, int(round(hhea.lineGap * scale)))
    out += struct.pack("<hhh", ascent, descent, leading)

    for adv in advances:
        out += struct.pack("<h", adv)

    for br in bounds_list:
        out += br

    # KerningCount = 0
    out += struct.pack("<H", 0)
    return bytes(out), codepoints


def build_export_assets_payload(exports: Sequence[Tuple[int, str]]) -> bytes:
    out = bytearray(struct.pack("<H", len(exports)))
    for char_id, name in exports:
        out += struct.pack("<H", char_id) + name.encode("utf-8") + b"\x00"
    return bytes(out)


def build_font_gfx(
    ttf_path: str = DEFAULT_FONT_PATH,
    export_names: Sequence[str] = DEFAULT_EXPORT_NAMES,
    compress: bool = False,
) -> Tuple[bytes, dict]:
    tt = TTFont(ttf_path)
    names = list(export_names) if export_names else ["$body"]
    # Build one DefineFont3 per font name so DefineFont3.FontName AND ExportAssets both match
    # Reuse the encoded shape/layout tables across IDs? Each DefineFont3 has its own FontID & FontName.
    df3_tags = bytearray()
    exports = []
    codepoints_ref: List[int] = []
    for idx, fname in enumerate(names, start=1):
        df3_payload, codepoints = build_define_font3_payload(tt, font_id=idx, font_name=fname)
        if not codepoints_ref:
            codepoints_ref = codepoints
        df3_tags += make_swf_tag(75, df3_payload)
        exports.append((idx, fname))

    exp_payload = build_export_assets_payload(exports)

    body = bytearray()
    body += encode_rect(0, 1280 * 20, 0, 720 * 20)
    body += struct.pack("<HH", 30 << 8, 1)  # FrameRate 30.0, FrameCount 1
    # Tag 1000 (ExporterInfo): required first tag for GFX files (Version 0x0300..0x0400)
    exp_info = struct.pack("<HIHBB", 0x0300, 0, 0, 0, 0)
    body += make_swf_tag(1000, exp_info)
    body += df3_tags                        # DefineFont3 x N
    body += make_swf_tag(56, exp_payload)   # ExportAssets
    body += struct.pack("<H", 1 << 6)       # ShowFrame (Tag 1, len 0)
    body += struct.pack("<H", 0)            # End (Tag 0, len 0)

    uncompressed_len = 8 + len(body)
    if compress:
        header = b"CFX" + struct.pack("<BI", 8, uncompressed_len)
        gfx_bytes = header + zlib.compress(bytes(body), level=9)
    else:
        header = b"GFX" + struct.pack("<BI", 8, uncompressed_len)
        gfx_bytes = header + bytes(body)

    meta = {
        "format": "CFX" if compress else "GFX",
        "uncompressed_bytes": uncompressed_len,
        "compressed_bytes": len(gfx_bytes),
        "glyph_count": len(codepoints_ref),
        "export_names": names,
        "has_lam_alef": (0xFEFB in codepoints_ref and 0xFEFC in codepoints_ref),
    }
    return gfx_bytes, meta


def main() -> None:
    parser = argparse.ArgumentParser(description="Build Scaleform font_lib_efigs.gfx with Arabic glyphs.")
    parser.add_argument("--ttf", default=DEFAULT_FONT_PATH, help="Input TTF font path")
    parser.add_argument("--out", default="workspace/CUSA08519_synapse/font_lib_efigs_ar.gfx", help="Output GFX path")
    parser.add_argument("--compress", action="store_true", help="Emit CFX (zlib) instead of uncompressed GFX")
    args = parser.parse_args()

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    gfx_bytes, meta = build_font_gfx(args.ttf, DEFAULT_EXPORT_NAMES, compress=args.compress)
    with open(args.out, "wb") as f:
        f.write(gfx_bytes)
    print(f"Built {args.out}: {meta}")


if __name__ == "__main__":
    main()
