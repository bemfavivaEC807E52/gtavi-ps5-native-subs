// subs_glyph.cpp - see subs_glyph.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_glyph.h"

#include <string.h>

namespace subs
{

constexpr uint16_t GlyphCache::kClassSide[GlyphCache::kClasses];

namespace
{
inline size_t align64(size_t v)
{
    return (v + 63u) & ~(size_t)63u;
}
inline uint32_t pow2_at_least(uint32_t v)
{
    uint32_t p = 1;
    while (p < v)
        p <<= 1;
    return p;
}
inline uint32_t mix32(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}
} // namespace

size_t GlyphCache::required_bytes(uint32_t atlas_bytes)
{
    const uint32_t pages = atlas_bytes / kPageBytes;
    const uint32_t entries = pages * kMaxSlots;
    const uint32_t table = pow2_at_least(entries * 2u < 16u ? 16u : entries * 2u);
    return align64((size_t)pages * kPageBytes) + align64(pages * sizeof(Page)) + align64(entries * sizeof(GlyphEntry)) +
           align64(table * sizeof(uint32_t)) + align64(128u * 128u) + 64u;
}

bool GlyphCache::init(void *mem, size_t bytes, uint32_t atlas_bytes, GlyphSource *source)
{
    if (!mem || !source || bytes < required_bytes(atlas_bytes) || atlas_bytes < kPageBytes)
        return false;
    npages_ = atlas_bytes / kPageBytes;
    const uint32_t entries = npages_ * kMaxSlots;
    const uint32_t table = pow2_at_least(entries * 2u < 16u ? 16u : entries * 2u);
    uint8_t *p = (uint8_t *)(((uintptr_t)mem + 63u) & ~(uintptr_t)63u);
    atlas_ = p, p += align64((size_t)npages_ * kPageBytes);
    pages_ = (Page *)p, p += align64(npages_ * sizeof(Page));
    entries_ = (GlyphEntry *)p, p += align64(entries * sizeof(GlyphEntry));
    table_ = (uint32_t *)p, p += align64(table * sizeof(uint32_t));
    scratch_ = p;
    table_mask_ = table - 1u;
    memset(pages_, 0, npages_ * sizeof(Page));
    for (uint32_t i = 0; i < npages_; i++)
        pages_[i].cls = -1;
    memset(entries_, 0, entries * sizeof(GlyphEntry));
    memset(table_, 0, table * sizeof(uint32_t));
    source_ = source;
    tick_ = 1;
    st_ = {};
    st_.pages_total = npages_;
    return true;
}

uint32_t GlyphCache::hash_key(int face, uint32_t cp, int px) const
{
    return mix32(cp * 0x9E3779B1u ^ ((uint32_t)px << 20) ^ ((uint32_t)face << 28)) & table_mask_;
}

int32_t GlyphCache::find(int face, uint32_t cp, int px) const
{
    for (uint32_t i = hash_key(face, cp, px);; i = (i + 1u) & table_mask_)
    {
        const uint32_t v = table_[i];
        if (v == 0u)
            return -1;
        const GlyphEntry &e = entries_[v - 1u];
        if (e.cp == cp && e.px == (uint16_t)px && e.face == (uint8_t)face)
            return (int32_t)(v - 1u);
    }
}

void GlyphCache::table_insert(uint32_t entry)
{
    const GlyphEntry &e = entries_[entry];
    uint32_t i = hash_key(e.face, e.cp, e.px);
    while (table_[i] != 0u)
        i = (i + 1u) & table_mask_;
    table_[i] = entry + 1u;
}

void GlyphCache::table_erase(uint32_t entry)
{
    const GlyphEntry &e = entries_[entry];
    uint32_t i = hash_key(e.face, e.cp, e.px);
    while (table_[i] != entry + 1u)
    {
        if (table_[i] == 0u)
            return;
        i = (i + 1u) & table_mask_;
    }
    table_[i] = 0u;
    // backward-shift deletion: pull later members of the run into the hole when their home allows it
    for (uint32_t j = (i + 1u) & table_mask_; table_[j] != 0u; j = (j + 1u) & table_mask_)
    {
        const GlyphEntry &m = entries_[table_[j] - 1u];
        const uint32_t home = hash_key(m.face, m.cp, m.px);
        const bool stays = i <= j ? (i < home && home <= j) : (i < home || home <= j);
        if (!stays)
        {
            table_[i] = table_[j];
            table_[j] = 0u;
            i = j;
        }
    }
}

void GlyphCache::evict(uint32_t entry)
{
    GlyphEntry &e = entries_[entry];
    if (!e.live)
        return;
    table_erase(entry);
    Page &pg = pages_[e.page];
    pg.mask &= ~(1ull << e.slot);
    pg.used--;
    e.live = 0;
    st_.evictions++;
    st_.cells_live--;
}

bool GlyphCache::take_cell(int cls, uint32_t &entry)
{
    const uint32_t slots = slots_of(cls);
    // 1. a free cell in a page of the class
    for (uint32_t p = 0; p < npages_; p++)
        if (pages_[p].cls == cls && pages_[p].used < slots)
            for (uint32_t s = 0; s < slots; s++)
                if (!(pages_[p].mask >> s & 1ull))
                {
                    entry = p * kMaxSlots + s;
                    return true;
                }
    // 2. a free page
    for (uint32_t p = 0; p < npages_; p++)
        if (pages_[p].cls < 0)
        {
            pages_[p].cls = (int8_t)cls, pages_[p].used = 0, pages_[p].mask = 0, pages_[p].last_tick = 0;
            st_.pages_used++;
            entry = p * kMaxSlots;
            return true;
        }
    // 3. the class's least-recently-used cell not used this frame
    uint32_t best = 0xFFFFFFFFu, best_tick = 0xFFFFFFFFu;
    for (uint32_t p = 0; p < npages_; p++)
        if (pages_[p].cls == cls)
            for (uint32_t s = 0; s < slots; s++)
            {
                const GlyphEntry &e = entries_[p * kMaxSlots + s];
                if (e.live && e.last_tick != tick_ && e.last_tick < best_tick)
                    best = p * kMaxSlots + s, best_tick = e.last_tick;
            }
    if (best != 0xFFFFFFFFu)
    {
        evict(best);
        entry = best;
        return true;
    }
    // 4. steal the least-recently-used page of another class (none of its glyphs used this frame)
    uint32_t victim = 0xFFFFFFFFu, victim_tick = 0xFFFFFFFFu;
    for (uint32_t p = 0; p < npages_; p++)
        if (pages_[p].cls >= 0 && pages_[p].cls != cls && pages_[p].last_tick != tick_ &&
            pages_[p].last_tick < victim_tick)
            victim = p, victim_tick = pages_[p].last_tick;
    if (victim == 0xFFFFFFFFu)
        return false;
    const uint32_t vslots = slots_of(pages_[victim].cls);
    for (uint32_t s = 0; s < vslots; s++)
        if (pages_[victim].mask >> s & 1ull)
            evict(victim * kMaxSlots + s);
    pages_[victim].cls = (int8_t)cls, pages_[victim].used = 0, pages_[victim].mask = 0;
    st_.page_steals++;
    entry = victim * kMaxSlots;
    return true;
}

bool GlyphCache::fill_cell(GlyphEntry &e, int cls, const GlyphMetrics &gm, int pad)
{
    const uint32_t side = kClassSide[cls];
    uint8_t *fill = atlas_ + (size_t)e.page * kPageBytes + (size_t)e.slot * side * side * 2u;
    uint8_t *halo = fill + side * side;
    memset(fill, 0, (size_t)side * side * 2u);
    const int iw = gm.x1 - gm.x0, ih = gm.y1 - gm.y0;
    memset(scratch_, 0, 128u * 128u);
    if (!source_->rasterize(e.face, e.cp, e.px, scratch_, 128, iw, ih))
        return false;
    for (int y = 0; y < ih; y++)
        memcpy(fill + (size_t)(y + pad) * side + pad, scratch_ + (size_t)y * 128u, (size_t)iw);
    // halo: coverage dilated by a disc of radius r with a one-pixel anti-aliased rim
    const int r = halo_radius(e.px);
    const int R = r + 1;
    int8_t ox[400], oy[400];
    uint8_t ow[400];
    int n = 0;
    for (int dy = -R; dy <= R; dy++)
        for (int dx = -R; dx <= R; dx++)
        {
            const float d = __builtin_sqrtf((float)(dx * dx + dy * dy));
            float w = (float)R - d;
            w = w < 0.f ? 0.f : w > 1.f ? 1.f : w;
            if (w > 0.f && n < 400)
                ox[n] = (int8_t)dx, oy[n] = (int8_t)dy, ow[n] = (uint8_t)(w * 255.f + 0.5f), n++;
        }
    const int w = iw + 2 * pad, h = ih + 2 * pad;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            uint32_t best = 0;
            for (int k = 0; k < n && best < 255u * 255u; k++)
            {
                const int sx = x + ox[k], sy = y + oy[k];
                if (sx < 0 || sy < 0 || sx >= w || sy >= h)
                    continue;
                const uint32_t v = (uint32_t)fill[(size_t)sy * side + sx] * ow[k];
                if (v > best)
                    best = v;
            }
            halo[(size_t)y * side + x] = (uint8_t)((best + 127u) / 255u);
        }
    e.w = (uint16_t)w, e.h = (uint16_t)h;
    return true;
}

const GlyphEntry *GlyphCache::get(int face, uint32_t cp, int px)
{
    const int32_t hit = find(face, cp, px);
    if (hit >= 0)
    {
        GlyphEntry &e = entries_[hit];
        e.last_tick = tick_;
        pages_[e.page].last_tick = tick_;
        st_.hits++;
        return &e;
    }
    st_.misses++;
    GlyphMetrics gm;
    if (!source_->has_glyph(face, cp) || !source_->metrics(face, cp, px, gm))
    {
        st_.failures++;
        return nullptr;
    }
    const int iw = gm.x1 - gm.x0, ih = gm.y1 - gm.y0;
    if (iw <= 0 || ih <= 0)
        return nullptr; // no ink (a space): nothing to draw
    const int pad = halo_radius(px) + 1;
    const int need = (iw > ih ? iw : ih) + 2 * pad;
    int cls = -1;
    for (uint32_t c = 0; c < kClasses && cls < 0; c++)
        if (need <= kClassSide[c])
            cls = (int)c;
    uint32_t entry = 0;
    if (cls < 0 || iw > 128 || ih > 128 || !take_cell(cls, entry))
    {
        st_.failures++;
        return nullptr;
    }
    GlyphEntry &e = entries_[entry];
    e.cp = cp, e.px = (uint16_t)px, e.face = (uint8_t)face;
    e.page = (uint16_t)(entry / kMaxSlots), e.slot = (uint16_t)(entry % kMaxSlots);
    e.ox = (int16_t)(gm.x0 - pad), e.oy = (int16_t)(gm.y0 - pad);
    e.advance = gm.advance;
    if (!fill_cell(e, cls, gm, pad))
    {
        st_.failures++;
        return nullptr;
    }
    e.live = 1;
    e.last_tick = tick_;
    Page &pg = pages_[e.page];
    pg.mask |= 1ull << e.slot;
    pg.used++;
    pg.last_tick = tick_;
    table_insert(entry);
    st_.cells_live++;
    return &e;
}

const uint8_t *GlyphCache::plane(const GlyphEntry *e, int which) const
{
    const uint32_t side = cell_side(e);
    return atlas_ + (size_t)e->page * kPageBytes + (size_t)e->slot * side * side * 2u + (which ? side * side : 0u);
}

uint32_t GlyphCache::cell_side(const GlyphEntry *e) const
{
    return kClassSide[pages_[e->page].cls];
}

GlyphCacheStats GlyphCache::stats() const
{
    return st_;
}

} // namespace subs
