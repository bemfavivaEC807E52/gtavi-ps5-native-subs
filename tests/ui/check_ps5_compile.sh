#!/bin/bash
# check_ps5_compile.sh - compile src/ui with the PS5 toolchain (prospero-clang18, the ps5-mvexport module flags) and
# list every external symbol the objects need: only libc memory / string functions are allowed (no libm, no OS calls).
#
# Run under the MSYS2 bash (Git Bash loses the exported toolchain variables):
#   <msys2>/usr/bin/bash.exe tests/ui/check_ps5_compile.sh [out_dir]
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
export PATH="/clang64/bin:/usr/bin:$PATH"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
OUT="${1:-${SCRATCH:-$REPO/../ps5-veyra-study/scratch-tmp}/gtavi-subs-ui/ps5-obj}"
TC="${PS5_TOOLCHAIN:-$REPO/../ps5-veyra-study/ps5-mvfg/toolchain}"
. "$TC/env.sh"
CC="$NAT/tooling/prospero-clang18"
mkdir -p "$OUT"
CFLAGS="-std=c++20 -O2 -march=znver2 -msse4.1 -mavx2 -mno-vzeroupper -fno-exceptions -fno-rtti -fPIC \
  -fvisibility=hidden -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -Werror"
echo "compiler: $(sh "$CC" --version | head -1)"
for f in "$REPO"/src/ui/*.cpp; do
  o="$OUT/$(basename "$f" .cpp).o"
  sh "$CC" $CFLAGS -c "$f" -o "$o"
  printf '  %-22s %8d bytes\n' "$(basename "$o")" "$(stat -c %s "$o")"
done
echo "C11 check of src/common/subs_format.h:"
printf '#include "subs_format.h"\nint subs_format_c11_probe(void){SubsConfig c; subs_config_defaults(&c); return c.font_px;}\n' \
  > "$OUT/format_c11.c"
sh "$CC" -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -I"$REPO/src/common" -c "$OUT/format_c11.c" -o "$OUT/format_c11.o"
echo "  format_c11.o ok"
echo "external symbols needed by src/ui (undefined in every src/ui object):"
llvm-nm --defined-only "$OUT"/subs_*.o | awk 'NF >= 3 {print $3}' | sort -u > "$OUT/defined.txt"
llvm-nm -u "$OUT"/subs_*.o | awk 'NF >= 2 {print $2}' | sort -u > "$OUT/undefined.txt"
comm -23 "$OUT/undefined.txt" "$OUT/defined.txt" > "$OUT/external.txt"
sed 's/^/  /' "$OUT/external.txt"
bad=$(grep -vE '^(memcpy|memset|memmove|memcmp|strlen|strcmp)$' "$OUT/external.txt" || true)
if [ -n "$bad" ]; then
  echo "FAIL: external symbols outside the allowed libc set: $bad"
  exit 1
fi
echo "OK: the only external references are libc memory / string functions (no libm, allocator, stdio, TLS or OS calls)"
