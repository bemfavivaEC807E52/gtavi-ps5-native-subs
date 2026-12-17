// subs_font_stb.cpp - see subs_font_stb.h. The only translation unit that compiles stb_truetype.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_font_stb.h"

#include <string.h>

#include "subs_math.h"

namespace
{
void *subs_stb_malloc(size_t n, void *user)
{
    auto *a = (subs::StbFontSource::Arena *)user;
    if (!a)
        return nullptr;
    const size_t at = (a->used + 15u) & ~(size_t)15u;
    if (at + n > a->size)
    {
        a->failures++;
        return nullptr;
    }
    a->used = at + n;
    if (a->used > a->peak)
        a->peak = a->used;
    return a->base + at;
}
} // namespace

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_ifloor(x) ((int)subs::m::floor((double)(x)))
#define STBTT_iceil(x) ((int)subs::m::ceil((double)(x)))
#define STBTT_sqrt(x) subs::m::sqrt((double)(x))
#define STBTT_pow(x, y) subs::m::pow((double)(x), (double)(y))
#define STBTT_fmod(x, y) subs::m::fmod((double)(x), (double)(y))
#define STBTT_cos(x) subs::m::cos((double)(x))
#define STBTT_acos(x) subs::m::acos((double)(x))
#define STBTT_fabs(x) subs::m::fabs((double)(x))
#define STBTT_malloc(x, u) subs_stb_malloc((size_t)(x), (u))
#define STBTT_free(x, u) ((void)(x), (void)(u))
#define STBTT_assert(x) ((void)0)
#define STBTT_strlen(x) strlen(x)
#define STBTT_memcpy memcpy
#define STBTT_memset memset

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wcast-qual"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wcomma"
#pragma clang diagnostic ignored "-Wdouble-promotion"
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wold-style-cast"
#endif
#include "third_party/stb_truetype.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace subs
{

static_assert(sizeof(stbtt_fontinfo) <= 256, "stbtt_fontinfo exceeds the reserved storage");

namespace
{
inline uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
inline uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}
inline stbtt_fontinfo *info_of(const unsigned char *blob)
{
    return (stbtt_fontinfo *)(void *)const_cast<unsigned char *>(blob);
}
} // namespace

bool sfnt_sane(const uint8_t *data, size_t size, int collection_index)
{
    if (!data || size < 12u || size > 0x7FFFFFFFu)
        return false;
    uint32_t start = 0;
    if (be32(data) == 0x74746366u) // 'ttcf'
    {
        const uint32_t n = be32(data + 8);
        if (collection_index < 0 || (uint32_t)collection_index >= n || 12u + 4u * (uint64_t)n > size)
            return false;
        start = be32(data + 12 + 4u * (uint32_t)collection_index);
    }
    else if (collection_index != 0)
        return false;
    if ((uint64_t)start + 12u > size)
        return false;
    const uint32_t tag = be32(data + start);
    if (tag != 0x00010000u && tag != 0x4F54544Fu /* OTTO */ && tag != 0x74727565u /* true */)
        return false;
    const uint32_t ntables = be16(data + start + 4);
    if (ntables == 0u || (uint64_t)start + 12u + 16u * (uint64_t)ntables > size)
        return false;
    bool cmap = false, head = false, hhea = false, hmtx = false;
    for (uint32_t i = 0; i < ntables; i++)
    {
        const uint8_t *rec = data + start + 12u + 16u * i;
        const uint32_t t = be32(rec), off = be32(rec + 8), len = be32(rec + 12);
        if ((uint64_t)off + len > size)
            return false;
        cmap |= t == 0x636D6170u, head |= t == 0x68656164u, hhea |= t == 0x68686561u, hmtx |= t == 0x686D7478u;
    }
    return cmap && head && hhea && hmtx;
}

bool StbFontSource::init(void *scratch, size_t bytes)
{
    if (!scratch || bytes < kScratchBytes || ((uintptr_t)scratch & 15u))
        return false;
    arena_ = {(uint8_t *)scratch, bytes, 0, 0, 0};
    nfaces_ = 0;
    return true;
}

int StbFontSource::add_face(const uint8_t *data, size_t size, int collection_index)
{
    if (nfaces_ >= kMaxFaces || !arena_.base || !sfnt_sane(data, size, collection_index))
        return -1;
    Face &f = faces_[nfaces_];
    memset(f.info, 0, sizeof(f.info));
    stbtt_fontinfo *info = info_of(f.info);
    const int off = stbtt_GetFontOffsetForIndex(data, collection_index);
    if (off < 0 || !stbtt_InitFont(info, data, off))
        return -1;
    info->userdata = &arena_;
    int asc = 0, desc = 0, gap = 0;
    if (!stbtt_GetFontVMetricsOS2(info, &asc, &desc, &gap))
        stbtt_GetFontVMetrics(info, &asc, &desc, &gap);
    const float em = stbtt_ScaleForMappingEmToPixels(info, 1.f);
    f.ascent_em = (float)asc * em;
    f.descent_em = (float)(-desc) * em;
    return nfaces_++;
}

bool StbFontSource::has_glyph(int face, uint32_t cp) const
{
    if (face < 0 || face >= nfaces_)
        return false;
    return stbtt_FindGlyphIndex(info_of(faces_[face].info), (int)cp) != 0;
}

bool StbFontSource::metrics(int face, uint32_t cp, int px, GlyphMetrics &out) const
{
    if (face < 0 || face >= nfaces_ || px <= 0)
        return false;
    stbtt_fontinfo *info = info_of(faces_[face].info);
    const int g = stbtt_FindGlyphIndex(info, (int)cp);
    if (g == 0)
        return false;
    arena_.used = 0;
    const float scale = stbtt_ScaleForMappingEmToPixels(info, (float)px);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(info, g, &adv, &lsb);
    out.advance = (float)adv * scale;
    stbtt_GetGlyphBitmapBox(info, g, scale, scale, &out.x0, &out.y0, &out.x1, &out.y1);
    if (out.x1 < out.x0)
        out.x1 = out.x0;
    if (out.y1 < out.y0)
        out.y1 = out.y0;
    return true;
}

bool StbFontSource::rasterize(int face, uint32_t cp, int px, uint8_t *dst, int stride, int w, int h)
{
    if (face < 0 || face >= nfaces_ || w <= 0 || h <= 0)
        return false;
    stbtt_fontinfo *info = info_of(faces_[face].info);
    const int g = stbtt_FindGlyphIndex(info, (int)cp);
    if (g == 0)
        return false;
    arena_.used = 0;
    const uint32_t fails = arena_.failures;
    const float scale = stbtt_ScaleForMappingEmToPixels(info, (float)px);
    stbtt_MakeGlyphBitmap(info, dst, w, h, stride, scale, scale, g);
    return arena_.failures == fails;
}

float StbFontSource::kern(int face, uint32_t a, uint32_t b, int px) const
{
    if (face < 0 || face >= nfaces_)
        return 0.f;
    stbtt_fontinfo *info = info_of(faces_[face].info);
    if (!info->kern && !info->gpos)
        return 0.f;
    const int ga = stbtt_FindGlyphIndex(info, (int)a), gb = stbtt_FindGlyphIndex(info, (int)b);
    if (!ga || !gb)
        return 0.f;
    return (float)stbtt_GetGlyphKernAdvance(info, ga, gb) * stbtt_ScaleForMappingEmToPixels(info, (float)px);
}

void StbFontSource::line_metrics(int face, int px, float &ascent, float &descent) const
{
    if (face < 0 || face >= nfaces_)
    {
        ascent = (float)px * 0.88f, descent = (float)px * 0.12f;
        return;
    }
    ascent = faces_[face].ascent_em * (float)px;
    descent = faces_[face].descent_em * (float)px;
}

} // namespace subs
