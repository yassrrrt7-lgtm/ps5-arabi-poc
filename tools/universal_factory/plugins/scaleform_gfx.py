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
TAG_DEFINE_COMPACTED_FONT = 1005
SWF_EM_SQUARE = 20480  # DefineFont3 uses 1024 * 20 twips

PRESERVED_TAGS = (TAG_EXPORTER_INFO, TAG_FILE_ATTRIBUTES, TAG_SET_BACKGROUND_COLOR, TAG_EXPORT_ASSETS)


def parse_compacted_font_header(payload: bytes) -> tuple[int, str]:
    """Dynamically parse (font_id, font_name) from any Scaleform DefineCompactedFont (Tag 1005) tag."""
    if len(payload) < 4:
        raise ValueError(f"Tag 1005 payload too short: {len(payload)} bytes")
    font_id = struct.unpack_from("<H", payload, 0)[0]
    # Primary Scaleform format: u16 font_id followed immediately by null-terminated UTF-8/ASCII font name
    nul = payload.find(b"\x00", 2)
    if nul > 2:
        cand = payload[2:nul]
        if all(32 <= b < 127 for b in cand):
            return font_id, cand.decode("ascii")
    # Alternate length-prefixed format: u16 font_id, u8 name_len, name[name_len]
    name_len = payload[2]
    if 0 < name_len and 3 + name_len <= len(payload):
        raw_name = payload[3 : 3 + name_len]
        if all(32 <= b < 127 for b in raw_name):
            return font_id, raw_name.decode("ascii")
    # Alternate variant: u16 font_id, u8 flags, u8 name_len, name[name_len]
    if len(payload) >= 5:
        alt_len = payload[3]
        if 0 < alt_len and 4 + alt_len <= len(payload):
            raw_alt = payload[4 : 4 + alt_len]
            if all(32 <= b < 127 for b in raw_alt):
                return font_id, raw_alt.decode("ascii")
    return font_id, f"font_{font_id}"


def analyze_compacted_font(payload: bytes) -> tuple[int, str, bool, dict]:
    """Generically classify a Scaleform DefineCompactedFont (Tag 1005) tag as text vs non-text/icon/numbers.

    Zero hardcoded font names. Returns (font_id, font_name, is_text_font, stats_dict).
    A font is preserved verbatim (is_text_font=False) if:
      - it is a tiny stub / unparseable table, OR
      - it does not cover all 26 basic uppercase ASCII letters (A-Z), OR
      - fewer than 20 of A-Z have distinct vector shape offsets (dummy/placeholder outlines, e.g. digits-only fonts), OR
      - lowercase a-z has fewer than 15 distinct shapes while digits 0-9 are present, OR
      - it is a sparse badge/icon/tag font (unique_shapes < 150 AND unique_ratio < 0.45),
        avoiding false skips on CJK-padded Latin text fonts (which have unique_shapes >= 200)
        and compact standalone ASCII text fonts (which have unique_ratio >= 0.45).
    """
    fid, fname = parse_compacted_font_header(payload)
    nul = payload.find(b"\x00", 2)
    if nul < 2 or nul + 19 > len(payload):
        return fid, fname, False, {"reason": "stub_or_short", "tag_len": len(payload)}
    off = nul + 1
    _flags, _nom, _asc, _desc, _lead, ng, gsize = struct.unpack_from("<HHHHHII", payload, off)
    gt = off + 18 + gsize
    if ng == 0 or gt + ng * 8 > len(payload):
        return fid, fname, False, {
            "reason": "empty_or_nonstandard_table",
            "ng": ng,
            "gsize": gsize,
            "tag_len": len(payload),
        }

    code_to_off: dict[int, int] = {}
    unique_offs: set[int] = set()
    for i in range(ng):
        code, _adv, shape_off = struct.unpack_from("<HHI", payload, gt + i * 8)
        code_to_off[code] = shape_off
        unique_offs.add(shape_off)

    unique_shapes = len(unique_offs)
    unique_ratio = unique_shapes / ng

    az_hi = range(ord("A"), ord("Z") + 1)
    az_lo = range(ord("a"), ord("z") + 1)
    digs = range(ord("0"), ord("9") + 1)
    az_present = sum(1 for c in az_hi if c in code_to_off)
    az_u = len({code_to_off[c] for c in az_hi if c in code_to_off})
    az_lo_u = len({code_to_off[c] for c in az_lo if c in code_to_off})
    dig_u = len({code_to_off[c] for c in digs if c in code_to_off})

    stats = {
        "ng": ng,
        "gsize": gsize,
        "tag_len": len(payload),
        "unique_shapes": unique_shapes,
        "unique_ratio": round(unique_ratio, 4),
        "AZ": az_present,
        "AZ_u": az_u,
        "az_u": az_lo_u,
        "dig_u": dig_u,
    }
    if az_present < 26:
        stats["reason"] = f"missing_AZ({az_present}/26)"
        return fid, fname, False, stats
    if az_u < 20:
        stats["reason"] = f"dummy_AZ_shapes({az_u}/26)"
        return fid, fname, False, stats
    if az_lo_u < 15 and dig_u >= 8:
        stats["reason"] = f"numbers_only(az_u={az_lo_u},dig_u={dig_u})"
        return fid, fname, False, stats
    if unique_shapes < 150 and unique_ratio < 0.45:
        stats["reason"] = f"sparse_nontext(u={unique_shapes}/{ng},r={unique_ratio:.3f})"
        return fid, fname, False, stats
    stats["reason"] = "full_text_font"
    return fid, fname, True, stats


def is_arabic_codepoint(cp: int) -> bool:
    """Return True for Arabic letters, presentation forms, and Arabic punctuation."""
    return (
        (0x0600 <= cp <= 0x06FF)
        or (0x0750 <= cp <= 0x077F)
        or (0x08A0 <= cp <= 0x08FF)
        or (0xFB50 <= cp <= 0xFDFF)
        or (0xFE70 <= cp <= 0xFEFC)
    )


def extract_compacted_font_spacers(payload: bytes, em_square: int = SWF_EM_SQUARE) -> dict[int, int]:
    """Dynamically detect blank/invisible spacer glyphs in a Tag 1005 font.

    Returns {codepoint: scaled_advance} for every glyph sharing the shape offset
    of space glyphs (U+0020 / U+00A0 / U+200B / U+3000), excluding basic ASCII
    alphanumerics (A-Z, a-z, 0-9). Zero hardcoded font names or game IDs.
    """
    nul = payload.find(b"\x00", 2)
    if nul < 2 or nul + 19 > len(payload):
        return {}
    off = nul + 1
    _flags, nom, _asc, _desc, _lead, ng, gsize = struct.unpack_from("<HHHHHII", payload, off)
    gt = off + 18 + gsize
    if ng == 0 or gt + ng * 8 > len(payload):
        return {}

    adv_scale = em_square / float(nom if nom > 0 else 256)
    entries: list[tuple[int, int, int]] = []
    space_offs: set[int] = set()
    for i in range(ng):
        code, adv, shape_off = struct.unpack_from("<HHI", payload, gt + i * 8)
        entries.append((code, adv, shape_off))
        if code in (0x0020, 0x00A0, 0x200B, 0x3000):
            space_offs.add(shape_off)

    if not space_offs:
        return {}

    spacers: dict[int, int] = {}
    for code, adv, shape_off in entries:
        if shape_off not in space_offs:
            continue
        if (0x30 <= code <= 0x39) or (0x41 <= code <= 0x5A) or (0x61 <= code <= 0x7A):
            continue
        scaled_adv = max(0, min(32767, int(round(adv * adv_scale))))
        spacers[code] = scaled_adv
    return spacers


def load_glyphs_from_ttf(
    ttf_path: str,
    ranges: tuple[tuple[int, int], ...] = (
        (0x0020, 0x007E),
        (0x00A0, 0x00FF),
        (0x0600, 0x077F),
        (0x2010, 0x2027),
        (0xFB50, 0xFDFF),
        (0xFE70, 0xFEFC),
    ),
    em_square: int = SWF_EM_SQUARE,
    arabic_scale: float = 1.0,
    latin_scale: float = 1.0,
    blank_codepoints: set[int] | None = None,
) -> tuple[dict[int, GlyphSpec], tuple[int, int, int]]:
    """Extract engine-agnostic vector GlyphSpecs and scaled (ascent, descent, leading) from any TTF/OTF.

    Supports independent optical scaling (`arabic_scale`, `latin_scale`) anchored to baseline Y=0
    with automatic ascent/descent balancing to avoid clipping.
    """
    from fontTools.pens.recordingPen import RecordingPen
    from fontTools.ttLib import TTFont

    tt = TTFont(ttf_path)
    upem = float(tt["head"].unitsPerEm)
    base_scale = em_square / upem
    cmap = tt.getBestCmap() or {}
    hmtx = tt["hmtx"]
    gset = tt.getGlyphSet()
    hhea = tt["hhea"]
    max_scale = max(float(arabic_scale), float(latin_scale), 0.1)
    ascent = max(0, int(round(hhea.ascent * base_scale * max_scale)))
    descent = max(0, int(round(-hhea.descent * base_scale * max_scale)))
    leading = max(0, int(round(hhea.lineGap * base_scale * max_scale)))
    force_blank = set(blank_codepoints or ())

    max_asc_seen = ascent
    max_desc_seen = descent
    glyphs: dict[int, GlyphSpec] = {}
    for lo, hi in ranges:
        for cp in range(lo, hi + 1):
            gname = cmap.get(cp)
            if not gname:
                continue
            g_mult = float(arabic_scale) if is_arabic_codepoint(cp) else float(latin_scale)
            scale = base_scale * g_mult
            adv_w, _ = hmtx[gname]
            scaled_adv = max(0, min(32767, int(round(adv_w * scale))))

            if cp in force_blank:
                glyphs[cp] = GlyphSpec(
                    codepoint=cp,
                    advance=scaled_adv,
                    bounds=(0, 0, 0, 0),
                    contours=[],
                )
                continue

            rp = RecordingPen()
            gset[gname].draw(rp)
            contours: list[list[tuple[int, int, bool]]] = []
            cur: list[tuple[int, int, bool]] = []
            xmin = ymin = 10**9
            xmax = ymax = -10**9
            has_pts = False

            def _clamp16(v: int) -> int:
                return -32760 if v < -32760 else (32760 if v > 32760 else v)

            def _pt(p: tuple[float, float]) -> tuple[int, int]:
                nonlocal xmin, xmax, ymin, ymax, has_pts
                x = _clamp16(int(round(p[0] * scale)))
                # Baseline stays strictly anchored at Y=0 (TTF Y-up -> SWF Y-down)
                y = _clamp16(int(round(-p[1] * scale)))
                if not has_pts:
                    xmin = xmax = x
                    ymin = ymax = y
                    has_pts = True
                else:
                    if x < xmin: xmin = x
                    if x > xmax: xmax = x
                    if y < ymin: ymin = y
                    if y > ymax: ymax = y
                return x, y

            for op, args in rp.value:
                if op == "moveTo":
                    if cur:
                        contours.append(cur)
                    x, y = _pt(args[0])
                    cur = [(x, y, True)]
                elif op == "lineTo":
                    x, y = _pt(args[0])
                    cur.append((x, y, True))
                elif op == "qCurveTo":
                    for pt in args[:-1]:
                        x, y = _pt(pt)
                        cur.append((x, y, False))
                    if args[-1] is not None:
                        x, y = _pt(args[-1])
                        cur.append((x, y, True))
                elif op == "closePath":
                    if cur:
                        contours.append(cur)
                        cur = []
            if cur:
                contours.append(cur)
            if has_pts:
                bounds = (xmin, xmax, ymin, ymax)
                if -ymin > max_asc_seen:
                    max_asc_seen = -ymin
                if ymax > max_desc_seen:
                    max_desc_seen = ymax
            else:
                bounds = (0, 0, 0, 0)
            glyphs[cp] = GlyphSpec(
                codepoint=cp,
                advance=scaled_adv,
                bounds=bounds,
                contours=contours,
            )

    # Ensure balanced Ascent/Descent without clipping scaled glyphs (int16 safe)
    ascent = min(32760, max(ascent, max_asc_seen))
    descent = min(32760, max(descent, max_desc_seen))
    return glyphs, (ascent, descent, leading)


def build_define_font3_payload(
    font_id: int,
    font_name: str,
    glyphs: dict[int, GlyphSpec],
    metrics: tuple[int, int, int] = (17408, 5120, 2048),
) -> bytes:
    """Build a complete DefineFont3 (Tag 75) payload (HasLayout | WideOffsets | WideCodes = 0x8C)."""
    sorted_cps = sorted(glyphs.keys())
    shapes: list[bytes] = []
    advances: list[int] = []
    bounds_raw: list[bytes] = []
    for cp in sorted_cps:
        g = glyphs[cp]
        shapes.append(_encode_glyph_shape(g))
        advances.append(int(g.advance))
        bounds_raw.append(_encode_rect(*g.bounds))

    fname_b = font_name.encode("utf-8")
    n = len(sorted_cps)
    out = bytearray()
    out += struct.pack("<HBBB", font_id, 0x8C, 0, len(fname_b))
    out += fname_b
    out += struct.pack("<H", n)
    if n > 0:
        cur_off = (n + 1) * 4
        offsets: list[int] = []
        for sb in shapes:
            offsets.append(cur_off)
            cur_off += len(sb)
        for o in offsets:
            out += struct.pack("<I", o)
        out += struct.pack("<I", cur_off)
        out += b"".join(shapes)
        for cp in sorted_cps:
            out += struct.pack("<H", cp & 0xFFFF)
    asc, desc, lead = metrics
    out += struct.pack("<hhh", asc, desc, lead)
    if n > 0:
        out += struct.pack(f"<{n}h", *advances)
        out += b"".join(bounds_raw)
    out += struct.pack("<H", 0)  # KerningCount = 0
    return bytes(out)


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


def _emit_straight_edge(bw: _BitWriter, cx: int, cy: int, nx: int, ny: int) -> tuple[int, int]:
    dx = nx - cx
    dy = ny - cy
    if dx == 0 and dy == 0:
        return cx, cy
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
    return nx, ny


def _emit_quad_edge(bw: _BitWriter, cx: int, cy: int, qx: int, qy: int, ax: int, ay: int) -> tuple[int, int]:
    """Emit a SWF CurvedEdgeRecord (quadratic Bezier) matching qCurveTo."""
    cdx = qx - cx
    cdy = qy - cy
    adx = ax - qx
    ady = ay - qy
    if cdx == 0 and cdy == 0 and adx == 0 and ady == 0:
        return cx, cy
    nb = max(2, _signed_bits_needed([cdx, cdy, adx, ady]))
    bw.write_ubits(1, 1)  # EdgeRecord
    bw.write_ubits(0, 1)  # StraightFlag = 0 (curved)
    bw.write_ubits(nb - 2, 4)
    bw.write_sbits(cdx, nb)
    bw.write_sbits(cdy, nb)
    bw.write_sbits(adx, nb)
    bw.write_sbits(ady, nb)
    return ax, ay


def _encode_glyph_shape(glyph: GlyphSpec) -> bytes:
    """Encode a GlyphSpec's contours (lines + quadratic curves) into a SWF SHAPE record (FillStyle0 = 1)."""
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

        # Normalize contour so it starts on an on-curve point
        pts = list(contour)
        if not pts[0][2]:
            if pts[-1][2]:
                pts = [pts[-1]] + pts[:-1]
            else:
                mx = (pts[-1][0] + pts[0][0]) // 2
                my = (pts[-1][1] + pts[0][1]) // 2
                pts = [(mx, my, True)] + pts

        x0, y0, _ = pts[0]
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
        i = 1
        n = len(pts)
        while i < n:
            px, py, on_curve = pts[i]
            if on_curve:
                cx, cy = _emit_straight_edge(bw, cx, cy, px, py)
                i += 1
            else:
                if i + 1 < n:
                    nx, ny, next_on = pts[i + 1]
                    if next_on:
                        cx, cy = _emit_quad_edge(bw, cx, cy, px, py, nx, ny)
                        i += 2
                    else:
                        ax = (px + nx) // 2
                        ay = (py + ny) // 2
                        cx, cy = _emit_quad_edge(bw, cx, cy, px, py, ax, ay)
                        i += 1
                else:
                    # Last point is off-curve; closes to contour start (x0, y0)
                    cx, cy = _emit_quad_edge(bw, cx, cy, px, py, x0, y0)
                    i += 1

        if cx != x0 or cy != y0:
            cx, cy = _emit_straight_edge(bw, cx, cy, x0, y0)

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

    DEFAULT_CODEPOINT_RANGES: tuple[tuple[int, int], ...] = (
        (0x0600, 0x077F),
        (0xFE70, 0xFEFC),
    )

    def inject_glyphs(
        self,
        container: ScaleformGFXContainer,
        glyphs: dict[int, GlyphSpec],
        codepoint_range: tuple[int, int] | list[tuple[int, int]] | tuple[tuple[int, int], ...] | None = None,
        metrics: tuple[int, int, int] = (17408, 5120, 2048),
        blank_codepoints: set[int] | None = None,
    ) -> ScaleformGFXContainer:
        """Inject 2-byte UTF-16LE glyphs into DefineFont3 (75) or replace DefineCompactedFont (1005) in place.

        Preserves Tag 1000 (ExporterInfo), Tag 69 (FileAttributes), Tag 9 (SetBackgroundColor),
        and all Tag 56 (ExportAssets) tags verbatim. Any blank/invisible spacer glyph detected
        in the original Tag 1005 font (sharing space's shape offset) or listed in
        `blank_codepoints` is emitted as a 0-contour transparent spacer preserving original advance.
        """
        if codepoint_range is None:
            ranges: tuple[tuple[int, int], ...] = self.DEFAULT_CODEPOINT_RANGES
        elif (
            isinstance(codepoint_range, tuple)
            and len(codepoint_range) == 2
            and isinstance(codepoint_range[0], int)
        ):
            ranges = (codepoint_range,)  # type: ignore[assignment]
        else:
            ranges = tuple(codepoint_range)  # type: ignore[arg-type]

        filtered = {
            cp: g
            for cp, g in glyphs.items()
            if any(lo <= cp <= hi for lo, hi in ranges)
        }
        if not filtered:
            return container

        forced_blank = set(blank_codepoints or ())
        has_df3 = any(t.code == TAG_DEFINE_FONT_3 for t in container.tags)
        self.last_patch_details: list[dict] = []
        for tag in container.tags:
            if tag.code == TAG_DEFINE_FONT_3:
                tag_glyphs = dict(filtered)
                for bcp in forced_blank:
                    if bcp in tag_glyphs:
                        old_g = tag_glyphs[bcp]
                        tag_glyphs[bcp] = GlyphSpec(codepoint=bcp, advance=old_g.advance, bounds=(0, 0, 0, 0), contours=[])
                tag.raw_payload = self._patch_define_font3(tag.raw_payload, tag_glyphs)
                tag.was_long = True
                self.last_patch_details.append({"action": "patched_df3"})
            elif tag.code == TAG_DEFINE_COMPACTED_FONT and not has_df3:
                font_id, font_name, is_text, stats = analyze_compacted_font(tag.raw_payload)
                if not is_text:
                    # Preserve original Tag 1005 bytes verbatim for icon/symbol/numbers-only/stub fonts
                    self.last_patch_details.append({
                        "fid": font_id,
                        "name": font_name,
                        "action": "kept_orig",
                        **stats,
                    })
                    continue
                spacer_map = extract_compacted_font_spacers(tag.raw_payload)
                font_glyphs = dict(filtered)
                spacers_preserved = 0
                for cp in set(spacer_map.keys()) | forced_blank:
                    if cp in font_glyphs:
                        adv = spacer_map.get(cp, font_glyphs[cp].advance)
                        font_glyphs[cp] = GlyphSpec(
                            codepoint=cp,
                            advance=adv,
                            bounds=(0, 0, 0, 0),
                            contours=[],
                        )
                        spacers_preserved += 1
                    elif cp in spacer_map and any(lo <= cp <= hi for lo, hi in ranges):
                        font_glyphs[cp] = GlyphSpec(
                            codepoint=cp,
                            advance=spacer_map[cp],
                            bounds=(0, 0, 0, 0),
                            contours=[],
                        )
                        spacers_preserved += 1
                tag.code = TAG_DEFINE_FONT_3
                tag.raw_payload = build_define_font3_payload(font_id, font_name, font_glyphs, metrics=metrics)
                tag.was_long = True
                self.last_patch_details.append({
                    "fid": font_id,
                    "name": font_name,
                    "action": "patched",
                    "spacers_preserved": spacers_preserved,
                    **stats,
                })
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
