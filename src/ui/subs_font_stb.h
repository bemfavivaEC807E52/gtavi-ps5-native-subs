// subs_font_stb.h - GlyphSource over stb_truetype (TrueType glyf and CFF OpenType, TTC collections).
//
// Fonts are read from memory the caller owns (on the PS5: /data/gtavi-subs/font.ttf read once at start-up, ~2-4 MiB
// for a CJK subset). Rasterization allocates only from a caller-provided scratch arena that is reset per glyph, so the
// module needs no malloc and no libm.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "subs_glyph.h"

namespace subs
{

class StbFontSource final : public GlyphSource
{
  public:
    static constexpr int kMaxFaces = 2;            // face 0: CJK (and everything else), face 1: optional Latin
    static constexpr size_t kScratchBytes = 512u * 1024u;

    // scratch: kScratchBytes, 16-byte aligned, alive as long as the source
    bool init(void *scratch, size_t bytes);
    // checks the table directory against size, then registers the face; returns its index or -1
    int add_face(const uint8_t *data, size_t size, int collection_index = 0);

    int face_count() const override
    {
        return nfaces_;
    }
    bool has_glyph(int face, uint32_t cp) const override;
    bool metrics(int face, uint32_t cp, int px, GlyphMetrics &out) const override;
    bool rasterize(int face, uint32_t cp, int px, uint8_t *dst, int stride, int w, int h) override;
    float kern(int face, uint32_t a, uint32_t b, int px) const override;
    void line_metrics(int face, int px, float &ascent, float &descent) const override;

    struct Arena
    {
        uint8_t *base;
        size_t size, used, peak;
        uint32_t failures;
    };
    const Arena &arena() const
    {
        return arena_;
    }

  private:
    struct Face
    {
        alignas(16) unsigned char info[256]; // stbtt_fontinfo (size checked in the .cpp)
        float ascent_em, descent_em;         // per unit of em
    };
    Face faces_[kMaxFaces];
    int nfaces_ = 0;
    mutable Arena arena_ = {};
};

// sanity check of an sfnt / TTC image: header, table directory, every table inside the file (stb_truetype trusts all
// offsets). Returns false for anything that is not a well-formed font.
bool sfnt_sane(const uint8_t *data, size_t size, int collection_index);

} // namespace subs
