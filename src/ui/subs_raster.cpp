// subs_raster.cpp - draw list replay into a canvas strip, and canvas -> display-format tiles. See subs_draw.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <string.h>

#include "subs_draw.h"
#include "subs_math.h"

namespace subs
{

namespace
{

struct Ink
{
    float r, g, b; // 0..65535
};
inline Ink ink_of(Rgb c)
{
    return Ink{(float)c.r * 257.f, (float)c.g * 257.f, (float)c.b * 257.f};
}

inline void over(uint16_t *c, const Ink &k, float a)
{
    if (!(a > 0.0004f))
        return;
    if (a > 1.f)
        a = 1.f;
    const float t = 1.f - a;
    c[0] = (uint16_t)(k.r * a + (float)c[0] * t + 0.5f);
    c[1] = (uint16_t)(k.g * a + (float)c[1] * t + 0.5f);
    c[2] = (uint16_t)(k.b * a + (float)c[2] * t + 0.5f);
    c[3] = (uint16_t)(65535.f * a + (float)c[3] * t + 0.5f);
}

inline float sd_rrect(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    const float qx = m::fabs(px - cx) - (hw - r), qy = m::fabs(py - cy) - (hh - r);
    const float ox = m::maxf(qx, 0.f), oy = m::maxf(qy, 0.f);
    return m::sqrtf(ox * ox + oy * oy) + m::minf(m::maxf(qx, qy), 0.f) - r;
}

inline void clip_box(const Canvas &cv, float fx0, float fy0, float fx1, float fy1, int &x0, int &y0, int &x1, int &y1)
{
    x0 = (int)m::floor(fx0) - cv.x0 - 1, y0 = (int)m::floor(fy0) - cv.y0 - 1;
    x1 = (int)m::ceil(fx1) - cv.x0 + 1, y1 = (int)m::ceil(fy1) - cv.y0 + 1;
    x0 = m::maxi(x0, 0), y0 = m::maxi(y0, 0), x1 = m::mini(x1, cv.w), y1 = m::mini(y1, cv.h);
}

void draw_rrect(const DrawCmd &c, Canvas &cv)
{
    int x0, y0, x1, y1;
    clip_box(cv, c.x0, c.y0, c.x1, c.y1, x0, y0, x1, y1);
    if (x0 >= x1 || y0 >= y1)
        return;
    const float cx = (c.x0 + c.x1) * 0.5f, cy = (c.y0 + c.y1) * 0.5f;
    const float hw = (c.x1 - c.x0) * 0.5f, hh = (c.y1 - c.y0) * 0.5f;
    const float r = m::minf(c.radius, m::minf(hw, hh));
    const float sw = c.stroke_alpha > 0.f ? c.stroke_w : 0.f;
    const float margin = r + sw + 1.5f;
    const Ink fill = ink_of(c.color), stroke = ink_of(c.stroke);
    // interior: every pixel whose centre is margin px inside the rectangle has fill coverage 1, stroke coverage 0
    const float ix0 = c.x0 + margin, ix1 = c.x1 - margin, iy0 = c.y0 + margin, iy1 = c.y1 - margin;
    for (int y = y0; y < y1; y++)
    {
        const float py = (float)(y + cv.y0) + 0.5f;
        uint16_t *row = cv.px + (size_t)y * cv.w * 4u;
        const bool mid = py > iy0 && py < iy1;
        int sx0 = x1, sx1 = x1; // the interior span [sx0, sx1)
        if (mid && ix1 > ix0)
        {
            sx0 = m::maxi(x0, (int)m::ceil(ix0 - 0.5f) - cv.x0);
            sx1 = m::mini(x1, (int)m::floor(ix1 - 0.5f) - cv.x0 + 1);
            if (sx1 < sx0)
                sx0 = sx1 = x1;
        }
        for (int x = x0; x < x1; x++)
        {
            uint16_t *p = row + (size_t)x * 4u;
            if (x >= sx0 && x < sx1)
            {
                if (c.alpha > 0.f)
                    over(p, fill, c.alpha);
                continue;
            }
            const float px = (float)(x + cv.x0) + 0.5f;
            const float d = sd_rrect(px, py, cx, cy, hw, hh, r);
            if (d > 1.f)
                continue;
            const float fc = m::clamp01(0.5f - d);
            if (c.alpha > 0.f)
                over(p, fill, fc * c.alpha);
            if (sw > 0.f)
            {
                const float sc = fc - m::clamp01(0.5f - (d + sw));
                over(p, stroke, sc * c.stroke_alpha);
            }
        }
    }
}

inline float smooth01(float t)
{
    t = m::clamp01(t);
    return t * t * (3.f - 2.f * t);
}

void draw_veil(const DrawCmd &c, Canvas &cv)
{
    int x0, y0, x1, y1;
    clip_box(cv, c.x0, c.y0, c.x1, c.y1, x0, y0, x1, y1);
    if (x0 >= x1 || y0 >= y1 || c.x1 <= c.x0 || c.y1 <= c.y0)
        return;
    const Ink k = ink_of(c.color);
    const float w = c.x1 - c.x0, f = m::maxf(c.radius, 1.f);
    static const float T[4] = {0.f, 0.35f, 0.65f, 1.f};
    for (int y = y0; y < y1; y++)
    {
        const float py = (float)(y + cv.y0) + 0.5f;
        const float vf = smooth01((py - c.y0) / f) * smooth01((c.y1 - py) / f);
        if (vf <= 0.f)
            continue;
        uint16_t *row = cv.px + (size_t)y * cv.w * 4u;
        for (int x = x0; x < x1; x++)
        {
            const float px = (float)(x + cv.x0) + 0.5f;
            float t = m::clamp01((px - c.x0) / w);
            if (c.mirror)
                t = 1.f - t;
            int s = 0;
            while (s < 2 && t > T[s + 1])
                s++;
            const float u = (t - T[s]) / (T[s + 1] - T[s]);
            const float a = (c.stops[s] + (c.stops[s + 1] - c.stops[s]) * u) * vf * c.alpha;
            over(row + (size_t)x * 4u, k, a);
        }
    }
}

void draw_glyph(const DrawCmd &c, const GlyphCache &cache, Canvas &cv)
{
    const GlyphEntry *e = c.glyph;
    if (!e || !e->live)
        return;
    const uint32_t side = cache.cell_side(e);
    const uint8_t *pl = cache.plane(e, c.plane);
    const int gx = (int)c.x0 - cv.x0, gy = (int)c.y0 - cv.y0;
    const int i0 = m::maxi(0, -gx), j0 = m::maxi(0, -gy);
    const int i1 = m::mini((int)e->w, cv.w - gx), j1 = m::mini((int)e->h, cv.h - gy);
    if (i0 >= i1 || j0 >= j1)
        return;
    const Ink k = ink_of(c.color);
    const float s = c.alpha / 255.f;
    for (int j = j0; j < j1; j++)
    {
        const uint8_t *src = pl + (size_t)j * side;
        // the row start, then the column: gx may be negative (a glyph entering from the left), and i >= -gx keeps
        // every texel address inside the canvas (no pointer is ever formed before cv.px)
        uint16_t *row = cv.px + (size_t)(gy + j) * (size_t)cv.w * 4u;
        for (int i = i0; i < i1; i++)
            if (src[i])
                over(row + (size_t)(gx + i) * 4u, k, (float)src[i] * s);
    }
}

inline uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}
inline uint64_t fnv_f(uint64_t h, float v)
{
    const int32_t q = (int32_t)m::floor((double)v * 256.0 + 0.5); // 1/256 px or alpha steps
    return fnv(h, &q, 4);
}

} // namespace

uint64_t DrawList::hash(uint8_t zone) const
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < count; i++)
    {
        const DrawCmd &c = cmds[i];
        if (c.zone != zone)
            continue;
        const uint8_t head[4] = {(uint8_t)c.kind, c.zone, c.plane, c.mirror};
        h = fnv(h, head, 4);
        h = fnv_f(h, c.x0), h = fnv_f(h, c.y0), h = fnv_f(h, c.x1), h = fnv_f(h, c.y1);
        h = fnv(h, &c.color, 3), h = fnv(h, &c.stroke, 3);
        h = fnv_f(h, c.alpha * 4.f), h = fnv_f(h, c.stroke_alpha * 4.f), h = fnv_f(h, c.stroke_w),
        h = fnv_f(h, c.radius);
        for (int s = 0; s < 4; s++)
            h = fnv_f(h, c.stops[s] * 4.f);
        if (c.glyph)
        {
            const uint32_t key[3] = {c.glyph->cp, c.glyph->px, c.glyph->face};
            h = fnv(h, key, sizeof(key));
        }
    }
    return h;
}

bool DrawList::bounds(uint8_t zone, float &x0, float &y0, float &x1, float &y1) const
{
    bool any = false;
    for (uint32_t i = 0; i < count; i++)
    {
        const DrawCmd &c = cmds[i];
        if (c.zone != zone)
            continue;
        if (!any)
            x0 = c.x0, y0 = c.y0, x1 = c.x1, y1 = c.y1, any = true;
        else
            x0 = m::minf(x0, c.x0), y0 = m::minf(y0, c.y0), x1 = m::maxf(x1, c.x1), y1 = m::maxf(y1, c.y1);
    }
    return any;
}

void raster_zone(const DrawList &list, uint8_t zone, const GlyphCache &cache, Canvas &cv)
{
    const float cx0 = (float)cv.x0 - 2.f, cy0 = (float)cv.y0 - 2.f;
    const float cx1 = (float)(cv.x0 + cv.w) + 2.f, cy1 = (float)(cv.y0 + cv.h) + 2.f;
    for (uint32_t i = 0; i < list.count; i++)
    {
        const DrawCmd &c = list.cmds[i];
        if (c.zone != zone || c.x1 < cx0 || c.x0 > cx1 || c.y1 < cy0 || c.y0 > cy1)
            continue;
        switch (c.kind)
        {
        case Prim::RRect:
            draw_rrect(c, cv);
            break;
        case Prim::Veil:
            draw_veil(c, cv);
            break;
        case Prim::Glyph:
            draw_glyph(c, cache, cv);
            break;
        }
    }
}

uint32_t pack_tiles(const Canvas &cv, uint32_t tx0, uint32_t ty, uint32_t ntx, const ColorLut &lut, TileLayer &layer)
{
    uint32_t added = 0;
    for (uint32_t t = 0; t < ntx; t++)
    {
        const uint32_t cx = t * kTileDim;
        if ((int)(cx + kTileDim) > cv.w || cv.h < (int)kTileDim)
            break;
        bool any = false;
        for (uint32_t y = 0; y < kTileDim && !any; y++)
        {
            const uint16_t *p = cv.px + ((size_t)y * cv.w + cx) * 4u;
            for (uint32_t x = 0; x < kTileDim; x++)
                if (p[x * 4u + 3u] >= 129u) // rounds to a non-zero 8-bit alpha
                {
                    any = true;
                    break;
                }
        }
        if (!any)
            continue;
        if (layer.count >= layer.capacity || tx0 + t >= layer.grid_w || ty >= layer.grid_h)
        {
            layer.overflow++;
            continue;
        }
        const uint32_t slot = layer.count++;
        layer.tile_pos[slot] = (uint16_t)((ty << 8) | (tx0 + t));
        uint32_t *col = layer.tile_col(slot);
        uint8_t *alpha = layer.tile_alpha(slot);
        for (uint32_t y = 0; y < kTileDim; y++)
        {
            const uint16_t *p = cv.px + ((size_t)y * cv.w + cx) * 4u;
            const uint32_t dy = kSwizzle.dy[y];
            // run cache of the last converted texel; a flag, not a sentinel key (every 64-bit value is a valid
            // RGBA16 texel - all ones is opaque white)
            bool has_last = false;
            uint64_t last_key = 0;
            uint32_t last_col = 0;
            uint8_t last_a = 0;
            for (uint32_t x = 0; x < kTileDim; x++, p += 4)
            {
                const uint32_t idx = (kSwizzle.dx[x] ^ dy) >> 2;
                if (!layer.hdr)
                {
                    col[idx] = pack_sdr(p);
                    continue;
                }
                uint64_t key;
                memcpy(&key, p, 8);
                if (!has_last || key != last_key)
                {
                    has_last = true;
                    last_key = key;
                    last_col = pack_hdr(lut, p, &last_a);
                }
                col[idx] = last_col;
                if (alpha)
                    alpha[idx] = last_a;
            }
        }
        added++;
    }
    return added;
}

} // namespace subs
