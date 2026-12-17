# blend_kernel.inc.sh - compiles the GPU blend kernel offline. Sourced by src/ps5/build_ps5.sh and
# tests/ps5/build_host.sh; defines one function:
#
#   build_blend_kernel OUT
#     Needs llvm-link, opt, llc, llvm-objcopy, llvm-nm, llvm-readelf (LLVM 18 or later with the AMDGPU target) and
#     glslangValidator + spirv-val on PATH. Writes OUT/gtavi_blend_isa.h (the ISA words and COMPUTE_PGM_RSRC1/2/3),
#     OUT/subs_blend.s (the listing) and OUT/subs_blend.spv (the GLSL specification, compiled as a check only).
#
# The build fails unless the kernel is exactly what gpu_blend.cpp programs for:
#   - one defined symbol, main, at .text offset 0, and no relocations;
#   - memory access through MUBUF buffer_load / buffer_store only (the form every shader proven on this console uses):
#     no FLAT / GLOBAL / SCRATCH instructions, no scalar memory loads (the scalar cache is not invalidated in front of
#     the dispatch), no LDS;
#   - no floating-point instructions, so COMPUTE_PGM_RSRC1's FLOAT_MODE / IEEE_MODE / DX10_CLAMP bits cannot change
#     a result;
#   - .AMDGPU.config with RSRC1 and RSRC2 (SCRATCH_EN 0, USER_SGPR 2: the first inreg argument is s2) and
#     COMPUTE_TMPRING_SIZE 0;
#   - wave32 (the dispatch sets CS_W32_EN) and at most 16 KiB of code including the s_code_end padding.
#
# The header's GTAVI_BLEND_RSRC1 is the mode word of the shaders proven on this console (ps5vk golden/c0 0x602c0001,
# the ps5vk pipelines inside this game 0x602c0003: WGP_MODE | MEM_ORDERED | DX10_CLAMP | FLOAT_MODE 0xc0, IEEE_MODE 0,
# FWD_PROGRESS 0) with LLVM's VGPR granule; LLVM's own word is kept as GTAVI_BLEND_RSRC1_LLVM for the log. The ISA is
# followed by s_code_end (0xbf9f0000) up to a 64-byte boundary and then 48 more, the GFX10 instruction-prefetch
# padding LLVM's code-object writer emits (the proven shaders end s_endpgm + 5 x s_code_end).
#
# SPDX-License-Identifier: GPL-3.0-or-later

build_blend_kernel() {
  local out="${1:-}"
  if [ -z "$out" ]; then
    echo "build_blend_kernel: usage: build_blend_kernel OUT" >&2
    return 1
  fi
  local src
  src="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
  local t
  for t in llvm-link opt llc llvm-objcopy llvm-nm llvm-readelf glslangValidator spirv-val od awk; do
    if ! command -v "$t" > /dev/null 2>&1; then
      echo "build_blend_kernel: $t not found" >&2
      return 1
    fi
  done
  mkdir -p "$out/kernel" || return 1
  local k="$out/kernel" target="-mtriple=amdgcn-mesa-mesa3d -mcpu=gfx1030"

  glslangValidator -V --target-env vulkan1.2 "$src/subs_blend.comp" -o "$out/subs_blend.spv" > "$k/glslang.log" 2>&1 ||
    { cat "$k/glslang.log" >&2; return 1; }
  spirv-val --target-env vulkan1.2 "$out/subs_blend.spv" || return 1

  llvm-link "$src/subs_blend_cs.ll" "$src/subs_blend_math.ll" -o "$k/linked.bc" || return 1
  # shellcheck disable=SC2086
  opt $target --internalize-public-api-list=main -passes='internalize,always-inline,globaldce,default<O2>' \
    "$k/linked.bc" -o "$k/opt.bc" || return 1
  # shellcheck disable=SC2086
  llc $target -O2 "$k/opt.bc" -o "$out/subs_blend.s" || return 1
  # shellcheck disable=SC2086
  llc $target -O2 -filetype=obj "$k/opt.bc" -o "$k/subs_blend.o" || return 1

  local syms
  syms="$(llvm-nm --defined-only "$k/subs_blend.o" | awk '{ print $1 " " $2 " " $3 }')"
  if [ "$syms" != "0000000000000000 T main" ]; then
    printf 'build_blend_kernel: FAIL: the kernel object must define only main at 0, it has:\n%s\n' "$syms" >&2
    return 1
  fi
  if llvm-readelf -r "$k/subs_blend.o" | grep -q 'R_AMDGPU_'; then
    echo "build_blend_kernel: FAIL: the kernel has relocations" >&2
    return 1
  fi
  local body
  body="$(grep -v '^[[:space:]]*;' "$out/subs_blend.s")"
  if echo "$body" | grep -qE '^[[:space:]]+(s_load_|s_buffer_load|scratch_|global_|ds_|flat_|image_|tbuffer_)'; then
    echo "build_blend_kernel: FAIL: the kernel uses scalar loads, scratch, global, flat, LDS or image memory" >&2
    return 1
  fi
  if ! echo "$body" | grep -qE '^[[:space:]]+buffer_load_' || ! echo "$body" | grep -qE '^[[:space:]]+buffer_store_'; then
    echo "build_blend_kernel: FAIL: the kernel has no MUBUF load or store" >&2
    return 1
  fi
  if echo "$body" | grep -qE '^[[:space:]]+v_[a-z0-9_]*(_f16|_f32|_f64|_bf16)([[:space:]_]|$)'; then
    echo "build_blend_kernel: FAIL: the kernel has floating-point instructions" >&2
    echo "$body" | grep -E '^[[:space:]]+v_[a-z0-9_]*(_f16|_f32|_f64|_bf16)([[:space:]_]|$)' | head -5 >&2
    return 1
  fi
  if ! echo "$body" | grep -qE '\.set \.Lmain\.private_seg_size, 0$' || ! echo "$body" | grep -q 'vcc_lo'; then
    echo "build_blend_kernel: FAIL: the kernel needs private memory or is not wave32" >&2
    return 1
  fi
  if ! echo "$body" | grep -q 's_endpgm'; then
    echo "build_blend_kernel: FAIL: no s_endpgm" >&2
    return 1
  fi

  llvm-objcopy -O binary --only-section=.text "$k/subs_blend.o" "$k/text.bin" || return 1
  llvm-objcopy --dump-section=.AMDGPU.config="$k/config.bin" "$k/subs_blend.o" "$k/scratch.o" || return 1
  local bytes
  bytes="$(wc -c < "$k/text.bin" | tr -d ' ')"
  if [ "$bytes" -eq 0 ] || [ $((bytes % 4)) -ne 0 ] || [ "$bytes" -gt 16384 ]; then
    echo "build_blend_kernel: FAIL: .text is $bytes bytes (must be 4..16384, a multiple of 4)" >&2
    return 1
  fi
  local cfg rsrc1 rsrc2 tmpring
  cfg="$(od -An -v -tu4 "$k/config.bin" | tr -s ' \n' '\n\n' | grep -v '^$' | paste -d' ' - -)"
  rsrc1="$(echo "$cfg" | awk '$1 == 47176 { print $2 }')"
  rsrc2="$(echo "$cfg" | awk '$1 == 47180 { print $2 }')"
  tmpring="$(echo "$cfg" | awk '$1 == 47200 { print $2 }')"
  if [ -z "$rsrc1" ] || [ -z "$rsrc2" ] || [ "${tmpring:-0}" != 0 ] || [ $((rsrc2 & 1)) -ne 0 ] ||
     [ $(((rsrc2 >> 1) & 31)) -ne 2 ]; then
    echo "build_blend_kernel: FAIL: .AMDGPU.config rsrc1=$rsrc1 rsrc2=$rsrc2 tmpring=$tmpring" >&2
    return 1
  fi
  local last
  last="$(od -An -v -tx4 -j $((bytes - 4)) "$k/text.bin" | tr -d ' \n')"
  if [ "$last" != "bf810000" ]; then
    echo "build_blend_kernel: FAIL: .text does not end with s_endpgm (last word $last)" >&2
    return 1
  fi
  local pad=$(( ((64 - bytes % 64) % 64) / 4 + 48 ))
  local words=$(( bytes / 4 + pad ))
  if [ $((words * 4)) -gt 16384 ]; then
    echo "build_blend_kernel: FAIL: $((words * 4)) bytes with the s_code_end padding" >&2
    return 1
  fi
  local rsrc1_hw=$(( 0x602C0000 | (rsrc1 & 0x3F) ))

  {
    echo "/* gtavi_blend_isa.h - generated by src/ps5/blend_kernel.inc.sh from subs_blend_cs.ll + subs_blend_math.ll"
    echo " * (llc $(llc --version | awk '/LLVM version/ { print $3 }'), amdgcn-mesa-mesa3d gfx1030, wave32). Do not edit. */"
    echo "#pragma once"
    echo "#include <stdint.h>"
    printf '#define GTAVI_BLEND_RSRC1 0x%08xu /* the proven mode bits with LLVM'"'"'s VGPR granule */\n' "$rsrc1_hw"
    printf '#define GTAVI_BLEND_RSRC1_LLVM 0x%08xu\n' "$rsrc1"
    printf '#define GTAVI_BLEND_RSRC2_LLVM 0x%08xu\n' "$rsrc2"
    echo "#define GTAVI_BLEND_RSRC3 0x00000000u"
    echo "#define GTAVI_BLEND_CODE_BYTES $bytes"
    echo "#define GTAVI_BLEND_ISA_WORDS ${words}u /* the code, then $pad x s_code_end */"
    echo "static const uint32_t gtavi_blend_isa[GTAVI_BLEND_ISA_WORDS] = {"
    od -An -v -tx4 "$k/text.bin" | awk '{ s = "   "; for (i = 1; i <= NF; i++) s = s " 0x" $i "u,"; print s }'
    awk -v n="$pad" 'BEGIN { s = "   "; for (i = 1; i <= n; i++) { s = s " 0xbf9f0000u,"; if (i % 8 == 0) { print s; s = "   " } } if (s != "   ") print s }'
    echo "};"
  } > "$out/gtavi_blend_isa.h" || return 1
  printf 'blend kernel: %s bytes of ISA + %s x s_code_end, RSRC1 0x%08x (LLVM 0x%08x), RSRC2 (LLVM) 0x%08x, %s\n' \
    "$bytes" "$pad" "$rsrc1_hw" "$rsrc1" "$rsrc2" \
    "$(echo "$body" | awk '/\.set \.Lmain\.num_vgpr/ { print $3 " VGPRs" }' | tr -d ',')"
}
