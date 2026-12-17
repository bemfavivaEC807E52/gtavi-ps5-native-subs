// subs_draw.h - the draw list the layout produces and the canvas the rasterizer fills.
//
// Coordinates are target-screen pixels (float). Colours are straight-alpha sRGB; the canvas is premultiplied sRGB at
// 16 bits a channel (menu_draw.h's canvas), composited with "over". The rasterizer replays the list into one tile row
// (128 lines) of a zone at a time, so canvas memory is zone width x 128 x 8 bytes.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "subs_color.h"
#include "subs_glyph.h"
#include "subs_tile.h"

namespace subs
{

struct Rgb
{
    uint8_t r, g, b;
};
constexpr Rgb rgb_hex(uint32_t v)
{
    return Rgb{(uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
}

enum class Prim : uint8_t
{
    RRect, // rounded rectangle: fill and / or inner stroke
    Veil,  // a rectangle with an alpha ramp along x (4 stops) and feathered top / bottom edges
    Glyph, // one plane of an atlas cell
};

struct DrawCmd
{
    Prim kind;
    uint8_t zone;  // 0 left, 1 right
    uint8_t plane; // Glyph: 0 fill, 1 halo
    uint8_t mirror; // Veil: 1 = ramp runs right -> left
    float x0, y0, x1, y1; // bounds (RRect / Veil: the shape; Glyph: the cell's used part)
    Rgb color;            // fill / glyph colour
    Rgb stroke;           // RRect stroke colour
    float alpha;          // fill alpha (Veil: overall multiplier)
    float stroke_alpha;   // RRect
    float stroke_w;       // RRect, px (inner stroke)
    float radius;         // RRect corner radius; Veil: feather px
    float stops[4];       // Veil: alpha at t = 0, 0.35, 0.65, 1
    const GlyphEntry *glyph; // Glyph
};

struct DrawList
{
    static constexpr uint32_t kMaxCmds = 2048;
    DrawCmd cmds[kMaxCmds];
    uint32_t count = 0;
    uint32_t dropped = 0;

    void clear()
    {
        count = 0, dropped = 0;
    }
    DrawCmd *push()
    {
        if (count >= kMaxCmds)
        {
            dropped++;
            return nullptr;
        }
        DrawCmd *c = &cmds[count++];
        *c = DrawCmd{};
        return c;
    }
    // FNV-1a over the commands that matter for pixels (glyph pointers -> their keys): equal hash, equal picture
    uint64_t hash(uint8_t zone) const;
    // the union of a zone's command bounds (false when the zone draws nothing)
    bool bounds(uint8_t zone, float &x0, float &y0, float &x1, float &y1) const;
};

// premultiplied sRGB RGBA16 canvas positioned on the screen
struct Canvas
{
    uint16_t *px; // w * h * 4
    int x0, y0;   // screen position of texel (0, 0)
    int w, h;
    void clear()
    {
        for (size_t i = 0, n = (size_t)w * h * 4u; i < n; i++)
            px[i] = 0;
    }
};

// replay every command of one zone that touches the canvas
void raster_zone(const DrawList &list, uint8_t zone, const GlyphCache &cache, Canvas &cv);

// pack the canvas, which must cover ntx whole tiles starting at tile (tx0, ty), into the layer; tiles with no coverage
// are skipped. Returns the tiles appended.
uint32_t pack_tiles(const Canvas &cv, uint32_t tx0, uint32_t ty, uint32_t ntx, const ColorLut &lut, TileLayer &layer);

} // namespace subs
