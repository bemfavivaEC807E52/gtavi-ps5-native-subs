#!/bin/bash
# build_host.sh - build and run the host UI tests and the preview with the MSYS2 clang64 toolchain.
#
#   tests/ui/build_host.sh [out_dir]
#
# out_dir defaults to <scratch-dir>/gtavi-subs-ui. The flags match the PS5 build's target
# (-mavx2 -mfma as -march=znver2 implies) so the AVX2 blend is the one tested.
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
OUT="${1:-${SCRATCH:-$REPO/../ps5-veyra-study/scratch-tmp}/gtavi-subs-ui}"
CLANG_BIN="${CLANG_BIN:-$REPO/../ps5-veyra-study/tools/msys64/clang64/bin}"
MVFG_M3="${MVFG_M3:-$REPO/../ps5-veyra-study/ps5-mvfg/native/m3b3}"
FONT_DIR="${FONT_DIR:-$REPO/../ps5-veyra-study/Veyra-aux-v225/qml/Veyra/overlay/fonts}"
export PATH="$CLANG_BIN:$PATH"
mkdir -p "$OUT/obj"

CXX=clang++
FLAGS="-std=c++20 -O2 -mavx2 -mfma -Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti"
TFLAGS="-std=c++20 -O2 -mavx2 -mfma -Wall -Wextra -Wno-unused-parameter"

objs=()
for f in "$REPO"/src/ui/*.cpp; do
  o="$OUT/obj/$(basename "$f" .cpp).o"
  "$CXX" $FLAGS -Werror -c "$f" -o "$o"
  objs+=("$o")
done
"$CXX" $TFLAGS -Werror "$HERE/test_ui.cpp" "${objs[@]}" -static -o "$OUT/test_ui.exe"
"$CXX" $TFLAGS -Werror "$HERE/preview.cpp" "${objs[@]}" -static -o "$OUT/preview.exe"

echo "=== test_ui ==="
"$OUT/test_ui.exe" "$MVFG_M3"
echo "=== preview ==="
"$OUT/preview.exe" "$FONT_DIR/SourceHanSansSC-Medium.otf" "$FONT_DIR/RobotoCondensed-Medium.ttf" "$OUT"
