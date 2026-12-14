"""Strict binary pre-flight validator for Universal Factory plugins."""

from __future__ import annotations

import hashlib
from dataclasses import dataclass, field
from typing import Any


class ValidationError(RuntimeError):
    """Raised when a strict binary pre-flight invariant fails."""


@dataclass
class ValidationReport:
    ok: bool
    sha256_before: str
    sha256_after: str
    orig_size: int
    final_size: int
    magic: str
    checks: dict[str, bool] = field(default_factory=dict)
    errors: list[str] = field(default_factory=list)


def sha256_bytes(data: bytes) -> str:
    """Return lowercase hex SHA-256 digest of *data*."""
    return hashlib.sha256(data).hexdigest()


def verify_magic(data: bytes, expected_magics: tuple[bytes, ...]) -> bool:
    """Return True if *data* starts with any of *expected_magics*."""
    return any(data.startswith(m) for m in expected_magics)


def verify_size_ceiling(
    final_size: int,
    orig_dst_size: int | None = None,
    *,
    in_place: bool = False,
) -> bool:
    """Verify output size: enforce ``final_size <= orig_dst_size`` only in ``in-place`` mode.

    In ``AFR`` and ``Additive-First`` paths, container growth is expected and allowed.
    """
    if final_size <= 0:
        return False
    if in_place and orig_dst_size is not None:
        return final_size <= orig_dst_size
    return True


def verify_round_trip(plugin: Any, orig_bytes: bytes) -> ValidationReport:
    """Enforce 100% Byte-Exact Round-Trip: unpack -> repack == orig_bytes (SHA-256)."""
    sha_before = sha256_bytes(orig_bytes)
    errors: list[str] = []
    checks: dict[str, bool] = {}

    magic_ok = verify_magic(orig_bytes, plugin.magic_headers)
    checks["magic_orig"] = magic_ok
    if not magic_ok:
        errors.append(f"Invalid magic header: {orig_bytes[:8]!r}")

    container = plugin.unpack(orig_bytes)
    repacked = plugin.repack(container)
    sha_after = sha256_bytes(repacked)

    rt_ok = sha_before == sha_after and len(repacked) == len(orig_bytes)
    checks["byte_exact_round_trip"] = rt_ok
    if not rt_ok:
        errors.append(
            f"Round-trip SHA-256 mismatch: {sha_before} ({len(orig_bytes)}B) != {sha_after} ({len(repacked)}B)"
        )

    struct_errors = plugin.validate_structure(repacked, orig_raw=orig_bytes)
    checks["structure_valid"] = len(struct_errors) == 0
    errors.extend(struct_errors)

    return ValidationReport(
        ok=len(errors) == 0,
        sha256_before=sha_before,
        sha256_after=sha_after,
        orig_size=len(orig_bytes),
        final_size=len(repacked),
        magic=orig_bytes[:4].hex(),
        checks=checks,
        errors=errors,
    )


def validate_patched(
    plugin: Any,
    orig_bytes: bytes,
    patched_bytes: bytes,
    orig_dst_size: int | None = None,
    mode: str = "additive",
    in_place: bool = False,
) -> ValidationReport:
    """Validate patched output against magic bytes, structural integrity, and optional in-place size ceiling."""
    ceiling = len(orig_bytes) if orig_dst_size is None else orig_dst_size
    is_in_place = in_place or mode.strip().lower().replace("_", "-") == "in-place"
    sha_before = sha256_bytes(orig_bytes)
    sha_after = sha256_bytes(patched_bytes)
    errors: list[str] = []
    checks: dict[str, bool] = {}

    magic_ok = verify_magic(patched_bytes, plugin.magic_headers)
    checks["magic_valid"] = magic_ok
    if not magic_ok:
        errors.append(f"Patched magic invalid: {patched_bytes[:8]!r}")

    size_ok = verify_size_ceiling(len(patched_bytes), ceiling, in_place=is_in_place)
    checks["size_ceiling"] = size_ok
    if not size_ok:
        if is_in_place:
            errors.append(f"Size ceiling exceeded (in-place): {len(patched_bytes)} > {ceiling}")
        else:
            errors.append(f"Invalid empty output size: {len(patched_bytes)}")

    struct_errors = plugin.validate_structure(patched_bytes, orig_raw=orig_bytes)
    checks["structure_valid"] = len(struct_errors) == 0
    errors.extend(struct_errors)

    return ValidationReport(
        ok=len(errors) == 0,
        sha256_before=sha_before,
        sha256_after=sha_after,
        orig_size=len(orig_bytes),
        final_size=len(patched_bytes),
        magic=patched_bytes[:4].hex(),
        checks=checks,
        errors=errors,
    )
