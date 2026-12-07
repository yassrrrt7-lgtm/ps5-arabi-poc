"""Universal Modular Font & Format Factory."""

from .validator import ValidationError, ValidationReport, sha256_bytes, verify_magic, verify_round_trip, verify_size_ceiling, validate_patched
from .font_patcher import FontPatcher, FontPlugin, GlyphSpec

__all__ = [
    "ValidationError",
    "ValidationReport",
    "sha256_bytes",
    "verify_magic",
    "verify_round_trip",
    "verify_size_ceiling",
    "validate_patched",
    "FontPatcher",
    "FontPlugin",
    "GlyphSpec",
]
