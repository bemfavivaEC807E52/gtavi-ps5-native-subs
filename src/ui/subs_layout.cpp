// subs_layout.cpp - see subs_layout.h. All geometry below is in reference pixels of a 3840 x 2160 screen, scaled by
// s = height / 2160.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_layout.h"

#include <string.h>

#include "subs_math.h"
#include "subs_text.h"

namespace subs
{

namespace
{

// ---- palette (straight-alpha sRGB) ----
constexpr Rgb kWhite = rgb_hex(0xFAFAFA);
constexpr Rgb kTextSecondary = rgb_hex(0xD9DBE1);
constexpr Rgb kHalo = rgb_hex(0x0B0C0F);
constexpr Rgb kShadow = rgb_hex(0x000000);
constexpr Rgb kPlate = rgb_hex(0x101113);
constexpr Rgb kPlateStroke = rgb_hex(0xFFFFFF);
constexpr Rgb kMuted = rgb_hex(0xB5B9C0);
constexpr Rgb kPoliceSecondary = rgb_hex(0xC4C4C4);
constexpr Rgb kAccentRadio = rgb_hex(0xF5B971); // warm amber
constexpr Rgb kAccentMusic = rgb_hex(0xF38DBD); // soft pink
constexpr Rgb kRoleDispatch = rgb_hex(0xE9E0C6);
constexpr Rgb kRoleOfficer = rgb_hex(0x91B6DF);
constexpr Rgb kRoleAir = rgb_hex(0x7FC7D0);
constexpr Rgb kRoleDefault = rgb_hex(0xBEC4CA);
constexpr Rgb kPrioTone[SUBS_PRIO_COUNT] = {rgb_hex(0x9AA0A8), rgb_hex(0xE9E0C6), rgb_hex(0xFFFFFF),
                                            rgb_hex(0xED2939)};
constexpr Rgb kCritical = rgb_hex(0xED2939);

// ---- geometry (reference px at 2160 lines) ----
constexpr float kPillH = 56.f, kPillGap = 18.f, kPillRadius = 10.f, kPillTitlePx = 28.f, kPillMetaPx = 26.f;
constexpr float kSecGap = 8.f, kCueRowGap = 18.f, kVeilPad = 40.f, kVeilTail = 220.f;
constexpr float kHeaderH = 72.f, kHeaderMinW = 560.f, kPlateGap = 12.f, kPlateMinW = 640.f;
constexpr float kLeftMinW = 480.f, kRightMinW = 560.f; // config.ini's smallest left_width / right_width
constexpr float kSlide = 28.f;                         // a plate slides in from this far right of its rest position
constexpr float kInk = 10.f;  // actual px a glyph's halo pad and shadow may reach past its pen box (pad <= 9)
constexpr float kLatinEm = 1.4f, kCjkEm = 1.0f; // nominal ascent + descent (em) when no font source is given

bool nonempty(const char *s)
{
    return s && *s;
}

int px_of(float ref_px, float s)
{
    const int p = m::iround(ref_px * s);
    return p < 8 ? 8 : p;
}

// display tiles (128 px) in actual px. An edge at v inks pixels no further than one pixel past it (anti-aliased rims),
// so a zone whose content lies in [x0, x1] touches the tiles tile_lo(x0) .. tile_hi(x1).
int tile_of_px(int p)
{
    return p >= 0 ? p / 128 : -((127 - p) / 128);
}
int tile_lo(float v)
{
    return tile_of_px((int)m::floor((double)v) - 1);
}
int tile_hi(float v)
{
    return tile_of_px((int)m::floor((double)v) + 1);
}
bool tiles_meet(float a0, float a1, float b0, float b1)
{
    return tile_lo(a0) <= tile_hi(b1) && tile_lo(b0) <= tile_hi(a1);
}

// The tallest a police plate can be, in actual px: two primary lines (CJK, or Latin at 90 %), one source line and one
// metadata line, measured with the loaded faces' own line metrics (layout_text's TextBlock::height()).
float plate_bound(const SubsConfig &cfg, float s, const GlyphSource *src)
{
    const int nf = src ? src->face_count() : 0;
    const int lf = nf > 1 ? 1 : 0;
    const auto box = [src, nf](int face, int px, float nominal_em) {
        if (nf == 0)
            return nominal_em * (float)px;
        float a = 0.f, d = 0.f;
        src->line_metrics(face < nf ? face : 0, px, a, d);
        return a + d;
    };
    const int hud = px_of((float)cfg.hud_font_px, s), lat = hud * 9 / 10;
    const int sec = px_of((float)cfg.hud_font_px * 0.78f, s), met = px_of((float)cfg.hud_font_px * 0.68f, s);
    const float zh2 = box(0, hud, kCjkEm) + 1.26f * (float)hud;
    const float la2 = box(lf, lat, kLatinEm) + 1.26f * (float)lat;
    const float body = m::maxf(zh2, la2) + 6.f * s + box(lf, sec, kLatinEm) + 8.f * s + box(0, met, kCjkEm);
    return 32.f * s + m::maxf(36.f * s, body);
}

// Both zones' geometry for one config and target size, in actual px, with the invariants of subs_layout.h applied.
struct Zones
{
    float s = 1.f;                 // height / 2160
    float w = 0.f;                 // target width
    float native_y = 0.f;          // first row of the native subtitle band
    float lx0 = 0.f, lw = 0.f;     // left zone: text origin x and text / pill width
    float ltop = 0.f, lybot = 0.f; // left zone: pill top and text block bottom
    ZoneRect larea = {};           // left zone extent (its clip)
    bool ron = false;              // the right zone has room for its header and one plate
    uint32_t rlines = 0;           // plates that fit
    float rxr = 0.f, rw = 0.f;     // right zone: right edge and width
    float rtop = 0.f;              // right zone: header top
    ZoneRect rarea = {};           // right zone extent (its clip)
};

Zones resolve_zones(const SubsConfig &cfg, uint32_t width, uint32_t height, const GlyphSource *src)
{
    Zones z;
    const float W = (float)width, H = (float)height, s = H / 2160.f;
    z.s = s, z.w = W;
    z.native_y = H - (float)cfg.native_safe_top * s;

    // left: anchored at its bottom; kept on screen, and above the native band with its veil padding (the band wins)
    const int zh_px = px_of((float)cfg.font_px, s);
    const int sec_px = px_of((float)cfg.font_px * (float)cfg.secondary_pct / 100.f, s);
    const float pad = kVeilPad * s;
    const float cur_h = (float)zh_px * 2.3f + kSecGap * s + (float)sec_px * 2.3f;
    const float prev_h = (float)zh_px * 1.4f + kSecGap * s + (float)sec_px * 1.4f + kCueRowGap * s;
    const float lh_one = (kPillH + kPillGap) * s + cur_h;
    const float lh_two = lh_one + prev_h;
    const float lh = lh_two + 2.f * pad <= z.native_y ? lh_two : lh_one;
    float ybot = H - (float)cfg.left_bottom * s;
    ybot = m::maxf(ybot, lh + pad);
    ybot = m::minf(ybot, z.native_y - pad);
    z.lybot = ybot, z.ltop = ybot - lh;
    z.lx0 = (float)cfg.left_x * s, z.lw = (float)cfg.left_w * s;
    z.larea = {0.f, m::maxf(0.f, z.ltop - pad),
               m::minf(W, m::maxf(m::minf(z.lx0 + z.lw + kVeilTail * s, W * 0.55f), z.lx0 + z.lw + kInk)), ybot + pad};

    // right: the header and as many plates as fit between ymin and ylim, as close to right_top as they allow
    z.rxr = W - (float)cfg.right_x * s, z.rw = (float)cfg.right_w * s;
    const float head = (kHeaderH + kPlateGap) * s, plate = plate_bound(cfg, s, src) + kPlateGap * s;
    const auto place = [&](float ymin, float ylim) {
        uint32_t n = m::mini((int)cfg.police_lines, (int)SUBS_POLICE_LINES_MAX);
        while (n > 0 && head + (float)n * plate > ylim - ymin)
            n--;
        z.rlines = n, z.ron = n > 0;
        if (!z.ron)
        {
            z.rtop = 0.f, z.rarea = {W, 0.f, W, 0.f};
            return;
        }
        const float h = head + (float)n * plate;
        z.rtop = m::clampf((float)cfg.right_top * s, ymin, ylim - h);
        z.rarea = {m::maxf(0.f, z.rxr - z.rw - kSlide * s), z.rtop, m::minf(W, z.rxr + kSlide * s), z.rtop + h};
    };
    place(0.f, z.native_y);

    // no shared display tile where the rows meet
    if (z.ron && tiles_meet(z.larea.y0, z.larea.y1, z.rarea.y0, z.rarea.y1) &&
        tiles_meet(z.larea.x0, z.larea.x1, z.rarea.x0, z.rarea.x1))
    {
        // 1. the right zone narrows, not below its minimum width, so that the left text keeps its width
        const float need = (float)((tile_hi(z.lx0 + z.lw + kInk) + 1) * 128 + 1); // first x the right zone may take
        const float rw0 = z.rw;
        z.rw = m::clampf(z.rxr - kSlide * s - need, m::minf(z.rw, kRightMinW * s), z.rw);
        z.rarea.x0 = m::maxf(0.f, z.rxr - z.rw - kSlide * s);
        // 2. the left zone (veil first, then text) ends before the right zone's first tile column
        const float lim = (float)(tile_lo(z.rarea.x0) * 128 - 2);
        if (lim - kInk - z.lx0 >= m::minf(z.lw, kLeftMinW * s))
        {
            z.lw = m::minf(z.lw, lim - kInk - z.lx0);
            z.larea.x1 = m::minf(z.larea.x1, lim);
        }
        else
        {
            // 3. both minimums do not fit side by side: the right zone moves above or below the left zone, whichever
            // leaves more room, at its configured width
            z.rw = rw0;
            const float above = (float)(tile_lo(z.larea.y0) * 128 - 2);
            const float below = (float)((tile_hi(z.larea.y1) + 1) * 128 + 1);
            if (above >= z.native_y - below)
                place(0.f, above);
            else
                place(below, z.native_y);
        }
    }
    return z;
}

struct Anim
{
    uint32_t now;
    float fade;
    bool animating = false;
    uint32_t next = 0;

    void schedule(uint32_t t)
    {
        if ((int32_t)(t - now) > 0 && (next == 0 || (int32_t)(t - next) < 0))
            next = t;
    }
    static float smooth(float t)
    {
        t = m::clamp01(t);
        return t * t * (3.f - 2.f * t);
    }
    float in(uint32_t t0)
    {
        const int32_t dt = (int32_t)(now - t0);
        if (dt < 0)
        {
            schedule(t0);
            return 0.f;
        }
        if ((float)dt < fade)
        {
            animating = true;
            return smooth((float)dt / fade);
        }
        return 1.f;
    }
    // a ramp that starts start_ms after t0 and lasts dur_ms (animating while waiting for its start, too)
    float window(uint32_t t0, float start_ms, float dur_ms)
    {
        const int32_t dt = (int32_t)(now - t0);
        if (dt < 0)
        {
            schedule(t0);
            return 0.f;
        }
        const float u = ((float)dt - start_ms) / m::maxf(dur_ms, 1.f);
        if (u < 1.f)
            animating = true;
        return smooth(u);
    }
    float out_after(uint32_t t_end)
    {
        const int32_t dt = (int32_t)(now - t_end);
        if (dt < 0)
        {
            schedule(t_end);
            return 1.f;
        }
        if ((float)dt < fade)
        {
            animating = true;
            return 1.f - smooth((float)dt / fade);
        }
        return 0.f;
    }
};

struct TextFx
{
    Rgb fill;
    float alpha;
    float halo_alpha;
    float shadow_alpha;
    float shadow_dy;
};

struct Emitter
{
    DrawList &dl;
    GlyphCache &cache;
    uint8_t zone;
    ZoneRect clip; // nothing is drawn outside it (subs_layout.h zone invariants)
    uint32_t misses = 0;
    uint32_t clipped = 0;

    DrawCmd *rrect(float x0, float y0, float x1, float y1, float radius, Rgb fill, float fill_a, Rgb stroke = kWhite,
                   float stroke_a = 0.f, float stroke_w = 0.f)
    {
        if (fill_a <= 0.002f && stroke_a <= 0.002f)
            return nullptr;
        if (x0 < clip.x0 || y0 < clip.y0 || x1 > clip.x1 || y1 > clip.y1)
        {
            clipped++;
            x0 = m::maxf(x0, clip.x0), y0 = m::maxf(y0, clip.y0), x1 = m::minf(x1, clip.x1), y1 = m::minf(y1, clip.y1);
            if (x1 <= x0 || y1 <= y0)
                return nullptr;
        }
        DrawCmd *c = dl.push();
        if (!c)
            return nullptr;
        c->kind = Prim::RRect, c->zone = zone;
        c->x0 = x0, c->y0 = y0, c->x1 = x1, c->y1 = y1, c->radius = radius;
        c->color = fill, c->alpha = fill_a, c->stroke = stroke, c->stroke_alpha = stroke_a, c->stroke_w = stroke_w;
        return c;
    }

    void glyph_pass(const TextBlock &tb, float x, float y_top, int plane, Rgb color, float alpha, float dx, float dy)
    {
        if (alpha <= 0.002f)
            return;
        for (int li = 0; li < tb.nlines; li++)
        {
            const LaidLine &ln = tb.lines[li];
            const float base = y_top + tb.ascent + tb.line_height * (float)li;
            for (int i = ln.first; i < ln.first + ln.count; i++)
            {
                const LaidGlyph &g = tb.glyphs[i];
                if (g.space)
                    continue;
                const GlyphEntry *e = cache.get(g.face, g.cp, tb.px);
                if (!e)
                {
                    GlyphMetrics gm;
                    if (plane == 0 && cache.metrics(g.face, g.cp, tb.px, gm) && gm.x1 > gm.x0)
                        misses++;
                    continue;
                }
                const float gx0 = (float)m::floor((double)(x + g.x + dx) + 0.5) + (float)e->ox;
                const float gy0 = (float)m::floor((double)(base + dy) + 0.5) + (float)e->oy;
                const float gx1 = gx0 + (float)e->w, gy1 = gy0 + (float)e->h;
                if (gx0 < clip.x0 || gy0 < clip.y0 || gx1 > clip.x1 || gy1 > clip.y1)
                {
                    clipped++;
                    continue;
                }
                DrawCmd *c = dl.push();
                if (!c)
                    return;
                c->kind = Prim::Glyph, c->zone = zone, c->plane = (uint8_t)plane, c->glyph = e;
                c->x0 = gx0, c->y0 = gy0, c->x1 = gx1, c->y1 = gy1;
                c->color = color, c->alpha = alpha;
            }
        }
    }

    void text(const TextBlock &tb, float x, float y_top, const TextFx &fx, float s)
    {
        if (fx.alpha <= 0.002f || tb.nlines == 0)
            return;
        glyph_pass(tb, x, y_top, 1, kShadow, fx.shadow_alpha * fx.alpha, 0.f, fx.shadow_dy * s);
        glyph_pass(tb, x, y_top, 1, kHalo, fx.halo_alpha * fx.alpha, 0.f, 0.f);
        glyph_pass(tb, x, y_top, 0, fx.fill, fx.alpha, 0.f, 0.f);
    }
};

struct CueText
{
    const char *primary;
    const char *secondary;
    bool primary_latin;
};

// src: a source-language line; one no loaded face can draw completely is treated as absent (subs_text.h)
CueText pick_text(const GlyphSource &fonts, const char *zh, const char *src, uint8_t mode)
{
    if (nonempty(src) && !text_renderable(fonts, src))
        src = "";
    CueText t = {"", "", false};
    if (mode == SUBS_TEXT_SRC_ONLY)
    {
        t.primary = nonempty(src) ? src : zh;
        t.primary_latin = nonempty(src);
        return t;
    }
    t.primary = nonempty(zh) ? zh : src;
    t.primary_latin = !nonempty(zh);
    if (mode == SUBS_TEXT_BILINGUAL && nonempty(zh) && nonempty(src))
        t.secondary = src;
    return t;
}

void append(char *dst, size_t cap, const char *s)
{
    size_t n = strlen(dst);
    while (*s && n + 1 < cap)
        dst[n++] = *s++;
    dst[n] = 0;
}

uint32_t first_cp(const char *s)
{
    return utf8_next(s);
}
uint32_t last_cp(const char *s)
{
    uint32_t cp = 0;
    while (*s)
        cp = utf8_next(s);
    return cp;
}
// two adjacent metadata words need a space unless both sides are CJK (or one already has a space): "black SUV",
// "黑色 SUV", "黑色轿车"
bool needs_space(const char *a, const char *b)
{
    const uint32_t l = last_cp(a), f = first_cp(b);
    return !is_space(l) && !is_space(f) && !(is_cjk(l) && is_cjk(f));
}

// a title, artist or metadata string, or "" when a loaded face cannot draw all of it
const char *drawable(const GlyphSource &fonts, const char *s)
{
    return nonempty(s) && text_renderable(fonts, s) ? s : "";
}

Rgb role_color(uint32_t role)
{
    switch (role)
    {
    case SUBS_ROLE_DISPATCH:
        return kRoleDispatch;
    case SUBS_ROLE_OFFICER:
        return kRoleOfficer;
    case SUBS_ROLE_AIR:
        return kRoleAir;
    default:
        return kRoleDefault;
    }
}
const char *role_label(uint32_t role)
{
    switch (role)
    {
    case SUBS_ROLE_DISPATCH:
        return "调度中心";
    case SUBS_ROLE_OFFICER:
        return "警员";
    case SUBS_ROLE_AIR:
        return "空中支援";
    default:
        return "警频";
    }
}

const char *category_label(uint8_t category)
{
    switch (category)
    {
    case SUBS_PCAT_REPORT:
        return "报案";
    case SUBS_PCAT_PURSUIT:
        return "追捕";
    case SUBS_PCAT_SEARCH:
        return "搜索";
    case SUBS_PCAT_BACKUP:
        return "增援";
    case SUBS_PCAT_STANDDOWN:
        return "解除";
    default:
        return nullptr; // SUBS_PCAT_GENERAL: no tag
    }
}

float block_h(const TextBlock &tb)
{
    return tb.nlines ? tb.height() : 0.f;
}

// ---------------------------------------------------------------------------------------------------------------------
void layout_left(const SubFrameState &st, const TextSource &txt, const SubsConfig &cfg, const Zones &z, Anim &an,
                 GlyphCache &cache, DrawList &dl, LayoutResult &res)
{
    const SubMediaSlot &md = st.media;
    const bool on = (md.channel == SUBS_CH_RADIO && cfg.radio) || (md.channel == SUBS_CH_MUSIC && cfg.music);
    if (!on || md.track_idx == G6SB_NONE)
        return;
    const float s = z.s;
    const GlyphSource &fonts = *cache.source();
    const float zone_a = (md.flags & SUBS_MEDIA_F_ACTIVE) ? 1.f : an.out_after(md.last_seen_ms + cfg.cue_linger_ms);
    if (zone_a <= 0.f)
        return;
    const float bf = (float)cfg.backdrop_pct / 60.f, tf = (float)cfg.text_pct / 100.f;
    const Rgb accent = md.channel == SUBS_CH_MUSIC ? kAccentMusic : kAccentRadio;

    Emitter em{dl, cache, 0, ZoneRect{-1e9f, z.larea.y0, z.larea.x1, z.larea.y1}};
    DrawCmd *veil = dl.push(); // placeholder: drawn first, bounds known at the end
    if (veil)
        veil->kind = Prim::Veil, veil->zone = 0xFF, veil->alpha = 0.f; // zone 0 once it has bounds

    const float x0 = z.lx0, zone_w = z.lw;
    const int zh_px = px_of((float)cfg.font_px, s);
    const int sec_px = px_of((float)cfg.font_px * (float)cfg.secondary_pct / 100.f, s);
    const float top = z.ltop;
    const float text_y = top + (kPillH + kPillGap) * s;
    float content_r = x0, content_b = text_y;

    // the title pill
    const char *title = drawable(fonts, txt.get(md.title_off)), *meta = drawable(fonts, txt.get(md.meta_off));
    float pill_a = 0.f;
    if (cfg.show_title && (nonempty(title) || nonempty(meta)))
        pill_a = an.in(md.track_since_ms) * an.out_after(md.track_since_ms + cfg.title_hold_ms) * zone_a;
    if (pill_a > 0.f)
    {
        TextBlock tt, mt, sep;
        TextOptions o;
        o.max_lines = 1, o.balance = false;
        o.px = px_of(kPillMetaPx, s);
        layout_text(cache, "·", o, sep);
        // the pill (marks 62, gaps 12 + 12, end 24 reference px, the separator, title, artist) fits the zone width
        const float avail = m::maxf(0.f, zone_w - 110.f * s - sep.width);
        o.px = px_of(kPillTitlePx, s);
        o.max_width = avail * 0.646f;
        layout_text(cache, title, o, tt);
        o.px = px_of(kPillMetaPx, s);
        o.max_width = avail * 0.354f;
        layout_text(cache, meta, o, mt);
        const float h = kPillH * s, cy = top + h * 0.5f;
        const float tx = x0 + 62.f * s;
        float w = 62.f * s + tt.width;
        const bool both = tt.nlines && mt.nlines;
        const float sep_x = tx + tt.width + 12.f * s;
        const float meta_x = both ? sep_x + sep.width + 12.f * s : tx;
        if (mt.nlines)
            w = (meta_x - x0) + mt.width;
        w += 24.f * s;
        em.rrect(x0, top, x0 + w, top + h, kPillRadius * s, kPlate, 0.62f * bf * pill_a, kPlateStroke,
                 0.16f * pill_a, 1.5f * s);
        em.rrect(x0 + 12.f * s, top + 13.f * s, x0 + 16.f * s, top + h - 13.f * s, 2.f * s, accent, 0.92f * pill_a);
        if (md.channel == SUBS_CH_MUSIC) // three still equalizer bars
        {
            const float bh[3] = {11.f, 22.f, 15.f};
            for (int i = 0; i < 3; i++)
            {
                const float bx = x0 + (28.f + 8.f * (float)i) * s;
                em.rrect(bx, cy + 11.f * s - bh[i] * s, bx + 4.f * s, cy + 11.f * s, 1.5f * s, accent, 0.95f * pill_a);
            }
        }
        else // a broadcast mark: dot and ring
        {
            const float cx = x0 + 39.f * s;
            em.rrect(cx - 4.f * s, cy - 4.f * s, cx + 4.f * s, cy + 4.f * s, 4.f * s, accent, 0.95f * pill_a);
            em.rrect(cx - 11.f * s, cy - 11.f * s, cx + 11.f * s, cy + 11.f * s, 11.f * s, accent, 0.f, accent,
                     0.8f * pill_a, 2.f * s);
        }
        const TextFx tfx = {rgb_hex(0xF2F2F2), pill_a * tf, 0.45f, 0.f, 0.f};
        const TextFx mfx = {rgb_hex(0xB9BDC6), pill_a * tf, 0.45f, 0.f, 0.f};
        em.text(tt, tx, cy - (tt.ascent + tt.descent) * 0.5f, tfx, s);
        if (both)
            em.text(sep, sep_x, cy - (sep.ascent + sep.descent) * 0.5f, mfx, s);
        if (mt.nlines)
            em.text(mt, meta_x, cy - (mt.ascent + mt.descent) * 0.5f, mfx, s);
        content_r = m::maxf(content_r, x0 + w);
    }

    // Two-row media display: previous cue stacked above (dimmed history, 1 line/track) + current cue below (full brightness).
    // When no current cue is active, the previous cue lingers alone in the primary slot until cue_linger_ms expires.
    const bool has_cur = (md.flags & SUBS_MEDIA_F_CUE) && md.cur.cue_idx != G6SB_NONE;
    const bool has_prev = (md.flags & SUBS_MEDIA_F_PREV) && md.prev.cue_idx != G6SB_NONE;
    float cur_a = 0.f, prev_a = 0.f;
    if (has_cur)
        cur_a = an.in(md.cue_since_ms) * zone_a;
    if (has_prev)
        prev_a = (has_cur ? 0.62f : an.out_after(md.prev_until_ms + cfg.cue_linger_ms)) * zone_a;

    struct CueLayout
    {
        bool ok = false, sec = false, primary_latin = false;
        TextBlock pb, sb;
        float height = 0.f, width = 0.f;
    };
    const auto build_cue = [&](const SubCueText &cue, int max_lines) {
        CueLayout cl;
        const CueText ct = pick_text(fonts, txt.get(cue.zh_off), txt.get(cue.src_off), cfg.text_mode);
        cl.primary_latin = ct.primary_latin;
        TextOptions o;
        o.px = ct.primary_latin ? sec_px + (zh_px - sec_px) / 2 : zh_px;
        o.max_width = zone_w, o.max_lines = max_lines, o.line_gap = 0.28f;
        o.force_face = ct.primary_latin && cache.source()->face_count() > 1 ? 1 : -1;
        if (!layout_text(cache, ct.primary, o, cl.pb))
            return cl;
        o.px = sec_px, o.line_gap = 0.24f;
        o.force_face = cache.source()->face_count() > 1 ? 1 : -1;
        cl.sec = nonempty(ct.secondary) && layout_text(cache, ct.secondary, o, cl.sb);
        cl.height = block_h(cl.pb) + (cl.sec ? kSecGap * s + block_h(cl.sb) : 0.f);
        cl.width = m::maxf(cl.pb.width, cl.sec ? cl.sb.width : 0.f);
        cl.ok = true;
        return cl;
    };

    CueLayout prev_cl = prev_a > 0.002f ? build_cue(md.prev, has_cur ? 1 : 2) : CueLayout{};
    CueLayout cur_cl = cur_a > 0.002f ? build_cue(md.cur, 2) : CueLayout{};
    const float row_gap = kCueRowGap * s;
    const float max_y = z.larea.y1 - kInk;
    bool show_prev = prev_cl.ok, show_cur = cur_cl.ok;
    if (show_prev && show_cur && text_y + prev_cl.height + row_gap + cur_cl.height > max_y)
        show_prev = false; // tight/hostile layout: keep the current cue unclipped

    const auto draw_cue = [&](const CueLayout &cl, float ty, float a) {
        const Rgb fill = cl.primary_latin ? kTextSecondary : kWhite;
        em.text(cl.pb, x0, ty, TextFx{fill, a * tf, 0.80f, 0.32f, 3.f}, s);
        float b = ty + block_h(cl.pb);
        if (cl.sec)
        {
            const float sy = b + kSecGap * s;
            em.text(cl.sb, x0, sy, TextFx{kTextSecondary, a * tf, 0.78f, 0.30f, 2.5f}, s);
            b = sy + block_h(cl.sb);
        }
        content_r = m::maxf(content_r, x0 + cl.width);
        content_b = m::maxf(content_b, b);
    };

    float next_y = text_y;
    if (show_prev)
    {
        draw_cue(prev_cl, next_y, prev_a);
        next_y += prev_cl.height + row_gap;
    }
    if (show_cur)
    {
        const float rise = (1.f - cur_a / m::maxf(zone_a, 0.001f)) * 10.f * s;
        const float ty = m::minf(next_y + rise, m::maxf(text_y, max_y - cur_cl.height));
        draw_cue(cur_cl, ty, cur_a);
    }

    const float any_a = m::maxf(pill_a, m::maxf(cur_a, prev_a));
    if (veil && any_a > 0.002f)
    {
        const float vt = text_y - (text_y - top) * (pill_a / m::maxf(any_a, 0.001f));
        veil->zone = 0;
        veil->x0 = 0.f;
        // the veil reaches past the content by its tail and padding, but never past the zone area (a veil is a soft
        // gradient: cutting it at the area edge is by design and not counted as clipping)
        veil->x1 = m::minf(m::minf(content_r + kVeilTail * s, z.w * 0.55f), z.larea.x1);
        veil->y0 = m::maxf(vt - kVeilPad * s, z.larea.y0);
        veil->y1 = m::minf(m::maxf(content_b, vt + kPillH * s) + kVeilPad * s, z.larea.y1);
        veil->radius = 44.f * s;
        veil->color = rgb_hex(0x000000);
        veil->alpha = any_a * bf;
        veil->stops[0] = 0.36f, veil->stops[1] = 0.24f, veil->stops[2] = 0.10f, veil->stops[3] = 0.f;
    }
    res.left_visible = any_a > 0.002f;
    res.glyph_misses += em.misses;
    res.clipped += em.clipped;
}

// ---------------------------------------------------------------------------------------------------------------------
void layout_right(const SubFrameState &st, const TextSource &txt, const SubsConfig &cfg, const Zones &z, Anim &an,
                  GlyphCache &cache, DrawList &dl, LayoutResult &res)
{
    const SubPoliceSlot &pol = st.police;
    if (!cfg.police || pol.count == 0 || !z.ron)
        return;
    const float s = z.s;
    const GlyphSource &fonts = *cache.source();
    const float bf = (float)cfg.backdrop_pct / 60.f, tf = (float)cfg.text_pct / 100.f;
    // the plates the zone has room for (the oldest lines beyond it are not shown)
    const uint32_t n = m::mini((int)pol.count, (int)z.rlines);
    // A line entering above visible older lines first makes room (its slot grows over the first half of the fade, the
    // older plates sliding down), then fades and slides in over a full fade: plates never overlap. A line entering an
    // empty stack fades in at once.
    float enter[SUBS_POLICE_LINES_MAX] = {}, slot[SUBS_POLICE_LINES_MAX] = {}, alpha[SUBS_POLICE_LINES_MAX] = {};
    float ex[SUBS_POLICE_LINES_MAX] = {};
    for (uint32_t i = 0; i < n; i++)
    {
        const SubPoliceLine &ln = pol.lines[i];
        ex[i] = (ln.flags & SUBS_POLICE_F_ACTIVE) ? 1.f : an.out_after(ln.last_seen_ms + cfg.police_hold_ms);
    }
    float header_a = 0.f;
    bool live = false;
    uint32_t code_off = 0, unit_off = 0;
    uint8_t prio = pol.priority < SUBS_PRIO_COUNT ? pol.priority : 0;
    for (uint32_t i = 0; i < n; i++)
    {
        const SubPoliceLine &ln = pol.lines[i];
        bool older_visible = false;
        for (uint32_t j = i + 1; j < n; j++)
            older_visible |= ex[j] > 0.f && (int32_t)(an.now - pol.lines[j].since_ms) >= 0;
        if (older_visible)
        {
            slot[i] = an.window(ln.since_ms, 0.f, an.fade * 0.5f);
            enter[i] = an.window(ln.since_ms, an.fade * 0.5f, an.fade);
        }
        else
            slot[i] = enter[i] = an.in(ln.since_ms);
        alpha[i] = enter[i] * ex[i] * ((i > 0 && !(ln.flags & SUBS_POLICE_F_ACTIVE)) ? 0.84f : 1.f);
        header_a = m::maxf(header_a, slot[i] * ex[i]);
        live |= (ln.flags & SUBS_POLICE_F_ACTIVE) != 0;
        if (!code_off && ln.code_off && alpha[i] > 0.f)
            code_off = ln.code_off;
        if (!unit_off && ln.unit_off && alpha[i] > 0.f)
            unit_off = ln.unit_off;
        if (ln.priority > prio && ln.priority < SUBS_PRIO_COUNT && alpha[i] > 0.f)
            prio = ln.priority;
    }
    if (header_a <= 0.002f)
        return;
    Emitter em{dl, cache, 1, ZoneRect{z.rarea.x0, z.rarea.y0, 1e9f, z.rarea.y1}};
    const float xr = z.rxr, zw = z.rw;
    float y = z.rtop;
    const int hud_px = px_of((float)cfg.hud_font_px, s);

    // header card: label, DISPATCH, category tag | unit chip, code chip, live mark
    {
        TextBlock lb, lat, cb, ub, tg;
        TextOptions o;
        o.max_lines = 1, o.balance = false;
        o.px = px_of(30.f, s), o.max_width = zw * 0.5f;
        const char *label = drawable(fonts, txt.get(pol.label_off));
        layout_text(cache, nonempty(label) ? label : "警方调度", o, lb);
        o.px = px_of(19.f, s), o.letter_spacing = 2.5f * s;
        o.force_face = fonts.face_count() > 1 ? 1 : -1;
        layout_text(cache, "DISPATCH", o, lat);
        o.px = px_of(21.f, s), o.letter_spacing = 0.5f * s, o.max_width = zw * 0.25f;
        bool has_code = code_off && layout_text(cache, drawable(fonts, txt.get(code_off)), o, cb);
        bool has_unit = unit_off && layout_text(cache, drawable(fonts, txt.get(unit_off)), o, ub);
        const char *cat = category_label(pol.category);
        o.force_face = -1, o.letter_spacing = 1.f * s;
        bool has_cat = cat && layout_text(cache, cat, o, tg);
        const float h = kHeaderH * s, cy = y + h * 0.5f;
        const float chip_pad = 12.f * s, chip_gap = 10.f * s, tag_pad = 10.f * s, tag_gap = 16.f * s;
        const float base = 32.f * s + lb.width + 14.f * s + lat.width + 28.f * s + 44.f * s;
        const auto width_of = [&] {
            float w = base;
            if (has_cat)
                w += tag_gap + tg.width + 2.f * tag_pad;
            if (has_code)
                w += cb.width + 2.f * chip_pad + chip_gap;
            if (has_unit)
                w += ub.width + 2.f * chip_pad + chip_gap;
            return w;
        };
        // a narrow zone drops the unit chip first, then the category tag, then the code chip
        if (width_of() > zw)
            has_unit = false;
        if (width_of() > zw)
            has_cat = false;
        if (width_of() > zw)
            has_code = false;
        const float w = m::clampf(width_of(), m::minf(kHeaderMinW * s, zw), zw);
        const float x0 = xr - w;
        const Rgb tone = kPrioTone[prio];
        em.rrect(x0, y, xr, y + h, 14.f * s, kPlate, 0.60f * bf * header_a, tone, 0.55f * header_a, 2.f * s);
        em.rrect(x0 + 12.f * s, y + 16.f * s, x0 + 18.f * s, y + h - 16.f * s, 3.f * s, tone, 0.85f * header_a);
        const TextFx lfx = {kWhite, header_a * tf, 0.45f, 0.f, 0.f};
        const TextFx mfx = {kMuted, header_a * tf, 0.40f, 0.f, 0.f};
        float tx = x0 + 32.f * s;
        em.text(lb, tx, cy - (lb.ascent + lb.descent) * 0.5f, lfx, s);
        tx += lb.width + 14.f * s;
        em.text(lat, tx, cy - (lat.ascent + lat.descent) * 0.5f + 1.f * s, mfx, s);
        tx += lat.width;
        if (has_cat) // the incident category: a quiet outlined tag in the priority tone
        {
            const float t0 = tx + tag_gap, tw = tg.width + 2.f * tag_pad, th = 34.f * s;
            em.rrect(t0, cy - th * 0.5f, t0 + tw, cy + th * 0.5f, 6.f * s, tone, 0.10f * header_a, tone,
                     0.50f * header_a, 1.5f * s);
            em.text(tg, t0 + tag_pad, cy - (tg.ascent + tg.descent) * 0.5f,
                    TextFx{rgb_hex(0xE6E8EC), header_a * tf, 0.3f, 0.f, 0.f}, s);
        }
        // chips and the live mark, right-aligned
        float cx = xr - 44.f * s;
        const float dot_c = xr - 26.f * s;
        if (live)
            em.rrect(dot_c - 7.f * s, cy - 7.f * s, dot_c + 7.f * s, cy + 7.f * s, 7.f * s,
                     prio >= SUBS_PRIO_URGENT ? kCritical : tone, 0.95f * header_a);
        else
            em.rrect(dot_c - 7.f * s, cy - 7.f * s, dot_c + 7.f * s, cy + 7.f * s, 7.f * s, tone, 0.f, tone,
                     0.7f * header_a, 2.f * s);
        const TextBlock *chips[2] = {has_unit ? &ub : nullptr, has_code ? &cb : nullptr};
        for (int k = 0; k < 2; k++)
        {
            if (!chips[k])
                continue;
            const TextBlock &tb = *chips[k];
            const float cw = tb.width + 2.f * chip_pad, ch = 38.f * s;
            const float c0 = cx - cw;
            const bool crit = k == 1 && prio == SUBS_PRIO_CRITICAL;
            em.rrect(c0, cy - ch * 0.5f, cx, cy + ch * 0.5f, 6.f * s, crit ? kCritical : kWhite,
                     (crit ? 0.22f : 0.06f) * header_a, crit ? kCritical : kWhite, (crit ? 0.9f : 0.26f) * header_a,
                     1.5f * s);
            em.text(tb, c0 + chip_pad, cy - (tb.ascent + tb.descent) * 0.5f,
                    TextFx{crit ? rgb_hex(0xFFD9DC) : rgb_hex(0xE6E8EC), header_a * tf, 0.3f, 0.f, 0.f}, s);
            cx = c0 - chip_gap;
        }
        y += h + kPlateGap * s;
    }

    // the plates, newest first
    for (uint32_t i = 0; i < n; i++)
    {
        const SubPoliceLine &ln = pol.lines[i];
        const float a = alpha[i];
        if (a <= 0.002f && !(slot[i] > 0.f && ex[i] > 0.f))
            continue;
        const uint32_t role = SUBS_CUE_ROLE(ln.role_flags);
        const Rgb rc = role_color(role);
        const CueText ct = pick_text(fonts, txt.get(ln.zh_off), txt.get(ln.src_off), cfg.text_mode);
        // location  ·  colour vehicle (items no loaded face can draw are left out)
        char meta[256] = {0};
        const char *loc = drawable(fonts, txt.get(ln.location_off)), *veh = drawable(fonts, txt.get(ln.vehicle_off)),
                   *col = drawable(fonts, txt.get(ln.color_off));
        if (nonempty(loc))
            append(meta, sizeof(meta), loc);
        if (nonempty(col) || nonempty(veh))
        {
            if (meta[0])
                append(meta, sizeof(meta), "  ·  ");
            append(meta, sizeof(meta), col);
            if (nonempty(col) && nonempty(veh) && needs_space(col, veh))
                append(meta, sizeof(meta), " ");
            append(meta, sizeof(meta), veh);
        }
        TextBlock badge, pb, sb, mb;
        TextOptions o;
        o.max_lines = 1, o.balance = false, o.px = px_of(21.f, s);
        layout_text(cache, role_label(role), o, badge);
        const float pad_l = 24.f * s, pad_t = 16.f * s;
        const float badge_w = badge.width + 20.f * s, badge_h = 36.f * s;
        const float body_off = pad_l + badge_w + 18.f * s;
        const float body_max = zw - body_off - 24.f * s;
        o.max_width = body_max, o.max_lines = 2, o.balance = true, o.px = ct.primary_latin ? hud_px * 9 / 10 : hud_px;
        o.line_gap = 0.26f;
        o.force_face = ct.primary_latin && fonts.face_count() > 1 ? 1 : -1;
        if (!layout_text(cache, ct.primary, o, pb))
            continue;
        o.max_lines = 1, o.balance = false, o.px = px_of((float)cfg.hud_font_px * 0.78f, s);
        o.force_face = fonts.face_count() > 1 ? 1 : -1;
        const bool sec = nonempty(ct.secondary) && layout_text(cache, ct.secondary, o, sb);
        o.px = px_of((float)cfg.hud_font_px * 0.68f, s), o.force_face = -1;
        const bool hasm = meta[0] && layout_text(cache, meta, o, mb);
        float body_h = block_h(pb);
        if (sec)
            body_h += 6.f * s + block_h(sb);
        if (hasm)
            body_h += 8.f * s + block_h(mb);
        const float ph = pad_t * 2.f + m::maxf(badge_h, body_h);
        if (y + ph > z.rarea.y1) // no room below: this and the older plates are not shown
            break;
        float bw = pb.width;
        if (sec)
            bw = m::maxf(bw, sb.width);
        if (hasm)
            bw = m::maxf(bw, mb.width + 22.f * s);
        const float pw = m::clampf(body_off + bw + 24.f * s, m::minf(kPlateMinW * s, zw), zw);
        const float slide = (1.f - enter[i]) * kSlide * s;
        const float x0 = xr - pw + slide, x1 = xr + slide;
        em.rrect(x0, y, x1, y + ph, 6.f * s, kPlate, 0.60f * bf * a, kPlateStroke, 0.18f * a, 1.5f * s);
        em.rrect(x0 + 8.f * s, y + 10.f * s, x0 + 14.f * s, y + ph - 10.f * s, 3.f * s, rc, 0.80f * a);
        const float bx = x0 + pad_l, by = y + pad_t;
        em.rrect(bx, by, bx + badge_w, by + badge_h, 5.f * s, rc, 0.09f * a, rc, 0.34f * a, 1.5f * s);
        em.text(badge, bx + 10.f * s, by + badge_h * 0.5f - (badge.ascent + badge.descent) * 0.5f,
                TextFx{rc, a * tf, 0.3f, 0.f, 0.f}, s);
        const float tx = x0 + body_off;
        float ty = y + pad_t;
        if (pb.nlines == 1 && !sec && !hasm) // a lone line centres on the badge
            ty += m::maxf(0.f, (badge_h - (pb.ascent + pb.descent)) * 0.5f);
        em.text(pb, tx, ty, TextFx{ct.primary_latin ? kPoliceSecondary : kWhite, a * tf, 0.55f, 0.f, 0.f}, s);
        ty += block_h(pb);
        if (sec)
        {
            ty += 6.f * s;
            em.text(sb, tx, ty, TextFx{kPoliceSecondary, a * tf, 0.5f, 0.f, 0.f}, s);
            ty += block_h(sb);
        }
        if (hasm)
        {
            ty += 8.f * s;
            const float mcy = ty + (mb.ascent + mb.descent) * 0.5f;
            em.rrect(tx, mcy - 4.f * s, tx + 8.f * s, mcy + 4.f * s, 4.f * s, rc, 0.85f * a); // location mark
            em.text(mb, tx + 22.f * s, ty, TextFx{kMuted, a * tf, 0.45f, 0.f, 0.f}, s);
        }
        y += (ph + kPlateGap * s) * slot[i];
    }
    res.right_visible = true;
    res.glyph_misses += em.misses;
    res.clipped += em.clipped;
}

} // namespace

void zone_areas(const SubsConfig &cfg, uint32_t width, uint32_t height, ZoneRect &left, ZoneRect &right,
                const GlyphSource *fonts)
{
    const Zones z = resolve_zones(cfg, width, height, fonts);
    left = z.larea, right = z.rarea;
}

void build_layout(const SubFrameState &st, const TextSource &txt, const SubsConfig &cfg,
                  uint32_t now_ms, uint32_t width, uint32_t height, GlyphCache &cache, DrawList &out,
                  LayoutResult &res)
{
    out.clear();
    res = LayoutResult{};
    cache.begin_frame();
    const Zones z = resolve_zones(cfg, width, height, cache.source());
    res.left_area = z.larea, res.right_area = z.rarea, res.right_lines = z.rlines;
    if (st.magic != SUBS_STATE_MAGIC || st.version != SUBS_STATE_VERSION || (st.flags & SUBS_STATE_F_HIDE) ||
        width == 0 || height == 0)
        return;
    Anim an;
    an.now = (st.flags & SUBS_STATE_F_PAUSED) ? st.now_ms : now_ms;
    an.fade = (float)(cfg.fade_ms ? cfg.fade_ms : 1u);
    layout_left(st, txt, cfg, z, an, cache, out, res);
    layout_right(st, txt, cfg, z, an, cache, out, res);
    res.animating = an.animating && !(st.flags & SUBS_STATE_F_PAUSED);
    res.next_event_ms = an.next;
}

} // namespace subs
