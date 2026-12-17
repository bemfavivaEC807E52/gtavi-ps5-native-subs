// subs_glyph.h - glyph source interface and the LRU glyph atlas.
//
// The atlas is a fixed budget (SubsConfig.glyph_cache_kib, default 1.5 MiB) carved into 64 KiB pages. A page serves one
// cell size class (24 / 32 / 48 / 64 / 96 / 128 px square); a cell holds two 8-bit planes of a glyph: its coverage
// (fill) and its coverage dilated by the halo radius (outline / shadow). Glyphs are rasterized on first use only: no
// pre-baked CJK bitmaps exist anywhere. A miss takes a free cell of the class, else a free page, else evicts the class's
// least-recently-used cell, else steals the least-recently-used page of another class. Entries used in the current
// frame (tick) are never evicted, so every glyph a draw list references stays valid until the frame is rasterized.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace subs
{

struct GlyphMetrics
{
    float advance;      // pen advance, px
    int x0, y0, x1, y1; // ink box relative to the pen on the baseline (y down: y0 < 0 above the baseline)
};

// what the cache rasterizes from (subs_font_stb.h: stb_truetype over a font file in memory; tests: a synthetic face)
class GlyphSource
{
  public:
    virtual int face_count() const = 0;
    virtual bool has_glyph(int face, uint32_t cp) const = 0;
    virtual bool metrics(int face, uint32_t cp, int px, GlyphMetrics &out) const = 0;
    // the ink box (w = x1 - x0, h = y1 - y0) as 8-bit coverage into dst (stride bytes a row)
    virtual bool rasterize(int face, uint32_t cp, int px, uint8_t *dst, int stride, int w, int h) = 0;
    virtual float kern(int face, uint32_t a, uint32_t b, int px) const = 0;
    virtual void line_metrics(int face, int px, float &ascent, float &descent) const = 0; // ascent > 0, descent > 0

  protected:
    ~GlyphSource() = default; // never deleted through the interface: no deleting destructor, no operator delete
};

struct GlyphEntry
{
    uint32_t cp;
    uint16_t px;
    uint8_t face;
    uint8_t live;     // 1: holds a glyph
    int16_t ox, oy;   // the cell's top-left relative to the pen on the baseline
    uint16_t w, h;    // used part of the cell (ink box + 2 * pad)
    float advance;
    uint32_t last_tick;
    uint16_t page, slot;
};

struct GlyphCacheStats
{
    uint64_t hits, misses, evictions, page_steals, failures;
    uint32_t pages_total, pages_used, cells_live;
};

class GlyphCache
{
  public:
    static constexpr uint32_t kPageBytes = 65536u;
    static constexpr uint32_t kClasses = 6u;
    static constexpr uint32_t kMaxSlots = 56u; // 65536 / (24 * 24 * 2)
    static constexpr uint16_t kClassSide[kClasses] = {24, 32, 48, 64, 96, 128};

    // bytes init() needs for an atlas of atlas_bytes (rounded down to whole pages)
    static size_t required_bytes(uint32_t atlas_bytes);
    bool init(void *mem, size_t bytes, uint32_t atlas_bytes, GlyphSource *source);

    void begin_frame()
    {
        tick_++;
    }
    // the glyph at px (rasterized on a miss); nullptr when the face has no glyph or the atlas cannot take it
    const GlyphEntry *get(int face, uint32_t cp, int px);
    // metrics only (no rasterization)
    bool metrics(int face, uint32_t cp, int px, GlyphMetrics &out) const
    {
        return source_->metrics(face, cp, px, out);
    }
    // plane 0: fill coverage, plane 1: halo coverage; row stride = cell_side(e)
    const uint8_t *plane(const GlyphEntry *e, int which) const;
    uint32_t cell_side(const GlyphEntry *e) const;
    GlyphSource *source() const
    {
        return source_;
    }
    GlyphCacheStats stats() const;
    // the halo radius the cache dilates a glyph of px by
    static int halo_radius(int px)
    {
        const int r = (px * 6 + 50) / 100;
        return r < 1 ? 1 : r > 8 ? 8 : r;
    }

  private:
    struct Page
    {
        int8_t cls;      // -1 free
        uint8_t used;
        uint8_t pad[2];
        uint32_t last_tick;
        uint64_t mask;   // used slots
    };
    uint32_t slots_of(int cls) const
    {
        return kPageBytes / ((uint32_t)kClassSide[cls] * kClassSide[cls] * 2u);
    }
    uint32_t hash_key(int face, uint32_t cp, int px) const;
    int32_t find(int face, uint32_t cp, int px) const;
    void table_insert(uint32_t entry);
    void table_erase(uint32_t entry);
    bool take_cell(int cls, uint32_t &entry);
    void evict(uint32_t entry);
    bool fill_cell(GlyphEntry &e, int cls, const GlyphMetrics &gm, int pad);

    GlyphSource *source_ = nullptr;
    uint8_t *atlas_ = nullptr;
    Page *pages_ = nullptr;
    GlyphEntry *entries_ = nullptr; // pages * kMaxSlots
    uint32_t *table_ = nullptr;     // open addressing, entry index + 1 (0 empty)
    uint8_t *scratch_ = nullptr;    // one 128 x 128 coverage bitmap
    uint32_t npages_ = 0, table_mask_ = 0;
    uint32_t tick_ = 1;
    GlyphCacheStats st_ = {};
};

} // namespace subs
