// test_ui.cpp - host unit tests: subs_format.h, no-libm maths, PQ / sRGB colour, 64KB_R_X tiling, blends, glyph cache,
// line breaking, zone layout, config parsing and the renderer end to end.
//
//   test_ui [path/to/ps5-mvfg/native/m3b3]   (with the path, the PQ and sRGB tables and the swizzle are also compared
//                                             with ps5-mvfg's menu_font.h / menu_draw.h)
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "../../src/common/subs_format.h"
#include "../../src/ui/subs_color.h"
#include "../../src/ui/subs_config.h"
#include "../../src/ui/subs_draw.h"
#include "../../src/ui/subs_glyph.h"
#include "../../src/ui/subs_layout.h"
#include "../../src/ui/subs_math.h"
#include "../../src/ui/subs_render.h"
#include "../../src/ui/subs_text.h"
#include "../../src/ui/subs_tile.h"
#include "scene.h"
#include "synth_font.h"

static int g_checks = 0, g_fail = 0;
#define CHECK(c)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        g_checks++;                                                                                                    \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            g_fail++;                                                                                                  \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                 \
        }                                                                                                              \
    } while (0)
#define SECTION(name) std::printf("[%s]\n", name)

using namespace subs;

static void *aligned(size_t n)
{
    void *p = nullptr;
#if defined(_WIN32)
    p = _aligned_malloc(n, 64);
#else
    if (posix_memalign(&p, 64, n))
        p = nullptr;
#endif
    if (p)
        std::memset(p, 0, n);
    return p;
}
static void aligned_free(void *p)
{
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
static std::vector<uint8_t> build_sample_bin(StringPool &pool)
{
    // 2 tracks (music with 3 cues, police fragment with 1 cue), 5 wave keys, 1 police meta
    G6sbTrack tracks[2] = {};
    tracks[0].channel = SUBS_CH_MUSIC, tracks[0].flags = G6SB_TRACK_F_LYRICS, tracks[0].cue_count = 3;
    tracks[0].cue_start = 0, tracks[0].duration_ms = 200000, tracks[0].title_off = pool.add("Neon Tides");
    tracks[0].meta_off = pool.add("The Sunset Arcade"), tracks[0].police_idx = G6SB_NONE;
    tracks[1].channel = SUBS_CH_POLICE, tracks[1].flags = G6SB_TRACK_F_FRAGMENT, tracks[1].cue_count = 1;
    tracks[1].cue_start = 3, tracks[1].duration_ms = 2400, tracks[1].police_idx = 0;
    G6sbCue cues[4] = {};
    const uint32_t se[4][2] = {{1000, 4000}, {4000, 7500}, {9000, 12000}, {0, 2300}};
    for (int i = 0; i < 4; i++)
        cues[i].start_ms = se[i][0], cues[i].end_ms = se[i][1], cues[i].zh_off = pool.add("测试"),
        cues[i].src_off = pool.add("test");
    G6sbPoliceMeta pm = {};
    pm.code_off = pool.add("10-80"), pm.unit_off = pool.add("2-ADAM-14"), pm.priority = SUBS_PRIO_URGENT;
    pm.category = SUBS_PCAT_PURSUIT;
    G6sbWaveKey keys[5] = {
        {G6SB_MODE_STEM, SUBS_CH_MUSIC, 0, 0x01234567u, 200000, 0},
        {G6SB_MODE_STEM, SUBS_CH_MUSIC, 0, 0x01234567u, 200010, 0}, // a second edit 10 ms longer
        {G6SB_MODE_SPEECH, SUBS_CH_POLICE, -1, 0x00ABCDEFu, 2400, 1},
        {G6SB_MODE_SPEECH, SUBS_CH_POLICE, 3, 0x00ABCDEFu, 2400, 1},
        {G6SB_MODE_SPEECH, SUBS_CH_POLICE, 5, 0x00ABCDF0u, 2400, 1},
    };
    while (pool.data.size() % 4)
        pool.data.push_back('\0');
    G6sbHeader h = {};
    h.magic = G6SB_MAGIC, h.version = G6SB_VERSION, h.header_size = sizeof(G6sbHeader);
    h.flags = G6SB_F_ZH_HANS | G6SB_F_HAS_SOURCE | G6SB_F_HAS_MUSIC | G6SB_F_HAS_POLICE;
    h.game_version = G6SB_GAME_VERSION;
    std::memcpy(h.title_id, G6SB_TITLE_ID, sizeof(G6SB_TITLE_ID) - 1);
    h.duration_tol_ms = 4;
    uint32_t off = sizeof(G6sbHeader);
    h.wave_key_count = 5, h.wave_key_off = off, off += sizeof(keys);
    h.track_count = 2, h.track_off = off, off += sizeof(tracks);
    h.cue_count = 4, h.cue_off = off, off += sizeof(cues);
    h.police_count = 1, h.police_off = off, off += sizeof(pm);
    h.strings_off = off, h.strings_size = h.strings_stored_size = pool.size(), off += pool.size();
    h.file_size = off;
    std::vector<uint8_t> img(off);
    std::memcpy(img.data() + h.wave_key_off, keys, sizeof(keys));
    std::memcpy(img.data() + h.track_off, tracks, sizeof(tracks));
    std::memcpy(img.data() + h.cue_off, cues, sizeof(cues));
    std::memcpy(img.data() + h.police_off, &pm, sizeof(pm));
    std::memcpy(img.data() + h.strings_off, pool.ptr(), pool.size());
    h.content_crc32 = g6sb_crc32_update(0, img.data() + sizeof(G6sbHeader), off - sizeof(G6sbHeader));
    std::memcpy(img.data(), &h, sizeof(h));
    return img;
}

static void test_format()
{
    SECTION("subs_format.h");
    CHECK(g6sb_crc32_update(0, "123456789", 9) == 0xCBF43926u);
    StringPool pool;
    std::vector<uint8_t> img = build_sample_bin(pool);
    const G6sbHeader *h = (const G6sbHeader *)img.data();
    CHECK(std::memcmp(img.data(), "G6SB", 4) == 0);
    CHECK(g6sb_validate_header(img.data(), img.size()) == G6SB_OK);
    const char *strings = (const char *)img.data() + h->strings_off;
    CHECK(g6sb_validate_tables(img.data(), strings, h->strings_size) == G6SB_OK);
    CHECK(g6sb_crc32_update(0, img.data() + h->header_size, h->file_size - h->header_size) == h->content_crc32);
    {
        std::vector<uint8_t> bad = img;
        bad[0] ^= 1;
        CHECK(g6sb_validate_header(bad.data(), bad.size()) == G6SB_ERR_MAGIC);
        bad = img;
        ((G6sbHeader *)bad.data())->cue_off = (uint32_t)bad.size() - 4;
        CHECK(g6sb_validate_header(bad.data(), bad.size()) == G6SB_ERR_SECTION);
        CHECK(g6sb_validate_header(img.data(), img.size() - 1) == G6SB_ERR_SIZE);
        bad = img;
        G6sbWaveKey *k = (G6sbWaveKey *)(bad.data() + h->wave_key_off);
        std::swap(k[0], k[3]);
        CHECK(g6sb_validate_tables(bad.data(), strings, h->strings_size) == G6SB_ERR_WAVE);
        bad = img;
        ((G6sbCue *)(bad.data() + h->cue_off))[1].end_ms = 3000;
        CHECK(g6sb_validate_tables(bad.data(), strings, h->strings_size) == G6SB_ERR_CUE);
        bad = img;
        ((G6sbTrack *)(bad.data() + h->track_off))[0].cue_count = 9;
        CHECK(g6sb_validate_tables(bad.data(), strings, h->strings_size) == G6SB_ERR_TRACK);
    }
    const G6sbWaveKey *keys = (const G6sbWaveKey *)(img.data() + h->wave_key_off);
    uint32_t out[16];
    // stems: exact, within the 4 ms tolerance, outside it; the 10 ms longer edit matches only itself
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_STEM, 0x01234567u, 0, 200000, 4, out, 16) == 1 && out[0] == 0);
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_STEM, 0x01234567u, 0, 200004, 4, out, 16) == 1);
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_STEM, 0x01234567u, 0, 200005, 4, out, 16) == 0); // 5 ms from both
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_STEM, 0x01234567u, 0, 200006, 4, out, 16) == 1 && out[0] == 0);
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_STEM, 0x01234567u, 0, 199995, 4, out, 16) == 0);
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_STEM, 0x02234567u, 0, 200000, 4, out, 16) == 0);
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_STEM, 0x01234567u | 0xE0000000u, 0, 200000, 4, out, 16) == 1); // masked
    // speech: the -1 wildcard and an exact index give the same track once (duplicates removed)
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_SPEECH, 0x00ABCDEFu, 3, 2398, 4, out, 16) == 1 && out[0] == 1);
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_SPEECH, 0x00ABCDEFu, 9, 2400, 4, out, 16) == 1);  // wildcard only
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_SPEECH, 0x00ABCDF0u, 9, 2400, 4, out, 16) == 0);  // index 5 only
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_SPEECH, 0x00ABCDF0u, 5, 2400, 4, out, 16) == 1);
    CHECK(g6sb_match_wave(keys, 5, G6SB_MODE_SPEECH, 0x00ABCDEEu, 3, 2400, 4, out, 16) == 0);
    const G6sbCue *cues = (const G6sbCue *)(img.data() + h->cue_off);
    CHECK(g6sb_cue_at(cues, 3, 500) == G6SB_NONE);
    CHECK(g6sb_cue_at(cues, 3, 1000) == 0);
    CHECK(g6sb_cue_at(cues, 3, 3999) == 0);
    CHECK(g6sb_cue_at(cues, 3, 4000) == 1);
    CHECK(g6sb_cue_at(cues, 3, 8000) == G6SB_NONE);
    CHECK(g6sb_cue_at(cues, 3, 11999) == 2);
    CHECK(g6sb_cue_at(cues, 3, 12000) == G6SB_NONE);
    SubFrameState st;
    subs_state_init(&st);
    CHECK(st.magic == SUBS_STATE_MAGIC && st.size == sizeof(SubFrameState) && st.media.cur.cue_idx == G6SB_NONE);
    SubsConfig c;
    subs_config_defaults(&c);
    CHECK(c.paper_white_nits == 203 && std::strcmp(c.font_path, "/data/gtavi-subs/font.ttf") == 0);
}

// ---------------------------------------------------------------------------------------------------------------------
static void test_math()
{
    SECTION("subs_math.h");
    double worst = 0;
    for (double x = -30; x <= 30; x += 0.37)
        worst = std::max(worst, std::fabs(m::exp2(x) - std::exp2(x)) / std::exp2(x));
    for (double x = 1e-6; x < 1e6; x *= 1.7)
        worst = std::max(worst, std::fabs(m::log2(x) - std::log2(x)) / std::max(1.0, std::fabs(std::log2(x))));
    for (double x = 0.001; x < 10; x *= 1.3)
        for (double y : {0.1593017578125, 78.84375, 1.0 / 2.4, 2.4, 1.0 / 3.0, 6.2})
            worst = std::max(worst, std::fabs(m::pow(x, y) - std::pow(x, y)) / std::pow(x, y));
    std::printf("  exp2 / log2 / pow worst relative error %.3g\n", worst);
    CHECK(worst < 1e-12);
    double cw = 0;
    for (double x = -20; x <= 20; x += 0.013)
        cw = std::max(cw, std::fabs(m::cos(x) - std::cos(x)));
    double aw = 0;
    for (double x = -1; x <= 1; x += 0.0007)
        aw = std::max(aw, std::fabs(m::acos(x) - std::acos(x)));
    std::printf("  cos worst abs error %.3g, acos %.3g\n", cw, aw);
    CHECK(cw < 1e-12);
    CHECK(aw < 1e-7);
    CHECK(std::fabs(m::fmod(7.5, 2.0) - 1.5) < 1e-15 && std::fabs(m::fmod(-7.5, 2.0) + 1.5) < 1e-15);
    CHECK(std::fabs(m::pow(-8.0, 3.0) + 512.0) < 1e-9);
}

// ---------------------------------------------------------------------------------------------------------------------
static bool read_file(const std::string &path, std::string &out)
{
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize((size_t)(n > 0 ? n : 0));
    const size_t got = n > 0 ? std::fread(&out[0], 1, (size_t)n, f) : 0;
    std::fclose(f);
    return got == (size_t)n;
}

// the numbers inside "name[...] = { ... };" of a generated C header
static std::vector<double> c_array(const std::string &src, const char *name)
{
    std::vector<double> v;
    const size_t at = src.find(name);
    if (at == std::string::npos)
        return v;
    size_t i = src.find('{', at), e = src.find("};", at);
    if (i == std::string::npos || e == std::string::npos)
        return v;
    for (i++; i < e;)
    {
        while (i < e && !(std::isdigit((unsigned char)src[i]) || src[i] == '-' || src[i] == '.'))
            i++;
        if (i >= e)
            break;
        char *end = nullptr;
        v.push_back(std::strtod(src.c_str() + i, &end));
        i = (size_t)(end - src.c_str());
        while (i < e && (src[i] == 'f' || src[i] == 'u'))
            i++;
    }
    return v;
}

static void test_color(const std::string &mvfg_dir)
{
    SECTION("subs_color: PQ / sRGB / BT.2020");
    double rt = 0;
    for (double nits = 0.005; nits <= 10000.0; nits *= 1.05)
        rt = std::max(rt, std::fabs(pq_decode(pq_encode(nits)) - nits) / nits);
    std::printf("  PQ decode(encode(x)) worst relative error %.3g (0.005 .. 10000 cd/m2)\n", rt);
    CHECK(rt < 1e-9);
    CHECK(pq_encode(0) < 1e-6 && std::fabs(pq_encode(10000.0) - 1.0) < 1e-12); // PQ(0) = c1^m2 = 7.3e-7: code 0
    CHECK(std::lround(pq_encode(0) * 1023.0) == 0);
    // reference values of SMPTE ST 2084 (100 cd/m2 -> 0.5081, 203 -> 0.5806, 1000 -> 0.7518)
    CHECK(std::fabs(pq_encode(100.0) - 0.50808) < 2e-4);
    CHECK(std::fabs(pq_encode(203.0) - 0.58069) < 2e-4);
    CHECK(std::fabs(pq_encode(1000.0) - 0.75183) < 2e-4);
    // every 10-bit code survives code -> nits -> code
    int code_err = 0;
    for (uint32_t c = 0; c < 1024; c++)
        code_err = std::max(code_err, std::abs((int)std::lround(pq_encode(pq_code_to_nits(c)) * 1023.0) - (int)c));
    CHECK(code_err == 0);
    double srgb_rt = 0;
    for (int c = 0; c < 256; c++)
        srgb_rt = std::max(srgb_rt, std::fabs(linear_to_srgb(srgb_to_linear(c / 255.0)) - c / 255.0));
    CHECK(srgb_rt < 1e-12);
    double w[3], o[3];
    w[0] = w[1] = w[2] = 1.0;
    bt709_to_bt2020(w, o);
    CHECK(std::fabs(o[0] - 1) < 1e-6 && std::fabs(o[1] - 1) < 1e-6 && std::fabs(o[2] - 1) < 1e-6);

    ColorLut lut;
    lut.build(203);
    const int white_code = (int)std::lround(pq_encode(203.0) * 1023.0);
    std::printf("  paper white 203 cd/m2 -> PQ code %d; LUT top %u\n", white_code, lut.pq[4095]);
    CHECK(lut.pq[4095] == white_code);
    // the LUT path vs exact maths for every opaque grey and the primaries: within one 10-bit code
    int worst = 0;
    for (int g = 0; g < 256; g++)
    {
        const uint16_t px[4] = {(uint16_t)(g * 257), (uint16_t)(g * 257), (uint16_t)(g * 257), 65535};
        uint8_t a8 = 0;
        const uint32_t v = pack_hdr(lut, px, &a8);
        const int exact = (int)std::lround(pq_encode(srgb_to_linear(g / 255.0) * 203.0) * 1023.0);
        for (int k = 0; k < 3; k++)
            worst = std::max(worst, std::abs((int)((v >> (10 * k)) & 1023u) - exact));
        CHECK(a8 == 255);
    }
    std::printf("  greys: LUT vs exact PQ, worst %d code(s)\n", worst);
    CHECK(worst <= 1);
    {
        const uint16_t red[4] = {65535, 0, 0, 65535};
        uint8_t a8;
        const uint32_t v = pack_hdr(lut, red, &a8);
        const double in[3] = {1, 0, 0};
        double l[3];
        bt709_to_bt2020(in, l);
        for (int k = 0; k < 3; k++)
        {
            const int exact = (int)std::lround(pq_encode(l[k] * 203.0) * 1023.0);
            CHECK(std::abs((int)((v >> (10 * k)) & 1023u) - exact) <= 1);
        }
        CHECK((v >> 30) == 0);
        // half-transparent white: codes premultiplied by alpha (128 / 255)
        const uint16_t half[4] = {32896, 32896, 32896, 32896};
        const uint32_t hv = pack_hdr(lut, half, &a8);
        CHECK(a8 == 128 && std::abs((int)(hv & 1023u) - (white_code * 128 + 127) / 255) <= 1);
        const uint16_t clear[4] = {0, 0, 0, 0};
        CHECK(pack_hdr(lut, clear, &a8) == 0 && a8 == 0);
    }
    SubsConfig cfg;
    subs_config_defaults(&cfg);
    ColorLut lut400;
    lut400.build(400);
    CHECK(lut400.pq[4095] == (int)std::lround(pq_encode(400.0) * 1023.0) && lut400.pq[4095] > lut.pq[4095]);

    if (!mvfg_dir.empty())
    {
        std::string font_h;
        if (read_file(mvfg_dir + "/menu_font.h", font_h))
        {
            const std::vector<double> pq = c_array(font_h, "g_mf_pq[4096]");
            const std::vector<double> sl = c_array(font_h, "g_mf_srgb_lin[256]");
            int diff = 0;
            for (size_t i = 0; i < pq.size() && i < 4096; i++)
                diff += (int)pq[i] != lut.pq[i];
            double sd = 0;
            for (size_t i = 0; i < sl.size() && i < 256; i++)
                sd = std::max(sd, std::fabs(sl[i] - lut.srgb_lin[i]));
            std::printf("  ps5-mvfg menu_font.h: g_mf_pq %zu entries, %d differ; g_mf_srgb_lin worst %.2g\n", pq.size(),
                        diff, sd);
            CHECK(pq.size() == 4096 && diff == 0);
            CHECK(sl.size() == 256 && sd < 1e-6);
        }
        else
            std::printf("  (menu_font.h not found under %s: table comparison skipped)\n", mvfg_dir.c_str());
    }
}

// ---------------------------------------------------------------------------------------------------------------------
static void test_tiling(const std::string &mvfg_dir)
{
    SECTION("subs_tile: 64KB_R_X swizzle");
    std::vector<uint8_t> seen(65536 / 4, 0);
    bool ok = true, lines_ok = true;
    for (uint32_t y = 0; y < 128; y++)
        for (uint32_t x = 0; x < 128; x++)
        {
            const uint32_t o = tile_byte_offset(x, y);
            ok &= (o & 3u) == 0 && o < 65536u && !seen[o >> 2];
            seen[o >> 2] = 1;
            // a 64-byte line holds one 4 x 4 texel block
            lines_ok &= (o >> 6) == (tile_byte_offset(x & ~3u, y & ~3u) >> 6);
        }
    CHECK(ok);
    CHECK(lines_ok);
    // the formulas, as written in ps5-mvfg native/m3b3/menu_draw.h md_init_tiling
    uint32_t md_dx[128], md_dy[128];
    for (uint32_t i = 0; i < 128; i++)
    {
        md_dx[i] = ((i << 2) & 0x0Cu) ^ ((i << 5) & 0x380u) ^ ((i << 4) & 0x400u) ^ ((i << 6) & 0x800u) ^
                   ((i << 9) & 0xA000u);
        md_dy[i] = ((i << 4) & 0x70u) ^ ((i << 5) & 0xF00u) ^ ((i << 9) & 0x1000u) ^ ((i << 8) & 0x4000u);
    }
    bool same = true;
    for (uint32_t i = 0; i < 128; i++)
        same &= kSwizzle.dx[i] == md_dx[i] && kSwizzle.dy[i] == md_dy[i];
    CHECK(same);
    if (!mvfg_dir.empty())
    {
        std::string src;
        if (read_file(mvfg_dir + "/menu_draw.h", src))
        {
            const bool has = src.find("g_md_dx[i] = ((i << 2) & 0x0Cu) ^ ((i << 5) & 0x380u) ^ ((i << 4) & 0x400u) ^ "
                                      "((i << 6) & 0x800u) ^") != std::string::npos &&
                             src.find("((i << 9) & 0xA000u);") != std::string::npos &&
                             src.find("g_md_dy[i] = ((i << 4) & 0x70u) ^ ((i << 5) & 0xF00u) ^ ((i << 9) & 0x1000u) ^ "
                                      "((i << 8) & 0x4000u);") != std::string::npos;
            std::printf("  ps5-mvfg menu_draw.h swizzle text %s\n", has ? "matches" : "DIFFERS");
            CHECK(has);
        }
    }
    CHECK(tile_grid_w(3840) == 30 && tile_grid_h(2160) == 17 && tile_grid_h(2176) == 17);
    CHECK(tile_texel_index(129, 2, 30) == kTileTexels + (tile_byte_offset(1, 2) >> 2));
    // linear -> tiled -> linear
    const uint32_t W = 300, H = 200, gw = tile_grid_w(W), gh = tile_grid_h(H);
    std::vector<uint32_t> lin(W * H), tiled((size_t)gw * gh * kTileTexels), back(W * H);
    for (uint32_t i = 0; i < W * H; i++)
        lin[i] = i * 2654435761u;
    tile_from_linear(lin.data(), W, H, gw, gh, tiled.data());
    detile(tiled.data(), gw, W, H, back.data());
    CHECK(lin == back);
}

// ---------------------------------------------------------------------------------------------------------------------
static void test_blend()
{
    SECTION("subs_tile: blends (scalar vs AVX2, md_blend_tile semantics)");
    std::printf("  AVX2 path %s\n", blend_avx2_available() ? "available" : "NOT available (scalar only)");
    std::mt19937 rng(1234);
    uint32_t *frame = (uint32_t *)aligned(kTileBytes), *a1 = (uint32_t *)aligned(kTileBytes),
             *a2 = (uint32_t *)aligned(kTileBytes), *layer = (uint32_t *)aligned(kTileBytes);
    uint8_t *alpha = (uint8_t *)aligned(kTileTexels);
    for (uint32_t k : {256u, 160u, 37u, 0u})
    {
        // SDR: premultiplied layer (channels <= alpha), a run of zero texels, an opaque run
        for (uint32_t i = 0; i < kTileTexels; i++)
        {
            frame[i] = rng();
            const uint32_t a = i < 2048 ? 0u : i < 4096 ? 255u : rng() & 255u;
            const uint32_t r = a ? rng() % (a + 1) : 0, g = a ? rng() % (a + 1) : 0, b = a ? rng() % (a + 1) : 0;
            layer[i] = r | (g << 8) | (b << 16) | (a << 24);
        }
        blend_tile_sdr_scalar(a1, frame, layer, k);
        blend_tile_sdr_avx2(a2, frame, layer, k);
        CHECK(std::memcmp(a1, a2, kTileBytes) == 0);
        bool zero_keeps = true, opaque_is_layer = true;
        for (uint32_t i = 0; i < 2048; i++)
            zero_keeps &= a1[i] == frame[i];
        for (uint32_t i = 2048; i < 4096 && k == 256u; i++)
            opaque_is_layer &= a1[i] == layer[i];
        CHECK(zero_keeps);
        CHECK(opaque_is_layer);
        if (k == 0u)
        {
            bool unchanged = true;
            for (uint32_t i = 0; i < kTileTexels; i++)
                unchanged &= a1[i] == frame[i];
            CHECK(unchanged);
        }
        // HDR: PQ codes premultiplied by alpha, separate alpha plane, the frame's top two bits kept
        for (uint32_t i = 0; i < kTileTexels; i++)
        {
            frame[i] = rng();
            const uint32_t a = i < 2048 ? 0u : i < 4096 ? 255u : rng() & 255u;
            alpha[i] = (uint8_t)a;
            uint32_t v = 0;
            for (int c = 0; c < 3; c++)
                v |= (a ? (uint32_t)(rng() % 1024u) * a / 255u : 0u) << (10 * c);
            layer[i] = v;
        }
        blend_tile_hdr_scalar(a1, frame, layer, alpha, k);
        blend_tile_hdr_avx2(a2, frame, layer, alpha, k);
        CHECK(std::memcmp(a1, a2, kTileBytes) == 0);
        bool top_bits = true, opaque_hdr = true;
        for (uint32_t i = 0; i < kTileTexels; i++)
            top_bits &= (a1[i] >> 30) == (frame[i] >> 30);
        for (uint32_t i = 2048; i < 4096 && k == 256u; i++)
            opaque_hdr &= (a1[i] & 0x3FFFFFFFu) == layer[i];
        CHECK(top_bits);
        CHECK(opaque_hdr);
    }
    // timing of the reference CPU blend (host CPU; the PS5 GPU path does not use it)
    const int reps = 400;
    auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; r++)
        blend_tile_hdr_avx2(frame, frame, layer, alpha, 256);
    auto t1 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; r++)
        blend_tile_sdr_avx2(frame, frame, layer, 256);
    auto t2 = std::chrono::steady_clock::now();
    std::printf("  host AVX2 blend, cached memory: HDR %.2f us/tile, SDR %.2f us/tile\n",
                std::chrono::duration<double, std::micro>(t1 - t0).count() / reps,
                std::chrono::duration<double, std::micro>(t2 - t1).count() / reps);
    aligned_free(frame), aligned_free(a1), aligned_free(a2), aligned_free(layer), aligned_free(alpha);
}

// ---------------------------------------------------------------------------------------------------------------------
static void test_glyph_cache()
{
    SECTION("subs_glyph: LRU atlas");
    SynthFont font;
    const uint32_t atlas = 4u * GlyphCache::kPageBytes; // 4 pages: tight on purpose
    void *mem = aligned(GlyphCache::required_bytes(atlas));
    GlyphCache cache;
    CHECK(cache.init(mem, GlyphCache::required_bytes(atlas), atlas, &font));
    // 46 px CJK: ink 40 x 43 + 2 * 4 pad -> the 64 px class, 8 cells a page, 32 in the atlas
    cache.begin_frame();
    const GlyphEntry *e = cache.get(0, 0x4E00, 46);
    CHECK(e && cache.cell_side(e) == 64 && e->live);
    // plane content matches the pattern at the cell's ink origin
    {
        const int pad = GlyphCache::halo_radius(46) + 1;
        const uint8_t *fill = cache.plane(e, 0), *halo = cache.plane(e, 1);
        bool ok = true;
        for (int y = 0; y < 10; y++)
            for (int x = 0; x < 10; x++)
                ok &= fill[(y + pad) * 64 + x + pad] == SynthFont::pattern(0x4E00, 46, x, y);
        CHECK(ok);
        CHECK(fill[0] == 0 && halo[0] == 0 && halo[(pad - 1) * 64 + pad] > 0); // the halo reaches into the pad
    }
    // repeated get is a hit
    const int before = font.rasterized;
    cache.get(0, 0x4E00, 46);
    CHECK(font.rasterized == before);
    // a space has no ink: no cell
    CHECK(cache.get(0, ' ', 46) == nullptr);
    CHECK(cache.get(0, 0xE000, 46) == nullptr);

    // fill all 4 pages with 64-class glyphs over several frames, then LRU eviction
    for (uint32_t i = 0; i < 32; i++)
    {
        cache.begin_frame();
        CHECK(cache.get(0, 0x4E00 + i, 46) != nullptr);
    }
    GlyphCacheStats s = cache.stats();
    CHECK(s.cells_live == 32 && s.pages_used == 4 && s.evictions == 0);
    cache.begin_frame();
    const GlyphEntry *n1 = cache.get(0, 0x5000, 46); // evicts the least recently used: 0x4E00
    CHECK(n1 != nullptr && cache.stats().evictions == 1);
    const int r0 = font.rasterized;
    cache.get(0, 0x4E01, 46); // still cached
    CHECK(font.rasterized == r0);
    cache.get(0, 0x4E00, 46); // was evicted: rasterized again
    CHECK(font.rasterized == r0 + 1);
    // entries used in the current frame are pinned: a frame wanting more than the atlas holds fails cleanly
    cache.begin_frame();
    int got = 0;
    for (uint32_t i = 0; i < 40; i++)
        got += cache.get(0, 0x6000 + i, 46) != nullptr;
    CHECK(got == 32);
    CHECK(cache.stats().failures >= 8);
    // another class steals the least recently used page
    cache.begin_frame();
    const GlyphEntry *small = cache.get(1, 'A', 24); // ink 11 x 17 + 2 * 3 pad -> the 24 px class
    CHECK(small != nullptr && cache.cell_side(small) == 24 && cache.stats().page_steals == 1);
    // stress: random keys over many frames; every returned entry has its own key and pattern
    std::mt19937 rng(77);
    bool consistent = true;
    for (int f = 0; f < 3000; f++)
    {
        cache.begin_frame();
        for (int k = 0; k < 6; k++)
        {
            const uint32_t cp = (rng() & 1) ? 0x4E00 + (rng() % 300) : 'A' + (rng() % 50);
            const int px = (rng() % 3 == 0) ? 24 : 46;
            const GlyphEntry *g = cache.get(rng() & 1, cp, px);
            if (!g)
                continue;
            const int pad = GlyphCache::halo_radius(px) + 1;
            consistent &= g->cp == cp && g->px == px && g->live;
            consistent &= cache.plane(g, 0)[pad * cache.cell_side(g) + pad] == SynthFont::pattern(cp, px, 0, 0);
        }
    }
    CHECK(consistent);
    s = cache.stats();
    std::printf("  stress: %llu hits, %llu misses, %llu evictions, %llu page steals, %u cells live\n",
                (unsigned long long)s.hits, (unsigned long long)s.misses, (unsigned long long)s.evictions,
                (unsigned long long)s.page_steals, s.cells_live);
    aligned_free(mem);
}

// ---------------------------------------------------------------------------------------------------------------------
struct CacheFixture
{
    SynthFont font;
    GlyphCache cache;
    void *mem;
    CacheFixture()
    {
        const uint32_t atlas = 1536u * 1024u;
        mem = aligned(GlyphCache::required_bytes(atlas));
        cache.init(mem, GlyphCache::required_bytes(atlas), atlas, &font);
        cache.begin_frame();
    }
    ~CacheFixture()
    {
        aligned_free(mem);
    }
};

static std::string line_text(const TextBlock &tb, int li)
{
    std::string s;
    const LaidLine &l = tb.lines[li];
    for (int i = l.first; i < l.first + l.count; i++)
    {
        const uint32_t c = tb.glyphs[i].cp;
        if (c < 0x80)
            s.push_back((char)c);
        else if (c < 0x800)
            s.push_back((char)(0xC0 | (c >> 6))), s.push_back((char)(0x80 | (c & 0x3F)));
        else
            s.push_back((char)(0xE0 | (c >> 12))), s.push_back((char)(0x80 | ((c >> 6) & 0x3F))),
                s.push_back((char)(0x80 | (c & 0x3F)));
    }
    return s;
}

static void test_text()
{
    SECTION("subs_text: UTF-8, breaking, balance, kinsoku, ellipsis");
    {
        const char *s = "a\xC3\xA9\xE4\xB8\x80\xF0\x9F\x98\x80\xC3";
        CHECK(utf8_next(s) == 'a');
        CHECK(utf8_next(s) == 0xE9);
        CHECK(utf8_next(s) == 0x4E00);
        CHECK(utf8_next(s) == 0x1F600);
        CHECK(utf8_next(s) == 0xFFFD); // truncated sequence
        const char *ov = "\xC0\x80";   // overlong NUL
        CHECK(utf8_next(ov) == 0xFFFD);
    }
    CacheFixture fx;
    TextBlock tb;
    TextOptions o;
    o.px = 40;
    // 30 ideographs, 20 em wide lines: greedy 20 + 10, balanced 15 + 15
    std::string cjk;
    for (int i = 0; i < 30; i++)
        cjk += "\xE6\xB5\x8B"; // 测
    o.max_width = 20 * 40, o.max_lines = 2, o.balance = false;
    CHECK(layout_text(fx.cache, cjk.c_str(), o, tb) && tb.nlines == 2 && tb.lines[0].count == 20);
    o.balance = true;
    CHECK(layout_text(fx.cache, cjk.c_str(), o, tb) && tb.nlines == 2 && tb.lines[0].count == 15 &&
          tb.lines[1].count == 15);
    CHECK(tb.width <= 20 * 40 + 0.01f);
    // kinsoku: the comma may not start a line; the opening bracket may not end one
    {
        o.balance = false, o.max_width = 5 * 40;
        layout_text(fx.cache, "一二三四五，六七", o, tb); // the comma falls at column 6
        CHECK(tb.nlines == 2 && line_text(tb, 1).rfind("，", 0) != 0);
        CHECK(line_text(tb, 0) == "一二三四" && line_text(tb, 1) == "五，六七");
        layout_text(fx.cache, "一二三四「五六」", o, tb);
        CHECK(tb.nlines == 2 && line_text(tb, 0) == "一二三四" && line_text(tb, 1) == "「五六」");
    }
    // Latin: words kept whole, the space dropped at the break, no leading space
    {
        o.px = 20, o.max_width = 20 * 0.55f * 12, o.balance = false; // 12 Latin advances
        layout_text(fx.cache, "radio waves at night", o, tb);
        CHECK(tb.nlines == 2 && line_text(tb, 0) == "radio waves" && line_text(tb, 1) == "at night");
        // a word longer than the line breaks between characters
        layout_text(fx.cache, "aaaaaaaaaaaaaaaaaaaa", o, tb);
        CHECK(tb.nlines == 2 && tb.lines[0].count == 12);
        // mixed: break allowed between Chinese and Latin
        o.px = 40, o.max_width = 6 * 40;
        layout_text(fx.cache, "今晚收听FM 88.4频道", o, tb);
        CHECK(tb.nlines >= 2 && line_text(tb, 0) == "今晚收听FM" && line_text(tb, 1).rfind("88.4", 0) == 0);
        o.max_width = 5 * 40;
        layout_text(fx.cache, "今晚收听FM", o, tb); // CJK -> Latin is a break opportunity
        CHECK(tb.nlines == 2 && line_text(tb, 0) == "今晚收听" && line_text(tb, 1) == "FM");
    }
    // truncation with an ellipsis
    {
        o.px = 40, o.max_width = 10 * 40, o.max_lines = 2, o.balance = true;
        layout_text(fx.cache, cjk.c_str(), o, tb);
        CHECK(tb.nlines == 2 && tb.truncated);
        CHECK(tb.glyphs[tb.lines[1].first + tb.lines[1].count - 1].cp == 0x2026);
        CHECK(tb.lines[1].width <= 10 * 40 + 0.01f && tb.lines[0].width <= 10 * 40 + 0.01f);
    }
    // forced newline
    {
        o.max_width = 30 * 40, o.max_lines = 3;
        layout_text(fx.cache, "一二\n三四", o, tb);
        CHECK(tb.nlines == 2 && line_text(tb, 0) == "一二" && line_text(tb, 1) == "三四");
    }
    // face choice: Latin text from the Latin face when there is one
    CHECK(pick_face(fx.font, 'A', -1) == 1 && pick_face(fx.font, 0x4E00, -1) == 0 && pick_face(fx.font, 0xE000, -1) == -1);
    fx.font.faces = 1;
    CHECK(pick_face(fx.font, 'A', -1) == 0);
    fx.font.faces = 2;
}

// ---------------------------------------------------------------------------------------------------------------------
static bool overlap(const ZoneRect &a, const ZoneRect &b)
{
    return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

struct ZoneCount
{
    int glyphs[2] = {0, 0};
    int rrects[2] = {0, 0};
    float plate_y[8];
    int nplates = 0;
};
static ZoneCount count_cmds(const DrawList &dl)
{
    ZoneCount z;
    for (uint32_t i = 0; i < dl.count; i++)
    {
        const DrawCmd &c = dl.cmds[i];
        if (c.zone > 1)
            continue;
        if (c.kind == Prim::Glyph && c.plane == 0)
            z.glyphs[c.zone]++;
        if (c.kind == Prim::RRect)
        {
            z.rrects[c.zone]++;
            // police plates: 6 px radius at 2160 lines, wider than 600 px
            if (c.zone == 1 && std::fabs(c.radius - 6.f) < 0.01f && c.x1 - c.x0 > 600 && z.nplates < 8)
                z.plate_y[z.nplates++] = c.y0;
        }
    }
    return z;
}

static void test_layout()
{
    SECTION("subs_layout: zones, stacking, fades, modes");
    SubsConfig cfg;
    subs_config_defaults(&cfg);
    for (uint32_t H : {2160u, 1440u, 1080u})
    {
        const uint32_t W = H * 16 / 9;
        ZoneRect L, R;
        zone_areas(cfg, W, H, L, R);
        const float s = (float)H / 2160.f;
        const ZoneRect native = {(float)W * 0.18f, (float)H - (float)cfg.native_safe_top * s, (float)W * 0.82f,
                                 (float)H};
        std::printf("  %ux%u: left [%.0f %.0f %.0f %.0f] right [%.0f %.0f %.0f %.0f] native band y >= %.0f\n", W, H,
                    L.x0, L.y0, L.x1, L.y1, R.x0, R.y0, R.x1, R.y1, native.y0);
        CHECK(!overlap(L, R));
        CHECK(!overlap(L, native) && !overlap(R, native));
        CHECK(L.x0 >= 0 && L.y0 >= 0 && L.x1 <= W && L.y1 <= H && R.x0 >= 0 && R.y0 >= 0 && R.x1 <= W && R.y1 <= H);
    }
    // a config that asks for both zones inside the native band is clamped out of it
    {
        SubsConfig bad = cfg;
        bad.left_bottom = 0, bad.right_top = 1800, bad.police_lines = 4, bad.hud_font_px = 72;
        for (uint32_t H : {2160u, 1080u})
        {
            const uint32_t W = H * 16 / 9;
            ZoneRect L, R;
            zone_areas(bad, W, H, L, R);
            const float band = (float)H - (float)bad.native_safe_top * (float)H / 2160.f;
            CHECK(L.y1 <= band + 0.5f && R.y1 <= band + 0.5f && R.y0 >= 0.f);
        }
    }
    CacheFixture fx;
    DrawList *dl = new DrawList();
    LayoutResult res;
    const uint32_t T = 500000;
    Scene sc = make_scene(SceneKind::MusicAndPolice, T);
    build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
    ZoneCount z = count_cmds(*dl);
    CHECK(res.left_visible && res.right_visible && dl->dropped == 0 && res.glyph_misses == 0);
    CHECK(z.glyphs[0] > 20 && z.glyphs[1] > 40);
    CHECK(z.nplates == 3 && z.plate_y[0] < z.plate_y[1] && z.plate_y[1] < z.plate_y[2]); // newest on top
    // a demand-paged string source (callback) gives the same draw list as the contiguous pool
    {
        const uint64_t h0 = dl->hash(0), h1 = dl->hash(1);
        struct Ctx
        {
            const char *pool;
            uint32_t size;
            uint32_t calls;
        } ctx = {sc.pool.ptr(), sc.pool.size(), 0};
        TextSource ts;
        ts.ctx = &ctx;
        ts.fetch = [](void *c, uint32_t off) -> const char * {
            Ctx *x = (Ctx *)c;
            x->calls++;
            return off < x->size ? x->pool + off : nullptr;
        };
        LayoutResult r2;
        build_layout(sc.st, ts, cfg, T, 3840, 2160, fx.cache, *dl, r2);
        CHECK(dl->hash(0) == h0 && dl->hash(1) == h1 && ctx.calls > 0);
        ts.fetch = [](void *, uint32_t) -> const char * { return nullptr; }; // every string unavailable
        build_layout(sc.st, ts, cfg, T, 3840, 2160, fx.cache, *dl, r2);
        CHECK(dl->dropped == 0 && r2.glyph_misses == 0);
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res); // restore
    }
    // every command of a zone stays inside its reserved area
    {
        float x0, y0, x1, y1;
        CHECK(dl->bounds(0, x0, y0, x1, y1) && x0 >= res.left_area.x0 - 1 && x1 <= res.left_area.x1 + 1 &&
              y0 >= res.left_area.y0 - 1 && y1 <= res.left_area.y1 + 1);
        std::printf("  sample scene: left zone draws [%.0f %.0f %.0f %.0f]", x0, y0, x1, y1);
        CHECK(dl->bounds(1, x0, y0, x1, y1) && x0 >= res.right_area.x0 - 1 && x1 <= res.right_area.x1 + 1 &&
              y0 >= res.right_area.y0 - 1 && y1 <= res.right_area.y1 + 1);
        std::printf(", right zone [%.0f %.0f %.0f %.0f]\n", x0, y0, x1, y1);
    }
    // deterministic: the same inputs hash the same
    const uint64_t h0 = dl->hash(0), h1 = dl->hash(1);
    build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
    CHECK(dl->hash(0) == h0 && dl->hash(1) == h1);
    // the third police line (last seen T - 4100, hold 5000) starts fading at T + 900: a scheduled event
    CHECK(res.next_event_ms == T + 900);
    // fades: mid-fade is animating; after hold + fade the line is gone
    build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T + 900 + cfg.fade_ms / 2, 3840, 2160, fx.cache, *dl, res);
    CHECK(res.animating);
    build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T + 900 + cfg.fade_ms + 1, 3840, 2160, fx.cache, *dl, res);
    z = count_cmds(*dl);
    CHECK(z.nplates == 2);
    // a new dispatch line entering above older ones: animating, and at no moment do two plates overlap
    {
        Scene s2 = make_scene(SceneKind::MusicAndPolice, T);
        bool ok = true;
        for (uint32_t dt = 0; dt <= (uint32_t)cfg.fade_ms * 2u; dt += 10)
        {
            s2.st.police.lines[0].since_ms = T - dt;
            build_layout(s2.st, s2.pool.ptr(), s2.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
            if (dt < cfg.fade_ms)
                ok &= res.animating;
            float y0[8], y1[8];
            int np = 0;
            for (uint32_t i = 0; i < dl->count && np < 8; i++)
            {
                const DrawCmd &c = dl->cmds[i];
                if (c.zone == 1 && c.kind == Prim::RRect && std::fabs(c.radius - 6.f) < 0.01f && c.x1 - c.x0 > 600)
                    y0[np] = c.y0, y1[np] = c.y1, np++;
            }
            for (int a = 0; a < np; a++)
                for (int b = a + 1; b < np; b++)
                    ok &= y1[a] <= y0[b] || y1[b] <= y0[a];
        }
        CHECK(ok);
    }
    // police lines limit
    {
        SubsConfig c1 = cfg;
        c1.police_lines = 1;
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), c1, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(count_cmds(*dl).nplates == 1);
    }
    // text modes: zh only has fewer glyphs than bilingual; src only has no CJK glyphs
    {
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        const int bil = count_cmds(*dl).glyphs[0];
        SubsConfig c2 = cfg;
        c2.text_mode = SUBS_TEXT_ZH_ONLY;
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), c2, T, 3840, 2160, fx.cache, *dl, res);
        const int zh = count_cmds(*dl).glyphs[0];
        CHECK(zh < bil);
        c2.text_mode = SUBS_TEXT_SRC_ONLY; // the scene's title and artist are Latin: no CJK glyph may remain
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), c2, T, 3840, 2160, fx.cache, *dl, res);
        int cjk = 0, latin = 0;
        for (uint32_t i = 0; i < dl->count; i++)
            if (dl->cmds[i].kind == Prim::Glyph && dl->cmds[i].zone == 0 && dl->cmds[i].glyph)
                (is_cjk(dl->cmds[i].glyph->cp) ? cjk : latin)++;
        CHECK(cjk == 0 && latin > 0);
    }
    // channels off / hide flag / paused
    {
        SubsConfig c3 = cfg;
        c3.music = 0, c3.police = 0;
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), c3, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(!res.left_visible && !res.right_visible && dl->count == 0);
        Scene s3 = make_scene(SceneKind::MusicAndPolice, T);
        s3.st.flags |= SUBS_STATE_F_HIDE;
        build_layout(s3.st, s3.pool.ptr(), s3.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(dl->count == 0 && !res.left_visible && !res.right_visible);
        s3.st.flags = SUBS_STATE_F_PAUSED;
        s3.st.police.lines[0].since_ms = T - 50;
        build_layout(s3.st, s3.pool.ptr(), s3.pool.size(), cfg, T + 10000, 3840, 2160, fx.cache, *dl, res);
        CHECK(!res.animating && res.right_visible); // frozen at st.now_ms
    }
    // audio stopped: the left zone lingers, then fades out
    {
        Scene s4 = make_scene(SceneKind::MusicAndPolice, T);
        s4.st.media.flags &= (uint8_t)~SUBS_MEDIA_F_ACTIVE;
        s4.st.media.last_seen_ms = T;
        build_layout(s4.st, s4.pool.ptr(), s4.pool.size(), cfg, T + cfg.cue_linger_ms - 1, 3840, 2160, fx.cache, *dl,
                     res);
        CHECK(res.left_visible);
        build_layout(s4.st, s4.pool.ptr(), s4.pool.size(), cfg, T + cfg.cue_linger_ms + cfg.fade_ms + 1, 3840, 2160,
                     fx.cache, *dl, res);
        CHECK(!res.left_visible);
    }
    // the title pill hides after title_hold_ms + fade
    {
        Scene s5 = make_scene(SceneKind::RadioTalk, T);
        build_layout(s5.st, s5.pool.ptr(), s5.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        const int with_pill = count_cmds(*dl).rrects[0];
        build_layout(s5.st, s5.pool.ptr(), s5.pool.size(), cfg, s5.st.media.track_since_ms + cfg.title_hold_ms +
                                                                    cfg.fade_ms + 1,
                     3840, 2160, fx.cache, *dl, res);
        CHECK(count_cmds(*dl).rrects[0] < with_pill && res.left_visible);
    }
    delete dl;
}

// ---------------------------------------------------------------------------------------------------------------------
static void test_config()
{
    SECTION("subs_config: config.ini");
    const char *ini = "\xEF\xBB\xBF; comment\n"
                      "[channels]\nradio = off\nmusic=ON\npolice = 0\n"
                      "[text]\nmode = zh\nscript = HANT\n"
                      "[style]\nfont_px = 200   ; clamped to 96\nsecondary_pct = 80\nbackdrop_opacity = 35\n"
                      "[hdr]\npaper_white_nits = 250\noutput = sdr\n"
                      "[layout]\nleft_x = 120\nright_width = 900\n"
                      "[police]\nlines = 4\nhold_ms = 7000\n"
                      "[paths]\nfont = /data/gtavi-subs/NotoSansSC-Subset.otf\n"
                      "[nonsense]\nx = 1\n"
                      "[style]\nunknown_key = 3\nfont_px = abc\n"
                      "no equals sign here\n";
    SubsConfig c;
    ConfigIssue is[16];
    const int n = parse_config(ini, std::strlen(ini), c, is, 16);
    CHECK(c.radio == 0 && c.music == 1 && c.police == 0);
    CHECK(c.text_mode == SUBS_TEXT_ZH_ONLY && c.script == SUBS_SCRIPT_HANT);
    CHECK(c.font_px == 96 && c.secondary_pct == 80 && c.backdrop_pct == 35);
    CHECK(c.paper_white_nits == 250 && c.output == SUBS_OUT_SDR);
    CHECK(c.left_x == 120 && c.right_w == 900 && c.police_lines == 4 && c.police_hold_ms == 7000);
    CHECK(std::strcmp(c.font_path, "/data/gtavi-subs/NotoSansSC-Subset.otf") == 0);
    CHECK(n == 5);
    if (n == 5)
    {
        CHECK(is[0].kind == ConfigIssueKind::Clamped && is[0].line == 10);
        CHECK(is[1].kind == ConfigIssueKind::UnknownSection);
        CHECK(is[2].kind == ConfigIssueKind::UnknownKey);
        CHECK(is[3].kind == ConfigIssueKind::BadValue);
        CHECK(is[4].kind == ConfigIssueKind::Syntax);
    }
    std::string longp = "[paths]\nsubs = /" + std::string(120, 'x') + "\n";
    CHECK(parse_config(longp.c_str(), longp.size(), c, is, 16) == 1 && is[0].kind == ConfigIssueKind::PathTooLong);
    // the default file parses back to the defaults
    char buf[4096];
    const size_t len = format_default_config(buf, sizeof(buf));
    SubsConfig d, e;
    subs_config_defaults(&d);
    CHECK(len > 200 && len < sizeof(buf));
    CHECK(parse_config(buf, len, e, is, 16) == 0 && std::memcmp(&d, &e, sizeof(d)) == 0);
}

// ---------------------------------------------------------------------------------------------------------------------
static void test_renderer()
{
    SECTION("subs_render: end to end (synthetic face)");
    SynthFont font;
    SubsConfig cfg;
    subs_config_defaults(&cfg);
    const size_t need = Renderer::required_bytes(cfg);
    void *mem = aligned(need);
    Renderer *r = new Renderer();
    CHECK(r->init(mem, need, cfg, &font, 3840, 2160));
    const uint32_t cap = 96;
    void *lm = aligned(layer_bytes(cap)), *rm = aligned(layer_bytes(cap));
    TileLayer L{}, R{};
    CHECK(layer_init(L, lm, layer_bytes(cap), cap, 0) && layer_init(R, rm, layer_bytes(cap), cap, 1));
    const uint32_t T = 700000;
    Scene sc = make_scene(SceneKind::MusicAndPolice, T);
    Renderer::Output out;
    r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, false, L, R, out);
    CHECK(out.changed[0] && out.changed[1] && L.count > 0 && R.count > 0 && L.overflow == 0 && R.overflow == 0);
    std::printf("  SDR: left %u tiles, right %u tiles, %u draw commands, renderer memory %.2f MiB, layers %.2f MiB each\n",
                L.count, R.count, out.draw_cmds, need / 1048576.0, layer_bytes(cap) / 1048576.0);
    // every tile is inside the screen grid and inside its zone's area
    bool inside = true;
    for (uint32_t i = 0; i < L.count; i++)
        inside &= L.tx(i) < 30 && L.ty(i) < 17 && L.tx(i) * 128 < out.layout.left_area.x1 + 128;
    for (uint32_t i = 0; i < R.count; i++)
        inside &= R.tx(i) < 30 && R.ty(i) < 17 && (R.tx(i) + 1) * 128 > out.layout.right_area.x0;
    CHECK(inside);
    // SDR premultiplied: no channel above alpha
    bool premul = true;
    for (uint32_t i = 0; i < L.count * kTileTexels; i++)
    {
        const uint32_t v = L.col[i], a = v >> 24;
        premul &= (v & 255u) <= a + 1 && ((v >> 8) & 255u) <= a + 1 && ((v >> 16) & 255u) <= a + 1;
    }
    CHECK(premul);
    // unchanged state: nothing rendered again
    r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, false, L, R, out);
    CHECK(!out.changed[0] && !out.changed[1]);
    // HDR: PQ codes never above paper white, the alpha plane matches coverage
    auto t0 = std::chrono::steady_clock::now();
    r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, L, R, out);
    auto t1 = std::chrono::steady_clock::now();
    CHECK(out.changed[0] && out.changed[1] && L.hdr && R.hdr);
    const uint32_t white = (uint32_t)std::lround(pq_encode(203.0) * 1023.0);
    uint32_t max_code = 0, max_alpha = 0;
    bool alpha_ok = true;
    for (uint32_t i = 0; i < R.count * kTileTexels; i++)
    {
        const uint32_t v = R.col[i];
        for (int k = 0; k < 3; k++)
            max_code = std::max(max_code, (v >> (10 * k)) & 1023u);
        alpha_ok &= R.alpha[i] != 0 || v == 0;
        max_alpha = std::max(max_alpha, (uint32_t)R.alpha[i]);
    }
    std::printf("  HDR: max PQ code %u (paper white %u), max alpha %u, render %.2f ms (host, synthetic face)\n",
                max_code, white, max_alpha, std::chrono::duration<double, std::milli>(t1 - t0).count());
    CHECK(max_code <= white && alpha_ok && max_alpha >= 200);
    // composite onto a mid-grey HDR frame: an opaque texel equals the layer, an empty one keeps the frame
    std::vector<uint32_t> frame((size_t)30 * 17 * kTileTexels, 0x40000000u | (400u << 20) | (400u << 10) | 400u);
    blend_layer(frame.data(), R, true);
    const size_t t = ((size_t)R.ty(0) * 30 + R.tx(0)) * kTileTexels;
    bool comp = true;
    for (uint32_t i = 0; i < kTileTexels; i++)
    {
        const uint32_t a = R.alpha[i], v = frame[t + i];
        if (a == 255)
            comp &= (v & 0x3FFFFFFFu) == R.col[i];
        if (a == 0)
            comp &= v == (0x40000000u | (400u << 20) | (400u << 10) | 400u);
        comp &= (v >> 30) == 1u;
    }
    CHECK(comp);
    delete r;
    aligned_free(mem), aligned_free(lm), aligned_free(rm);
}

// ---------------------------------------------------------------------------------------------------------------------
// Regression tests for the cross-audit findings (docs/AUDIT-seat-arch-p1.md B1-B5, docs/AUDIT-seat-core-p1p2.md A1-A5)

// the display tiles a zone's draw commands can ink (a pixel past each edge for anti-aliased rims)
static int tile_of_px_t(int p)
{
    return p >= 0 ? p / 128 : -((127 - p) / 128);
}
static std::set<int> zone_tiles(const DrawList &dl, uint8_t zone)
{
    std::set<int> t;
    for (uint32_t i = 0; i < dl.count; i++)
    {
        const DrawCmd &c = dl.cmds[i];
        if (c.zone != zone)
            continue;
        const int x0 = tile_of_px_t((int)std::floor(c.x0) - 1), x1 = tile_of_px_t((int)std::floor(c.x1) + 1);
        const int y0 = tile_of_px_t((int)std::floor(c.y0) - 1), y1 = tile_of_px_t((int)std::floor(c.y1) + 1);
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++)
                t.insert(y * 256 + x);
    }
    return t;
}
static bool disjoint(const std::set<int> &a, const std::set<int> &b)
{
    for (int v : a)
        if (b.count(v))
            return false;
    return true;
}
static float max_y1(const DrawList &dl, uint8_t zone)
{
    float y = -1e9f;
    for (uint32_t i = 0; i < dl.count; i++)
        if (dl.cmds[i].zone == zone)
            y = std::max(y, dl.cmds[i].y1);
    return y;
}
// zone 1 plane-0 glyph commands with code point cp
static int count_cp(const DrawList &dl, uint8_t zone, uint32_t cp)
{
    int n = 0;
    for (uint32_t i = 0; i < dl.count; i++)
        n += dl.cmds[i].kind == Prim::Glyph && dl.cmds[i].zone == zone && dl.cmds[i].plane == 0 &&
             dl.cmds[i].glyph && dl.cmds[i].glyph->cp == cp;
    return n;
}
// x distance from the fill glyph before cp to the fill glyph cp (the first occurrence in a zone)
static float gap_before(const DrawList &dl, uint8_t zone, uint32_t cp)
{
    float prev = -1e9f;
    for (uint32_t i = 0; i < dl.count; i++)
    {
        const DrawCmd &c = dl.cmds[i];
        if (c.kind != Prim::Glyph || c.zone != zone || c.plane != 0 || !c.glyph)
            continue;
        if (c.glyph->cp == cp)
            return c.x0 - prev;
        prev = c.x0;
    }
    return -1.f;
}

static void test_audit_fixes()
{
    SECTION("audit fixes: B1-B5, A1, A2, A4, A5");

    // ---- B5: header target checks ----
    {
        StringPool pool;
        const std::vector<uint8_t> img = build_sample_bin(pool);
        const auto hdr_rc = [&](void (*edit)(G6sbHeader &)) {
            std::vector<uint8_t> b = img;
            edit(*(G6sbHeader *)b.data());
            return g6sb_validate_header(b.data(), b.size());
        };
        CHECK(hdr_rc([](G6sbHeader &) {}) == G6SB_OK);
        CHECK(hdr_rc([](G6sbHeader &h) { h.game_version = 0; }) == G6SB_ERR_TARGET);
        CHECK(hdr_rc([](G6sbHeader &h) { h.title_id[0] = 'X'; }) == G6SB_ERR_TARGET);
        CHECK(hdr_rc([](G6sbHeader &h) { std::memset(h.title_id, 0, 12); }) == G6SB_ERR_TARGET);       // empty
        CHECK(hdr_rc([](G6sbHeader &h) { std::memset(h.title_id, 'P', 12); }) == G6SB_ERR_TARGET);     // no NUL
        CHECK(hdr_rc([](G6sbHeader &h) { h.title_id[11] = 'Z'; }) == G6SB_ERR_TARGET);                 // not padded
        CHECK(hdr_rc([](G6sbHeader &h) { h.title_id[8] = 0; }) == G6SB_ERR_TARGET);                    // "PPSA3850"
        CHECK(hdr_rc([](G6sbHeader &h) { h.duration_tol_ms = 0xFFFFFFFFu; }) == G6SB_ERR_TARGET);
        CHECK(hdr_rc([](G6sbHeader &h) { h.duration_tol_ms = G6SB_DURATION_TOL_MAX + 1u; }) == G6SB_ERR_TARGET);
        CHECK(hdr_rc([](G6sbHeader &h) { h.duration_tol_ms = G6SB_DURATION_TOL_MAX; }) == G6SB_OK);
        CHECK(hdr_rc([](G6sbHeader &h) { h.duration_tol_ms = 0; }) == G6SB_OK);
        // the audit's combined corruption
        CHECK(hdr_rc([](G6sbHeader &h) {
                  h.game_version = 0, h.title_id[0] = 'X', h.duration_tol_ms = 0xFFFFFFFFu;
              }) == G6SB_ERR_TARGET);
        // the earlier checks keep their codes
        CHECK(hdr_rc([](G6sbHeader &h) { h.magic ^= 1u, h.game_version = 0; }) == G6SB_ERR_MAGIC);
    }

    // ---- A2: closest-duration ranking and the ambiguity verdict ----
    {
        const G6sbWaveKey k[5] = {
            {G6SB_MODE_SPEECH, SUBS_CH_POLICE, -1, 0x777u, 1500, 10},
            {G6SB_MODE_SPEECH, SUBS_CH_POLICE, -1, 0x777u, 1502, 11},
            {G6SB_MODE_SPEECH, SUBS_CH_POLICE, -1, 0x777u, 1502, 12},
            {G6SB_MODE_SPEECH, SUBS_CH_POLICE, -1, 0x777u, 1503, 10},
            {G6SB_MODE_SPEECH, SUBS_CH_POLICE, 2, 0x777u, 1501, 13},
        };
        uint32_t out[8], d[8], plain[8];
        int v = -1;
        uint32_t n = g6sb_match_wave_closest(k, 5, G6SB_MODE_SPEECH, 0x777u, 2, 1501, 4, out, d, 8, &v);
        CHECK(n == 4 && out[0] == 13 && d[0] == 0 && out[1] == 10 && out[2] == 11 && out[3] == 12 && d[3] == 1 &&
              v == G6SB_MATCH_NEAR);
        // the same set as g6sb_match_wave, which keeps table order
        const uint32_t np = g6sb_match_wave(k, 5, G6SB_MODE_SPEECH, 0x777u, 2, 1501, 4, plain, 8);
        CHECK(np == n && std::set<uint32_t>(plain, plain + np) == std::set<uint32_t>(out, out + n));
        n = g6sb_match_wave_closest(k, 5, G6SB_MODE_SPEECH, 0x777u, 7, 1501, 4, out, d, 8, &v); // index 2 key out
        CHECK(n == 3 && out[0] == 10 && out[1] == 11 && out[2] == 12 && v == G6SB_MATCH_TIED);
        n = g6sb_match_wave_closest(k, 5, G6SB_MODE_SPEECH, 0x777u, 7, 1501, 4, out, nullptr, 1, &v); // one slot
        CHECK(n == 1 && out[0] == 10 && v == G6SB_MATCH_TIED);
        n = g6sb_match_wave_closest(k, 5, G6SB_MODE_SPEECH, 0x777u, 7, 1506, 4, out, d, 8, &v); // 1503 key for 10
        CHECK(n == 3 && out[0] == 10 && d[0] == 3 && d[1] == 4 && d[2] == 4 && v == G6SB_MATCH_NEAR);
        n = g6sb_match_wave_closest(k, 5, G6SB_MODE_SPEECH, 0x777u, 7, 1497, 4, out, d, 8, &v);
        CHECK(n == 1 && out[0] == 10 && d[0] == 3 && v == G6SB_MATCH_UNIQUE);
        n = g6sb_match_wave_closest(k, 5, G6SB_MODE_SPEECH, 0x777u, 7, 1490, 4, out, d, 8, &v);
        CHECK(n == 0 && v == G6SB_MATCH_NONE);
        CHECK(g6sb_match_wave_closest(k, 5, G6SB_MODE_SPEECH, 0x778u, 7, 1500, 4, out, d, 8, nullptr) == 0);
        // more distinct candidates than the ranking holds: the closest ones survive, in order
        std::vector<G6sbWaveKey> many;
        for (uint32_t i = 0; i < 40; i++)
            many.push_back({G6SB_MODE_SPEECH, SUBS_CH_POLICE, -1, 0x900u, 2000u + (39u - i) % 9u, 100u + i});
        std::sort(many.begin(), many.end(), [](const G6sbWaveKey &a, const G6sbWaveKey &b) {
            return a.duration_ms != b.duration_ms ? a.duration_ms < b.duration_ms : a.track_idx < b.track_idx;
        });
        uint32_t o16[16], d16[16];
        n = g6sb_match_wave_closest(many.data(), 40, G6SB_MODE_SPEECH, 0x900u, 0, 2004, 8, o16, d16, 16, &v);
        bool sorted = n == 16 && d16[0] == 0;
        for (uint32_t i = 1; i < n; i++)
            sorted &= d16[i - 1] <= d16[i];
        // by brute force: the 16 smallest deltas of the 40 tracks
        std::vector<uint32_t> all;
        for (const G6sbWaveKey &w : many)
            all.push_back(w.duration_ms > 2004 ? w.duration_ms - 2004 : 2004 - w.duration_ms);
        std::sort(all.begin(), all.end());
        for (uint32_t i = 0; i < n && sorted; i++)
            sorted &= d16[i] == all[i];
        CHECK(sorted && v == G6SB_MATCH_TIED);
        // the flags fit the existing fields: no layout change
        CHECK(SUBS_POLICE_F_AMBIGUOUS != SUBS_POLICE_F_ACTIVE && sizeof(SubPoliceLine) == 48 &&
              sizeof(SubFrameState) == 312);
    }

    // ---- B2: a glyph entering a tile from the left / top is clipped without forming an out-of-range pointer ----
    {
        CacheFixture fx;
        const GlyphEntry *e = fx.cache.get(0, 0x4E00, 40);
        CHECK(e != nullptr);
        DrawList *d = new DrawList();
        DrawCmd *c = d->push();
        c->kind = Prim::Glyph, c->zone = 0, c->plane = 0, c->alpha = 1.f, c->color = rgb_hex(0xFFFFFF), c->glyph = e;
        c->x0 = 108.f, c->y0 = 100.f, c->x1 = c->x0 + (float)e->w, c->y1 = c->y0 + (float)e->h;
        std::vector<uint16_t> full((size_t)256 * 256 * 4), tile((size_t)128 * 128 * 4);
        Canvas ref{full.data(), 0, 0, 256, 256};
        ref.clear();
        raster_zone(*d, 0, fx.cache, ref);
        bool same = true, any = false;
        const int origins[3][2] = {{128, 64}, {0, 120}, {128, 120}}; // gx < 0; gy < 0; both
        for (const auto &o : origins)
        {
            Canvas cv{tile.data(), o[0], o[1], 128, 128};
            cv.clear();
            raster_zone(*d, 0, fx.cache, cv);
            for (int y = 0; y < 128; y++)
                for (int x = 0; x < 128; x++)
                    for (int k = 0; k < 4; k++)
                    {
                        const uint16_t a = tile[((size_t)y * 128 + x) * 4 + k];
                        const uint16_t b = full[((size_t)(y + o[1]) * 256 + (x + o[0])) * 4 + k];
                        same &= a == b;
                        any |= a != 0;
                    }
        }
        CHECK(same && any);
        delete d;
    }

    // ---- B3: opaque white RGBA16 packs as opaque white in HDR (the run cache has no sentinel key) ----
    {
        ColorLut *lut = new ColorLut();
        lut->build(203);
        std::vector<uint16_t> px((size_t)kTileTexels * 4, 0xFFFFu);
        Canvas cv{px.data(), 0, 0, 128, 128};
        void *m = aligned(layer_bytes(2));
        TileLayer L{};
        CHECK(layer_init(L, m, layer_bytes(2), 2, 0));
        L.reset(true, 30, 17);
        CHECK(pack_tiles(cv, 0, 0, 1, *lut, L) == 1 && L.count == 1);
        uint8_t a_ref = 0;
        const uint32_t white = pack_hdr(*lut, px.data(), &a_ref);
        bool ok = a_ref == 255 && white != 0;
        for (uint32_t i = 0; i < kTileTexels; i++)
            ok &= L.alpha[i] == 255 && L.col[i] == white;
        // a run that starts with white after another colour, too
        for (uint32_t i = 0; i < kTileTexels; i += 2)
            px[(size_t)i * 4 + 0] = 0x1234;
        L.reset(true, 30, 17);
        pack_tiles(cv, 0, 0, 1, *lut, L);
        uint32_t whites = 0;
        for (uint32_t i = 0; i < kTileTexels; i++)
            whites += L.col[i] == white && L.alpha[i] == 255;
        CHECK(ok && whites == kTileTexels / 2);
        aligned_free(m);
        delete lut;
    }

    // ---- B1: double-buffered layer sets each get every change ----
    {
        SynthFont font;
        SubsConfig cfg;
        subs_config_defaults(&cfg);
        const size_t need = Renderer::required_bytes(cfg);
        void *mem = aligned(need);
        Renderer *r = new Renderer();
        CHECK(r->init(mem, need, cfg, &font, 3840, 2160));
        const uint32_t cap = 120;
        TileLayer S[2][2] = {};
        void *lm[2][2];
        for (int j = 0; j < 2; j++)
            for (int z = 0; z < 2; z++)
            {
                lm[j][z] = aligned(layer_bytes(cap));
                CHECK(layer_init(S[j][z], lm[j][z], layer_bytes(cap), cap, (uint8_t)z));
            }
        const auto same_layer = [](const TileLayer &a, const TileLayer &b) {
            return a.count == b.count && a.hdr == b.hdr &&
                   std::memcmp(a.tile_pos, b.tile_pos, a.count * sizeof(uint16_t)) == 0 &&
                   std::memcmp(a.col, b.col, (size_t)a.count * kTileBytes) == 0 &&
                   std::memcmp(a.alpha, b.alpha, (size_t)a.count * kTileTexels) == 0;
        };
        const uint32_t T = 700000;
        Scene sc = make_scene(SceneKind::MusicAndPolice, T);
        Renderer::Output out;
        // 1. initial -> S0
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[0][0], S[0][1], out);
        CHECK(out.changed[0] && out.changed[1] && S[0][0].count > 0 && S[0][1].count > 0);
        // 2. left_only -> S1: the right zone is unchanged, but S1 has never held it: it is rendered in full
        sc.st.media.cur.zh_off = sc.st.media.prev.zh_off;
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[1][0], S[1][1], out);
        CHECK(out.changed[0] && out.changed[1] && out.tiles[1] == S[0][1].count);
        CHECK(same_layer(S[1][1], S[0][1]) && S[1][1].overflow == 0);
        // 3. hide_right -> S0: S0's left zone is two states old and its right zone must empty
        sc.st.police.count = 0;
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[0][0], S[0][1], out);
        CHECK(out.changed[0] && out.changed[1] && S[0][1].count == 0 && same_layer(S[0][0], S[1][0]));
        // 4. the same state -> S1: its left zone already holds it (skipped), its right zone is stale (rewritten)
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[1][0], S[1][1], out);
        CHECK(!out.changed[0] && out.changed[1] && S[1][1].count == 0);
        // 5. both sets current: nothing is rendered
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[0][0], S[0][1], out);
        CHECK(!out.changed[0] && !out.changed[1]);
        // 6. a format change is per layer: SDR into S0, then S1 is still HDR and current
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, false, S[0][0], S[0][1], out);
        CHECK(out.changed[0] && !S[0][0].hdr);
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[1][0], S[1][1], out);
        CHECK(!out.changed[0] && S[1][0].hdr);
        // 7. set_config invalidates every layer of every set, once
        r->set_config(cfg);
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[1][0], S[1][1], out);
        CHECK(out.changed[0] && out.changed[1]);
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[0][0], S[0][1], out);
        CHECK(out.changed[0] && out.changed[1]);
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[0][0], S[0][1], out);
        CHECK(!out.changed[0] && !out.changed[1]);
        // 8. a layer reset by its owner (e.g. after a mode switch) is rewritten
        S[0][0].reset(true, 30, 17);
        r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, true, S[0][0], S[0][1], out);
        CHECK(out.changed[0] && !out.changed[1] && same_layer(S[0][0], S[1][0]));
        delete r;
        aligned_free(mem);
        for (int j = 0; j < 2; j++)
            for (int z = 0; z < 2; z++)
                aligned_free(lm[j][z]);
    }

    // ---- B4: hostile config.ini layouts ----
    {
        CacheFixture fx;
        DrawList *dl = new DrawList();
        LayoutResult res;
        const uint32_t T = 500000;
        Scene sc = make_scene(SceneKind::MusicAndPolice, T);
        sc.st.police.count = 4;
        sc.st.police.lines[3] = sc.st.police.lines[2];
        sc.st.police.lines[3].since_ms = T - 6600;
        SubsConfig base;
        subs_config_defaults(&base);
        // (a) the right zone asked into the native band with the tallest plates
        {
            SubsConfig c = base;
            c.native_safe_top = 1080, c.right_top = 1800, c.hud_font_px = 72, c.police_lines = 4;
            for (uint32_t H : {2160u, 1080u})
            {
                const uint32_t W = H * 16 / 9;
                const float band = (float)H - (float)c.native_safe_top * (float)H / 2160.f;
                build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), c, T, W, H, fx.cache, *dl, res);
                ZoneCount zc;
                const float sc_s = (float)H / 2160.f;
                for (uint32_t i = 0; i < dl->count; i++) // plates: 6 px radius at 2160 lines, wider than 600 px
                {
                    const DrawCmd &q = dl->cmds[i];
                    zc.nplates += q.zone == 1 && q.kind == Prim::RRect && std::fabs(q.radius - 6.f * sc_s) < 0.01f &&
                                  q.x1 - q.x0 > 600.f * sc_s;
                }
                std::printf("  hostile native band (%u lines): right [%.0f %.0f %.0f %.0f], %u plates fit, %d drawn,"
                            " lowest command %.1f / %.1f, band y >= %.0f\n",
                            H, res.right_area.x0, res.right_area.y0, res.right_area.x1, res.right_area.y1,
                            res.right_lines, zc.nplates, max_y1(*dl, 0), max_y1(*dl, 1), band);
                CHECK(res.left_visible && res.right_visible && res.clipped == 0 && dl->dropped == 0);
                CHECK(res.right_area.y1 <= band && res.left_area.y1 <= band && res.right_area.y0 >= 0.f);
                CHECK(max_y1(*dl, 0) <= band && max_y1(*dl, 1) <= band);
                CHECK(res.right_lines >= 1 && res.right_lines < 4 && zc.nplates >= 1 &&
                      zc.nplates <= (int)res.right_lines);
                CHECK(disjoint(zone_tiles(*dl, 0), zone_tiles(*dl, 1)));
            }
        }
        // (b) the right zone asked across the left zone: (c) both zones asked into the middle at minimum widths
        const char *inis[2] = {"[layout]\nright_x=1800\nright_top=1200\nright_width=1600\n",
                               "[layout]\nleft_x=1800\nleft_width=1900\nright_x=1800\nright_top=1200\n"
                               "right_width=1600\n"};
        for (int k = 0; k < 2; k++)
        {
            SubsConfig c;
            CHECK(parse_config(inis[k], std::strlen(inis[k]), c, nullptr, 0) == 0);
            for (uint32_t H : {2160u, 1080u})
            {
                const uint32_t W = H * 16 / 9;
                const float band = (float)H - (float)c.native_safe_top * (float)H / 2160.f;
                build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), c, T, W, H, fx.cache, *dl, res);
                const std::set<int> lt = zone_tiles(*dl, 0), rt = zone_tiles(*dl, 1);
                std::printf("  hostile overlap %c (%u lines): left [%.0f %.0f %.0f %.0f] right [%.0f %.0f %.0f %.0f],"
                            " %zu + %zu tiles\n",
                            'b' + k, H, res.left_area.x0, res.left_area.y0, res.left_area.x1, res.left_area.y1,
                            res.right_area.x0, res.right_area.y0, res.right_area.x1, res.right_area.y1, lt.size(),
                            rt.size());
                CHECK(res.left_visible && res.right_visible && res.clipped == 0 && dl->dropped == 0);
                CHECK(disjoint(lt, rt) && max_y1(*dl, 0) <= band && max_y1(*dl, 1) <= band);
            }
        }
        // (b, c) through the renderer: the two layers never hold the same tile, nothing is inked in the band
        {
            SynthFont font;
            for (int k = 0; k < 3; k++)
            {
                SubsConfig c = base;
                if (k < 2)
                    parse_config(inis[k], std::strlen(inis[k]), c, nullptr, 0);
                else
                    c.native_safe_top = 1080, c.right_top = 1800, c.hud_font_px = 72, c.police_lines = 4;
                const size_t need = Renderer::required_bytes(c);
                void *mem = aligned(need);
                Renderer *r = new Renderer();
                CHECK(r->init(mem, need, c, &font, 3840, 2160));
                const uint32_t cap = 200;
                void *lm = aligned(layer_bytes(cap)), *rm = aligned(layer_bytes(cap));
                TileLayer L{}, R{};
                layer_init(L, lm, layer_bytes(cap), cap, 0), layer_init(R, rm, layer_bytes(cap), cap, 1);
                Renderer::Output o;
                r->render(sc.st, sc.pool.ptr(), sc.pool.size(), T, false, L, R, o);
                bool shared = false;
                for (uint32_t i = 0; i < L.count; i++)
                    for (uint32_t j = 0; j < R.count; j++)
                        shared |= L.tile_pos[i] == R.tile_pos[j];
                // composite both onto a black frame: no texel at or below the band
                std::vector<uint32_t> frame((size_t)30 * 17 * kTileTexels, 0u), lin((size_t)3840 * 2176);
                blend_layer(frame.data(), L, false), blend_layer(frame.data(), R, false);
                detile(frame.data(), 30, 3840, 2176, lin.data());
                const uint32_t band = 2160u - c.native_safe_top;
                uint64_t inked_below = 0;
                for (size_t i = (size_t)band * 3840; i < (size_t)2160 * 3840; i++)
                    inked_below += lin[i] != 0;
                CHECK(!shared && inked_below == 0 && L.count > 0 && R.count > 0 && L.overflow == 0 &&
                      R.overflow == 0);
                delete r;
                aligned_free(mem), aligned_free(lm), aligned_free(rm);
            }
        }
        // a sweep of random layouts: every invariant holds for every one
        {
            std::mt19937 rng(20261217u);
            const auto pick = [&](uint32_t lo, uint32_t hi) {
                return (uint16_t)std::uniform_int_distribution<uint32_t>(lo, hi)(rng);
            };
            int bad = 0, cases = 0;
            for (int it = 0; it < 300; it++)
            {
                SubsConfig c = base;
                c.left_x = pick(0, 1800), c.left_bottom = pick(0, 2000), c.left_w = pick(480, 1900);
                c.right_x = pick(0, 1800), c.right_top = pick(0, 1800), c.right_w = pick(560, 1600);
                c.native_safe_top = pick(0, 1080), c.font_px = pick(24, 96), c.hud_font_px = pick(20, 72);
                c.secondary_pct = (uint8_t)pick(50, 100), c.police_lines = (uint8_t)pick(1, 4);
                for (uint32_t H : {2160u, 1080u})
                {
                    const uint32_t W = H * 16 / 9;
                    const float band = (float)H - (float)c.native_safe_top * (float)H / 2160.f;
                    build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), c, T, W, H, fx.cache, *dl, res);
                    ZoneRect la, ra;
                    zone_areas(c, W, H, la, ra, &fx.font);
                    const bool dis = disjoint(zone_tiles(*dl, 0), zone_tiles(*dl, 1));
                    const bool same = la.y1 == res.left_area.y1 && ra.x0 == res.right_area.x0;
                    const bool ok = res.clipped == 0 && dl->dropped == 0 && max_y1(*dl, 0) <= band &&
                                    max_y1(*dl, 1) <= band && dis && res.left_visible && same && la.y0 >= 0.f &&
                                    ra.y0 >= 0.f;
                    if (!ok && bad < 3)
                        std::printf("  sweep case %d (%u lines): clipped %u, lowest %.1f / %.1f, band %.0f, disjoint %d,"
                                    " left %d, same %d, left [%.0f %.0f %.0f %.0f] right [%.0f %.0f %.0f %.0f]"
                                    " lx %u lw %u rx %u rw %u rt %u lb %u\n",
                                    it, H, res.clipped, max_y1(*dl, 0), max_y1(*dl, 1), band, dis, res.left_visible,
                                    same, la.x0, la.y0, la.x1, la.y1, ra.x0, ra.y0, ra.x1, ra.y1, c.left_x, c.left_w,
                                    c.right_x, c.right_w, c.right_top, c.left_bottom);
                    bad += !ok, cases++;
                }
            }
            std::printf("  random layouts: %d cases, %d violations\n", cases, bad);
            CHECK(bad == 0);
        }
        delete dl;
    }

    // ---- A1 category tag, A4 unsupported scripts, A5 metadata spacing ----
    {
        CacheFixture fx;
        DrawList *dl = new DrawList();
        LayoutResult res;
        SubsConfig cfg;
        subs_config_defaults(&cfg);
        const uint32_t T = 500000;
        // A1: the pursuit category shows as a tag; none for the general category
        Scene sc = make_scene(SceneKind::MusicAndPolice, T);
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(count_cp(*dl, 1, 0x8FFD) == 1 && count_cp(*dl, 1, 0x6355) == 1); // 追捕
        sc.st.police.category = SUBS_PCAT_GENERAL;
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(count_cp(*dl, 1, 0x8FFD) == 0);
        sc.st.police.category = SUBS_PCAT_STANDDOWN;
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(count_cp(*dl, 1, 0x89E3) == 1); // 解除
        // A5: CJK colour + CJK vehicle join directly; Latin ones get a space
        sc = make_scene(SceneKind::MusicAndPolice, T);
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        const float meta_px = (float)std::lround(34 * 0.68);
        CHECK(std::fabs(gap_before(*dl, 1, 0x53CC) - meta_px) < 1.01f); // 色 -> 双: one CJK advance
        sc.st.police.lines[0].color_off = sc.pool.add("olive");
        sc.st.police.lines[0].vehicle_off = sc.pool.add("Wagon");
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        const float g = gap_before(*dl, 1, 'W'); // e -> W: 0.55 em without the space, 0.85 em with it
        CHECK(g > 0.75f * meta_px && g < 0.95f * meta_px);
        // A4: a source line with a code point no face has is left out whole (the synthetic faces lack U+E000)
        CHECK(text_renderable(fx.font, "abc") && text_renderable(fx.font, "") && text_renderable(fx.font, nullptr));
        CHECK(!text_renderable(fx.font, "ab\xEE\x80\x80" "c") && text_renderable(fx.font, "a\xE2\x80\x8B" "b"));
        // 'Z' and 'Q' occur in no other string of the scene
        sc = make_scene(SceneKind::MusicAndPolice, T);
        sc.st.police.lines[0].src_off = sc.pool.add("Zulu units respond");
        sc.st.media.cur.src_off = sc.pool.add("Quiet breeze");
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        const ZoneCount before = count_cmds(*dl);
        CHECK(count_cp(*dl, 1, 'Z') == 1 && count_cp(*dl, 0, 'Q') == 1);
        sc.st.police.lines[0].src_off = sc.pool.add("Zulu units \xEE\x80\x80 respond");
        sc.st.media.cur.src_off = sc.pool.add("Quiet \xEE\x80\x80 breeze");
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        const ZoneCount after = count_cmds(*dl);
        CHECK(after.glyphs[1] < before.glyphs[1] && after.glyphs[0] < before.glyphs[0] && after.nplates == 3);
        CHECK(count_cp(*dl, 1, 'Z') == 0 && count_cp(*dl, 0, 'Q') == 0);
        CHECK(count_cp(*dl, 1, 0xE000) == 0 && count_cp(*dl, 0, 0xE000) == 0);
        CHECK(count_cp(*dl, 1, 0x6240) == 1 && count_cp(*dl, 0, 0x9713) == 1); // the Chinese lines (所, 霓) stay
        // source-only mode falls back to the Chinese line instead of an incomplete source line
        SubsConfig so = cfg;
        so.text_mode = SUBS_TEXT_SRC_ONLY;
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), so, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(count_cp(*dl, 1, 0x6240) == 1 && count_cp(*dl, 0, 0x9713) == 1); // 所, 霓
        // a title in an unsupported script is left out of the pill; the artist stays
        sc.st.media.title_off = sc.pool.add("\xEE\x80\x80\xEE\x80\x80");
        build_layout(sc.st, sc.pool.ptr(), sc.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
        CHECK(count_cp(*dl, 0, 0xE000) == 0 && count_cp(*dl, 0, 'A') >= 1); // the artist, "The Sunset Arcade"
        // every code point the layout adds on its own is in SUBS_UI_FIXED_TEXT (the font subset's fixed list): all data
        // strings are 'x', long enough to be cut with the ellipsis, over every role and category
        {
            std::set<uint32_t> fixed = {' ', 'x'};
            for (const char *f = SUBS_UI_FIXED_TEXT; *f;)
                fixed.insert(utf8_next(f));
            Scene xs = make_scene(SceneKind::MusicAndPolice, T);
            std::string lots;
            for (int i = 0; i < 160; i++)
                lots += "xx ";
            const uint32_t x = xs.pool.add("x"), lx = xs.pool.add(lots.c_str());
            SubMediaSlot &md = xs.st.media;
            md.title_off = x, md.meta_off = x, md.cur.zh_off = lx, md.cur.src_off = lx, md.prev.zh_off = lx,
            md.prev.src_off = lx;
            uint32_t stray = 0, cps = 0;
            for (int cat = 0; cat < SUBS_PCAT_COUNT; cat++)
                for (int role = 0; role < SUBS_ROLE_COUNT; role++)
                {
                    xs.st.police.category = (uint8_t)cat;
                    for (uint32_t i = 0; i < xs.st.police.count; i++)
                    {
                        SubPoliceLine &ln = xs.st.police.lines[i];
                        ln.zh_off = lx, ln.src_off = lx, ln.code_off = x, ln.unit_off = x, ln.location_off = x;
                        ln.vehicle_off = x, ln.color_off = x, ln.role_flags = (uint16_t)((role + (int)i) % SUBS_ROLE_COUNT);
                    }
                    build_layout(xs.st, xs.pool.ptr(), xs.pool.size(), cfg, T, 3840, 2160, fx.cache, *dl, res);
                    for (uint32_t i = 0; i < dl->count; i++)
                        if (dl->cmds[i].kind == Prim::Glyph && dl->cmds[i].glyph)
                            cps++, stray += !fixed.count(dl->cmds[i].glyph->cp);
                }
            CHECK(cps > 0 && stray == 0 && count_cp(*dl, 1, 0x2026) > 0); // the ellipsis was exercised
        }
        delete dl;
    }
}

int main(int argc, char **argv)
{
    const std::string mvfg = argc > 1 ? argv[1] : "";
    test_format();
    test_math();
    test_color(mvfg);
    test_tiling(mvfg);
    test_blend();
    test_glyph_cache();
    test_text();
    test_layout();
    test_config();
    test_renderer();
    test_audit_fixes();
    std::printf("\n%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
