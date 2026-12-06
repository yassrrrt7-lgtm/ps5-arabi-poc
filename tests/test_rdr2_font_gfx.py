#!/usr/bin/env python3
"""Byte-level verifier for Scaleform CFX/GFX DefineFont3 + ExportAssets output."""

import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from tools.build_rdr2_font_gfx import DEFAULT_EXPORT_NAMES, build_font_gfx


class BitReader:
    def __init__(self, data: bytes, pos: int = 0) -> None:
        self.data = data
        self.byte_pos = pos
        self.bit_pos = 0

    def read_bits(self, nbits: int) -> int:
        val = 0
        for _ in range(nbits):
            if self.byte_pos >= len(self.data):
                raise EOFError("Unexpected EOF inside SWF bitstream")
            b = (self.data[self.byte_pos] >> (7 - self.bit_pos)) & 1
            val = (val << 1) | b
            self.bit_pos += 1
            if self.bit_pos == 8:
                self.bit_pos = 0
                self.byte_pos += 1
        return val

    def read_sb(self, nbits: int) -> int:
        if nbits == 0:
            return 0
        v = self.read_bits(nbits)
        if v & (1 << (nbits - 1)):
            v -= 1 << nbits
        return v

    def align(self) -> None:
        if self.bit_pos > 0:
            self.bit_pos = 0
            self.byte_pos += 1


def read_rect(data: bytes, pos: int) -> int:
    br = BitReader(data, pos)
    nbits = br.read_bits(5)
    for _ in range(4):
        br.read_sb(nbits)
    br.align()
    return br.byte_pos


def verify_shape_record(shape_bytes: bytes) -> None:
    br = BitReader(shape_bytes, 0)
    num_fill_bits = br.read_bits(4)
    num_line_bits = br.read_bits(4)
    assert num_fill_bits == 1 and num_line_bits == 0

    while True:
        type_flag = br.read_bits(1)
        if type_flag == 0:
            flags = br.read_bits(5)
            if flags == 0:
                break  # EndShapeRecord
            state_new_styles = (flags >> 4) & 1
            state_line_style = (flags >> 3) & 1
            state_fill1 = (flags >> 2) & 1
            state_fill0 = (flags >> 1) & 1
            state_move = flags & 1
            assert state_new_styles == 0 and state_line_style == 0 and state_fill1 == 0
            if state_move:
                mbits = br.read_bits(5)
                br.read_sb(mbits)
                br.read_sb(mbits)
            if state_fill0:
                fill_idx = br.read_bits(num_fill_bits)
                assert fill_idx == 1
        else:
            straight = br.read_bits(1)
            nbits = br.read_bits(4) + 2
            if straight:
                gen = br.read_bits(1)
                if gen:
                    br.read_sb(nbits)
                    br.read_sb(nbits)
                else:
                    br.read_bits(1)
                    br.read_sb(nbits)
            else:
                br.read_sb(nbits)
                br.read_sb(nbits)
                br.read_sb(nbits)
                br.read_sb(nbits)

    br.align()
    assert br.byte_pos == len(shape_bytes), f"Shape length mismatch: {br.byte_pos} != {len(shape_bytes)}"


def test_build_and_verify_cfx() -> None:
    gfx_bytes, meta = build_font_gfx(compress=False)
    assert gfx_bytes[:3] == b"GFX"
    version, uncomp_len = struct.unpack_from("<BI", gfx_bytes, 3)
    assert version == 8
    body = gfx_bytes[8:]
    assert 8 + len(body) == uncomp_len
    assert len(gfx_bytes) < 900 * 1024, f"Too large for arena_rw: {len(gfx_bytes)}"

    pos = read_rect(body, 0)
    fps, frames = struct.unpack_from("<HH", body, pos)
    assert fps == (30 << 8) and frames == 1
    pos += 4

    # First tag MUST be ExporterInfo (Tag 1000) with GFx version 0x0300..0x0400
    ei_hdr = struct.unpack_from("<H", body, pos)[0]
    assert (ei_hdr >> 6) == 1000, f"First tag must be ExporterInfo (1000), got {ei_hdr >> 6}"
    ei_len = ei_hdr & 0x3F
    assert ei_len >= 10 and ei_len != 0x3F
    ei_ver, ei_flags, ei_fmt, ei_plen, ei_slen = struct.unpack_from("<HIHBB", body, pos + 2)
    assert 0x0300 <= ei_ver <= 0x0400, f"ExporterInfo version out of range: 0x{ei_ver:04x}"

    df3_names = []
    seen_export = False
    while pos < len(body):
        hdr = struct.unpack_from("<H", body, pos)[0]
        pos += 2
        tag_code = hdr >> 6
        tag_len = hdr & 0x3F
        if tag_len == 0x3F:
            tag_len = struct.unpack_from("<I", body, pos)[0]
            pos += 4
        payload = body[pos : pos + tag_len]
        pos += tag_len

        if tag_code == 75:  # DefineFont3
            font_id, flags, lang, fname_len = struct.unpack_from("<HBBB", payload, 0)
            assert font_id == len(df3_names) + 1 and flags == 0x8C and lang == 0
            df3_names.append(payload[5 : 5 + fname_len].decode("utf-8"))
            p = 5 + fname_len
            num_glyphs = struct.unpack_from("<H", payload, p)[0]
            p += 2
            off_base = p
            offsets = list(struct.unpack_from(f"<{num_glyphs}I", payload, p))
            p += num_glyphs * 4
            code_table_off = struct.unpack_from("<I", payload, p)[0]
            for i in range(num_glyphs):
                s_start = off_base + offsets[i]
                s_end = off_base + (offsets[i + 1] if i + 1 < num_glyphs else code_table_off)
                verify_shape_record(payload[s_start:s_end])

            ct_pos = off_base + code_table_off
            codes = list(struct.unpack_from(f"<{num_glyphs}H", payload, ct_pos))
            assert codes == sorted(codes) and len(set(codes)) == len(codes), "CodeTable must be strictly sorted"
            for cp in range(0x0020, 0x007F):
                assert cp in codes, f"Missing Latin U+{cp:04X}"
            for cp in (0x0627, 0x0628, 0x0644, 0x0645, 0xFEFB, 0xFEFC):
                assert cp in codes, f"Missing Arabic U+{cp:04X}"
        elif tag_code == 56:  # ExportAssets
            seen_export = True
            cnt = struct.unpack_from("<H", payload, 0)[0]
            p = 2
            names = []
            for idx in range(cnt):
                cid = struct.unpack_from("<H", payload, p)[0]
                assert cid == idx + 1
                p += 2
                nul = payload.index(0, p)
                names.append(payload[p:nul].decode("utf-8"))
                p = nul + 1
            assert names == list(DEFAULT_EXPORT_NAMES)
        elif tag_code == 0:
            break

    assert df3_names == list(DEFAULT_EXPORT_NAMES) and seen_export
    print(
        f"PASS: test_rdr2_font_gfx (format={meta['format']}, size={len(gfx_bytes)}B, "
        f"uncompressed={uncomp_len}B, glyphs={meta['glyph_count']}, df3_names={df3_names})"
    )


if __name__ == "__main__":
    test_build_and_verify_cfx()
