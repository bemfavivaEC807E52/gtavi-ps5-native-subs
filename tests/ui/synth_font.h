// synth_font.h - a deterministic GlyphSource for layout and cache tests (no font file).
//   CJK (subs::is_cjk): advance = px, ink box 0.06 px .. 0.94 px wide, 0.84 px above to 0.10 px below the baseline.
//   everything else:   advance = 0.55 px (space 0.30 px, no ink), ink box 0.05 .. 0.50 px, 0.70 px above the baseline.
//   cp 0xE000 is missing from every face. Coverage is a pattern of (cp, px, x, y) so cache aliasing shows up.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cmath>
#include <cstdint>

#include "../../src/ui/subs_glyph.h"
#include "../../src/ui/subs_text.h"

class SynthFont final : public subs::GlyphSource
{
  public:
    int faces = 2;
    mutable int rasterized = 0;

    static uint8_t pattern(uint32_t cp, int px, int x, int y)
    {
        return (uint8_t)((cp * 31u + (uint32_t)px * 5u + (uint32_t)x * 7u + (uint32_t)y * 3u) | 0x80u);
    }
    int face_count() const override
    {
        return faces;
    }
    bool has_glyph(int face, uint32_t cp) const override
    {
        return face >= 0 && face < faces && cp != 0xE000u;
    }
    bool metrics(int face, uint32_t cp, int px, subs::GlyphMetrics &out) const override
    {
        if (!has_glyph(face, cp))
            return false;
        const float p = (float)px;
        if (subs::is_cjk(cp))
        {
            out.advance = p;
            out.x0 = (int)std::lround(0.06f * p), out.x1 = (int)std::lround(0.94f * p);
            out.y0 = -(int)std::lround(0.84f * p), out.y1 = (int)std::lround(0.10f * p);
        }
        else if (subs::is_space(cp))
        {
            out.advance = 0.30f * p;
            out.x0 = out.x1 = out.y0 = out.y1 = 0;
        }
        else
        {
            out.advance = 0.55f * p;
            out.x0 = (int)std::lround(0.05f * p), out.x1 = (int)std::lround(0.50f * p);
            out.y0 = -(int)std::lround(0.70f * p), out.y1 = 0;
        }
        return true;
    }
    bool rasterize(int face, uint32_t cp, int px, uint8_t *dst, int stride, int w, int h) override
    {
        if (!has_glyph(face, cp))
            return false;
        rasterized++;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                dst[y * stride + x] = pattern(cp, px, x, y);
        return true;
    }
    float kern(int, uint32_t, uint32_t, int) const override
    {
        return 0.f;
    }
    void line_metrics(int, int px, float &ascent, float &descent) const override
    {
        ascent = 0.88f * (float)px, descent = 0.12f * (float)px;
    }
};
