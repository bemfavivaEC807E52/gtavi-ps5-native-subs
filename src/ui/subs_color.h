// subs_color.h - colour conversion for the two display formats.
//
// SDR: premultiplied RGBA8, R in the low byte, alpha in the top byte (the display buffers' RGBA8 layout,
//      menu_draw.h md_convert).
// HDR: packed 2:10:10:10 SMPTE ST 2084 (PQ) BT.2020 codes, R in bits 0-9, G 10-19, B 20-29, bits 30-31 left to the
//      frame; premultiplied in code space by an 8-bit alpha kept in a separate plane. sRGB 1.0 maps to the configured
//      paper white (default 203 cd/m2, ITU-R BT.2408 reference white).
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

namespace subs
{

// exact reference curves (double precision; tests and LUT construction)
double srgb_to_linear(double v);
double linear_to_srgb(double v);
double pq_encode(double nits);  // cd/m2 -> PQ signal [0, 1]
double pq_decode(double signal); // PQ signal [0, 1] -> cd/m2
// BT.709 primaries -> BT.2020 primaries, linear light (ITU-R BT.2087 matrix)
void bt709_to_bt2020(const double in[3], double out[3]);

// the tables the packer uses (built once per paper-white change; 9.2 KiB)
struct ColorLut
{
    float srgb_lin[256];   // 8-bit sRGB code -> linear [0, 1]
    uint16_t pq[4096];     // index round(sqrt(L) * 4095), L linear BT.2020 relative to paper white, clipped to 1
    uint16_t paper_white;  // cd/m2 the table was built for
    void build(uint16_t paper_white_nits);
};

// one premultiplied 16-bit canvas texel (0..65535) -> the display formats
inline uint32_t pack_sdr(const uint16_t c[4])
{
    const uint32_t r = ((uint32_t)c[0] * 255u + 32767u) / 65535u, g = ((uint32_t)c[1] * 255u + 32767u) / 65535u,
                   b = ((uint32_t)c[2] * 255u + 32767u) / 65535u, a = ((uint32_t)c[3] * 255u + 32767u) / 65535u;
    return r | (g << 8) | (b << 16) | (a << 24);
}
// HDR: returns the packed PQ texel (premultiplied by alpha, top two bits 0) and the 8-bit alpha in *a8
uint32_t pack_hdr(const ColorLut &lut, const uint16_t c[4], uint8_t *a8);

// a PQ 10-bit code -> cd/m2 (preview and tests)
inline double pq_code_to_nits(uint32_t code)
{
    return pq_decode((double)code / 1023.0);
}

} // namespace subs
