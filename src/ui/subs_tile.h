// subs_tile.h - the PS5 display buffers' 64KB_R_X tiling, the overlay's sparse tile layer, and the reference blend.
//
// Tiling (identical to ps5-mvfg native/m3b3/menu_draw.h md_init_tiling / md_tile_index): a display buffer is a grid of
// 128 x 128-texel tiles, 64 KiB each, stored row-major (30 tiles a row at 3840 px, 17 rows for the 2176-line layout
// that holds 2160 lines). Inside a tile, a texel's byte offset is dx(x & 127) ^ dy(y & 127).
//
// Layer: the overlay is handed to the compositor as a list of whole tiles in display tile order and display format,
// so composition is element-wise over 16384 texels a tile (no swizzle arithmetic in the blend, CPU or GPU):
//   dst = layer + frame * (1 - alpha)          (premultiplied "over", menu_draw.h md_blend_tile_*)
// with an optional per-layer opacity k (0..256; 256 = as rendered) for zone fades without re-rendering.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace subs
{

constexpr uint32_t kTileDim = 128u;
constexpr uint32_t kTileTexels = kTileDim * kTileDim; // 16384
constexpr uint32_t kTileBytes = kTileTexels * 4u;     // 65536

constexpr uint32_t tile_dx(uint32_t i)
{
    return ((i << 2) & 0x0Cu) ^ ((i << 5) & 0x380u) ^ ((i << 4) & 0x400u) ^ ((i << 6) & 0x800u) ^ ((i << 9) & 0xA000u);
}
constexpr uint32_t tile_dy(uint32_t i)
{
    return ((i << 4) & 0x70u) ^ ((i << 5) & 0xF00u) ^ ((i << 9) & 0x1000u) ^ ((i << 8) & 0x4000u);
}

struct SwizzleTable
{
    uint32_t dx[128];
    uint32_t dy[128];
    constexpr SwizzleTable() : dx(), dy()
    {
        for (uint32_t i = 0; i < 128u; i++)
            dx[i] = tile_dx(i), dy[i] = tile_dy(i);
    }
};
inline constexpr SwizzleTable kSwizzle{};

// byte offset of texel (x, y) inside its tile
inline uint32_t tile_byte_offset(uint32_t x, uint32_t y)
{
    return kSwizzle.dx[x & 127u] ^ kSwizzle.dy[y & 127u];
}
// texel index of (x, y) in a tile-ordered surface grid_w tiles wide
inline uint32_t tile_texel_index(uint32_t x, uint32_t y, uint32_t grid_w)
{
    return ((y >> 7) * grid_w + (x >> 7)) * kTileTexels + (tile_byte_offset(x, y) >> 2);
}
// tiles a row / rows for a w x h picture (the display layout pads h up to whole tiles: 2160 -> 2176)
inline uint32_t tile_grid_w(uint32_t w)
{
    return (w + kTileDim - 1u) / kTileDim;
}
inline uint32_t tile_grid_h(uint32_t h)
{
    return (h + kTileDim - 1u) / kTileDim;
}

// a sparse set of overlay tiles in the display format. Storage is the caller's (subs_render.h sizes it).
struct TileLayer
{
    uint32_t *col;      // capacity * kTileTexels texels: SDR premultiplied RGBA8, or HDR premultiplied PQ 2:10:10:10
    uint8_t *alpha;     // capacity * kTileTexels alpha bytes (HDR only; nullptr allowed for an SDR-only layer)
    uint16_t *tile_pos; // capacity entries: (ty << 8) | tx of each tile
    uint16_t capacity;
    uint16_t count;
    uint16_t grid_w;     // the display surface's tiles a row
    uint16_t grid_h;
    uint16_t opacity_q8; // 0..256, applied at blend time
    uint8_t hdr;
    uint8_t zone;        // 0 left (radio / music), 1 right (police)
    uint32_t overflow;   // tiles that did not fit (never blended)
    // what this layer holds (subs_render.h): the draw-list hash, the renderer configuration generation and the zone of
    // its content. rendered_gen == 0: no valid content (fresh, reset or cleared), so the next render rewrites it.
    // Tracked per layer, not per renderer, so double-buffered layer sets each get every change.
    uint64_t rendered_hash;
    uint32_t rendered_gen;
    uint8_t rendered_zone;

    inline uint32_t tx(uint32_t i) const
    {
        return tile_pos[i] & 0xFFu;
    }
    inline uint32_t ty(uint32_t i) const
    {
        return (uint32_t)tile_pos[i] >> 8;
    }
    inline uint32_t *tile_col(uint32_t i) const
    {
        return col + (size_t)i * kTileTexels;
    }
    inline uint8_t *tile_alpha(uint32_t i) const
    {
        return alpha ? alpha + (size_t)i * kTileTexels : nullptr;
    }
    void reset(bool is_hdr, uint32_t surface_grid_w, uint32_t surface_grid_h)
    {
        count = 0, overflow = 0, opacity_q8 = 256, hdr = is_hdr ? 1u : 0u;
        grid_w = (uint16_t)surface_grid_w, grid_h = (uint16_t)surface_grid_h;
        rendered_hash = 0, rendered_gen = 0, rendered_zone = 0xFFu;
    }
};

// ---- reference composition (host preview, tests, and the CPU present-copy path of ps5-mvfg-style integrations) ----
// One tile: dst = layer + src * (1 - alpha). dst and src may be the same tile (in place). k: opacity 0..256.
void blend_tile_sdr_scalar(uint32_t *dst, const uint32_t *src, const uint32_t *layer, uint32_t k);
void blend_tile_hdr_scalar(uint32_t *dst, const uint32_t *src, const uint32_t *layer, const uint8_t *alpha, uint32_t k);
// AVX2 versions (streaming stores, as md_blend_tile_*): bit-identical to the scalar ones. Present only when the
// translation unit is built with AVX2 available (__AVX2__) - always on PS5 (-march=znver2).
bool blend_avx2_available();
void blend_tile_sdr_avx2(uint32_t *dst, const uint32_t *src, const uint32_t *layer, uint32_t k);
void blend_tile_hdr_avx2(uint32_t *dst, const uint32_t *src, const uint32_t *layer, const uint8_t *alpha, uint32_t k);

// every tile of a layer into a tile-ordered surface (grid_w x grid_h tiles), in place; use_avx2 picks the path
void blend_layer(uint32_t *surface, const TileLayer &layer, bool use_avx2);

// tile-ordered surface <-> linear rows (preview only)
void detile(const uint32_t *tiled, uint32_t grid_w, uint32_t w, uint32_t h, uint32_t *linear);
void tile_from_linear(const uint32_t *linear, uint32_t w, uint32_t h, uint32_t grid_w, uint32_t grid_h, uint32_t *tiled);

} // namespace subs
