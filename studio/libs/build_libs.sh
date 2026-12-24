#!/usr/bin/env bash
# Universal builder for PS5 Arabi Studio native helper libraries:
#   - libtfit.so  (TFIT v1 17-round white-box CBC decryption)
#   - liblzb16.so (Oodle LZB16 clean-room block decompression)
#   - libooz.so   (open-source zao/ooz Kraken/Mermaid/Selkie/Leviathan decompression)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="${1:-$SCRIPT_DIR}"
mkdir -p "$OUT_DIR"

CC="${CC:-gcc}"
CXX="${CXX:-g++}"

echo "[1/3] Building libtfit.so..."
"$CC" -O3 -shared -fPIC -Wall -Wextra -o "$OUT_DIR/libtfit.so" "$SCRIPT_DIR/libtfit.c"

echo "[2/3] Building liblzb16.so..."
"$CC" -O3 -shared -fPIC -Wall -Wextra -o "$OUT_DIR/liblzb16.so" "$SCRIPT_DIR/liblzb16.c"

if [[ "${SKIP_OOZ:-0}" != "1" ]]; then
  echo "[3/3] Building libooz.so from zao/ooz..."
  OOZ_DIR="${OOZ_SRC_DIR:-/tmp/ooz_build}"
  if [[ ! -f "$OOZ_DIR/kraken.cpp" ]]; then
    rm -rf "$OOZ_DIR"
    git clone --depth 1 https://github.com/zao/ooz.git "$OOZ_DIR"
  fi
  (
    cd "$OOZ_DIR"
    if [[ ! -f "simde/simde/x86/sse2.h" ]]; then
      git submodule update --init --depth 1
    fi
    "$CXX" -O3 -shared -fPIC -std=c++14 -I. -Isimde \
      -DBUILD_SHARED_LIBS=1 -DOOZ_DLL_EXPORT=1 \
      -o "$OUT_DIR/libooz.so" \
      kraken.cpp bitknit.cpp lzna.cpp compress.cpp compr_entropy.cpp compr_kraken.cpp \
      compr_leviathan.cpp compr_match_finder.cpp compr_mermaid.cpp \
      compr_multiarray.cpp compr_tans.cpp
  )
else
  echo "[3/3] Skipping libooz.so (SKIP_OOZ=1)."
fi

ls -lh "$OUT_DIR"/lib*.so
echo "DONE: Native libraries built in $OUT_DIR"
