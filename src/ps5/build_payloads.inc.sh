# build_payloads.inc.sh - builds the two PS5 payloads of gtavi-subs. Sourced by build_ps5.sh; defines one function:
#
#   build_payloads OUT MODULE_BIN
#     OUT         output directory: gtavi-subs.elf and gtavi-subs-auto.elf; intermediates in OUT/payloads-obj
#     MODULE_BIN  the linked in-game module (ps5-native-tool output), embedded into gtavi-subs.elf
#
# The caller has sourced the ps5-mvfg toolchain's env.sh (LLD, OBJCOPY, LLVM_BIN, PS5_CLANG) and exported REPO (this
# repository) and TC (the toolchain directory). MVFG_NATIVE_ONE may name ps5-mvfg's native/one directory (cave_layout.h);
# it defaults to $TC/../native/one.
#
# The transient stub (gtavi_threadblob.c) is compiled with the host clang for x86_64-unknown-none-elf, linked with
# gtavi_threadblob.ld and flattened to its .text bytes. The build fails unless:
#   - the object's relocations are all PC-relative (R_X86_64_PC32 / PLT32: calls inside the stub) and it has no
#     undefined symbols, and the linked stub has no relocations at all (the bytes run at any address);
#   - no instruction has a RIP-relative memory operand (the stub owns no data);
#   - gtavi_sf is at offset 0 and gtavi_thread at GTAVI_STUB_THREAD_OFF (0x400);
#   - the bytes hold exactly one GTAVI_HANDOFF_PLACEHOLDER (the value is read from gtavi_handoff.h);
#   - the stub fits the largest stretch of the .text padding the loader can use (STUB_MAX_BYTES).
# The stub bytes and MODULE_BIN are embedded with ld.lld -r -b binary (symbols _binary_gtavi_threadblob_bin_* and
# _binary_gtavi_subs_module_bin_*), and the payloads are built with the payload SDK's prospero-clang under
# -Wall -Wextra -Werror.
#
# SPDX-License-Identifier: GPL-3.0-or-later

# 0x8f69300 (CL_LO) .. 0x8f6a000 - CL_MARGIN: the padding below ps5-mvfg's reghook place, the only stretch this large
STUB_MAX_BYTES=3296

build_payloads() {
  local out="${1:-}" module="${2:-}"
  if [ -z "$out" ] || [ ! -f "$module" ]; then
    echo "build_payloads: usage: build_payloads OUT MODULE_BIN (MODULE_BIN must exist)" >&2
    return 1
  fi
  : "${REPO:?build_payloads: REPO is not set}" "${TC:?build_payloads: TC is not set}"
  local src="$REPO/src/ps5" obj="$out/payloads-obj"
  local bin="${LLVM_BIN:-$(dirname "$(command -v ld.lld)")}"
  local hcc="${PS5_CLANG:-$bin/clang}" lld="${LLD:-$bin/ld.lld}" objcopy="${OBJCOPY:-$bin/llvm-objcopy}"
  local readelf="$bin/llvm-readelf" objdump="$bin/llvm-objdump" nm="$bin/llvm-nm"
  local pcc="$TC/ps5-payload-sdk/bin/prospero-clang" one="${MVFG_NATIVE_ONE:-$TC/../native/one}"
  local f
  for f in "$hcc" "$lld" "$objcopy" "$readelf" "$objdump" "$nm" "$pcc" "$one/cave_layout.h" "$src/gtavi_handoff.h"; do
    if [ ! -e "$f" ]; then
      echo "build_payloads: missing $f" >&2
      return 1
    fi
  done
  if [ -z "${LLVM_CONFIG:-}" ] && [ -x /clang64/bin/llvm-config ]; then
    export LLVM_CONFIG=/clang64/bin/llvm-config
  fi
  mkdir -p "$out" "$obj" || return 1

  echo "=== payloads 1/4: the transient stub ==="
  "$hcc" --target=x86_64-unknown-none-elf -std=c11 -Oz -fPIC -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-jump-tables -mno-red-zone -mgeneral-regs-only -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -Wall -Wextra -Werror -I"$src" -c "$src/gtavi_threadblob.c" -o "$obj/gtavi_threadblob.o" || return 1
  "$lld" -m elf_x86_64 -T "$src/gtavi_threadblob.ld" --no-pie -e gtavi_sf \
    -o "$obj/gtavi_threadblob.elf" "$obj/gtavi_threadblob.o" || return 1
  "$objcopy" -O binary --only-section=.text "$obj/gtavi_threadblob.elf" "$obj/gtavi_threadblob.bin" || return 1

  local bad
  bad="$("$readelf" -r "$obj/gtavi_threadblob.o" | grep -E 'R_X86_64_' | grep -vE 'R_X86_64_(PC32|PLT32)[[:space:]]' || true)"
  if [ -n "$bad" ]; then
    printf 'build_payloads: FAIL: the stub object has non-PC-relative relocations:\n%s\n' "$bad" >&2
    return 1
  fi
  bad="$("$nm" -u "$obj/gtavi_threadblob.o")"
  if [ -n "$bad" ]; then
    printf 'build_payloads: FAIL: the stub has undefined symbols:\n%s\n' "$bad" >&2
    return 1
  fi
  if "$readelf" -r "$obj/gtavi_threadblob.elf" | grep -qE 'R_X86_64_'; then
    echo "build_payloads: FAIL: the linked stub has relocations" >&2
    return 1
  fi
  if "$objdump" -d "$obj/gtavi_threadblob.elf" | grep -q '(%rip)'; then
    echo "build_payloads: FAIL: the stub has RIP-relative operands" >&2
    return 1
  fi
  local sf th
  sf="$("$nm" "$obj/gtavi_threadblob.elf" | awk '$3 == "gtavi_sf" { print $1 }')"
  th="$("$nm" "$obj/gtavi_threadblob.elf" | awk '$3 == "gtavi_thread" { print $1 }')"
  if [ -z "$sf" ] || [ -z "$th" ] || [ $((16#$sf)) -ne 0 ] || [ $((16#$th)) -ne $((0x90)) ]; then
    echo "build_payloads: FAIL: entry points gtavi_sf=$sf gtavi_thread=$th (want 0 and 0x90)" >&2
    return 1
  fi
  local ph le nph size
  ph="$(sed -n 's/.*define GTAVI_HANDOFF_PLACEHOLDER UINT64_C(0x\([0-9a-fA-F]\{16\}\)).*/\1/p' "$src/gtavi_handoff.h")"
  if [ ${#ph} -ne 16 ]; then
    echo "build_payloads: FAIL: GTAVI_HANDOFF_PLACEHOLDER not found in gtavi_handoff.h" >&2
    return 1
  fi
  le="$(echo "$ph" | tr 'A-F' 'a-f' | sed 's/\(..\)/\1 /g' | awk '{ for (i = NF; i >= 1; i--) printf "%s%s", $i, (i > 1 ? " " : "") }')"
  nph="$(od -An -v -tx1 "$obj/gtavi_threadblob.bin" | tr -s ' \n' '\n\n' | grep -v '^$' |
    awk -v want="$le" 'BEGIN { n = split(want, w, " ") } { b[NR] = $1 }
      END { c = 0; for (i = 1; i + n - 1 <= NR; i++) { m = 1; for (j = 1; j <= n && m; j++) m = b[i + j - 1] == w[j]; c += m } print c }')"
  if [ "$nph" != 1 ]; then
    echo "build_payloads: FAIL: the stub holds the placeholder $nph times (need 1)" >&2
    return 1
  fi
  size="$(wc -c < "$obj/gtavi_threadblob.bin" | tr -d ' ')"
  if [ "$size" -le $((0x400)) ] || [ "$size" -gt "$STUB_MAX_BYTES" ]; then
    echo "build_payloads: FAIL: the stub is $size bytes (must be over 0x400 and at most $STUB_MAX_BYTES)" >&2
    return 1
  fi
  echo "stub: $size bytes (gtavi_sf +0x0, gtavi_thread +0x400; 1 placeholder; no relocations, no RIP-relative operands)"

  echo "=== payloads 2/4: embed the stub and the module ==="
  cp "$module" "$obj/gtavi_subs_module.bin" || return 1
  (cd "$obj" && "$lld" -m elf_x86_64 -r -b binary -o gtavi_subs_blobs.o gtavi_threadblob.bin gtavi_subs_module.bin) ||
    return 1

  echo "=== payloads 3/4: gtavi-subs.elf ==="
  "$pcc" -O2 -Wall -Wextra -Werror -I"$src" -I"$one" -c "$src/gtavi_subs_loader.c" -o "$obj/gtavi_subs_loader.o" ||
    return 1
  "$pcc" -O2 -Wall -Wextra -Werror "$obj/gtavi_subs_loader.o" "$obj/gtavi_subs_blobs.o" -o "$out/gtavi-subs.elf" ||
    return 1

  echo "=== payloads 4/4: gtavi-subs-auto.elf ==="
  "$pcc" -O2 -Wall -Wextra -Werror -I"$src" -c "$src/gtavi_subs_auto.c" -o "$obj/gtavi_subs_auto.o" || return 1
  "$pcc" -O2 -Wall -Wextra -Werror "$obj/gtavi_subs_auto.o" -o "$out/gtavi-subs-auto.elf" || return 1

  local p
  for p in "$obj/gtavi_threadblob.bin" "$obj/gtavi_subs_module.bin" "$out/gtavi-subs.elf" "$out/gtavi-subs-auto.elf"; do
    printf '%10s  %s  %s\n' "$(wc -c < "$p" | tr -d ' ')" "$(sha256sum "$p" | cut -d' ' -f1)" "$p"
  done
}
