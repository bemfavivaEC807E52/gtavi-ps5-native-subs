// subs_text.h - UTF-8 decoding, character classes and line breaking for mixed Chinese / Latin subtitles.
//
// Break rules (a subset of UAX #14 tuned for subtitles):
//   - between two CJK characters, and between CJK and Latin text: allowed;
//   - after a space or a hyphen inside Latin text: allowed; elsewhere inside a Latin word: not allowed (a word wider
//     than the line is broken between characters as a last resort);
//   - kinsoku: never before closing punctuation (，。、！？；：）」』】》… and ASCII ,.!?;:)]}%), never after opening
//     punctuation (（「『【《“‘ and ([{).
// Wrapping is balanced: with n lines needed, the narrowest width that still gives n lines is used, so a two-line cue
// splits into two lines of similar length instead of a full line and a short tail.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

#include "subs_glyph.h"

namespace subs
{

// one code point from s (advancing it); malformed bytes give U+FFFD
uint32_t utf8_next(const char *&s);

bool is_cjk(uint32_t cp);
bool is_space(uint32_t cp);
bool no_break_before(uint32_t cp); // closing punctuation
bool no_break_after(uint32_t cp);  // opening punctuation
bool prefers_latin_face(uint32_t cp);

struct LaidGlyph
{
    uint32_t cp;
    float x;     // pen position relative to the line start
    float adv;   // advance including kerning to the next glyph and letter spacing
    uint8_t face;
    uint8_t space;
};
struct LaidLine
{
    uint16_t first, count; // glyphs [first, first + count), trailing spaces excluded
    float width;
};

struct TextBlock
{
    static constexpr int kMaxGlyphs = 256;
    static constexpr int kMaxLines = 4;
    LaidGlyph glyphs[kMaxGlyphs];
    LaidLine lines[kMaxLines];
    int nglyphs = 0, nlines = 0;
    int px = 0;
    float width = 0.f;           // widest line
    float ascent = 0.f, descent = 0.f;
    float line_height = 0.f;     // baseline to baseline
    bool truncated = false;      // an ellipsis replaced the rest
    float height() const
    {
        return nlines > 0 ? ascent + descent + line_height * (float)(nlines - 1) : 0.f;
    }
};

struct TextOptions
{
    int px = 32;
    float max_width = 1e9f;
    int max_lines = 2;
    bool balance = true;
    float letter_spacing = 0.f; // px between glyphs
    float line_gap = 0.30f;      // extra leading, em fraction
    int force_face = -1;         // -1: per code point (Latin face for Latin text when loaded)
};

// lay out utf8 (NUL-terminated) into out; false when nothing printable remains
bool layout_text(GlyphCache &cache, const char *utf8, const TextOptions &opt, TextBlock &out);

// the face a code point is drawn with
int pick_face(const GlyphSource &src, uint32_t cp, int force_face);

// code points that never need a glyph: C0 / C1 controls, line separators, zero-width spaces and joiners, word joiner and
// invisible operators, variation selectors, BOM
bool is_ignorable(uint32_t cp);
// every other code point of utf8 has a glyph in some loaded face. The layout treats a source-language line, a title or
// a metadata item that fails this as absent, so a script no face covers (Devanagari, Thai, Arabic, Ethiopic, ...) is
// left out whole instead of being drawn with holes. An empty or null string is renderable.
bool text_renderable(const GlyphSource &src, const char *utf8);

} // namespace subs
