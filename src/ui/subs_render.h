// subs_render.h - the renderer: SubFrameState -> two sparse tile layers (left zone, right zone) in the display format.
//
//   layout (subs_layout) -> draw list -> per 128 x 128 tile: raster into a 128 KiB canvas -> pack (subs_draw) -> layer
//
// Memory is one block the caller allocates at bring-up (required_bytes); nothing is allocated afterwards. A zone is not
// rendered again when the layer passed for it already holds exactly that content: the same draw-list hash, zone,
// format, surface grid and renderer configuration generation, all recorded in the layer itself
// (TileLayer::rendered_*). Output.changed[z] is then false and the layer is left untouched. Because the record lives in
// the layer, alternating double-buffered layer sets (S0, S1, S0, ...) is safe: each set is brought up to date on its
// own turn. set_config() and init() advance the generation, so every layer is rewritten once afterwards.
// A layer belongs to one Renderer.
//
// Threading: one thread calls render(); the layers it writes must not be read by the compositor at the same time
// (double-buffer them; the GPU path also fences them, docs/RENDER_ARCH.md section 4).
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../common/subs_format.h"
#include "subs_color.h"
#include "subs_draw.h"
#include "subs_glyph.h"
#include "subs_layout.h"
#include "subs_tile.h"

namespace subs
{

// storage of a layer of max_tiles tiles (64 KiB colour + 16 KiB alpha + position a tile)
size_t layer_bytes(uint32_t max_tiles);
bool layer_init(TileLayer &layer, void *mem, size_t bytes, uint32_t max_tiles, uint8_t zone);

class Renderer
{
  public:
    struct Output
    {
        bool changed[2];   // the zone's layer was rewritten
        uint32_t tiles[2]; // tiles in each layer after this call
        LayoutResult layout;
        uint32_t draw_cmds;
    };

    static size_t required_bytes(const SubsConfig &cfg);
    // width / height: the display buffer (3840 x 2160 for the GTA VI 4K output; any size works)
    bool init(void *mem, size_t bytes, const SubsConfig &cfg, GlyphSource *source, uint32_t width, uint32_t height);
    void set_config(const SubsConfig &cfg); // takes effect at the next render (forces a redraw)

    void render(const SubFrameState &st, const TextSource &text, uint32_t now_ms, bool hdr, TileLayer &left,
                TileLayer &right, Output &out);
    // contiguous pool convenience form
    void render(const SubFrameState &st, const char *pool, uint32_t pool_size, uint32_t now_ms, bool hdr,
                TileLayer &left, TileLayer &right, Output &out)
    {
        TextSource t;
        t.pool = pool, t.size = pool ? pool_size : 0;
        render(st, t, now_ms, hdr, left, right, out);
    }

    GlyphCache &cache()
    {
        return cache_;
    }
    const DrawList &draw_list() const
    {
        return *list_;
    }

  private:
    void render_zone(uint8_t zone, bool hdr, TileLayer &layer);

    SubsConfig cfg_ = {};
    GlyphCache cache_;
    ColorLut *lut_ = nullptr;
    DrawList *list_ = nullptr;
    uint16_t *canvas_ = nullptr; // 128 x 128 RGBA16
    void bump_gen();

    uint32_t width_ = 0, height_ = 0;
    uint32_t gen_ = 0; // configuration generation stamped into the layers rendered (TileLayer::rendered_gen)
    bool ready_ = false;
};

} // namespace subs
