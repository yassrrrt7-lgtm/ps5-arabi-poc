#!/usr/bin/env python3
"""
PS5 Arabi Studio — Universal PlayStation Texture Swizzle Library (`studio/ps_texture_swizzle.py`)

Reusable across all game engines (Unity, Unreal, RE Engine, RAGE, etc.) for PS4/PS5
GPU texture tiling layouts.

Currently implements PS4/PS5 GNM 1D-Thin 8x8 Morton Z-order micro-tiling for:
  - 8bpp  (e.g., Alpha8 / R8)
  - 16bpp (e.g., R16 / RG8 / RGB565 / RGBA4444)
  - 32bpp (e.g., RGBA32 / BGRA32 / ARGB32)

Extensible architecture for future BCn block-compressed and PS5 2D/macro-tiled modes.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
from typing import Tuple, Union


# Unity BuildTarget enum values for PlayStation platforms
PS4_PLATFORM_IDS = {31}
PS5_PLATFORM_IDS = {44}
PS_SWIZZLE_PLATFORM_IDS = PS4_PLATFORM_IDS | PS5_PLATFORM_IDS

# Precomputed 8x8 Morton Z-order lookup table:
# tile_idx (0..63) -> (lx, ly) inside 8x8 pixel micro-tile
_MORTON_8X8_LUT: Tuple[Tuple[int, int], ...] = tuple(
    (
        (i & 1) | ((i & 4) >> 1) | ((i & 16) >> 2),
        ((i & 2) >> 1) | ((i & 8) >> 2) | ((i & 32) >> 3),
    )
    for i in range(64)
)


def is_ps_swizzle_platform(target_platform: Union[int, str, None]) -> bool:
    """Return True if target_platform corresponds to PS4/PS5 GPU swizzled textures."""
    if target_platform is None:
        return False
    if isinstance(target_platform, str):
        low = target_platform.strip().lower()
        if low in ("ps4", "ps5", "orbis", "prospero"):
            return True
        try:
            target_platform = int(low)
        except ValueError:
            return False
    return int(target_platform) in PS_SWIZZLE_PLATFORM_IDS


def _validate_params(width: int, height: int, bpp: int) -> Tuple[int, int]:
    if bpp not in (1, 2, 4):
        raise ValueError(f"Unsupported bpp={bpp}; supported values are 1 (8bpp), 2 (16bpp), 4 (32bpp)")
    if width <= 0 or height <= 0:
        raise ValueError(f"Invalid texture dimensions: {width}x{height}")
    if (width % 8) != 0 or (height % 8) != 0:
        raise ValueError(f"Dimensions must be multiples of 8 for 8x8 GNM tiling, got {width}x{height}")
    return width // 8, height // 8


def unswizzle_ps4_1d_thin(data: bytes, width: int, height: int, bpp: int = 1) -> bytes:
    """
    Convert PS4 GNM 1D-Thin (8x8 Morton micro-tiled) raw bytes into linear row-major bytes.
    """
    tiles_x, tiles_y = _validate_params(width, height, bpp)
    expected_len = width * height * bpp
    if len(data) < expected_len:
        raise ValueError(f"Input buffer too small: got {len(data)} bytes, expected >= {expected_len}")

    src = memoryview(data)
    out = bytearray(expected_len)
    dst = memoryview(out)
    tile_stride = 64 * bpp
    row_stride = width * bpp

    for ty in range(tiles_y):
        y_base = ty * 8
        for tx in range(tiles_x):
            x_base = tx * 8
            tile_off = (ty * tiles_x + tx) * tile_stride
            for i in range(64):
                lx, ly = _MORTON_8X8_LUT[i]
                src_off = tile_off + i * bpp
                dst_off = (y_base + ly) * row_stride + (x_base + lx) * bpp
                dst[dst_off : dst_off + bpp] = src[src_off : src_off + bpp]

    return bytes(out)


def swizzle_ps4_1d_thin(data: bytes, width: int, height: int, bpp: int = 1) -> bytes:
    """
    Convert linear row-major raw bytes into PS4 GNM 1D-Thin (8x8 Morton micro-tiled) bytes.
    """
    tiles_x, tiles_y = _validate_params(width, height, bpp)
    expected_len = width * height * bpp
    if len(data) < expected_len:
        raise ValueError(f"Input buffer too small: got {len(data)} bytes, expected >= {expected_len}")

    src = memoryview(data)
    out = bytearray(expected_len)
    dst = memoryview(out)
    tile_stride = 64 * bpp
    row_stride = width * bpp

    for ty in range(tiles_y):
        y_base = ty * 8
        for tx in range(tiles_x):
            x_base = tx * 8
            tile_off = (ty * tiles_x + tx) * tile_stride
            for i in range(64):
                lx, ly = _MORTON_8X8_LUT[i]
                src_off = (y_base + ly) * row_stride + (x_base + lx) * bpp
                dst_off = tile_off + i * bpp
                dst[dst_off : dst_off + bpp] = src[src_off : src_off + bpp]

    return bytes(out)


def swizzle_texture_bytes(
    linear_data: bytes,
    width: int,
    height: int,
    bpp: int = 1,
    target_platform: Union[int, str, None] = None,
    mode: str = "auto",
) -> bytes:
    """High-level dispatcher for encoding linear texture bytes to target console layout."""
    m = (mode or "auto").strip().lower()
    if m == "none":
        return linear_data
    if m == "ps4" or (m == "auto" and is_ps_swizzle_platform(target_platform)):
        return swizzle_ps4_1d_thin(linear_data, width, height, bpp=bpp)
    return linear_data


def unswizzle_texture_bytes(
    raw_data: bytes,
    width: int,
    height: int,
    bpp: int = 1,
    target_platform: Union[int, str, None] = None,
    mode: str = "auto",
) -> bytes:
    """High-level dispatcher for decoding target console texture bytes to linear layout."""
    m = (mode or "auto").strip().lower()
    if m == "none":
        return raw_data
    if m == "ps4" or (m == "auto" and is_ps_swizzle_platform(target_platform)):
        return unswizzle_ps4_1d_thin(raw_data, width, height, bpp=bpp)
    return raw_data


def verify_roundtrip(raw_data: bytes, width: int, height: int, bpp: int = 1) -> dict:
    """Verify 100% SHA-256 invertibility: swizzle(unswizzle(raw)) == raw."""
    orig_sha = hashlib.sha256(raw_data).hexdigest()
    unswizzled = unswizzle_ps4_1d_thin(raw_data, width, height, bpp=bpp)
    reswizzled = swizzle_ps4_1d_thin(unswizzled, width, height, bpp=bpp)
    rt_sha = hashlib.sha256(reswizzled).hexdigest()
    return {
        "ok": orig_sha == rt_sha and len(raw_data) == len(reswizzled),
        "width": width,
        "height": height,
        "bpp": bpp,
        "bytes": len(raw_data),
        "orig_sha256": orig_sha,
        "roundtrip_sha256": rt_sha,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="PS4/PS5 Texture Swizzle Self-Test")
    ap.add_argument("raw_file", help="Path to raw texture bytes")
    ap.add_argument("--width", type=int, required=True)
    ap.add_argument("--height", type=int, required=True)
    ap.add_argument("--bpp", type=int, default=1, choices=[1, 2, 4])
    args = ap.parse_args()

    with open(args.raw_file, "rb") as f:
        raw = f.read()
    res = verify_roundtrip(raw, args.width, args.height, bpp=args.bpp)
    print(json.dumps(res, indent=2))
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
