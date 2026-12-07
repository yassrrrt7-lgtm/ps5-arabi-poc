"""Scaleform GFX/SWF Live-Template Plugin for Universal Factory."""

from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass, field

from ..font_patcher import FontPlugin, GlyphSpec

TAG_END = 0
TAG_SET_BACKGROUND_COLOR = 9
TAG_EXPORT_ASSETS = 56
TAG_FILE_ATTRIBUTES = 69
TAG_DEFINE_FONT_3 = 75
TAG_EXPORTER_INFO = 1000

PRESERVED_TAGS = (TAG_EXPORTER_INFO, TAG_FILE_ATTRIBUTES, TAG_SET_BACKGROUND_COLOR, TAG_EXPORT_ASSETS)


class _BitWriter:
    """MSB-first SWF bit-stream writer."""

    def __init__(self) -> None:
        self._buf = bytearray()
        self._cur = 0
        self._bit_pos = 0

    def write_ubits(self, value: int, nbits: int) -> None:
        for i in range(nbits - 1, -1, -1):
            bit = (value >> i) & 1
            self._cur = (self._cur << 1) | bit
            self._bit_pos += 1
            if self._bit_pos == 8:
                self._buf.append(self._cur)
                self._cur = 0
                self._bit_pos = 0

    def write_sbits(self, value: int, nbits: int) -> None:
        if nbits > 0:
            mask = (1 << nbits) - 1
            self.write_ubits(value & mask, nbits)

    def align(self) -> None:
        if self._bit_pos > 0:
            self._cur <<= 8 - self._bit_pos
            self._buf.append(self._cur)
            self._cur = 0
            self._bit_pos = 0

    def to_bytes(self) -> bytes:
        self.align()
        return bytes(self._buf)


def _signed_bits_needed(values: list[int]) -> int:
    if not values:
        return 1
    max_bits = 1
    for v in values:
        if v == 0:
            continue
        b = v.bit_length() + 1 if v > 0 else (abs(v) - 1).bit_length() + 1
        if b > max_bits:
            max_bits = b
    return min(max_bits, 31)


def _encode_rect(xmin: int, xmax: int, ymin: int, ymax: int) -> bytes:
    nbits = _signed_bits_needed([xmin, xmax, ymin, ymax])
    bw = _BitWriter()
    bw.write_ubits(nbits, 5)
    bw.write_sbits(xmin, nbits)
    bw.write_sbits(xmax, nbits)
    bw.write_sbits(ymin, nbits)
    bw.write_sbits(ymax, nbits)
    return bw.to_bytes()


def _skip_rect(data: bytes, pos: int) -> int:
    nbits = data[pos] >> 3
    total_bits = 5 + 4 * nbits
    return pos + (total_bits + 7) // 8


def _encode_glyph_shape(glyph: GlyphSpec) -> bytes:
    """Encode a GlyphSpec's contours into a SWF SHAPE record (FillStyle0 = 1)."""
    bw = _BitWriter()
    bw.write_ubits(1, 4)  # NumFillBits
    bw.write_ubits(0, 4)  # NumLineBits

    if not glyph.contours:
        bw.write_ubits(0, 6)  # EndShapeRecord
        return bw.to_bytes()

    first = True
    for contour in glyph.contours:
        if len(contour) < 2:
            continue
        x0, y0, _ = contour[0]
        mbits = _signed_bits_needed([x0, y0])
        # StyleChangeRecord: TypeFlag=0, StateNewStyles=0, LineStyle=0, FillStyle1=0, FillStyle0=first, MoveTo=1
        bw.write_ubits(0, 1)
        bw.write_ubits(0, 1)
        bw.write_ubits(0, 1)
        bw.write_ubits(0, 1)
        bw.write_ubits(1 if first else 0, 1)
        bw.write_ubits(1, 1)
        bw.write_ubits(mbits, 5)
        bw.write_sbits(x0, mbits)
        bw.write_sbits(y0, mbits)
        if first:
            bw.write_ubits(1, 1)  # FillStyle0 = 1
            first = False

        cx, cy = x0, y0
        pts = list(contour[1:]) + [contour[0]]
        for nx, ny, _ in pts:
            dx = nx - cx
            dy = ny - cy
            if dx == 0 and dy == 0:
                continue
            nb = max(2, _signed_bits_needed([dx, dy]))
            bw.write_ubits(1, 1)  # EdgeRecord
            bw.write_ubits(1, 1)  # StraightEdge
            bw.write_ubits(nb - 2, 4)
            if dx != 0 and dy != 0:
                bw.write_ubits(1, 1)  # GeneralLineFlag
                bw.write_sbits(dx, nb)
                bw.write_sbits(dy, nb)
            elif dx != 0:
                bw.write_ubits(0, 1)
                bw.write_ubits(0, 1)  # Horizontal
                bw.write_sbits(dx, nb)
            else:
                bw.write_ubits(0, 1)
                bw.write_ubits(1, 1)  # Vertical
                bw.write_sbits(dy, nb)
            cx, cy = nx, ny

    bw.write_ubits(0, 6)  # EndShapeRecord
    return bw.to_bytes()


@dataclass
class ScaleformTag:
    code: int
    raw_payload: bytes
    was_long: bool = False


@dataclass
class ScaleformGFXContainer:
    sig: bytes
    version: int
    file_length: int
    rect_raw: bytes
    frame_rate: int
    frame_count: int
    tags: list[ScaleformTag] = field(default_factory=list)
    trailing: bytes = b""


class ScaleformGFXPlugin(FontPlugin):
    """Live-template plugin for Scaleform GFX/CFX (SWF) font containers."""

    name = "scaleform_gfx"
    magic_headers = (b"GFX", b"CFX")

    def unpack(self, raw: bytes) -> ScaleformGFXContainer:
        if len(raw) < 12 or raw[:3] not in self.magic_headers:
            raise ValueError(f"Not a valid Scaleform GFX/CFX file: {raw[:8]!r}")

        sig = raw[:3]
        version = raw[3]
        file_length = struct.unpack_from("<I", raw, 4)[0]
        body = zlib.decompress(raw[8:]) if sig == b"CFX" else raw[8:]

        rect_end = _skip_rect(body, 0)
        rect_raw = body[:rect_end]
        frame_rate, frame_count = struct.unpack_from("<HH", body, rect_end)
        pos = rect_end + 4

        tags: list[ScaleformTag] = []
        while pos + 2 <= len(body):
            th = struct.unpack_from("<H", body, pos)[0]
            code = th >> 6
            short_len = th & 0x3F
            if short_len == 0x3F:
                length = struct.unpack_from("<I", body, pos + 2)[0]
                hdr_len = 6
                was_long = True
            else:
                length = short_len
                hdr_len = 2
                was_long = False

            payload = body[pos + hdr_len : pos + hdr_len + length]
            tags.append(ScaleformTag(code=code, raw_payload=payload, was_long=was_long))
            pos += hdr_len + length
            if code == TAG_END:
                break

        trailing = body[pos:]
        return ScaleformGFXContainer(
            sig=sig,
            version=version,
            file_length=file_length,
            rect_raw=rect_raw,
            frame_rate=frame_rate,
            frame_count=frame_count,
            tags=tags,
            trailing=trailing,
        )

    def repack(self, container: ScaleformGFXContainer) -> bytes:
        chunks = [
            container.rect_raw,
            struct.pack("<HH", container.frame_rate, container.frame_count),
        ]
        for tag in container.tags:
            length = len(tag.raw_payload)
            if tag.was_long or length >= 0x3F:
                chunks.append(struct.pack("<HI", (tag.code << 6) | 0x3F, length))
            else:
                chunks.append(struct.pack("<H", (tag.code << 6) | length))
            chunks.append(tag.raw_payload)
        if container.trailing:
            chunks.append(container.trailing)

        body = b"".join(chunks)
        uncompressed_len = 8 + len(body)
        container.file_length = uncompressed_len
        encoded_body = zlib.compress(body, 9) if container.sig == b"CFX" else body
        return container.sig + bytes([container.version]) + struct.pack("<I", uncompressed_len) + encoded_body

    def inject_glyphs(
        self,
        container: ScaleformGFXContainer,
        glyphs: dict[int, GlyphSpec],
        codepoint_range: tuple[int, int] = (0x0600, 0x077F),
    ) -> ScaleformGFXContainer:
        """Inject 2-byte UTF-16LE glyphs into DefineFont3 (75) tags without touching preserved tags."""
        lo, hi = codepoint_range
        filtered = {cp: g for cp, g in glyphs.items() if lo <= cp <= hi}
        if not filtered:
            return container

        for tag in container.tags:
            if tag.code == TAG_DEFINE_FONT_3:
                tag.raw_payload = self._patch_define_font3(tag.raw_payload, filtered)
                tag.was_long = True
        return container

    def _patch_define_font3(self, payload: bytes, glyphs: dict[int, GlyphSpec]) -> bytes:
        font_id = struct.unpack_from("<H", payload, 0)[0]
        flags = payload[2]
        lang_code = payload[3]
        name_len = payload[4]
        pos = 5
        font_name = payload[pos : pos + name_len]
        pos += name_len

        num_glyphs = struct.unpack_from("<H", payload, pos)[0]
        pos += 2

        has_layout = bool(flags & 0x80)
        wide_offsets = bool(flags & 0x08)
        wide_codes = bool(flags & 0x04)

        shapes: list[bytes] = []
        codes: list[int] = []
        advances: list[int] = []
        bounds_raw: list[bytes] = []
        ascent = descent = leading = 0
        kerning_tail = b""

        if num_glyphs > 0:
            off_fmt = "<I" if wide_offsets else "<H"
            off_sz = 4 if wide_offsets else 2
            table_start = pos
            offsets = [struct.unpack_from(off_fmt, payload, pos + i * off_sz)[0] for i in range(num_glyphs)]
            code_table_off = struct.unpack_from(off_fmt, payload, pos + num_glyphs * off_sz)[0]
            pos += (num_glyphs + 1) * off_sz

            for i in range(num_glyphs):
                s_abs = table_start + offsets[i]
                e_abs = table_start + (offsets[i + 1] if i + 1 < num_glyphs else code_table_off)
                shapes.append(payload[s_abs:e_abs])

            pos = table_start + code_table_off
            code_fmt = "<H" if wide_codes else "<B"
            code_sz = 2 if wide_codes else 1
            for i in range(num_glyphs):
                codes.append(struct.unpack_from(code_fmt, payload, pos + i * code_sz)[0])
            pos += num_glyphs * code_sz

        if has_layout:
            ascent, descent, leading = struct.unpack_from("<hhh", payload, pos)
            pos += 6
            if num_glyphs > 0:
                advances = list(struct.unpack_from(f"<{num_glyphs}h", payload, pos))
                pos += num_glyphs * 2
                for _ in range(num_glyphs):
                    end_r = _skip_rect(payload, pos)
                    bounds_raw.append(payload[pos:end_r])
                    pos = end_r
            kerning_tail = payload[pos:]

        # Merge / replace glyphs using 2-byte WideCodes (UTF-16LE)
        code_to_idx = {cp: i for i, cp in enumerate(codes)}
        for cp, g in sorted(glyphs.items()):
            shape_bytes = _encode_glyph_shape(g)
            b_bytes = _encode_rect(*g.bounds)
            if cp in code_to_idx:
                idx = code_to_idx[cp]
                shapes[idx] = shape_bytes
                if has_layout:
                    advances[idx] = g.advance
                    bounds_raw[idx] = b_bytes
            else:
                code_to_idx[cp] = len(codes)
                codes.append(cp)
                shapes.append(shape_bytes)
                if has_layout:
                    advances.append(g.advance)
                    bounds_raw.append(b_bytes)

        # Force WideCodes (0x04) and WideOffsets (0x08) for 2-byte Arabic codepoints
        new_flags = flags | 0x04 | 0x08
        new_num = len(codes)

        out = bytearray()
        out += struct.pack("<HBB B", font_id, new_flags, lang_code, name_len)
        out += font_name
        out += struct.pack("<H", new_num)

        if new_num > 0:
            off_table_size = (new_num + 1) * 4
            cur_off = off_table_size
            new_offsets = []
            for s in shapes:
                new_offsets.append(cur_off)
                cur_off += len(s)
            code_table_rel = cur_off
            for o in new_offsets:
                out += struct.pack("<I", o)
            out += struct.pack("<I", code_table_rel)
            for s in shapes:
                out += s
            for cp in codes:
                out += struct.pack("<H", cp)

        if has_layout:
            out += struct.pack("<hhh", ascent, descent, leading)
            if new_num > 0:
                out += struct.pack(f"<{new_num}h", *advances)
                out += b"".join(bounds_raw)
            out += kerning_tail if kerning_tail else struct.pack("<H", 0)

        return bytes(out)

    def validate_structure(self, raw: bytes, orig_raw: bytes | None = None) -> list[str]:
        errors: list[str] = []
        if len(raw) < 12 or raw[:3] not in self.magic_headers:
            return [f"Invalid Scaleform header: {raw[:8]!r}"]

        try:
            c = self.unpack(raw)
        except Exception as exc:
            return [f"Failed to unpack Scaleform GFX: {exc}"]

        body = zlib.decompress(raw[8:]) if raw[:3] == b"CFX" else raw[8:]
        expected_len = 8 + len(body)
        if c.file_length != expected_len:
            errors.append(f"FileLength mismatch: header={c.file_length} actual={expected_len}")

        if not c.tags or c.tags[-1].code != TAG_END:
            errors.append("Tag chain does not terminate with End (0)")

        if orig_raw is not None:
            orig_c = self.unpack(orig_raw)
            for tcode in PRESERVED_TAGS:
                orig_list = [t.raw_payload for t in orig_c.tags if t.code == tcode]
                new_list = [t.raw_payload for t in c.tags if t.code == tcode]
                if orig_list != new_list:
                    errors.append(f"Preserved tag {tcode} was altered or dropped")

        return errors
