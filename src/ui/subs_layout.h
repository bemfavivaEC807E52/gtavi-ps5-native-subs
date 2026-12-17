// subs_layout.h - SubFrameState + SubsConfig + time -> draw list for the two zones.
//
// Left zone (radio / music): a station / song title pill, then the Chinese line(s) and the original line(s) on a soft
// horizontal veil that fades out towards the screen centre; text has a crisp dark outline and a soft drop shadow.
// Right zone (police): a dispatch header card (channel label, dispatch code and unit chips, priority-toned outline and a
// live indicator) over a stack of recent dispatch plates, newest on top (role rail, speaker badge, Chinese line,
// original line, location / vehicle row), each fading in, holding, then fading out.
// The layout is a pure function of its inputs: the same state, config and time always give the same draw list.
//
// Zone invariants (whatever config.ini requests; docs/RENDER_ARCH.md section 4.7):
//   - neither zone draws at or below the native subtitle band (y >= height - native_safe_top * height / 2160): the left
//     zone is lifted above it, the right zone is moved up and, if still too tall, loses its oldest plates;
//   - the two zones never touch the same 128 x 128 display tile: where their rows meet, the right zone narrows (not
//     below right_width's minimum, 560), then the left zone narrows (not below left_width's minimum, 480); if both
//     minimums do not fit side by side, the right zone moves above or below the left zone;
//   - every draw command of a zone lies inside that zone's area (LayoutResult::left_area / right_area). The layout keeps
//     to it by construction; a command that would still cross it is cut (rectangles) or left out (glyphs) and counted in
//     LayoutResult::clipped, which stays 0 for every configuration the tests exercise.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

#include "../common/subs_format.h"
#include "subs_draw.h"
#include "subs_glyph.h"

namespace subs
{

// Every code point the layout draws on its own, whatever the subtitle data: role badges, the header label, DISPATCH,
// category tags, separators and the truncation ellipsis (plus the space). A font subset needs these in addition to the
// code points of the subs.bin string pool (tools/subset_font.py). The tests check that the layout draws no other fixed
// code point.
#define SUBS_UI_FIXED_TEXT "调度中心警员空中支援警频警方调度DISPATCH报案追捕搜索增援解除·…"

struct ZoneRect
{
    float x0, y0, x1, y1;
};

struct LayoutResult
{
    bool left_visible, right_visible;
    bool animating;         // a fade or slide is in progress: the picture changes every frame until it ends
    uint32_t next_event_ms; // the next clock value at which a still picture starts changing (0: none pending)
    ZoneRect left_area;     // the furthest extent each zone may ever take with this config and target size
    ZoneRect right_area;    // (empty, x0 == x1, when the police zone has no room at all)
    uint32_t right_lines;   // police plates the right zone has room for (<= police.lines)
    uint32_t glyph_misses;  // glyphs the atlas could not supply this frame
    uint32_t clipped;       // draw commands cut or left out at a zone's area (0 in practice)
};

// Read access to the subs.bin string pool that a SubFrameState's *_off fields refer to. Either a contiguous inflated
// pool (pool != nullptr), or a callback for a demand-paged reader (docs/RENDER_ARCH.md section 8.3): fetch returns the
// NUL-terminated string at off, or nullptr; the pointer must stay valid until build_layout / render returns. An offset
// that resolves to nothing reads as the empty string.
struct TextSource
{
    const char *pool = nullptr;
    uint32_t size = 0;
    const char *(*fetch)(void *ctx, uint32_t off) = nullptr;
    void *ctx = nullptr;

    const char *get(uint32_t off) const
    {
        if (pool)
            return off < size ? pool + off : "";
        const char *s = fetch ? fetch(ctx, off) : nullptr;
        return s ? s : "";
    }
};

// the reserved areas only (configuration checks, tile budgets, tests). fonts: the loaded faces, whose line metrics bound
// the plate height; nullptr assumes nominal metrics (CJK face 1.0 em, Latin face 1.4 em ascent + descent). build_layout
// uses the GlyphCache's source, so pass the same faces to get the same areas.
void zone_areas(const SubsConfig &cfg, uint32_t width, uint32_t height, ZoneRect &left, ZoneRect &right,
                const GlyphSource *fonts = nullptr);

void build_layout(const SubFrameState &st, const TextSource &text, const SubsConfig &cfg, uint32_t now_ms,
                  uint32_t width, uint32_t height, GlyphCache &cache, DrawList &out, LayoutResult &res);

// contiguous pool convenience form
inline void build_layout(const SubFrameState &st, const char *pool, uint32_t pool_size, const SubsConfig &cfg,
                         uint32_t now_ms, uint32_t width, uint32_t height, GlyphCache &cache, DrawList &out,
                         LayoutResult &res)
{
    TextSource t;
    t.pool = pool, t.size = pool ? pool_size : 0;
    build_layout(st, t, cfg, now_ms, width, height, cache, out, res);
}

} // namespace subs
