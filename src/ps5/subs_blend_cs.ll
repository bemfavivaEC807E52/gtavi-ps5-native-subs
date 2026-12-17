; subs_blend_cs.ll - the GPU blend kernel's entry (amdgpu_cs, gfx1030, wave32): one 64 KiB 64KB_R_X tile a workgroup.
;
; Hand-written LLVM IR instead of GLSL so the module needs no shader compiler: build_ps5.sh links it with
; subs_blend_math.ll, compiles it offline with llc (amdgcn-mesa-mesa3d, gfx1030) and embeds the .text bytes and
; COMPUTE_PGM_RSRC1 in a generated header (gtavi_blend_isa.h). subs_blend.comp is the same kernel in GLSL, kept as the
; readable specification and compiled to SPIR-V by the build as a syntax check only.
;
; Memory access: MUBUF raw buffer loads and stores through two buffer descriptors (V#), the form every shader proven
; on this console uses (ps5vk golden/c0 and the ps5vk pipelines run inside this game: buffer_load / buffer_store, no
; FLAT or GLOBAL instructions). The CPU builds both descriptors (gpu_blend.cpp gpu_buffer_desc) in the storage-buffer
; form ps5vk_draw.c writes: address, size in bytes, word 3 = 0x31016fac (raw, byte-addressed, range-checked). An
; access outside a descriptor's size is discarded by the hardware (a load returns 0), so no job can make the kernel
; touch memory outside the GPU block or outside one display buffer.
;
; Arguments (user SGPRs; the calling convention leaves s0:s1 to the driver, so the first inreg argument is s2):
;   s2..s5   V# of the GPU block (job tables, colour and alpha tiles)    COMPUTE_USER_DATA_2..5
;   s6..s9   V# of the destination (one display buffer, 510 tiles)      COMPUTE_USER_DATA_6..9
;   s10      byte offset of the job table in the GPU block              COMPUTE_USER_DATA_10
;   s11      the number of jobs                                         COMPUTE_USER_DATA_11
;   s12      the workgroup id X (TGID_X_EN, after the 12 user SGPRs)
;   v0       the thread id X (0..255; COMPUTE_NUM_THREAD_X = 256)
; Job record (gpu_blend.h GpuJob, 32 bytes): +0 tile byte offset in the destination, +4 opacity k (1..256), +8 colour
; tile offset in the GPU block, +12 alpha tile offset in the GPU block (HDR), +16 flags (bit 0 HDR), +20..31 reserved.
;
; Each thread blends 4 consecutive texels 16 times: texel i = it * 1024 + tid * 4, so a wave touches 512 contiguous
; bytes per access. Everything read from the GPU block is loaded with GLC | DLC (aux 5): the CPU rewrites the job
; tables and tiles between uses, and these loads bypass the per-CU and per-array caches. The barrier in front of the
; dispatch invalidates GLV and GL1 as well, and the completion packet after it writes back and invalidates GL2.
;
; SPDX-License-Identifier: GPL-3.0-or-later

target triple = "amdgcn-mesa-mesa3d"

declare i32 @g6_blend_sdr(i32, i32, i32)
declare i32 @g6_blend_hdr(i32, i32, i32, i32)

declare <4 x i32> @llvm.amdgcn.raw.buffer.load.v4i32(<4 x i32>, i32, i32, i32 immarg)
declare i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32>, i32, i32, i32 immarg)
declare void @llvm.amdgcn.raw.buffer.store.v4i32(<4 x i32>, <4 x i32>, i32, i32, i32 immarg)

define amdgpu_cs void @main(<4 x i32> inreg %blk, <4 x i32> inreg %dst, i32 inreg %joff, i32 inreg %njobs,
                            i32 inreg %tg, i32 %tid) #0 {
entry:
  %tg_ok = icmp ult i32 %tg, %njobs
  %tid_ok = icmp ult i32 %tid, 256
  %ok = and i1 %tg_ok, %tid_ok
  br i1 %ok, label %job, label %done

job:
  %jrec = shl i32 %tg, 5
  %jp = add i32 %joff, %jrec
  %j0 = call <4 x i32> @llvm.amdgcn.raw.buffer.load.v4i32(<4 x i32> %blk, i32 %jp, i32 0, i32 5)
  %jp16 = add i32 %jp, 16
  %flags = call i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32> %blk, i32 %jp16, i32 0, i32 5)
  %dst_off = extractelement <4 x i32> %j0, i32 0
  %k = extractelement <4 x i32> %j0, i32 1
  %col_off = extractelement <4 x i32> %j0, i32 2
  %al_off = extractelement <4 x i32> %j0, i32 3
  %tbytes = shl i32 %tid, 4
  %abytes = shl i32 %tid, 2
  %hdr_bit = and i32 %flags, 1
  %hdr = icmp ne i32 %hdr_bit, 0
  br i1 %hdr, label %hdr_loop, label %sdr_loop

sdr_loop:
  %si = phi i32 [ 0, %job ], [ %si_next, %sdr_loop ]
  %s_row = shl i32 %si, 12
  %s_off = add i32 %s_row, %tbytes
  %s_doff = add i32 %dst_off, %s_off
  %s_soff = add i32 %col_off, %s_off
  %s_dv = call <4 x i32> @llvm.amdgcn.raw.buffer.load.v4i32(<4 x i32> %dst, i32 %s_doff, i32 0, i32 0)
  %s_sv = call <4 x i32> @llvm.amdgcn.raw.buffer.load.v4i32(<4 x i32> %blk, i32 %s_soff, i32 0, i32 5)
  %s_d0 = extractelement <4 x i32> %s_dv, i32 0
  %s_d1 = extractelement <4 x i32> %s_dv, i32 1
  %s_d2 = extractelement <4 x i32> %s_dv, i32 2
  %s_d3 = extractelement <4 x i32> %s_dv, i32 3
  %s_s0 = extractelement <4 x i32> %s_sv, i32 0
  %s_s1 = extractelement <4 x i32> %s_sv, i32 1
  %s_s2 = extractelement <4 x i32> %s_sv, i32 2
  %s_s3 = extractelement <4 x i32> %s_sv, i32 3
  %s_o0 = call i32 @g6_blend_sdr(i32 %s_d0, i32 %s_s0, i32 %k)
  %s_o1 = call i32 @g6_blend_sdr(i32 %s_d1, i32 %s_s1, i32 %k)
  %s_o2 = call i32 @g6_blend_sdr(i32 %s_d2, i32 %s_s2, i32 %k)
  %s_o3 = call i32 @g6_blend_sdr(i32 %s_d3, i32 %s_s3, i32 %k)
  %s_v0 = insertelement <4 x i32> poison, i32 %s_o0, i32 0
  %s_v1 = insertelement <4 x i32> %s_v0, i32 %s_o1, i32 1
  %s_v2 = insertelement <4 x i32> %s_v1, i32 %s_o2, i32 2
  %s_v3 = insertelement <4 x i32> %s_v2, i32 %s_o3, i32 3
  call void @llvm.amdgcn.raw.buffer.store.v4i32(<4 x i32> %s_v3, <4 x i32> %dst, i32 %s_doff, i32 0, i32 0)
  %si_next = add i32 %si, 1
  %s_more = icmp ult i32 %si_next, 16
  br i1 %s_more, label %sdr_loop, label %done

hdr_loop:
  %hi = phi i32 [ 0, %job ], [ %hi_next, %hdr_loop ]
  %h_row = shl i32 %hi, 12
  %h_off = add i32 %h_row, %tbytes
  %h_arow = shl i32 %hi, 10
  %h_aoff = add i32 %h_arow, %abytes
  %h_doff = add i32 %dst_off, %h_off
  %h_soff = add i32 %col_off, %h_off
  %h_aoff2 = add i32 %al_off, %h_aoff
  %h_dv = call <4 x i32> @llvm.amdgcn.raw.buffer.load.v4i32(<4 x i32> %dst, i32 %h_doff, i32 0, i32 0)
  %h_sv = call <4 x i32> @llvm.amdgcn.raw.buffer.load.v4i32(<4 x i32> %blk, i32 %h_soff, i32 0, i32 5)
  %h_av = call i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32> %blk, i32 %h_aoff2, i32 0, i32 5)
  %h_d0 = extractelement <4 x i32> %h_dv, i32 0
  %h_d1 = extractelement <4 x i32> %h_dv, i32 1
  %h_d2 = extractelement <4 x i32> %h_dv, i32 2
  %h_d3 = extractelement <4 x i32> %h_dv, i32 3
  %h_s0 = extractelement <4 x i32> %h_sv, i32 0
  %h_s1 = extractelement <4 x i32> %h_sv, i32 1
  %h_s2 = extractelement <4 x i32> %h_sv, i32 2
  %h_s3 = extractelement <4 x i32> %h_sv, i32 3
  %h_a1 = lshr i32 %h_av, 8
  %h_a2 = lshr i32 %h_av, 16
  %h_a3 = lshr i32 %h_av, 24
  %h_o0 = call i32 @g6_blend_hdr(i32 %h_d0, i32 %h_s0, i32 %h_av, i32 %k)
  %h_o1 = call i32 @g6_blend_hdr(i32 %h_d1, i32 %h_s1, i32 %h_a1, i32 %k)
  %h_o2 = call i32 @g6_blend_hdr(i32 %h_d2, i32 %h_s2, i32 %h_a2, i32 %k)
  %h_o3 = call i32 @g6_blend_hdr(i32 %h_d3, i32 %h_s3, i32 %h_a3, i32 %k)
  %h_v0 = insertelement <4 x i32> poison, i32 %h_o0, i32 0
  %h_v1 = insertelement <4 x i32> %h_v0, i32 %h_o1, i32 1
  %h_v2 = insertelement <4 x i32> %h_v1, i32 %h_o2, i32 2
  %h_v3 = insertelement <4 x i32> %h_v2, i32 %h_o3, i32 3
  call void @llvm.amdgcn.raw.buffer.store.v4i32(<4 x i32> %h_v3, <4 x i32> %dst, i32 %h_doff, i32 0, i32 0)
  %hi_next = add i32 %hi, 1
  %h_more = icmp ult i32 %hi_next, 16
  br i1 %h_more, label %hdr_loop, label %done

done:
  ret void
}

; "amdgpu-ieee"="true": amdgpu_cs defaults to IEEE mode off and ordinary functions to on, and the inliner refuses to
; inline across different floating-point modes. The kernel does integer arithmetic only (blend_kernel.inc.sh fails the
; build on any floating-point instruction), so the mode has no effect on its results; the dispatch programs the
; COMPUTE_PGM_RSRC1 mode bits every shader proven on this console uses (blend_kernel.inc.sh).
attributes #0 = { nounwind "amdgpu-flat-work-group-size"="256,256" "amdgpu-ieee"="true" }
