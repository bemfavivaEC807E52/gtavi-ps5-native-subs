// subs_render.cpp - see subs_render.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_render.h"

#include <new>
#include <string.h>

#include "subs_math.h"

namespace subs
{

namespace
{
inline size_t align64(size_t v)
{
    return (v + 63u) & ~(size_t)63u;
}
inline uint8_t *align_ptr(void *p)
{
    return (uint8_t *)(((uintptr_t)p + 63u) & ~(uintptr_t)63u);
}
uint32_t atlas_bytes_of(const SubsConfig &cfg)
{
    uint32_t kib = cfg.glyph_cache_kib < 512u ? 512u : cfg.glyph_cache_kib > 4096u ? 4096u : cfg.glyph_cache_kib;
    return (kib * 1024u) / GlyphCache::kPageBytes * GlyphCache::kPageBytes;
}
constexpr size_t kCanvasBytes = (size_t)kTileTexels * 8u;
} // namespace

size_t layer_bytes(uint32_t max_tiles)
{
    return align64((size_t)max_tiles * kTileBytes) + align64((size_t)max_tiles * kTileTexels) +
           align64((size_t)max_tiles * 2u) + 64u;
}

bool layer_init(TileLayer &layer, void *mem, size_t bytes, uint32_t max_tiles, uint8_t zone)
{
    if (!mem || max_tiles == 0 || max_tiles > 0xFFFFu || bytes < layer_bytes(max_tiles))
        return false;
    uint8_t *p = align_ptr(mem);
    layer.col = (uint32_t *)p, p += align64((size_t)max_tiles * kTileBytes);
    layer.alpha = p, p += align64((size_t)max_tiles * kTileTexels);
    layer.tile_pos = (uint16_t *)p;
    layer.capacity = (uint16_t)max_tiles;
    layer.count = 0, layer.overflow = 0, layer.opacity_q8 = 256, layer.hdr = 0, layer.zone = zone;
    layer.grid_w = layer.grid_h = 0;
    layer.rendered_hash = 0, layer.rendered_gen = 0, layer.rendered_zone = 0xFFu;
    return true;
}

size_t Renderer::required_bytes(const SubsConfig &cfg)
{
    return align64(GlyphCache::required_bytes(atlas_bytes_of(cfg))) + align64(sizeof(ColorLut)) +
           align64(sizeof(DrawList)) + align64(kCanvasBytes) + 64u;
}

bool Renderer::init(void *mem, size_t bytes, const SubsConfig &cfg, GlyphSource *source, uint32_t width,
                    uint32_t height)
{
    ready_ = false;
    if (!mem || !source || bytes < required_bytes(cfg) || width == 0 || height == 0 ||
        tile_grid_w(width) > 255u || tile_grid_h(height) > 255u)
        return false;
    uint8_t *p = align_ptr(mem);
    const size_t cache_bytes = GlyphCache::required_bytes(atlas_bytes_of(cfg));
    if (!cache_.init(p, cache_bytes, atlas_bytes_of(cfg), source))
        return false;
    p += align64(cache_bytes);
    lut_ = (ColorLut *)p, p += align64(sizeof(ColorLut));
    list_ = new (p) DrawList(), p += align64(sizeof(DrawList));
    canvas_ = (uint16_t *)p;
    width_ = width, height_ = height;
    cfg_ = cfg;
    lut_->build(cfg.paper_white_nits);
    bump_gen();
    ready_ = true;
    return true;
}

void Renderer::bump_gen()
{
    // never 0 (the "no content" value of TileLayer::rendered_gen); a re-init also bumps, so layers rendered before it
    // are rewritten
    if (++gen_ == 0u)
        gen_ = 1u;
}

void Renderer::set_config(const SubsConfig &cfg)
{
    if (cfg.paper_white_nits != cfg_.paper_white_nits && lut_)
        lut_->build(cfg.paper_white_nits);
    cfg_ = cfg;
    bump_gen(); // every layer's content is now stale: redraw both zones of every layer set
}

void Renderer::render_zone(uint8_t zone, bool hdr, TileLayer &layer)
{
    layer.reset(hdr, tile_grid_w(width_), tile_grid_h(height_));
    float x0, y0, x1, y1;
    if (!list_->bounds(zone, x0, y0, x1, y1))
        return;
    const int gw = (int)layer.grid_w, gh = (int)layer.grid_h;
    const int tx0 = m::maxi(0, (int)m::floor(x0 / 128.f) - 0), ty0 = m::maxi(0, (int)m::floor(y0 / 128.f));
    const int tx1 = m::mini(gw - 1, (int)m::floor((x1 + 1.f) / 128.f)), ty1 = m::mini(gh - 1, (int)m::floor((y1 + 1.f) / 128.f));
    Canvas cv{canvas_, 0, 0, (int)kTileDim, (int)kTileDim};
    for (int ty = ty0; ty <= ty1; ty++)
        for (int tx = tx0; tx <= tx1; tx++)
        {
            cv.x0 = tx * (int)kTileDim, cv.y0 = ty * (int)kTileDim;
            cv.clear();
            raster_zone(*list_, zone, cache_, cv);
            pack_tiles(cv, (uint32_t)tx, (uint32_t)ty, 1u, *lut_, layer);
        }
}

void Renderer::render(const SubFrameState &st, const TextSource &text, uint32_t now_ms, bool hdr, TileLayer &left,
                      TileLayer &right, Output &out)
{
    out = Output{};
    if (!ready_)
        return;
    build_layout(st, text, cfg_, now_ms, width_, height_, cache_, *list_, out.layout);
    out.draw_cmds = list_->count;
    TileLayer *layers[2] = {&left, &right};
    for (uint8_t z = 0; z < 2; z++)
    {
        const uint64_t h = list_->hash(z);
        TileLayer &L = *layers[z];
        // skip only when this very layer already holds this content in this format (a double-buffered set's other
        // layer may hold an older frame or nothing)
        if (L.rendered_gen == gen_ && L.rendered_hash == h && L.rendered_zone == z && L.hdr == (hdr ? 1u : 0u) &&
            L.grid_w == tile_grid_w(width_) && L.grid_h == tile_grid_h(height_))
        {
            out.tiles[z] = L.count;
            continue;
        }
        render_zone(z, hdr, L); // resets the layer (rendered_gen = 0) and rewrites it
        L.rendered_hash = h, L.rendered_gen = gen_, L.rendered_zone = z;
        out.changed[z] = true;
        out.tiles[z] = L.count;
    }
}

} // namespace subs
