#!/bin/bash
# build_host.sh - build and run the host tests of src/ps5 (subs.raw.bin reader, tracker policy, GPU blend path,
# module allocator) with
# the MSYS2 clang64 toolchain, against the real subs.raw.bin, font and console captures.
#
#   tests/ps5/build_host.sh [out_dir]
#
# out_dir defaults to <scratch-dir>/gtavi-subs-ps5/host. Inputs (override by environment):
#   SUBS_DB     subs.raw.bin                       (scratch-tmp/gtavi-subs-db/subs.raw.bin)
#   SUBS_FONT   the deployed font.otf              (scratch-tmp/gtavi-subs-db/font.otf)
#   MATCHES     matches.log of the Phase 2 import  (scratch-tmp/gtavi-subs-db/matches.log)
#   CAPTURES    Phase 2 and Phase 2B capture files (the recorded runs listed in docs/PS5_OFFSETS.md)
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
SCRATCH="${SCRATCH:-$REPO/../ps5-veyra-study/scratch-tmp}"
OUT="${1:-$SCRATCH/gtavi-subs-ps5/host}"
CLANG_BIN="${CLANG_BIN:-$REPO/../ps5-veyra-study/tools/msys64/clang64/bin}"
SUBS_DB="${SUBS_DB:-$SCRATCH/gtavi-subs-db/subs.raw.bin}"
SUBS_FONT="${SUBS_FONT:-$SCRATCH/gtavi-subs-db/font.otf}"
MATCHES="${MATCHES:-$SCRATCH/gtavi-subs-db/matches.log}"
P="$SCRATCH/gtavi-subs-probe"
CAPTURES="${CAPTURES:-$P/run-mBkZDWkF/runs/ps5_wave_probe-20261217-212629.txt
$SCRATCH/gtavi-subs-db/runs/ps5_wave_probe-20261217-213214.txt
$P/phase2b/run-y1k5Uwx4/runs/ps5_audible_probe-20261217-222013.txt
$P/phase2b/run-y1k5Uwx4/runs/ps5_audible_probe-20261217-222045.txt
$P/phase2b/run-k82PdxbG/runs/ps5_audible_probe-20261217-222152.txt
$P/phase2b/run-k82PdxbG/runs/ps5_audible_probe-20261217-222448.txt
$P/phase2b/run-k82PdxbG/runs/ps5_audible_probe-20261217-222723.txt}"
export PATH="$CLANG_BIN:$PATH"
mkdir -p "$OUT/obj"

CXX=clang++
FLAGS="-std=c++20 -O2 -mavx2 -mfma -Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti"
TFLAGS="-std=c++20 -O2 -mavx2 -mfma -Wall -Wextra -Wno-unused-parameter"

objs=()
for f in "$REPO"/src/ui/*.cpp "$REPO"/src/ps5/subs_db_reader.cpp "$REPO"/src/ps5/rage_tracker.cpp \
  "$REPO"/src/ps5/gpu_blend.cpp; do
  o="$OUT/obj/$(basename "$f" .cpp).o"
  "$CXX" $FLAGS -Werror -c "$f" -o "$o"
  objs+=("$o")
done
"$CXX" $TFLAGS -Werror "$HERE/test_db_reader.cpp" "${objs[@]}" -static -lpsapi -o "$OUT/test_db_reader.exe"

# the GPU blend kernel: compiled offline for gfx1030 (gtavi_blend_isa.h) and, for the arithmetic test, for the host
. "$REPO/src/ps5/blend_kernel.inc.sh"
build_blend_kernel "$OUT"
"$CXX" -O2 -Wall -Werror -Wno-override-module -x ir -c "$REPO/src/ps5/subs_blend_math.ll" -o "$OUT/obj/subs_blend_math.o"
"$CXX" $TFLAGS -Werror -I"$OUT" "$HERE/test_blend_math.cpp" "${objs[@]}" "$OUT/obj/subs_blend_math.o" -static \
  -o "$OUT/test_blend_math.exe"
# the in-game module's allocator (header-only, the same code the module compiles)
"$CXX" $TFLAGS -Werror "$HERE/test_module_heap.cpp" -static -o "$OUT/test_module_heap.exe"

echo "=== test_db_reader ==="
mapfile -t caps <<< "$CAPTURES"
"$OUT/test_db_reader.exe" "$SUBS_DB" "$SUBS_FONT" "$MATCHES" "${caps[@]}"
echo "=== test_blend_math ==="
"$OUT/test_blend_math.exe"
echo "=== test_module_heap ==="
"$OUT/test_module_heap.exe"
