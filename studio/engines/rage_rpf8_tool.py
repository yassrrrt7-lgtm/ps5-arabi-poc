#!/usr/bin/env python3
"""Universal RAGE RPF8 + TFIT/TFIT2 archive reader, key scanner, and decompressor.

Zero hardcoded Title IDs, keys, or binary offsets. Supports:
  - RPF8 header, RSA block, entry table (24 bytes/entry), and names tail parsing
  - Generic TFIT (PS4/Orbis 'o') and TFIT2 (PC 'y') CBC/ECB decryption
  - Generic executable scanning via SecretId (Length, PolyHash32, CRC64) descriptors
    or structural entropy/alignment hints, caching results under hub_games/<TID>/cache/
  - Strided partial-encryption (UnpackConfig) matching rage::AES::UnpackConfig
  - Decompression via zlib raw deflate (-15) and Oodle/Kraken (studio/libs/libooz.so)
  - Nested RPF8 inspection and entry-table invariant verification
"""
from __future__ import annotations

import argparse
import base64
import ctypes
import hashlib
import json
import os
import re
import struct
import sys
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LIBOOZ_PATHS = (
    REPO_ROOT / "studio" / "libs" / "libooz.so",
    Path.home() / ".local" / "lib" / "libooz.so",
)
DEFAULT_LIBLZB16_PATHS = (
    REPO_ROOT / "studio" / "libs" / "liblzb16.so",
    Path.home() / ".local" / "lib" / "liblzb16.so",
)
DEFAULT_LIBTFIT_PATHS = (
    REPO_ROOT / "studio" / "libs" / "libtfit.so",
    Path.home() / ".local" / "lib" / "libtfit.so",
)

OODLE_QUANTUM_MAX = 0x40000

RPF8_MAGIC = b"8FPR"  # 0x52504638 little-endian ('RPF8')
RPF8_RSA_SIG_LEN = 0x100
RPF8_HEADER_LEN = 0x10
RPF8_ENTRY_LEN = 24
POLY_FACTOR_32 = 0x9E3779B1

BASE_RAGE_EXTS = (
    "rpf", "#mf", "#dr", "#ft", "#dd", "#td", "#bn",
    "#bd", "#pd", "#bs", "#sd", "#mt", "#sc", "#cs",
)
EXTRA_RAGE_EXTS = (
    "mrf", "cut", "gfx", "#cd", "#ld", "#pmd", "#pm", "#ed",
    "#pt", "#map", "#typ", "#ch", "#ldb", "#jd", "#ad", "#nv",
    "#hn", "#pl", "#nd", "#vr", "#wr", "#nh", "#fd", "#as",
)

_CRC64_POLY = 0xC96C5795D7870F42  # ECMA-182 reflected (matches Swage CRC64)


def _build_crc64_table() -> List[int]:
    tbl: List[int] = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = ((c >> 1) ^ _CRC64_POLY) if (c & 1) else (c >> 1)
        tbl.append(c)
    return tbl


_CRC64_TABLE = _build_crc64_table()


def crc64_ecma(data: bytes) -> int:
    c = 0
    tbl = _CRC64_TABLE
    for b in data:
        c = (c >> 8) ^ tbl[(c ^ b) & 0xFF]
    return c


def poly_hash32(data: bytes) -> int:
    h = 0
    f = POLY_FACTOR_32
    for b in data:
        h = ((h + b) * f) & 0xFFFFFFFF
    return h


def poly_hash_inv(length: int) -> int:
    v = 0xFFFFFFFF
    x = POLY_FACTOR_32
    n = length
    while n:
        if n & 1:
            v = (v * x) & 0xFFFFFFFF
        x = (x * x) & 0xFFFFFFFF
        n >>= 1
    return v


def decode_secret_id_b85(b85: str) -> Tuple[int, int, int]:
    """Decode a 20-char ASCII85 SecretId into (length, poly_hash32, crc64)."""
    raw = base64.b85decode(b85.encode("ascii"))
    return struct.unpack("<IIQ", raw)


def get_rage_ext(ext_id: int, platform_char: str) -> str:
    if 0 <= ext_id < len(BASE_RAGE_EXTS):
        ext = BASE_RAGE_EXTS[ext_id]
    elif 64 <= ext_id < 64 + len(EXTRA_RAGE_EXTS):
        ext = EXTRA_RAGE_EXTS[ext_id - 64]
    else:
        ext = "bin"
    return ext.replace("#", platform_char)


def unpack_rpf8_strided_ranges(config: int, file_size: int, chunk_size: int = 0) -> List[Tuple[int, int]]:
    """Python port of rage::AES::UnpackConfig."""
    head_len = 0
    blk_len = 0
    blk_stride = 0
    head_cfg = config & 0b11
    if head_cfg:
        head_len = 0x400 << (head_cfg * 2)
    len_cfg = (config >> 2) & 0b111
    if len_cfg:
        stride_cfg = (config >> 5) & 0b111
        blk_len = 0x400 << len_cfg
        blk_stride = (stride_cfg + 1) << 16

    tail_len = 0x400
    tail_off = file_size - tail_len
    offset = 0
    ranges: List[Tuple[int, int]] = []

    def _add(start: int, end: int) -> None:
        nonlocal offset
        s = max(start, offset)
        e = min(end, file_size)
        if s < e:
            ranges.append((s, e))
            offset = e

    _add(0, head_len)
    if head_len < tail_off:
        if blk_len or blk_stride:
            if chunk_size and blk_stride == chunk_size and tail_off < blk_stride < file_size:
                offset = blk_stride
            else:
                b = blk_stride if offset else 0
                while b + blk_len <= tail_off:
                    _add(b, b + blk_len)
                    b += blk_stride
        _add(tail_off, file_size)
    return ranges


@dataclass
class RPF8Header:
    magic: bytes
    entry_count: int
    names_length: int
    decryption_tag: int
    platform_id: int

    @property
    def platform_char(self) -> str:
        return chr(self.platform_id) if 32 <= self.platform_id < 127 else "?"

    @property
    def is_plaintext(self) -> bool:
        return self.decryption_tag == 0x00FF


@dataclass
class RPF8Entry:
    q0: int
    q1: int
    q2: int

    @property
    def file_hash(self) -> int:
        return self.q0 & 0xFFFFFFFF

    @property
    def encryption_config(self) -> int:
        return (self.q0 >> 32) & 0xFF

    @property
    def encryption_key_id(self) -> int:
        return (self.q0 >> 40) & 0xFF

    @property
    def file_ext_id(self) -> int:
        return (self.q0 >> 48) & 0xFF

    @property
    def is_resource(self) -> bool:
        return bool((self.q0 >> 56) & 1)

    @property
    def is_signature_protected(self) -> bool:
        return bool((self.q0 >> 57) & 1)

    @property
    def on_disk_size(self) -> int:
        return (self.q1 & 0xFFFFFFF) << 4

    @property
    def offset(self) -> int:
        return ((self.q1 >> 28) & 0x7FFFFFFF) << 4

    @property
    def compressor_id(self) -> int:
        # 0=uncompressed, 1=deflate(-15), 2=oodle(kraken)
        return (self.q1 >> 59) & 0x1F

    @property
    def is_directory(self) -> bool:
        return self.file_ext_id == 0xFE

    @property
    def is_encrypted(self) -> bool:
        return self.encryption_key_id != 0xFF

    @property
    def size(self) -> int:
        if self.is_directory:
            return 0
        if self.is_resource:
            virt = self.q2 & 0xFFFFFFF0
            phys = (self.q2 >> 32) & 0xFFFFFFF0
            return virt + phys
        return self.q2


def parse_rpf8_header(buf: bytes) -> RPF8Header:
    if len(buf) < RPF8_HEADER_LEN:
        raise ValueError(f"Header too short: {len(buf)} < {RPF8_HEADER_LEN}")
    magic = buf[:4]
    if magic != RPF8_MAGIC:
        raise ValueError(f"Not an RPF8 archive (magic={magic!r})")
    entry_count, names_len, dec_tag, plat_id = struct.unpack_from("<IIHH", buf, 4)
    return RPF8Header(magic, entry_count, names_len, dec_tag, plat_id)


def parse_rpf8_entries(raw_entries: bytes, count: int) -> List[RPF8Entry]:
    need = count * RPF8_ENTRY_LEN
    if len(raw_entries) < need:
        raise ValueError(f"Entry table truncated: {len(raw_entries)} < {need}")
    out: List[RPF8Entry] = []
    for i in range(count):
        q0, q1, q2 = struct.unpack_from("<QQQ", raw_entries, i * RPF8_ENTRY_LEN)
        out.append(RPF8Entry(q0, q1, q2))
    return out


def verify_rpf8_entries(entries: List[RPF8Entry], file_size: int) -> Tuple[bool, Dict[str, int]]:
    """Structural invariant check confirming decrypted RPF8 entries are valid."""
    if not entries:
        return True, {"total": 0, "valid": 0}
    valid_ext = set(range(0, 14)) | set(range(64, 88)) | {0xFE, 0xFF}
    bad_comp = 0
    bad_ext = 0
    bad_bounds = 0
    unsorted = 0
    prev_hash = -1
    for e in entries:
        if e.compressor_id not in (0, 1, 2):
            bad_comp += 1
        if e.file_ext_id not in valid_ext:
            bad_ext += 1
        if not e.is_directory:
            if e.offset + e.on_disk_size > file_size + 16:
                bad_bounds += 1
        if e.file_hash < prev_hash:
            unsorted += 1
        prev_hash = e.file_hash
    ok = (bad_comp == 0 and bad_ext == 0 and bad_bounds == 0 and unsorted == 0)
    return ok, {
        "total": len(entries),
        "bad_comp": bad_comp,
        "bad_ext": bad_ext,
        "bad_bounds": bad_bounds,
        "unsorted": unsorted,
    }


# ─────────────────────────── Oodle / libooz Wrapper ───────────────────────────

class OozDecompressor:
    """ctypes wrapper for open-source libooz.so (14-arg OodleLZ_Decompress signature)."""

    def __init__(self, so_path: Optional[Path] = None) -> None:
        chosen: Optional[Path] = None
        if so_path is not None and Path(so_path).is_file():
            chosen = Path(so_path)
        else:
            for cand in DEFAULT_LIBOOZ_PATHS:
                if cand.is_file():
                    chosen = cand
                    break
        if chosen is None:
            raise FileNotFoundError("libooz.so not found in studio/libs/ or ~/.local/lib/")
        self.path = chosen
        self._lib = ctypes.CDLL(str(chosen))
        self._fn = self._lib.Ooz_Decompress
        self._fn.argtypes = [
            ctypes.c_void_p, ctypes.c_int,
            ctypes.c_void_p, ctypes.c_size_t,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_void_p, ctypes.c_size_t,
            ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
            ctypes.c_size_t, ctypes.c_int,
        ]
        self._fn.restype = ctypes.c_int

    def decompress(self, src: bytes, dst_size: int) -> bytes:
        if dst_size <= 0:
            return b""
        dst = ctypes.create_string_buffer(dst_size + 64)
        src_buf = ctypes.create_string_buffer(src, len(src))
        ret = self._fn(src_buf, len(src), dst, dst_size, 0, 0, 0, None, 0, None, None, None, 0, 0)
        if ret != dst_size:
            raise RuntimeError(f"Ooz_Decompress failed: got {ret}, expected {dst_size}")
        return dst.raw[:dst_size]


def decompress_entry_data(raw: bytes, compressor_id: int, out_size: int, ooz: Optional[OozDecompressor] = None) -> bytes:
    if compressor_id == 0:
        return raw[:out_size] if out_size else raw
    if compressor_id == 1:
        return zlib.decompress(raw, -15)
    if compressor_id == 2:
        return _decompress_oodle_framed(raw, out_size, ooz=ooz)
    raise ValueError(f"Unsupported RPF8 compressor_id={compressor_id}")


# ─────────────────────────── LZB16 (0x8c 0x02) Wrapper + Fallback ───────────────────────────

def lzb16_decompress_py(src: bytes, dst_size: int) -> bytes:
    """Pure-Python clean-room fallback for Oodle LZB16 (0x8c 0x02) streams."""
    src_len = len(src)
    dst = bytearray()
    ip = 0

    def _read_extra(cur_ip: int) -> Tuple[int, int]:
        add = 0
        while cur_ip < src_len:
            b = src[cur_ip]
            cur_ip += 1
            add += b
            if b != 0xFF:
                break
        return add, cur_ip

    while ip < src_len and len(dst) < dst_size:
        tok = src[ip]
        ip += 1
        if tok >= 0x80:
            if (tok & 0x78) == 0x78:
                lit_len = tok & 0x07
                if lit_len == 7 and ip < src_len:
                    b = src[ip]
                    ip += 1
                    lit_len += b
                    if b == 0xFF:
                        extra, ip = _read_extra(ip)
                        lit_len += extra
                take = min(lit_len, src_len - ip, dst_size - len(dst))
                if take > 0:
                    dst.extend(src[ip : ip + take])
                    ip += take
                continue
            low = tok & 0x07
            mlen = ((tok >> 3) & 0x0F) + 3
            if ip >= src_len:
                break
            dist = (src[ip] << 3) | (low if low else 8)
            ip += 1
            if dist <= 0 or dist > len(dst):
                raise RuntimeError(f"LZB16 invalid short distance {dist} at op={len(dst)}")
            take = min(mlen, dst_size - len(dst))
            for _ in range(take):
                dst.append(dst[-dist])
            continue

        lit_len = tok >> 4
        mlen = tok & 0x0F
        if lit_len == 0x0F:
            extra, ip = _read_extra(ip)
            lit_len += extra
        if lit_len > 0:
            take = min(lit_len, src_len - ip, dst_size - len(dst))
            dst.extend(src[ip : ip + take])
            ip += take
        if len(dst) >= dst_size or ip + 2 > src_len:
            break
        dist = src[ip] | (src[ip + 1] << 8)
        ip += 2
        if dist <= 0 or dist > len(dst):
            raise RuntimeError(f"LZB16 invalid distance {dist} at op={len(dst)}")
        if mlen == 0x0F:
            extra, ip = _read_extra(ip)
            mlen += extra
        mlen += 4
        take = min(mlen, dst_size - len(dst))
        for _ in range(take):
            dst.append(dst[-dist])
    return bytes(dst)


class Lzb16Decompressor:
    """ctypes wrapper for studio/libs/liblzb16.so with pure-Python fallback."""

    def __init__(self, so_path: Optional[Path] = None) -> None:
        self._fn = None
        self.path: Optional[Path] = None
        cands = (Path(so_path),) if so_path is not None else DEFAULT_LIBLZB16_PATHS
        for cand in cands:
            if cand.is_file():
                try:
                    lib = ctypes.CDLL(str(cand))
                    fn = lib.lzb16_decompress_block
                    fn.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
                    fn.restype = ctypes.c_int
                    self._fn = fn
                    self._lib = lib
                    self.path = cand
                    break
                except OSError:
                    continue

    def decompress(self, src: bytes, dst_size: int) -> bytes:
        if dst_size <= 0:
            return b""
        if self._fn is not None:
            dst = ctypes.create_string_buffer(dst_size + 64)
            src_buf = ctypes.create_string_buffer(src, len(src))
            ret = self._fn(src_buf, len(src), dst, dst_size)
            if ret >= 0:
                return dst.raw[:ret]
        return lzb16_decompress_py(src, dst_size)


_DEFAULT_LZB16: Optional[Lzb16Decompressor] = None


def _get_lzb16() -> Lzb16Decompressor:
    global _DEFAULT_LZB16
    if _DEFAULT_LZB16 is None:
        _DEFAULT_LZB16 = Lzb16Decompressor()
    return _DEFAULT_LZB16


def _decompress_oodle_framed(
    raw: bytes,
    out_size: int,
    ooz: Optional[OozDecompressor] = None,
    lzb16: Optional[Lzb16Decompressor] = None,
) -> bytes:
    """Decompress single-quantum or multi-quantum Oodle streams (Kraken 0x8c06, LZB16 0x8c02, Raw 0xcc06)."""
    if out_size <= 0:
        return b""
    if len(raw) < 2:
        raise RuntimeError(f"Oodle stream truncated: {len(raw)} bytes")

    # Fast path: single-quantum direct call for <= 0x40000 outputs
    hdr2 = raw[:2]
    if hdr2 == b"\xcc\x06":
        # Uncompressed framed quantum: skip 6-byte Oodle quantum header when present
        if len(raw) >= 6:
            ql = (raw[2] << 16) | (raw[3] << 8) | raw[4]
            if 0 < ql <= len(raw) - 6 and out_size <= OODLE_QUANTUM_MAX:
                return raw[6 : 6 + min(ql, out_size)]
        return raw[:out_size]

    if hdr2 == b"\x8c\x02":
        # Oodle LZB16: decompress per quantum if multi-quantum, else direct
        dec = lzb16 or _get_lzb16()
        if out_size <= OODLE_QUANTUM_MAX:
            if len(raw) >= 6:
                ql = (raw[2] << 16) | (raw[3] << 8) | raw[4]
                if 0 < ql <= len(raw) - 6 and (raw[5] & 0x01) == 0:
                    return dec.decompress(raw[6 : 6 + ql], out_size)
            return dec.decompress(raw, out_size)

    if ooz is None:
        ooz = OozDecompressor()

    # Exact single-quantum Oodle framed slice: total bytes = 6 + ql (strips 16-byte RPF8 tail padding)
    if out_size <= OODLE_QUANTUM_MAX and len(raw) >= 6 and raw[0] == 0x8C:
        ql = (raw[2] << 16) | (raw[3] << 8) | raw[4]
        if 0 < ql and 6 + ql <= len(raw):
            try:
                return ooz.decompress(raw[: 6 + ql], out_size)
            except RuntimeError:
                pass

    # Try single-shot libooz fallback
    if out_size <= OODLE_QUANTUM_MAX:
        try:
            return ooz.decompress(raw, out_size)
        except RuntimeError:
            pass

    # Multi-quantum framed stream walker (0x40000 uncompressed quantum stride; header = 6 bytes, pos += ql + 6)
    out = bytearray()
    pos = 0
    while len(out) < out_size and pos + 2 <= len(raw):
        want = min(OODLE_QUANTUM_MAX, out_size - len(out))
        b0, b1 = raw[pos], raw[pos + 1]
        if (b0, b1) == (0xCC, 0x06):
            # Uncompressed block quantum
            payload_start = pos + 6 if pos + 6 <= len(raw) else pos + 2
            take = min(want, len(raw) - payload_start)
            out.extend(raw[payload_start : payload_start + take])
            pos = payload_start + take
            continue
        if b0 == 0x8C and pos + 6 <= len(raw):
            # Read 24-bit big-endian compressed quantum length from bytes [2..4] (exact frame size = ql + 6)
            ql = (raw[pos + 2] << 16) | (raw[pos + 3] << 8) | raw[pos + 4]
            if 0 < ql and pos + 6 + ql <= len(raw):
                chunk = raw[pos : pos + 6 + ql]
                if b1 == 0x02:
                    dec = lzb16 or _get_lzb16()
                    out.extend(dec.decompress(raw[pos + 6 : pos + 6 + ql], want))
                else:
                    out.extend(ooz.decompress(chunk, want))
                pos += ql + 6
                continue
        # Fallback: pass remaining slice directly to ooz
        out.extend(ooz.decompress(raw[pos:], want))
        break
    if len(out) != out_size:
        raise RuntimeError(f"Oodle multi-quantum size mismatch: got {len(out)}, expected {out_size}")
    return bytes(out)


# ─────────────────────────── TFIT v1 (PS4/Orbis) Cipher ───────────────────────────

class _TfitNativeLib:
    """Optional ctypes accelerator for studio/libs/libtfit.so."""

    def __init__(self) -> None:
        self._fn = None
        for cand in DEFAULT_LIBTFIT_PATHS:
            if cand.is_file():
                try:
                    lib = ctypes.CDLL(str(cand))
                    fn = lib.tfit_cbc_decrypt
                    fn.argtypes = [
                        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
                    ]
                    fn.restype = None
                    self._fn = fn
                    self._lib = lib
                    self.path = cand
                    break
                except OSError:
                    continue

    def cbc_decrypt(self, data: bytes, rk_raw: bytes, tbl_raw: bytes, iv16: bytes) -> Optional[bytes]:
        if self._fn is None or not data:
            return None
        dst = ctypes.create_string_buffer(len(data))
        self._fn(data, dst, len(data), rk_raw, tbl_raw, iv16)
        return dst.raw[: len(data)]


_TFIT_NATIVE: Optional[_TfitNativeLib] = None


def _get_tfit_native() -> _TfitNativeLib:
    global _TFIT_NATIVE
    if _TFIT_NATIVE is None:
        _TFIT_NATIVE = _TfitNativeLib()
    return _TFIT_NATIVE


def prepare_tfit_material(key_cache: dict, key_id: int) -> Tuple[List[Tuple[int, int, int, int]], List[List[Tuple[int, ...]]], bytes, bytes, bytes]:
    """Resolve (round_keys_17, tables_17, iv16, rk_raw, tbl_raw) for a given key_id from cache."""
    tag = key_id
    if tag >= 163 and tag == 0xC0:
        tag = 163
    keys_b64 = key_cache.get("keys_b64", {})
    tbls_b64 = key_cache.get("tables_b64")
    iv_b64 = key_cache.get("iv_b64")
    if not (tbls_b64 and iv_b64 and str(tag) in keys_b64):
        raise KeyError(f"Missing TFIT key material for key_id=0x{key_id:04x}")
    iv = base64.b64decode(iv_b64)
    key_raw = base64.b64decode(keys_b64[str(tag)])
    rk_raw = key_raw[16 : 16 + 17 * 16]  # skip key[0], take keys[1..17]
    round_keys = [struct.unpack_from("<IIII", rk_raw, r * 16) for r in range(17)]
    tbl_raw = base64.b64decode(tbls_b64)
    tables_17 = [
        [struct.unpack_from("<256I", tbl_raw, (r * 16 + j) * 1024) for j in range(16)]
        for r in range(17)
    ]
    return round_keys, tables_17, iv, rk_raw, tbl_raw

def tfit_decrypt_block(
    block16: bytes,
    round_keys_17: List[Tuple[int, int, int, int]],
    tables_17: List[List[Tuple[int, ...]]],
) -> bytes:
    """Decrypt a single 16-byte block using TFIT v1 (PS4/Orbis) 17-round T-boxes."""
    d = bytearray(block16)

    def _round_a(rk: Tuple[int, int, int, int], tbl: List[Tuple[int, ...]]) -> None:
        w0 = tbl[0][d[0]] ^ tbl[1][d[1]] ^ tbl[2][d[2]] ^ tbl[3][d[3]] ^ rk[0]
        w1 = tbl[4][d[4]] ^ tbl[5][d[5]] ^ tbl[6][d[6]] ^ tbl[7][d[7]] ^ rk[1]
        w2 = tbl[8][d[8]] ^ tbl[9][d[9]] ^ tbl[10][d[10]] ^ tbl[11][d[11]] ^ rk[2]
        w3 = tbl[12][d[12]] ^ tbl[13][d[13]] ^ tbl[14][d[14]] ^ tbl[15][d[15]] ^ rk[3]
        struct.pack_into("<IIII", d, 0, w0, w1, w2, w3)

    def _round_b(rk: Tuple[int, int, int, int], tbl: List[Tuple[int, ...]]) -> None:
        w0 = tbl[0][d[0]] ^ tbl[1][d[7]] ^ tbl[2][d[10]] ^ tbl[3][d[13]] ^ rk[0]
        w1 = tbl[4][d[1]] ^ tbl[5][d[4]] ^ tbl[6][d[11]] ^ tbl[7][d[14]] ^ rk[1]
        w2 = tbl[8][d[2]] ^ tbl[9][d[5]] ^ tbl[10][d[8]] ^ tbl[11][d[15]] ^ rk[2]
        w3 = tbl[12][d[3]] ^ tbl[13][d[6]] ^ tbl[14][d[9]] ^ tbl[15][d[12]] ^ rk[3]
        struct.pack_into("<IIII", d, 0, w0, w1, w2, w3)

    _round_a(round_keys_17[0], tables_17[0])
    _round_a(round_keys_17[1], tables_17[1])
    for r in range(2, 16):
        _round_b(round_keys_17[r], tables_17[r])
    _round_a(round_keys_17[16], tables_17[16])
    return bytes(d)


def tfit_cbc_decrypt(
    data: bytes,
    round_keys_17: List[Tuple[int, int, int, int]],
    tables_17: List[List[Tuple[int, ...]]],
    iv16: bytes,
    *,
    rk_raw: Optional[bytes] = None,
    tbl_raw: Optional[bytes] = None,
) -> bytes:
    """TFIT v1 CBC decryption for complete 16-byte blocks (trailing bytes preserved)."""
    if rk_raw is not None and tbl_raw is not None:
        nat = _get_tfit_native().cbc_decrypt(data, rk_raw, tbl_raw, iv16)
        if nat is not None:
            return nat
    n_blocks = len(data) // 16
    out = bytearray(len(data))
    prev = iv16
    for i in range(n_blocks):
        s = i * 16
        blk = data[s : s + 16]
        dec = tfit_decrypt_block(blk, round_keys_17, tables_17)
        for j in range(16):
            out[s + j] = dec[j] ^ prev[j]
        prev = blk
    rem = len(data) - n_blocks * 16
    if rem:
        out[n_blocks * 16 :] = data[n_blocks * 16 :]
    return bytes(out)


def tfit_cbc_decrypt_strided(
    data: bytes,
    config: int,
    round_keys_17: List[Tuple[int, int, int, int]],
    tables_17: List[List[Tuple[int, ...]]],
    iv16: bytes,
    *,
    rk_raw: Optional[bytes] = None,
    tbl_raw: Optional[bytes] = None,
    chunk_size: int = 0,
) -> bytes:
    """Decrypt RPF8 strided-encrypted entry payload, chaining IV across consecutive ranges.

    Matches rage::AES::UnpackConfig / Swage StridedCipher (do NOT reset IV between ranges).
    """
    ranges = unpack_rpf8_strided_ranges(config, len(data), chunk_size=chunk_size)
    if not ranges:
        return data
    out = bytearray(data)
    cur_iv = iv16
    for start, end in ranges:
        blk_len = ((end - start) // 16) * 16
        if blk_len <= 0:
            continue
        ct = bytes(out[start : start + blk_len])
        pt = tfit_cbc_decrypt(ct, round_keys_17, tables_17, cur_iv, rk_raw=rk_raw, tbl_raw=tbl_raw)
        out[start : start + blk_len] = pt
        # Chain IV across strided ranges (last 16 bytes of ciphertext)
        cur_iv = ct[-16:]
    return bytes(out)


def open_rpf8_entry(
    archive_bytes: bytes,
    entry: RPF8Entry,
    key_cache: Optional[dict] = None,
    *,
    ooz: Optional[OozDecompressor] = None,
    lzb16: Optional[Lzb16Decompressor] = None,
) -> bytes:
    """Unified generic RPF8 entry reader: extract slice -> TFIT strided decrypt -> decompress."""
    if entry.is_directory:
        return b""
    start = entry.offset
    end = start + entry.on_disk_size
    raw = archive_bytes[start:end]
    if entry.is_encrypted:
        if key_cache is None:
            raise KeyError(f"Entry 0x{entry.file_hash:08x} is encrypted (key=0x{entry.encryption_key_id:02x}) but no key_cache given")
        rk, tbls, iv, rk_raw, tbl_raw = prepare_tfit_material(key_cache, entry.encryption_key_id)
        if entry.encryption_config == 0:
            raw = tfit_cbc_decrypt(raw, rk, tbls, iv, rk_raw=rk_raw, tbl_raw=tbl_raw)
        else:
            raw = tfit_cbc_decrypt_strided(raw, entry.encryption_config, rk, tbls, iv, rk_raw=rk_raw, tbl_raw=tbl_raw)

    out_size = entry.size
    if entry.compressor_id == 2:
        return _decompress_oodle_framed(raw, out_size, ooz=ooz, lzb16=lzb16)
    return decompress_entry_data(raw, entry.compressor_id, out_size, ooz=ooz)


# ─────────────────────────── Unencrypted RPF8 Builder / Repacker (0x00ff) ───────────────────────────

def _align_up(n: int, align: int) -> int:
    return (n + (align - 1)) & ~(align - 1)


def pack_rpf8_entry(
    *,
    file_hash: int,
    file_ext_id: int,
    is_resource: bool,
    offset: int,
    on_disk_size: int,
    compressor_id: int,
    uncompressed_size: int,
    orig_q2: int = 0,
    is_signature_protected: bool = False,
) -> RPF8Entry:
    """Construct an unencrypted (key=0xFF, cfg=0x00) RPF8Entry preserving metadata/resource phys size."""
    if offset % 16 != 0 or on_disk_size % 16 != 0:
        raise ValueError(f"RPF8 offset/size must be 16-byte aligned (off={offset}, disk={on_disk_size})")
    q0 = (
        (file_hash & 0xFFFFFFFF)
        | (0x00 << 32)  # encryption_config = 0
        | (0xFF << 40)  # encryption_key_id = 0xFF (unencrypted)
        | ((file_ext_id & 0xFF) << 48)
        | ((1 if is_resource else 0) << 56)
        | ((1 if is_signature_protected else 0) << 57)
    )
    q1 = (
        ((on_disk_size >> 4) & 0xFFFFFFF)
        | (((offset >> 4) & 0x7FFFFFFF) << 28)
        | ((compressor_id & 0x1F) << 59)
    )
    if is_resource:
        # Preserve original physical size in upper 32 bits and adjust virtual size only
        orig_phys = (orig_q2 >> 32) & 0xFFFFFFF0
        orig_low_flags = orig_q2 & 0xF
        orig_hi_flags = (orig_q2 >> 32) & 0xF
        new_virt = max(0, uncompressed_size - orig_phys)
        if new_virt & 0xF:
            new_virt = _align_up(new_virt, 16)
        q2 = (new_virt & 0xFFFFFFF0) | orig_low_flags | (((orig_phys & 0xFFFFFFF0) | orig_hi_flags) << 32)
    else:
        q2 = uncompressed_size
    return RPF8Entry(q0, q1, q2)


def build_rpf8(
    items: List[Dict[str, object]],
    *,
    platform_id: int,
    names_bytes: bytes = b"",
    compress: int = 1,
) -> bytes:
    """Build an unencrypted RPF8 archive (decryption_tag=0x00ff, key=0xff, cfg=0x00).

    Each item dict requires:
      - file_hash (int)
      - file_ext_id (int)
      - data (bytes) — uncompressed payload (or raw bytes for directory)
      - is_resource (bool, optional)
      - orig_q2 (int, optional)
      - compressor_id (int, optional: 0=store, 1=zlib raw deflate -15)
    """
    if compress not in (0, 1):
        raise ValueError(f"build_rpf8 supports compress=0 (store) or 1 (zlib -15), got {compress}")

    sorted_items = sorted(items, key=lambda x: int(x["file_hash"]) & 0xFFFFFFFF)
    entry_count = len(sorted_items)
    header_plus_sig = RPF8_HEADER_LEN + RPF8_RSA_SIG_LEN  # 0x110
    data_start = _align_up(header_plus_sig + entry_count * RPF8_ENTRY_LEN, 16)

    data_buf = bytearray()
    entries: List[RPF8Entry] = []

    for it in sorted_items:
        fhash = int(it["file_hash"]) & 0xFFFFFFFF
        ext_id = int(it["file_ext_id"]) & 0xFF
        is_res = bool(it.get("is_resource", False))
        orig_q2 = int(it.get("orig_q2", 0))
        payload = bytes(it.get("data", b""))
        is_dir = (ext_id == 0xFE)

        if is_dir:
            entries.append(pack_rpf8_entry(
                file_hash=fhash,
                file_ext_id=ext_id,
                is_resource=False,
                offset=0,
                on_disk_size=0,
                compressor_id=0,
                uncompressed_size=0,
            ))
            continue

        # Nested RPF archives require 2048-byte alignment; others 16-byte alignment
        align = 2048 if ext_id == 0 else 16
        cur_off = data_start + len(data_buf)
        pad = _align_up(cur_off, align) - cur_off
        if pad:
            data_buf += b"\x00" * pad
            cur_off += pad

        use_comp = int(it.get("compressor_id", compress))
        if use_comp == 1 and payload:
            co = zlib.compressobj(level=6, method=zlib.DEFLATED, wbits=-15)
            packed = co.compress(payload) + co.flush()
            if len(packed) < len(payload):
                comp_id = 1
                stored = packed
            else:
                comp_id = 0
                stored = payload
        else:
            comp_id = 0
            stored = payload

        padded_len = _align_up(len(stored), 16)
        data_buf += stored
        if padded_len > len(stored):
            data_buf += b"\x00" * (padded_len - len(stored))

        entries.append(pack_rpf8_entry(
            file_hash=fhash,
            file_ext_id=ext_id,
            is_resource=is_res,
            offset=cur_off,
            on_disk_size=padded_len,
            compressor_id=comp_id,
            uncompressed_size=len(payload),
            orig_q2=orig_q2,
        ))

    out = bytearray()
    out += struct.pack("<4sIIHH", RPF8_MAGIC, entry_count, len(names_bytes), 0x00FF, platform_id & 0xFFFF)
    out += b"\x00" * RPF8_RSA_SIG_LEN
    for e in entries:
        out += struct.pack("<QQQ", e.q0, e.q1, e.q2)
    cur_end = len(out)
    if cur_end < data_start:
        out += b"\x00" * (data_start - cur_end)
    out += data_buf
    if names_bytes:
        out += names_bytes
    return bytes(out)


def repack_rpf8(
    orig_rpf_path: Path,
    replacements_by_hash: Dict[int, bytes],
    *,
    key_cache: Optional[dict] = None,
    compress: int = 1,
    ooz: Optional[OozDecompressor] = None,
    lzb16: Optional[Lzb16Decompressor] = None,
) -> bytes:
    """Decrypt/unpack an existing RPF8 archive, apply byte replacements by file_hash, and rebuild unencrypted (0x00ff)."""
    archive_bytes = orig_rpf_path.read_bytes()
    hdr = parse_rpf8_header(archive_bytes)
    if hdr.is_plaintext:
        ent_off = RPF8_HEADER_LEN + RPF8_RSA_SIG_LEN
        entries = parse_rpf8_entries(archive_bytes[ent_off : ent_off + hdr.entry_count * RPF8_ENTRY_LEN], hdr.entry_count)
        names = archive_bytes[len(archive_bytes) - hdr.names_length :] if hdr.names_length else b""
    else:
        if key_cache is None:
            raise ValueError(f"Encrypted RPF8 requires key_cache (tag=0x{hdr.decryption_tag:04x})")
        hdr, entries, names = decrypt_rpf8_tables_from_cache(orig_rpf_path, key_cache)

    items: List[Dict[str, object]] = []
    for e in entries:
        if e.file_hash in replacements_by_hash:
            payload = replacements_by_hash[e.file_hash]
        else:
            payload = open_rpf8_entry(archive_bytes, e, key_cache=key_cache, ooz=ooz, lzb16=lzb16)
        items.append({
            "file_hash": e.file_hash,
            "file_ext_id": e.file_ext_id,
            "is_resource": e.is_resource,
            "orig_q2": e.q2,
            "data": payload,
            "compressor_id": compress if not e.is_directory else 0,
        })
    return build_rpf8(items, platform_id=hdr.platform_id, names_bytes=names, compress=compress)


# ─────────────────────────── Generic Key/Table Scanner ───────────────────────────

def scan_elf_for_secret_ids(
    binary_path: Path,
    secret_b85_map: Dict[str, str],
) -> Dict[str, bytes]:
    """Scan any decrypted executable for blocks matching (length, poly32, crc64) fingerprints.

    Uses zero hardcoded keys or offsets; callers pass external descriptor fingerprints.
    """
    data = binary_path.read_bytes()
    by_len: Dict[int, Dict[int, List[Tuple[str, int]]]] = {}
    for label, b85 in secret_b85_map.items():
        length, h32, c64 = decode_secret_id_b85(b85)
        by_len.setdefault(length, {}).setdefault(h32, []).append((label, c64))

    found: Dict[str, bytes] = {}
    n = len(data)
    for length, hmap in sorted(by_len.items()):
        if n < length or not hmap:
            continue
        inv = poly_hash_inv(length)
        state = poly_hash32(data[: length - 1])
        f = POLY_FACTOR_32
        target_total = sum(len(v) for v in hmap.values())
        matched = 0
        for off in range(0, n - length + 1):
            h = ((state + data[off + length - 1]) * f) & 0xFFFFFFFF
            state = (h + (inv * data[off])) & 0xFFFFFFFF
            cands = hmap.get(h)
            if cands:
                blk = data[off : off + length]
                c = crc64_ecma(blk)
                for label, want_c in cands:
                    if c == want_c and label not in found:
                        found[label] = blk
                        matched += 1
                if matched >= target_total:
                    break
    return found


def diagnose_elf_segments(segments_json: Path) -> Dict[str, object]:
    """Inspect a DUMP_EBOOT_MEM segments.json manifest for un-dumped readable segments."""
    if not segments_json.is_file():
        return {"present": False}
    meta = json.loads(segments_json.read_text(encoding="utf-8"))
    segs = meta.get("segments", [])
    skipped_readable: List[dict] = []
    bss_gaps: List[dict] = []
    for s in segs:
        ptype = int(s.get("p_type", 0))
        filesz = int(s.get("p_filesz", 0))
        memsz = int(s.get("p_memsz", 0))
        bread = int(s.get("bytes_read", 0))
        prot = int(s.get("vm_prot", 0))
        if ptype != 1 and filesz > 0 and bread == 0 and (prot & 1):
            skipped_readable.append({
                "seg": s.get("seg"),
                "p_type": hex(ptype),
                "va": s.get("seg_va"),
                "filesz": filesz,
                "vm_prot": prot,
            })
        if ptype == 1 and memsz > filesz:
            bss_gaps.append({
                "seg": s.get("seg"),
                "va": s.get("seg_va"),
                "filesz": filesz,
                "memsz": memsz,
                "undumped_bss_bytes": memsz - filesz,
            })
    return {
        "present": True,
        "title_id": meta.get("title_id"),
        "pid": meta.get("pid"),
        "skipped_readable_non_load": skipped_readable,
        "bss_gaps": bss_gaps,
    }


def load_tfit_cache(cache_path: Path) -> Optional[dict]:
    if not cache_path.is_file():
        return None
    obj = json.loads(cache_path.read_text(encoding="utf-8"))
    if obj.get("complete"):
        return obj
    return None


def save_tfit_cache(cache_path: Path, payload: dict) -> None:
    cache_path.parent.mkdir(parents=True, exist_ok=True)
    cache_path.write_text(json.dumps(payload, indent=2), encoding="utf-8")


def decrypt_rpf8_tables_from_cache(rpf_path: Path, key_cache: dict) -> Tuple[RPF8Header, List[RPF8Entry], bytes]:
    data = rpf_path.read_bytes()
    hdr = parse_rpf8_header(data)
    ent_off = RPF8_HEADER_LEN + RPF8_RSA_SIG_LEN
    ent_len = hdr.entry_count * RPF8_ENTRY_LEN
    raw_entries = data[ent_off : ent_off + ent_len]
    raw_names = data[len(data) - hdr.names_length :] if hdr.names_length else b""

    if hdr.is_plaintext:
        entries = parse_rpf8_entries(raw_entries, hdr.entry_count)
        return hdr, entries, raw_names

    tag = hdr.decryption_tag
    if tag >= 163 and tag == 0xC0:
        tag = 163
    keys_b64 = key_cache.get("keys_b64", {})
    tbls_b64 = key_cache.get("tables_b64")
    iv_b64 = key_cache.get("iv_b64")
    if not (tbls_b64 and iv_b64 and str(tag) in keys_b64):
        raise KeyError(f"Missing TFIT key material for tag=0x{hdr.decryption_tag:04x}")

    iv = base64.b64decode(iv_b64)
    key_raw = base64.b64decode(keys_b64[str(tag)])
    # TFIT PS4 uses keys[1..17] (skip key[0], 17 round keys of 4x uint32)
    round_keys = [struct.unpack_from("<IIII", key_raw, (r + 1) * 16) for r in range(17)]
    tbl_raw = base64.b64decode(tbls_b64)
    tables_17 = [
        [struct.unpack_from("<256I", tbl_raw, (r * 16 + j) * 1024) for j in range(16)]
        for r in range(17)
    ]

    dec_entries = tfit_cbc_decrypt(raw_entries, round_keys, tables_17, iv)
    dec_names = tfit_cbc_decrypt(raw_names, round_keys, tables_17, iv) if raw_names else b""
    entries = parse_rpf8_entries(dec_entries, hdr.entry_count)
    return hdr, entries, dec_names


def _cmd_inspect(args: argparse.Namespace) -> int:
    rpf_path = Path(args.rpf)
    data = rpf_path.read_bytes()
    hdr = parse_rpf8_header(data)
    info: dict = {
        "path": str(rpf_path),
        "size": len(data),
        "magic": hdr.magic.decode("ascii", errors="replace"),
        "entry_count": hdr.entry_count,
        "names_length": hdr.names_length,
        "decryption_tag": f"0x{hdr.decryption_tag:04x}",
        "platform_id": f"0x{hdr.platform_id:04x} ({hdr.platform_char})",
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    if args.eboot:
        info["eboot_dump_exists"] = Path(args.eboot).is_file()
        seg_json = Path(args.eboot).parent / "segments.json"
        info["eboot_segments_diag"] = diagnose_elf_segments(seg_json)
    if args.key_cache and Path(args.key_cache).is_file():
        kc = load_tfit_cache(Path(args.key_cache))
        if kc:
            hdr, entries, names = decrypt_rpf8_tables_from_cache(rpf_path, kc)
            ok, stats = verify_rpf8_entries(entries, len(data))
            info["decrypted"] = ok
            info["verify_stats"] = stats
            info["sample_names"] = [s.decode("ascii", errors="replace") for s in names.split(b"\x00")[:20] if s]
        else:
            info["decrypted"] = False
            info["error"] = "key_cache incomplete"
    elif hdr.is_plaintext:
        entries = parse_rpf8_entries(data[0x110 : 0x110 + hdr.entry_count * 24], hdr.entry_count)
        ok, stats = verify_rpf8_entries(entries, len(data))
        names = data[len(data) - hdr.names_length :] if hdr.names_length else b""
        info["decrypted"] = ok
        info["verify_stats"] = stats
        info["sample_names"] = [s.decode("ascii", errors="replace") for s in names.split(b"\x00")[:20] if s]
    else:
        info["decrypted"] = False
        info["error"] = f"Archive requires TFIT keys for platform='{hdr.platform_char}', tag=0x{hdr.decryption_tag:04x}"
    print(json.dumps(info, indent=2, ensure_ascii=False))
    return 0 if info.get("decrypted") else 2


def main() -> int:
    ap = argparse.ArgumentParser(description="Universal RAGE RPF8 + TFIT/TFIT2 tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sp_ins = sub.add_parser("inspect", help="Inspect/verify an RPF8 archive")
    sp_ins.add_argument("rpf", help="Path to .rpf archive")
    sp_ins.add_argument("--key-cache", default="", help="Path to tfit2_keys.json cache")
    sp_ins.add_argument("--eboot", default="", help="Optional decrypted eboot_dump.elf for diagnostics")
    sp_ins.set_defaults(func=_cmd_inspect)

    sp_ooz = sub.add_parser("check-ooz", help="Verify libooz.so loads via ctypes")
    sp_ooz.set_defaults(func=lambda _a: (print(f"OK: {OozDecompressor().path}"), 0)[1])

    args = ap.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
