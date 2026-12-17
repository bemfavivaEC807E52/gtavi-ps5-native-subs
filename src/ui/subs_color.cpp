// subs_color.cpp - see subs_color.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_color.h"

#include "subs_math.h"

namespace subs
{

namespace
{
// SMPTE ST 2084 constants
constexpr double kM1 = 2610.0 / 16384.0;         // 0.1593017578125
constexpr double kM2 = 2523.0 / 4096.0 * 128.0;  // 78.84375
constexpr double kC1 = 3424.0 / 4096.0;          // 0.8359375
constexpr double kC2 = 2413.0 / 4096.0 * 32.0;   // 18.8515625
constexpr double kC3 = 2392.0 / 4096.0 * 32.0;   // 18.6875
} // namespace

double srgb_to_linear(double v)
{
    return v <= 0.04045 ? v / 12.92 : m::pow((v + 0.055) / 1.055, 2.4);
}

double linear_to_srgb(double v)
{
    if (v <= 0.0)
        return 0.0;
    if (v >= 1.0)
        return 1.0;
    return v <= 0.0031308 ? v * 12.92 : 1.055 * m::pow(v, 1.0 / 2.4) - 0.055;
}

double pq_encode(double nits)
{
    const double y = nits <= 0.0 ? 0.0 : nits >= 10000.0 ? 1.0 : nits / 10000.0;
    const double yp = m::pow(y, kM1);
    return m::pow((kC1 + kC2 * yp) / (1.0 + kC3 * yp), kM2);
}

double pq_decode(double signal)
{
    const double e = signal <= 0.0 ? 0.0 : signal >= 1.0 ? 1.0 : signal;
    const double ep = m::pow(e, 1.0 / kM2);
    const double num = ep - kC1;
    const double den = kC2 - kC3 * ep;
    if (num <= 0.0)
        return 0.0;
    return 10000.0 * m::pow(num / den, 1.0 / kM1);
}

void bt709_to_bt2020(const double in[3], double out[3])
{
    out[0] = 0.627403895934699 * in[0] + 0.329283038377884 * in[1] + 0.043313065687417 * in[2];
    out[1] = 0.069097289358232 * in[0] + 0.919540395075459 * in[1] + 0.011362315566309 * in[2];
    out[2] = 0.016391438875150 * in[0] + 0.088013307877226 * in[1] + 0.895595253247624 * in[2];
}

void ColorLut::build(uint16_t paper_white_nits)
{
    paper_white = paper_white_nits;
    for (int c = 0; c < 256; c++)
        srgb_lin[c] = (float)srgb_to_linear((double)c / 255.0);
    for (int i = 0; i < 4096; i++)
    {
        const double s = (double)i / 4095.0;
        const double code = pq_encode(s * s * (double)paper_white_nits) * 1023.0;
        pq[i] = (uint16_t)m::floor(code + 0.5);
    }
}

uint32_t pack_hdr(const ColorLut &lut, const uint16_t c[4], uint8_t *a8)
{
    const uint32_t a = ((uint32_t)c[3] * 255u + 32767u) / 65535u;
    *a8 = (uint8_t)a;
    if (a == 0u)
        return 0u;
    // unpremultiply -> sRGB code -> linear -> BT.2020 -> PQ code, premultiplied again (menu_draw.h md_convert)
    const float inv = 255.f / (float)c[3];
    float lin[3];
    for (int k = 0; k < 3; k++)
    {
        int code = (int)((float)c[k] * inv + 0.5f);
        lin[k] = lut.srgb_lin[code < 0 ? 0 : code > 255 ? 255 : code];
    }
    const float l2020[3] = {0.6274039f * lin[0] + 0.3292830f * lin[1] + 0.0433131f * lin[2],
                            0.0690973f * lin[0] + 0.9195404f * lin[1] + 0.0113623f * lin[2],
                            0.0163914f * lin[0] + 0.0880133f * lin[1] + 0.8955953f * lin[2]};
    uint32_t pq[3];
    for (int k = 0; k < 3; k++)
    {
        const int i = (int)(m::sqrtf(m::clamp01(l2020[k])) * 4095.f + 0.5f);
        pq[k] = ((uint32_t)lut.pq[i > 4095 ? 4095 : i] * a + 127u) / 255u;
    }
    return pq[0] | (pq[1] << 10) | (pq[2] << 20);
}

} // namespace subs
