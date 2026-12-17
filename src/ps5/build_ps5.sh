#!/bin/bash
# build_ps5.sh - builds the PS5 side of gtavi-subs: the in-game module, gtavi-subs.elf (loader) and
# gtavi-subs-auto.elf (auto-launcher).
#
#   src/ps5/build_ps5.sh [out_dir]
#
# Run under the MSYS2 bash of the workspace (<msys2>/usr/bin/bash.exe), with the ps5-mvfg
# toolchain prepared (toolchain/setup.sh). out_dir defaults to <scratch-dir>/gtavi-subs-ps5;
# intermediates go to out_dir/obj. Steps:
#   1. the GPU blend kernel, compiled offline (blend_kernel.inc.sh -> obj/gtavi_blend_isa.h)
#   2. the module sources with prospero-clang18 (-Werror), the module link as ps5-mvexport does it (build_mvexport.sh:
#      lld -pie with ps5-pie.ld and the SDK stubs, then ps5-native-tool link)
#   3. the payloads with the embedded module (build_payloads.inc.sh)
# Nothing is sent to a console.
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
export PATH="/clang64/bin:/usr/bin:$PATH"
SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export REPO="$(cd "$SRC/../.." && pwd)"
export TC="${TC:-$REPO/../ps5-veyra-study/ps5-mvfg/toolchain}"
OUT="${1:-${SCRATCH:-$REPO/../ps5-veyra-study/scratch-tmp}/gtavi-subs-ps5}"
OBJ="$OUT/obj"
mkdir -p "$OBJ"
. "$TC/env.sh"
. "$SRC/blend_kernel.inc.sh"
. "$SRC/build_payloads.inc.sh"

CC="$NAT/tooling/prospero-clang18"
SDK="$PS5_PAYLOAD_SDK"
STUB_DIR="$SDK/target/lib"
for f in "$CC" "$TOOL" "$LLD" "$NAT/tooling/native/ps5-pie.ld" "$HERE_ORBIS/orbis-shims/ehframe.ld" "$SDK/target/lib/libc.a"; do
  if [ ! -e "$f" ]; then
    echo "build_ps5: missing $f" >&2
    exit 1
  fi
done

echo "=== 1/3 GPU blend kernel ==="
build_blend_kernel "$OBJ"

echo "=== 2/3 in-game module ==="
CXXFLAGS="-std=c++20 -O2 -march=znver2 -mavx2 -mfma -mno-vzeroupper -fPIC -fvisibility=hidden -ffunction-sections \
  -fdata-sections -fno-exceptions -fno-rtti -DGTAVI_PS5=1 -Wall -Wextra -Wno-unused-parameter -Werror -I$OBJ"
objs=()
for f in "$REPO"/src/ui/*.cpp "$SRC/subs_db_reader.cpp" "$SRC/rage_tracker.cpp" "$SRC/gpu_blend.cpp" \
  "$SRC/gtavi_subs_mod.cpp"; do
  o="$OBJ/$(basename "$f" .cpp).o"
  # shellcheck disable=SC2086
  sh "$CC" $CXXFLAGS -c "$f" -o "$o"
  objs+=("$o")
done
STUBS=$(find "$STUB_DIR" -maxdepth 1 -name '*.so' ! -name 'libScePosixForWebKit.so' ! -name 'libSceGLSlimVSH.so' | sort)
# shellcheck disable=SC2086
"$LLD" -m elf_x86_64 -pie ${LLD_EXTRA:-} -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
  -T "$NAT/tooling/native/ps5-pie.ld" -T "$HERE_ORBIS/orbis-shims/ehframe.ld" --eh-frame-hdr \
  --version-script "$SRC/gtavi_subs_mod.map" -e module_start --no-dynamic-linker --gc-sections \
  -o "$OBJ/gtavi_subs_module.elf" "${objs[@]}" \
  --as-needed $STUBS -L "$SDK/target/lib" "$SDK/target/lib/libc.a" -lpthread
# the module must not depend on TLS (pthread keys fault for module threads in this process) or on the game's malloc
if llvm-nm -u "$OBJ/gtavi_subs_module.elf" | grep -qE '__emutls_get_address|__tls_get_addr'; then
  echo "build_ps5: FAIL: the module uses thread-local storage" >&2
  exit 1
fi
"$TOOL" link --in "$OBJ/gtavi_subs_module.elf" --out "$OBJ/gtavi_subs_module.bin" --stub-dir "$STUB_DIR" \
  --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name "gtavi_subs.prx"
echo "module imports:"
llvm-nm -u "$OBJ/gtavi_subs_module.elf" | awk '{ print "  " $2 }' | sort | tr '\n' ' '
echo

echo "=== 3/3 payloads ==="
build_payloads "$OUT" "$OBJ/gtavi_subs_module.bin"
ls -l "$OUT/gtavi-subs.elf" "$OUT/gtavi-subs-auto.elf"
echo "build_ps5: OK"
