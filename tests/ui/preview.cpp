// preview.cpp - host visual preview of the subtitle overlay on a synthetic 3840 x 2160 frame, through the same code the
// console runs: layout -> raster -> display-format tiles -> 64KB_R_X blend into a tiled frame -> detile -> PNG.
//
//   preview <cjk_font> <latin_font|-> <out_dir>
//
// Writes into out_dir:
//   preview-sdr.png              3840 x 2160, SDR RGBA8 path
//   preview-sdr-1080.png         the same, 2x box-downscaled
//   preview-hdr-tonemapped.png   1920 x 1080: the HDR10 path (PQ BT.2020) decoded back to SDR for viewing
//   preview-crop-left.png        1:1 crop of the radio / music zone
//   preview-crop-right.png       1:1 crop of the police zone
//   preview-radio-1080.png       a radio talk segment (left zone only)
//   preview-police-timeline.png  the police zone at four moments of a new dispatch line (enter, settle, hold, exit)
// The background (sky, skyline, sea, a mock minimap / native subtitle / wanted HUD) is synthetic: no game asset is used.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../src/common/subs_format.h"
#include "../../src/ui/subs_color.h"
#include "../../src/ui/subs_draw.h"
#include "../../src/ui/subs_font_stb.h"
#include "../../src/ui/subs_render.h"
#include "../../src/ui/subs_text.h"
#include "../../src/ui/subs_tile.h"
#include "png_write.h"
#include "scene.h"

using namespace subs;
using Clock = std::chrono::steady_clock;

static constexpr uint32_t W = 3840, H = 2160;
static const uint32_t GW = tile_grid_w(W), GH = tile_grid_h(H);

static std::vector<uint8_t> load(const char *path)
{
    std::vector<uint8_t> v;
    FILE *f = std::fopen(path, "rb");
    if (!f)
        return v;
    std::fseek(f, 0, SEEK_END);
    v.resize((size_t)std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(v.data(), 1, v.size(), f) != v.size())
        v.clear();
    std::fclose(f);
    return v;
}

static void *aligned(size_t n)
{
    void *p = _aligned_malloc(n, 64);
    std::memset(p, 0, n);
    return p;
}

static double ms_since(Clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

// ---- the synthetic scene, in linear light (BT.709), plus an HDR boost for highlights ----
struct Lin
{
    float r, g, b, boost;
};
static float sl(int c)
{
    return (float)srgb_to_linear(c / 255.0);
}
static Lin mixl(Lin a, Lin b, float t)
{
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.boost + (b.boost - a.boost) * t};
}
static Lin hexl(uint32_t v, float boost = 1.f)
{
    return {sl((v >> 16) & 255), sl((v >> 8) & 255), sl(v & 255), boost};
}
static float hash2(int x, int y)
{
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) & 0xFFFF) / 65535.f;
}

static void make_background(std::vector<Lin> &img)
{
    img.resize((size_t)W * H);
    const float horizon = 0.635f * H;
    const float sun_x = 0.30f * W, sun_y = 0.615f * H, sun_r = 0.075f * H;
    // skyline heights per 24 px column block
    std::vector<float> sky_h(W / 24 + 1);
    for (size_t i = 0; i < sky_h.size(); i++)
    {
        const float n = hash2((int)i / 3, 7) * 0.6f + hash2((int)i, 3) * 0.4f;
        const float tall = (i > 70 && i < 110) ? 1.9f : (i > 120 && i < 135) ? 1.5f : 1.f;
        sky_h[i] = (0.025f + n * 0.09f) * H * tall;
    }
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
        {
            Lin c;
            const float fy = (float)y / H;
            if (y < horizon)
            {
                // sky: indigo -> magenta -> orange at the horizon
                const float t = fy / 0.635f;
                c = t < 0.55f ? mixl(hexl(0x161238), hexl(0x7A2C6E), t / 0.55f)
                              : mixl(hexl(0x7A2C6E), hexl(0xF2905A), (t - 0.55f) / 0.45f);
                // sun and its glow
                const float dx = (float)x - sun_x, dy = (float)y - sun_y, d = std::sqrt(dx * dx + dy * dy);
                if (d < sun_r)
                    c = mixl(c, hexl(0xFFE2B0, 6.f), 0.97f);
                else
                {
                    const float g = std::exp(-(d - sun_r) / (0.10f * H)) * 0.55f;
                    c = mixl(c, hexl(0xFFB070, 2.f), g);
                }
                // clouds: soft horizontal bands
                const float band = std::sin(fy * 70.f + std::sin((float)x * 0.0021f) * 2.f);
                if (fy > 0.22f && fy < 0.48f && band > 0.86f)
                    c = mixl(c, hexl(0xE58AA0), (band - 0.86f) * 3.f);
                // skyline silhouettes with lit windows
                const uint32_t col = x / 24;
                const float top = horizon - sky_h[col];
                if ((float)y > top)
                {
                    c = mixl(hexl(0x1E1028), hexl(0x2B1736), (horizon - (float)y) / (0.2f * H));
                    if ((x % 24) > 5 && (x % 24) < 11 && (y % 30) > 8 && (y % 30) < 18 && hash2(x / 24, y / 30) > 0.62f)
                        c = hexl(0xFFC872, 1.6f);
                }
            }
            else
            {
                // sea with the sun's reflection column
                const float t = (fy - 0.635f) / 0.365f;
                c = mixl(hexl(0x2A2F5C), hexl(0x0B1022), t);
                const float dx = std::fabs((float)x - sun_x) / (sun_r * (1.2f + t * 2.5f));
                const float shimmer = 0.5f + 0.5f * std::sin((float)y * 0.9f + std::sin((float)x * 0.05f) * 3.f);
                if (dx < 1.f)
                    c = mixl(c, hexl(0xFFC890, 4.f), (1.f - dx) * (1.f - dx) * shimmer * (1.f - t * 0.7f));
                // foreground road
                if (fy > 0.90f)
                {
                    c = hexl(0x14141A);
                    if (fy > 0.945f && fy < 0.95f && (x / 160) % 2 == 0)
                        c = hexl(0xC8B060, 1.2f);
                }
            }
            img[(size_t)y * W + x] = c;
        }
}

// ---- a mock HUD drawn with the renderer's own primitives (zone 0 of a separate list) ----
struct HudBuilder
{
    DrawList &dl;
    GlyphCache &cache;
    void rrect(float x0, float y0, float x1, float y1, float r, Rgb f, float fa, Rgb s = {255, 255, 255}, float sa = 0,
               float sw = 0)
    {
        DrawCmd *c = dl.push();
        c->kind = Prim::RRect, c->zone = 0, c->x0 = x0, c->y0 = y0, c->x1 = x1, c->y1 = y1, c->radius = r;
        c->color = f, c->alpha = fa, c->stroke = s, c->stroke_alpha = sa, c->stroke_w = sw;
    }
    void text(const char *s, float x, float y_top, int px, Rgb col, float halo, bool center = false, int face = -1)
    {
        TextBlock tb;
        TextOptions o;
        o.px = px, o.max_lines = 1, o.balance = false, o.force_face = face, o.max_width = 3000;
        if (!layout_text(cache, s, o, tb))
            return;
        if (center)
            x -= tb.width * 0.5f;
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < tb.lines[0].count; i++)
            {
                const LaidGlyph &g = tb.glyphs[i];
                const GlyphEntry *e = g.space ? nullptr : cache.get(g.face, g.cp, px);
                if (!e)
                    continue;
                DrawCmd *c = dl.push();
                c->kind = Prim::Glyph, c->zone = 0, c->plane = pass == 0 ? 1 : 0, c->glyph = e;
                c->x0 = std::floor(x + g.x + 0.5f) + e->ox, c->y0 = std::floor(y_top + tb.ascent + 0.5f) + e->oy;
                c->x1 = c->x0 + e->w, c->y1 = c->y0 + e->h;
                c->color = pass == 0 ? Rgb{0, 0, 0} : col, c->alpha = pass == 0 ? halo : 1.f;
            }
    }
};

static void build_mock_hud(DrawList &dl, GlyphCache &cache)
{
    dl.clear();
    cache.begin_frame();
    HudBuilder hb{dl, cache};
    // minimap (bottom left)
    hb.rrect(72, 1668, 640, 2088, 26, {12, 16, 22}, 0.78f, {255, 255, 255}, 0.55f, 4);
    hb.rrect(92, 1688, 620, 2068, 18, {40, 70, 60}, 0.55f);
    for (int i = 0; i < 7; i++)
        hb.rrect(92 + i * 80.f, 1688, 96 + i * 80.f, 2068, 2, {120, 150, 140}, 0.35f);
    hb.rrect(346, 1858, 366, 1878, 10, {255, 255, 255}, 0.95f);
    hb.rrect(92, 2040, 620, 2068, 0, {60, 190, 90}, 0.85f);
    // native story subtitle (bottom centre) - the band the overlay must never cover
    hb.text("（剧情字幕区域 · native story subtitles stay here）", W * 0.5f, 1890, 52, {255, 255, 255}, 0.9f, true);
    // wanted level and cash (top right)
    hb.text("$1,250,000", W - 110.f - 400.f, 70, 64, {120, 220, 130}, 0.9f, false, 1);
    for (int i = 0; i < 5; i++)
        hb.rrect(W - 110.f - 70.f * (5 - i), 180, W - 110.f - 70.f * (5 - i) + 52, 232, 10,
                 i < 3 ? Rgb{255, 255, 255} : Rgb{90, 90, 90}, i < 3 ? 0.95f : 0.6f);
}

// sRGB-space "over" of a premultiplied 16-bit canvas onto the scene (UI composited in display encoding)
static void composite_hud(std::vector<Lin> &img, const Canvas &cv)
{
    for (int y = 0; y < cv.h; y++)
        for (int x = 0; x < cv.w; x++)
        {
            const uint16_t *p = cv.px + ((size_t)y * cv.w + x) * 4;
            if (!p[3])
                continue;
            Lin &c = img[(size_t)(y + cv.y0) * W + (x + cv.x0)];
            const float a = p[3] / 65535.f;
            float rgb[3] = {c.r, c.g, c.b};
            for (int k = 0; k < 3; k++)
            {
                const float enc = (float)linear_to_srgb(rgb[k]) * (1 - a) + p[k] / 65535.f;
                rgb[k] = (float)srgb_to_linear(std::min(1.f, enc));
            }
            c = {rgb[0], rgb[1], rgb[2], c.boost + (1.f - c.boost) * a};
        }
}

static void frame_sdr(const std::vector<Lin> &img, std::vector<uint32_t> &tiled)
{
    std::vector<uint32_t> lin((size_t)W * H);
    for (size_t i = 0; i < lin.size(); i++)
    {
        const Lin &c = img[i];
        const uint32_t r = (uint32_t)std::lround(linear_to_srgb(c.r) * 255), g = (uint32_t)std::lround(linear_to_srgb(c.g) * 255),
                       b = (uint32_t)std::lround(linear_to_srgb(c.b) * 255);
        lin[i] = r | (g << 8) | (b << 16) | (255u << 24);
    }
    tiled.assign((size_t)GW * GH * kTileTexels, 0);
    tile_from_linear(lin.data(), W, H, GW, GH, tiled.data());
}

static void frame_hdr(const std::vector<Lin> &img, std::vector<uint32_t> &tiled, double paper_white)
{
    std::vector<uint32_t> lin((size_t)W * H);
    for (size_t i = 0; i < lin.size(); i++)
    {
        const Lin &c = img[i];
        const double in[3] = {c.r, c.g, c.b};
        double o[3];
        bt709_to_bt2020(in, o);
        uint32_t v = 3u << 30;
        for (int k = 0; k < 3; k++)
            v |= (uint32_t)std::lround(pq_encode(std::max(0.0, o[k]) * paper_white * c.boost) * 1023.0) << (10 * k);
        lin[i] = v;
    }
    tiled.assign((size_t)GW * GH * kTileTexels, 0);
    tile_from_linear(lin.data(), W, H, GW, GH, tiled.data());
}

// a tiled display frame -> RGB8 (SDR as is; HDR decoded, BT.2020 -> BT.709, paper white = 1.0, clipped)
static void to_rgb(const std::vector<uint32_t> &tiled, bool hdr, double paper_white, std::vector<uint8_t> &rgb)
{
    std::vector<uint32_t> lin((size_t)W * H);
    detile(tiled.data(), GW, W, H, lin.data());
    rgb.resize((size_t)W * H * 3);
    std::vector<double> lut(1024);
    for (int c = 0; c < 1024; c++)
        lut[c] = pq_code_to_nits(c) / paper_white;
    for (size_t i = 0; i < lin.size(); i++)
    {
        const uint32_t v = lin[i];
        if (!hdr)
        {
            rgb[i * 3] = v & 255, rgb[i * 3 + 1] = (v >> 8) & 255, rgb[i * 3 + 2] = (v >> 16) & 255;
            continue;
        }
        const double r20 = lut[v & 1023], g20 = lut[(v >> 10) & 1023], b20 = lut[(v >> 20) & 1023];
        const double r = 1.660491 * r20 - 0.587641 * g20 - 0.072850 * b20;
        const double g = -0.124550 * r20 + 1.132900 * g20 - 0.008349 * b20;
        const double b = -0.018151 * r20 - 0.100579 * g20 + 1.118730 * b20;
        rgb[i * 3] = (uint8_t)std::lround(linear_to_srgb(r) * 255);
        rgb[i * 3 + 1] = (uint8_t)std::lround(linear_to_srgb(g) * 255);
        rgb[i * 3 + 2] = (uint8_t)std::lround(linear_to_srgb(b) * 255);
    }
}

static std::vector<uint8_t> half(const std::vector<uint8_t> &rgb, uint32_t w, uint32_t h)
{
    std::vector<uint8_t> o((size_t)(w / 2) * (h / 2) * 3);
    for (uint32_t y = 0; y < h / 2; y++)
        for (uint32_t x = 0; x < w / 2; x++)
            for (int k = 0; k < 3; k++)
            {
                const size_t a = ((size_t)(2 * y) * w + 2 * x) * 3 + k, b = a + (size_t)w * 3;
                o[((size_t)y * (w / 2) + x) * 3 + k] = (uint8_t)((rgb[a] + rgb[a + 3] + rgb[b] + rgb[b + 3] + 2) / 4);
            }
    return o;
}

static std::vector<uint8_t> crop(const std::vector<uint8_t> &rgb, uint32_t x0, uint32_t y0, uint32_t cw, uint32_t ch)
{
    std::vector<uint8_t> o((size_t)cw * ch * 3);
    for (uint32_t y = 0; y < ch; y++)
        std::memcpy(&o[(size_t)y * cw * 3], &rgb[((size_t)(y0 + y) * W + x0) * 3], (size_t)cw * 3);
    return o;
}

int main(int argc, char **argv)
{
    if (argc < 4)
    {
        std::printf("usage: preview <cjk_font> <latin_font|-> <out_dir>\n");
        return 2;
    }
    const std::string out = argv[3];
    std::vector<uint8_t> cjk = load(argv[1]), latin = std::strcmp(argv[2], "-") ? load(argv[2]) : std::vector<uint8_t>();
    if (cjk.empty())
    {
        std::printf("cannot read %s\n", argv[1]);
        return 2;
    }
    void *scratch = aligned(StbFontSource::kScratchBytes);
    StbFontSource src;
    src.init(scratch, StbFontSource::kScratchBytes);
    const int f0 = src.add_face(cjk.data(), cjk.size());
    const int f1 = latin.empty() ? -1 : src.add_face(latin.data(), latin.size());
    std::printf("fonts: CJK face %d (%.1f MiB), Latin face %d (%.2f MiB)\n", f0, cjk.size() / 1048576.0, f1,
                latin.size() / 1048576.0);
    if (f0 != 0)
        return 2;

    SubsConfig cfg;
    subs_config_defaults(&cfg);
    // the tile budget the zone areas imply with these faces (docs/RENDER_ARCH.md section 11)
    {
        const auto tiles = [](float a0, float a1) { // tiles an extent [a0, a1] can touch (a pixel past each edge)
            const int lo = ((int)std::floor(a0) - 1) / 128, hi = ((int)std::floor(a1) + 1) / 128;
            return hi >= lo ? hi - lo + 1 : 0;
        };
        for (int lines = 2; lines <= 4; lines++)
        {
            SubsConfig c = cfg;
            c.police_lines = (uint8_t)lines;
            ZoneRect la, ra, na, nr;
            zone_areas(c, W, H, la, ra, &src);
            zone_areas(c, W, H, na, nr, nullptr);
            const int lw = tiles(la.x0, la.x1), lh = tiles(la.y0, la.y1), rw = tiles(ra.x0, ra.x1),
                      rh = tiles(ra.y0, ra.y1), nrh = tiles(nr.y0, nr.y1);
            std::printf("tile bound, police lines %d: left %d x %d + right %d x %d = %d tiles (right [%.0f %.0f %.0f %.0f];"
                        " nominal metrics: right y1 %.0f, %d rows)\n",
                        lines, lw, lh, rw, rh, lw * lh + rw * rh, ra.x0, ra.y0, ra.x1, ra.y1, nr.y1, nrh);
        }
    }
    const size_t need = Renderer::required_bytes(cfg);
    void *mem = aligned(need);
    Renderer *r = new Renderer();
    if (!r->init(mem, need, cfg, &src, W, H))
        return 3;
    const uint32_t cap = 64;
    TileLayer L{}, R{};
    void *lm = aligned(layer_bytes(cap)), *rm = aligned(layer_bytes(cap));
    layer_init(L, lm, layer_bytes(cap), cap, 0);
    layer_init(R, rm, layer_bytes(cap), cap, 1);

    // background + mock HUD
    auto t0 = Clock::now();
    std::vector<Lin> bg;
    make_background(bg);
    {
        DrawList *hud = new DrawList();
        build_mock_hud(*hud, r->cache());
        Canvas cv{(uint16_t *)aligned((size_t)W * H * 8), 0, 0, (int)W, (int)H};
        raster_zone(*hud, 0, r->cache(), cv);
        composite_hud(bg, cv);
        _aligned_free(cv.px);
        delete hud;
    }
    std::printf("background: %.0f ms\n", ms_since(t0));

    const uint32_t T = 1000000;
    Scene sc = make_scene(SceneKind::MusicAndPolice, T);
    Renderer::Output o;

    // SDR: cold glyph cache, then warm (a forced redraw at the same content)
    t0 = Clock::now();
    r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, false, L, R, o);
    const double cold = ms_since(t0);
    const GlyphCacheStats gs = r->cache().stats();
    r->set_config(cfg);
    t0 = Clock::now();
    r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, false, L, R, o);
    const double warm = ms_since(t0);
    t0 = Clock::now();
    Renderer::Output o2;
    r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, false, L, R, o2);
    const double idle = ms_since(t0);
    std::printf("render SDR: cold %.1f ms (%llu glyphs rasterized), warm %.1f ms, unchanged %.3f ms (changed %d/%d)\n",
                cold, (unsigned long long)gs.misses, warm, idle, o2.changed[0], o2.changed[1]);
    std::printf("layers: left %u tiles, right %u tiles (%u overflow), %u draw commands, %u glyph misses\n", L.count,
                R.count, L.overflow + R.overflow, o.draw_cmds, o.layout.glyph_misses);
    std::printf("stb arena peak %.1f KiB, atlas %u/%u pages, %u cells\n", src.arena().peak / 1024.0,
                r->cache().stats().pages_used, r->cache().stats().pages_total, r->cache().stats().cells_live);

    std::vector<uint32_t> frame;
    std::vector<uint8_t> rgb;
    frame_sdr(bg, frame);
    t0 = Clock::now();
    blend_layer(frame.data(), L, true);
    blend_layer(frame.data(), R, true);
    std::printf("blend SDR (host AVX2, cached memory): %.3f ms for %u tiles\n", ms_since(t0), L.count + R.count);
    to_rgb(frame, false, cfg.paper_white_nits, rgb);
    const std::string p_sdr = out + "/preview-sdr.png";
    pngw::write_png(p_sdr.c_str(), rgb.data(), W, H);
    const std::vector<uint8_t> h1 = half(rgb, W, H);
    pngw::write_png((out + "/preview-sdr-1080.png").c_str(), h1.data(), W / 2, H / 2);
    {
        const ZoneRect &la = o.layout.left_area, &ra = o.layout.right_area;
        const uint32_t lx = 0, ly = (uint32_t)std::max(0.f, la.y0 - 40), lw = 1800, lh = (uint32_t)(la.y1 - la.y0 + 80);
        const std::vector<uint8_t> cl = crop(rgb, lx, ly, lw, lh);
        pngw::write_png((out + "/preview-crop-left.png").c_str(), cl.data(), lw, lh);
        const uint32_t rx = (uint32_t)std::max(0.f, ra.x0 - 120), ry = (uint32_t)std::max(0.f, ra.y0 - 40);
        const uint32_t rw = W - rx, rh = std::min(H - ry, (uint32_t)(ra.y1 - ra.y0 + 80));
        const std::vector<uint8_t> cr = crop(rgb, rx, ry, rw, rh);
        pngw::write_png((out + "/preview-crop-right.png").c_str(), cr.data(), rw, rh);
    }

    // HDR10: the same picture through the PQ path
    t0 = Clock::now();
    r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, L, R, o);
    const double hdr_ms = ms_since(t0);
    uint32_t max_code = 0;
    for (uint32_t i = 0; i < L.count * kTileTexels; i++)
        for (int k = 0; k < 3; k++)
            max_code = std::max(max_code, (L.col[i] >> (10 * k)) & 1023u);
    frame_hdr(bg, frame, cfg.paper_white_nits);
    blend_layer(frame.data(), L, true);
    blend_layer(frame.data(), R, true);
    to_rgb(frame, true, cfg.paper_white_nits, rgb);
    const std::vector<uint8_t> h2 = half(rgb, W, H);
    pngw::write_png((out + "/preview-hdr-tonemapped.png").c_str(), h2.data(), W / 2, H / 2);
    std::printf("render HDR: %.1f ms; brightest overlay PQ code %u = %.1f cd/m2 (paper white %u)\n", hdr_ms, max_code,
                pq_code_to_nits(max_code), cfg.paper_white_nits);

    // radio talk segment
    {
        Scene rs = make_scene(SceneKind::RadioTalk, T);
        r->render(rs.st, rs.pool.ptr(), rs.pool.size(), T, false, L, R, o);
        frame_sdr(bg, frame);
        blend_layer(frame.data(), L, true);
        if (o.layout.right_visible)
            blend_layer(frame.data(), R, true);
        to_rgb(frame, false, cfg.paper_white_nits, rgb);
        const std::vector<uint8_t> h3 = half(rgb, W, H);
        pngw::write_png((out + "/preview-radio-1080.png").c_str(), h3.data(), W / 2, H / 2);
    }

    // police timeline: a new dispatch line at +60 ms, +150 ms, +2 s, and fading out after its hold
    {
        const uint32_t dts[4] = {60, 150, 2000, 0};
        std::vector<std::vector<uint8_t>> crops;
        uint32_t cw = 0, ch = 0;
        for (int k = 0; k < 4; k++)
        {
            Scene ps = make_scene(SceneKind::MusicAndPolice, T);
            SubPoliceLine &a = ps.st.police.lines[0];
            uint32_t now = T;
            if (k < 3)
                a.since_ms = T - dts[k];
            else // audio ended 1 s ago at T - 1000; evaluate inside the exit fade
            {
                a.flags = 0, a.since_ms = T - 6000, a.last_seen_ms = T - 1000;
                ps.st.police.lines[1].last_seen_ms = T - 1000, ps.st.police.lines[2].last_seen_ms = T - 1000;
                now = T - 1000 + cfg.police_hold_ms + cfg.fade_ms / 2;
            }
            r->render(ps.st, ps.pool.ptr(), ps.pool.size(), now, false, L, R, o);
            frame_sdr(bg, frame);
            blend_layer(frame.data(), R, true);
            to_rgb(frame, false, cfg.paper_white_nits, rgb);
            const ZoneRect &ra = o.layout.right_area;
            const uint32_t rx = (uint32_t)std::max(0.f, ra.x0 - 60), ry = (uint32_t)std::max(0.f, ra.y0 - 30);
            cw = W - rx, ch = std::min(H - ry, (uint32_t)(ra.y1 - ra.y0 + 60));
            crops.push_back(crop(rgb, rx, ry, cw, ch));
        }
        // 2 x 2 sheet at half size
        const uint32_t hw = cw / 2, hh = ch / 2;
        std::vector<uint8_t> sheet((size_t)hw * 2 * hh * 2 * 3, 0);
        for (int k = 0; k < 4; k++)
        {
            std::vector<uint8_t> hc((size_t)hw * hh * 3);
            for (uint32_t y = 0; y < hh; y++)
                for (uint32_t x = 0; x < hw; x++)
                    for (int c = 0; c < 3; c++)
                    {
                        const size_t a = ((size_t)(2 * y) * cw + 2 * x) * 3 + c, b = a + (size_t)cw * 3;
                        hc[((size_t)y * hw + x) * 3 + c] =
                            (uint8_t)((crops[k][a] + crops[k][a + 3] + crops[k][b] + crops[k][b + 3] + 2) / 4);
                    }
            const uint32_t ox = (k % 2) * hw, oy = (k / 2) * hh;
            for (uint32_t y = 0; y < hh; y++)
                std::memcpy(&sheet[((size_t)(oy + y) * hw * 2 + ox) * 3], &hc[(size_t)y * hw * 3], (size_t)hw * 3);
        }
        pngw::write_png((out + "/preview-police-timeline.png").c_str(), sheet.data(), hw * 2, hh * 2);
    }
    // worst case for the tile budget: two-line title-pill song with two-line lyrics, four two-line dispatch plates
    {
        SubsConfig wc = cfg;
        wc.police_lines = 4;
        r->set_config(wc);
        Scene ws = make_scene(SceneKind::MusicAndPolice, T);
        ws.st.media.cur.zh_off = ws.pool.add("霓虹映着海风，我们沿着海岸一路向南，直到黎明把城市的灯一盏一盏地熄灭，"
                                             "直到浪花把我们的名字写进沙滩");
        ws.st.media.cur.src_off = ws.pool.add("Neon in the sea breeze, we ride the coast road south until the dawn "
                                              "turns the city lights off one by one");
        ws.st.police.count = 4;
        for (int k = 0; k < 4; k++)
        {
            SubPoliceLine &ln = ws.st.police.lines[k];
            ln = ws.st.police.lines[0];
            ln.zh_off = ws.pool.add("所有单位注意，嫌疑车辆正沿海滨大道向北高速逃逸，车上两名男性，其中一人可能持有武器");
            ln.since_ms = T - 3000 - 500 * k, ln.last_seen_ms = T, ln.flags = SUBS_POLICE_F_ACTIVE;
        }
        r->render(ws.st, ws.pool.ptr(), ws.pool.size(), T, true, L, R, o);
        std::printf("worst case: left %u tiles, right %u tiles, overflow %u, %u draw commands, %u glyph misses "
                    "(HDR layer %.2f MiB at 80 KiB a tile)\n",
                    L.count, R.count, L.overflow + R.overflow, o.draw_cmds, o.layout.glyph_misses,
                    (L.count + R.count) * 80.0 / 1024.0);
        frame_hdr(bg, frame, cfg.paper_white_nits);
        blend_layer(frame.data(), L, true);
        blend_layer(frame.data(), R, true);
        to_rgb(frame, true, cfg.paper_white_nits, rgb);
        const std::vector<uint8_t> h4 = half(rgb, W, H);
        pngw::write_png((out + "/preview-worstcase-1080.png").c_str(), h4.data(), W / 2, H / 2);
        r->set_config(cfg);
    }
    std::printf("wrote %s (+ -1080, -hdr-tonemapped, -crop-left, -crop-right, -radio-1080, -police-timeline, "
                "-worstcase-1080)\n",
                p_sdr.c_str());
    delete r;
    return 0;
}
