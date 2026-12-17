; subs_blend_math.ll - the per-texel arithmetic of the GPU blend kernel, target independent.
;
; g6_blend_sdr / g6_blend_hdr are blend_tile_sdr_scalar / blend_tile_hdr_scalar (src/ui/subs_tile.cpp) for one texel:
;   SDR  d: frame RGBA8, s0: premultiplied RGBA8 layer texel, k: opacity 0..256
;          s = each byte (b * k) >> 8;  a = s >> 24;  ia = 256 - a - (a >> 7)
;          each byte min(255, ((d_b * ia) >> 8) + s_b);  s0 == 0 keeps d
;   HDR  d: frame 2:10:10:10, s: premultiplied PQ 10:10:10 layer texel, a0: the layer's alpha byte
;          a = (a0 * k) >> 8;  ia = 256 - a - (a >> 7)
;          each 10-bit channel min(1023, ((d_c * ia) >> 8) + ((s_c * k) >> 8));  bits 30..31 of d kept;  a0 == 0 keeps d
; The reference skips the scaling for k == 256; (x * 256) >> 8 == x, so scaling unconditionally gives the same result.
;
; The same file is linked into the GPU kernel (subs_blend_cs.ll, gfx1030) and compiled for the host, where
; tests/ps5/test_blend_math.cpp compares it with the reference functions over every alpha, k and channel case.
;
; SPDX-License-Identifier: GPL-3.0-or-later

define internal i32 @g6_field(i32 %x, i32 %sh, i32 %mask) alwaysinline {
  %a = lshr i32 %x, %sh
  %b = and i32 %a, %mask
  ret i32 %b
}

; ((field(x) * k) >> 8) << sh
define internal i32 @g6_scaled(i32 %x, i32 %sh, i32 %mask, i32 %k) alwaysinline {
  %f = call i32 @g6_field(i32 %x, i32 %sh, i32 %mask)
  %m = mul i32 %f, %k
  %q = lshr i32 %m, 8
  ret i32 %q
}

; min(max, ((field(d) * ia) >> 8) + sc) << sh
define internal i32 @g6_channel(i32 %d, i32 %sc, i32 %ia, i32 %sh, i32 %mask) alwaysinline {
  %dc = call i32 @g6_field(i32 %d, i32 %sh, i32 %mask)
  %m = mul i32 %dc, %ia
  %q = lshr i32 %m, 8
  %c = add i32 %q, %sc
  %lt = icmp ult i32 %c, %mask
  %cl = select i1 %lt, i32 %c, i32 %mask
  %r = shl i32 %cl, %sh
  ret i32 %r
}

define internal i32 @g6_inverse(i32 %a) alwaysinline {
  %a7 = lshr i32 %a, 7
  %x = sub i32 256, %a
  %ia = sub i32 %x, %a7
  ret i32 %ia
}

define i32 @g6_blend_sdr(i32 %d, i32 %s0, i32 %k) alwaysinline {
  %t0 = call i32 @g6_scaled(i32 %s0, i32 0, i32 255, i32 %k)
  %t1 = call i32 @g6_scaled(i32 %s0, i32 8, i32 255, i32 %k)
  %t2 = call i32 @g6_scaled(i32 %s0, i32 16, i32 255, i32 %k)
  %t3 = call i32 @g6_scaled(i32 %s0, i32 24, i32 255, i32 %k)
  %ia = call i32 @g6_inverse(i32 %t3)
  %c0 = call i32 @g6_channel(i32 %d, i32 %t0, i32 %ia, i32 0, i32 255)
  %c1 = call i32 @g6_channel(i32 %d, i32 %t1, i32 %ia, i32 8, i32 255)
  %c2 = call i32 @g6_channel(i32 %d, i32 %t2, i32 %ia, i32 16, i32 255)
  %c3 = call i32 @g6_channel(i32 %d, i32 %t3, i32 %ia, i32 24, i32 255)
  %o01 = or i32 %c0, %c1
  %o23 = or i32 %c2, %c3
  %o = or i32 %o01, %o23
  %z = icmp eq i32 %s0, 0
  %r = select i1 %z, i32 %d, i32 %o
  ret i32 %r
}

define i32 @g6_blend_hdr(i32 %d, i32 %s, i32 %a0, i32 %k) alwaysinline {
  %am = and i32 %a0, 255
  %as = mul i32 %am, %k
  %a = lshr i32 %as, 8
  %ia = call i32 @g6_inverse(i32 %a)
  %s0 = call i32 @g6_scaled(i32 %s, i32 0, i32 1023, i32 %k)
  %s1 = call i32 @g6_scaled(i32 %s, i32 10, i32 1023, i32 %k)
  %s2 = call i32 @g6_scaled(i32 %s, i32 20, i32 1023, i32 %k)
  %c0 = call i32 @g6_channel(i32 %d, i32 %s0, i32 %ia, i32 0, i32 1023)
  %c1 = call i32 @g6_channel(i32 %d, i32 %s1, i32 %ia, i32 10, i32 1023)
  %c2 = call i32 @g6_channel(i32 %d, i32 %s2, i32 %ia, i32 20, i32 1023)
  %top = and i32 %d, -1073741824
  %o01 = or i32 %c0, %c1
  %o2t = or i32 %c2, %top
  %o = or i32 %o01, %o2t
  %z = icmp eq i32 %am, 0
  %r = select i1 %z, i32 %d, i32 %o
  ret i32 %r
}
