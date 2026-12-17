#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
study="$root/../../ps5-veyra-study"
sdk=${1:-${PS5_PAYLOAD_SDK:-$study/ps5-mvfg/toolchain/ps5-payload-sdk}}
out=${2:-${WAVE_PROBE_OUT:-$study/scratch-tmp/gtavi-subs-probe}}
windows=${WAVE_PROBE_WINDOWS:-8}
kind=${3:-wave}
case "$kind" in
    wave) flags=() ;;
    audible) flags=(-DG6_AUDIBLE=1) ;;
    *) echo "Expected wave or audible" >&2; exit 1 ;;
esac
if [[ ! $windows =~ ^[1-9][0-9]{0,2}$ ]] || (( windows > 120 )); then
    echo 'WAVE_PROBE_WINDOWS must be an integer in [1, 120].' >&2
    exit 1
fi
if command -v cygpath >/dev/null; then
    export PATH="/clang64/bin:/usr/bin:$PATH"
    export LLVM_CONFIG=${LLVM_CONFIG:-/clang64/bin/llvm-config}
    sdk=$(cygpath -u "$sdk")
    out=$(cygpath -u "$out")
fi
sdk=$(cd "$sdk" && pwd)
mkdir -p "$out"
dir=$(mktemp -d "$(cd "$out" && pwd)/run-XXXXXXXX")
export TMPDIR="$dir" TEMP="$dir" TMP="$dir"
cd "$dir"
"$sdk/bin/prospero-clang" -std=gnu11 -O2 -Wall -Wextra -Werror -Wformat=2 \
    "${flags[@]}" -DWAVE_PROBE_WINDOWS="$windows" -c "$root/ps5_wave_probe.c" -o wave.o
llvm-nm -u wave.o > imports.txt
if grep -E 'ptrace|copyin|mdbg_set|kernel_set|kill|kern_write' imports.txt; then
    echo 'Unexpected memory or process control import.' >&2
    exit 1
fi
grep -w mdbg_copyout imports.txt
elf="$dir/ps5_${kind}_probe.elf"
"$sdk/bin/prospero-clang" wave.o -o "$elf"
llvm-readelf -h -l -n "$elf" > elf.txt
wc -c "$elf"
echo "WAVE_PROBE_WINDOWS=$windows"
sha256sum "$elf" "$root/ps5_wave_probe.c"
if [[ $kind == audible ]]; then sha256sum "$root/audible.inc"; fi
if command -v cygpath >/dev/null; then
    elf=$(cygpath -w "$elf")
fi
echo "ELF=$elf"
