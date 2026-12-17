// subs_tile.cpp - see subs_tile.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_tile.h"

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace subs
{

void blend_tile_sdr_scalar(uint32_t *dst, const uint32_t *src, const uint32_t *layer, uint32_t k)
{
    for (uint32_t i = 0; i < kTileTexels; i++)
    {
        uint32_t s = layer[i];
        const uint32_t d = src[i];
        if (s == 0u)
        {
            dst[i] = d;
            continue;
        }
        if (k != 256u)
        {
            uint32_t t = 0;
            for (uint32_t sh = 0; sh < 32u; sh += 8u)
                t |= ((((s >> sh) & 0xFFu) * k) >> 8) << sh;
            s = t;
        }
        const uint32_t a = s >> 24;
        const uint32_t ia = 256u - a - (a >> 7); // 255 -> 0, 0 -> 256 (md_blend_tile_sdr)
        uint32_t out = 0;
        for (uint32_t sh = 0; sh < 32u; sh += 8u)
        {
            uint32_t c = ((((d >> sh) & 0xFFu) * ia) >> 8) + ((s >> sh) & 0xFFu);
            out |= (c > 255u ? 255u : c) << sh;
        }
        dst[i] = out;
    }
}

void blend_tile_hdr_scalar(uint32_t *dst, const uint32_t *src, const uint32_t *layer, const uint8_t *alpha, uint32_t k)
{
    for (uint32_t i = 0; i < kTileTexels; i++)
    {
        const uint32_t d = src[i];
        uint32_t a = alpha[i];
        if (a == 0u)
        {
            dst[i] = d;
            continue;
        }
        const uint32_t s = layer[i];
        if (k != 256u)
            a = (a * k) >> 8;
        const uint32_t ia = 256u - a - (a >> 7);
        uint32_t out = d & 0xC0000000u; // the frame's two top bits stay
        for (uint32_t sh = 0; sh < 30u; sh += 10u)
        {
            uint32_t sc = (s >> sh) & 0x3FFu;
            if (k != 256u)
                sc = (sc * k) >> 8;
            uint32_t c = ((((d >> sh) & 0x3FFu) * ia) >> 8) + sc;
            out |= (c > 1023u ? 1023u : c) << sh;
        }
        dst[i] = out;
    }
}

#if defined(__AVX2__)
bool blend_avx2_available()
{
    return true;
}

void blend_tile_sdr_avx2(uint32_t *dst, const uint32_t *src, const uint32_t *layer, uint32_t k)
{
    const __m256i z = _mm256_setzero_si256(), k256 = _mm256_set1_epi16(256), kk = _mm256_set1_epi16((short)k);
    const bool scale = k != 256u;
    for (uint32_t i = 0; i < kTileTexels; i += 8)
    {
        const __m256i d = _mm256_load_si256((const __m256i *)(src + i));
        const __m256i s = _mm256_load_si256((const __m256i *)(layer + i));
        if (_mm256_testz_si256(s, s))
        {
            _mm256_stream_si256((__m256i *)(dst + i), d);
            continue;
        }
        __m256i slo = _mm256_unpacklo_epi8(s, z), shi = _mm256_unpackhi_epi8(s, z);
        if (scale)
        {
            slo = _mm256_srli_epi16(_mm256_mullo_epi16(slo, kk), 8);
            shi = _mm256_srli_epi16(_mm256_mullo_epi16(shi, kk), 8);
        }
        __m256i alo = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(slo, 0xFF), 0xFF);
        __m256i ahi = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(shi, 0xFF), 0xFF);
        alo = _mm256_sub_epi16(_mm256_sub_epi16(k256, alo), _mm256_srli_epi16(alo, 7));
        ahi = _mm256_sub_epi16(_mm256_sub_epi16(k256, ahi), _mm256_srli_epi16(ahi, 7));
        const __m256i dlo = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_unpacklo_epi8(d, z), alo), 8);
        const __m256i dhi = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_unpackhi_epi8(d, z), ahi), 8);
        const __m256i out = _mm256_packus_epi16(_mm256_add_epi16(dlo, slo), _mm256_add_epi16(dhi, shi));
        _mm256_stream_si256((__m256i *)(dst + i), out);
    }
    _mm_sfence();
}

void blend_tile_hdr_avx2(uint32_t *dst, const uint32_t *src, const uint32_t *layer, const uint8_t *alpha, uint32_t k)
{
    const __m256i m10 = _mm256_set1_epi32(0x3ff), k256 = _mm256_set1_epi32(256), kk = _mm256_set1_epi32((int)k),
                  top = _mm256_set1_epi32((int)0xC0000000u);
    const bool scale = k != 256u;
    for (uint32_t i = 0; i < kTileTexels; i += 8)
    {
        const __m256i d = _mm256_load_si256((const __m256i *)(src + i));
        __m256i a = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(alpha + i)));
        if (_mm256_testz_si256(a, a))
        {
            _mm256_stream_si256((__m256i *)(dst + i), d);
            continue;
        }
        if (scale)
            a = _mm256_srli_epi32(_mm256_mullo_epi32(a, kk), 8);
        const __m256i s = _mm256_load_si256((const __m256i *)(layer + i));
        const __m256i ia = _mm256_sub_epi32(_mm256_sub_epi32(k256, a), _mm256_srli_epi32(a, 7));
        __m256i out = _mm256_and_si256(d, top);
        for (int sh = 0; sh < 30; sh += 10)
        {
            const __m256i dc = _mm256_and_si256(_mm256_srli_epi32(d, sh), m10);
            __m256i sc = _mm256_and_si256(_mm256_srli_epi32(s, sh), m10);
            if (scale)
                sc = _mm256_srli_epi32(_mm256_mullo_epi32(sc, kk), 8);
            const __m256i c =
                _mm256_min_epu32(_mm256_add_epi32(_mm256_srli_epi32(_mm256_mullo_epi32(dc, ia), 8), sc), m10);
            out = _mm256_or_si256(out, _mm256_slli_epi32(c, sh));
        }
        _mm256_stream_si256((__m256i *)(dst + i), out);
    }
    _mm_sfence();
}
#else
bool blend_avx2_available()
{
    return false;
}
void blend_tile_sdr_avx2(uint32_t *dst, const uint32_t *src, const uint32_t *layer, uint32_t k)
{
    blend_tile_sdr_scalar(dst, src, layer, k);
}
void blend_tile_hdr_avx2(uint32_t *dst, const uint32_t *src, const uint32_t *layer, const uint8_t *alpha, uint32_t k)
{
    blend_tile_hdr_scalar(dst, src, layer, alpha, k);
}
#endif

void blend_layer(uint32_t *surface, const TileLayer &layer, bool use_avx2)
{
    const uint32_t k = layer.opacity_q8 > 256u ? 256u : layer.opacity_q8;
    if (k == 0u)
        return;
    for (uint32_t i = 0; i < layer.count; i++)
    {
        const uint32_t tx = layer.tx(i), ty = layer.ty(i);
        if (tx >= layer.grid_w || ty >= layer.grid_h)
            continue;
        uint32_t *t = surface + ((size_t)ty * layer.grid_w + tx) * kTileTexels;
        if (layer.hdr)
        {
            if (!layer.alpha)
                continue;
            if (use_avx2)
                blend_tile_hdr_avx2(t, t, layer.tile_col(i), layer.tile_alpha(i), k);
            else
                blend_tile_hdr_scalar(t, t, layer.tile_col(i), layer.tile_alpha(i), k);
        }
        else if (use_avx2)
            blend_tile_sdr_avx2(t, t, layer.tile_col(i), k);
        else
            blend_tile_sdr_scalar(t, t, layer.tile_col(i), k);
    }
}

void detile(const uint32_t *tiled, uint32_t grid_w, uint32_t w, uint32_t h, uint32_t *linear)
{
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            linear[(size_t)y * w + x] = tiled[tile_texel_index(x, y, grid_w)];
}

void tile_from_linear(const uint32_t *linear, uint32_t w, uint32_t h, uint32_t grid_w, uint32_t grid_h, uint32_t *tiled)
{
    for (uint32_t y = 0; y < grid_h * kTileDim; y++)
        for (uint32_t x = 0; x < grid_w * kTileDim; x++)
        {
            const uint32_t sx = x < w ? x : w - 1u, sy = y < h ? y : h - 1u;
            tiled[tile_texel_index(x, y, grid_w)] = linear[(size_t)sy * w + sx];
        }
}

} // namespace subs
