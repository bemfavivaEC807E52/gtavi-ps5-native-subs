// test_blend_math.cpp - host test of the GPU blend path (src/ps5/gpu_blend, subs_blend_math.ll).
//
//   1. the kernel's arithmetic (subs_blend_math.ll compiled for the host) equals blend_tile_sdr_scalar /
//      blend_tile_hdr_scalar for every alpha value, opacities 0..256 and edge-case colours;
//   2. the job tables gpu_build_jobs writes, executed with the kernel's own indexing (texel it * 1024 + tid * 4 of the
//      tile at dst_off, the same arithmetic), give the surface blend_layer gives, SDR and HDR, in the real GPU block
//      layout the module uses;
//   3. the PM4 words: whole packets, the ps5vk words, the fields the kernel reads (the two buffer descriptors, the job
//      table offset, the job count), refusal of bad arguments; the self-test (bring-up stage 2) passes after the
//      kernel ran over its jobs and reports a dispatch that did not run or a single wrong texel;
//   4. the zone areas of the default and the largest configurations never share a tile and fit the tile budgets;
//   5. BlendSets under a concurrent renderer, hook and simulated GPU: no set is written while a flip can read it.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include <malloc.h>

#include "../../src/ps5/gpu_blend.h"
#include "../../src/ps5/gtavi_handoff.h"
#include "../../src/ui/subs_config.h"
#include "gtavi_blend_isa.h"

extern "C" uint32_t g6_blend_sdr(uint32_t d, uint32_t s0, uint32_t k);
extern "C" uint32_t g6_blend_hdr(uint32_t d, uint32_t s, uint32_t a0, uint32_t k);

using namespace subs;

static int g_fail = 0, g_checks = 0;
#define CHECK(c)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        g_checks++;                                                                                                    \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            g_fail++;                                                                                                  \
            if (g_fail <= 30)                                                                                          \
                printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                  \
        }                                                                                                              \
    } while (0)

// a buffer descriptor's range as the kernel sees it: a load outside [0, bytes) returns 0, a store there is discarded
struct Buf
{
    uint8_t *base;
    uint64_t bytes;
};
static uint32_t buf_load(const Buf &b, uint32_t off)
{
    uint32_t v = 0;
    if ((uint64_t)off + 4u <= b.bytes)
        memcpy(&v, b.base + off, 4);
    return v;
}
static void buf_store(const Buf &b, uint32_t off, uint32_t v)
{
    if ((uint64_t)off + 4u <= b.bytes)
        memcpy(b.base + off, &v, 4);
}

// the kernel, executed on the CPU with the IR's addressing (subs_blend_cs.ll): workgroup tg, thread tid, iteration it;
// every access goes through the GPU block's or the destination's descriptor range
static void run_kernel(const Buf &blk, const Buf &dst, uint32_t jobs_off, uint32_t njobs)
{
    for (uint32_t tg = 0; tg < njobs; tg++)
    {
        const uint32_t jp = jobs_off + tg * 32u;
        const uint32_t dst_off = buf_load(blk, jp), k = buf_load(blk, jp + 4u), col = buf_load(blk, jp + 8u);
        const uint32_t alpha = buf_load(blk, jp + 12u), flags = buf_load(blk, jp + 16u);
        for (uint32_t tid = 0; tid < 256; tid++)
            for (uint32_t it = 0; it < 16; it++)
            {
                const uint32_t t = it * 4096u + tid * 16u;
                if (flags & kJobHdr)
                {
                    const uint32_t a = buf_load(blk, alpha + it * 1024u + tid * 4u);
                    for (uint32_t c = 0; c < 4; c++)
                        buf_store(dst, dst_off + t + 4u * c,
                                  g6_blend_hdr(buf_load(dst, dst_off + t + 4u * c), buf_load(blk, col + t + 4u * c),
                                               a >> (8u * c), k));
                }
                else
                    for (uint32_t c = 0; c < 4; c++)
                        buf_store(dst, dst_off + t + 4u * c,
                                  g6_blend_sdr(buf_load(dst, dst_off + t + 4u * c), buf_load(blk, col + t + 4u * c), k));
            }
    }
}

static void fill_tile(std::mt19937 &rng, uint32_t *col, uint8_t *alpha, bool hdr)
{
    for (uint32_t i = 0; i < kTileTexels; i++)
    {
        const uint32_t r = rng();
        const uint32_t mode = r & 7u;
        uint32_t a = mode == 0 ? 0u : mode == 1 ? 255u : mode == 2 ? 1u : mode == 3 ? 128u : (rng() & 255u);
        if (hdr)
        {
            // premultiplied-like colour, but any value must blend the same
            col[i] = (mode == 4) ? 0xFFFFFFFFu : rng();
            alpha[i] = (uint8_t)a;
        }
        else
        {
            const uint32_t rgb = rng() & 0x00FFFFFFu;
            col[i] = mode == 0 ? 0u : mode == 5 ? 0xFFFFFFFFu : (a << 24) | rgb;
        }
    }
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::mt19937 rng(0x6b1e9du);

    // ---- 1. arithmetic ----
    {
        const uint32_t ks[] = {0, 1, 2, 37, 127, 128, 160, 200, 255, 256};
        std::vector<uint32_t> dst(kTileTexels), src(kTileTexels), layer(kTileTexels), ref(kTileTexels);
        std::vector<uint8_t> alpha(kTileTexels);
        uint64_t texels = 0, bad = 0;
        for (int hdr = 0; hdr < 2; hdr++)
            for (uint32_t k : ks)
                for (int rep = 0; rep < 6; rep++)
                {
                    for (uint32_t i = 0; i < kTileTexels; i++)
                        src[i] = rep == 0 ? 0u : rep == 1 ? 0xFFFFFFFFu : rng();
                    fill_tile(rng, layer.data(), alpha.data(), hdr != 0);
                    if (rep == 2) // every alpha value against every frame byte pattern
                        for (uint32_t i = 0; i < kTileTexels; i++)
                            alpha[i] = (uint8_t)i, layer[i] = hdr ? rng() : ((i & 255u) << 24) | (rng() & 0xFFFFFFu);
                    if (hdr)
                        blend_tile_hdr_scalar(ref.data(), src.data(), layer.data(), alpha.data(), k);
                    else
                        blend_tile_sdr_scalar(ref.data(), src.data(), layer.data(), k);
                    for (uint32_t i = 0; i < kTileTexels; i++)
                    {
                        const uint32_t g = hdr ? g6_blend_hdr(src[i], layer[i], alpha[i], k)
                                               : g6_blend_sdr(src[i], layer[i], k);
                        bad += g != ref[i];
                    }
                    texels += kTileTexels;
                }
        printf("arithmetic: %llu texels (SDR + HDR, 10 opacities, edge cases), %llu differences\n",
               (unsigned long long)texels, (unsigned long long)bad);
        CHECK(bad == 0 && texels > 0);
        uint64_t bad2 = 0;
        for (uint32_t a = 0; a < 256; a++)
            for (uint32_t k = 0; k <= 256; k++)
            {
                const uint32_t d = 0x89ABCDEFu ^ (a * 0x01010101u), s = (a << 24) | 0x00402010u;
                const uint32_t al = a, hs = 0x3FF003FFu ^ (k * 0x00100401u);
                // reference per texel, written out (blend_tile_* work on whole tiles)
                uint32_t want_s, want_h;
                {
                    uint32_t ss = s;
                    if (ss == 0u)
                        want_s = d;
                    else
                    {
                        if (k != 256u)
                        {
                            uint32_t t = 0;
                            for (uint32_t sh = 0; sh < 32u; sh += 8u)
                                t |= ((((ss >> sh) & 0xFFu) * k) >> 8) << sh;
                            ss = t;
                        }
                        const uint32_t aa = ss >> 24, ia = 256u - aa - (aa >> 7);
                        want_s = 0;
                        for (uint32_t sh = 0; sh < 32u; sh += 8u)
                        {
                            const uint32_t c = ((((d >> sh) & 0xFFu) * ia) >> 8) + ((ss >> sh) & 0xFFu);
                            want_s |= (c > 255u ? 255u : c) << sh;
                        }
                    }
                }
                {
                    uint32_t aa = al;
                    if (aa == 0u)
                        want_h = d;
                    else
                    {
                        if (k != 256u)
                            aa = (aa * k) >> 8;
                        const uint32_t ia = 256u - aa - (aa >> 7);
                        want_h = d & 0xC0000000u;
                        for (uint32_t sh = 0; sh < 30u; sh += 10u)
                        {
                            uint32_t sc = (hs >> sh) & 0x3FFu;
                            if (k != 256u)
                                sc = (sc * k) >> 8;
                            const uint32_t c = ((((d >> sh) & 0x3FFu) * ia) >> 8) + sc;
                            want_h |= (c > 1023u ? 1023u : c) << sh;
                        }
                    }
                }
                bad2 += g6_blend_sdr(d, s, k) != want_s;
                bad2 += g6_blend_hdr(d, hs, al | 0xABCD00u, k) != want_h; // bits above the alpha byte are ignored
            }
        printf("arithmetic: every alpha x opacity 0..256, SDR and HDR: %llu differences\n", (unsigned long long)bad2);
        CHECK(bad2 == 0);
    }

    // ---- 2. jobs in the real block layout, executed with the kernel's indexing ----
    {
        const uint64_t bytes = GTAVI_GPU_BYTES(GTAVI_GPU_TILES_0);
        uint8_t *block = (uint8_t *)_aligned_malloc((size_t)bytes, 0x10000);
        const uint32_t grid_w = 30, grid_h = 17; // the 3840 x 2176 64KB_R_X display buffer
        const size_t disp_bytes = (size_t)grid_w * grid_h * kTileBytes;
        uint8_t *display = (uint8_t *)_aligned_malloc(disp_bytes, 0x10000);
        uint32_t *expect = (uint32_t *)_aligned_malloc(disp_bytes, 64);
        GpuBlock b;
        const uint32_t zone_tiles[2] = {64, 60};
        CHECK(gpu_block_init(b, block, bytes, zone_tiles, gtavi_blend_isa, GTAVI_BLEND_ISA_WORDS));
        CHECK(b.tiles == GTAVI_GPU_TILES_0 && b.cap[0] + b.cap[1] <= b.tiles);
        CHECK(memcmp(b.code, gtavi_blend_isa, GTAVI_BLEND_ISA_WORDS * 4) == 0 && *b.fence == 0 && *b.label == 0);
        for (int s = 0; s < 2; s++)
            for (int z = 0; z < 2; z++)
            {
                const TileLayer &L = b.layer[s][z];
                CHECK((uint8_t *)L.col >= block + GTAVI_GPU_CTRL_BYTES && (uint8_t *)L.tile_pos + 2u * L.capacity <=
                                                                              block + bytes);
            }
        CHECK((uint8_t *)b.layer[0][1].tile_pos + 2u * b.layer[0][1].capacity <= (uint8_t *)b.layer[1][0].col);
        uint64_t bad = 0;
        uint32_t total_jobs = 0;
        for (int hdr = 0; hdr < 2; hdr++)
            for (int s = 0; s < 2; s++)
            {
                for (size_t i = 0; i < disp_bytes / 4; i++)
                    ((uint32_t *)display)[i] = rng();
                TileLayer *L = b.layer[s];
                for (int z = 0; z < 2; z++)
                {
                    L[z].reset(hdr != 0, grid_w, grid_h);
                    L[z].opacity_q8 = z ? 256 : (uint16_t)(hdr ? 160 : 200);
                    // distinct tiles: left zone in the lower left, right zone in the upper right
                    const uint32_t n = z ? b.cap[1] : b.cap[0];
                    for (uint32_t i = 0; i < n; i++)
                    {
                        const uint32_t tx = z ? 29u - (i % 8u) : i % 8u, ty = z ? i / 8u : 16u - i / 8u;
                        L[z].tile_pos[i] = (uint16_t)((ty << 8) | tx);
                        fill_tile(rng, L[z].tile_col(i), L[z].tile_alpha(i), hdr != 0);
                    }
                    L[z].count = (uint16_t)n;
                }
                memcpy(expect, display, disp_bytes);
                blend_layer(expect, L[0], false);
                blend_layer(expect, L[1], false);
                JobStats js;
                const uint32_t nj = gpu_build_jobs(L[0], L[1], grid_w, grid_h, block, bytes, b.jobs[s], kMaxJobs, &js);
                CHECK(nj == L[0].count + L[1].count && js.duplicate == 0 && js.outside == 0);
                run_kernel({block, bytes}, {display, disp_bytes},
                           (uint32_t)(kGpuJobsOff + (uint64_t)s * kGpuJobsStride), nj);
                for (size_t i = 0; i < disp_bytes / 4; i++)
                    bad += ((uint32_t *)display)[i] != expect[i];
                total_jobs += nj;
            }
        // a duplicate tile keeps the left zone's job; an out-of-grid tile and an opacity-0 layer add nothing
        {
            TileLayer *L = b.layer[0];
            L[0].reset(false, grid_w, grid_h), L[1].reset(false, grid_w, grid_h);
            L[0].tile_pos[0] = (5 << 8) | 7, L[0].count = 1;
            L[1].tile_pos[0] = (5 << 8) | 7, L[1].tile_pos[1] = (20 << 8) | 7, L[1].tile_pos[2] = (1 << 8) | 2;
            L[1].count = 3;
            JobStats js;
            const uint32_t nj = gpu_build_jobs(L[0], L[1], grid_w, grid_h, block, bytes, b.jobs[0], kMaxJobs, &js);
            CHECK(nj == 2 && js.duplicate == 1 && js.outside == 1 && b.jobs[0][0].dst_off == (5u * 30u + 7u) * 65536u);
            CHECK(b.jobs[0][0].col_off == (uint32_t)((uint8_t *)L[0].tile_col(0) - block) && b.jobs[0][0].alpha_off == 0);
            // tile storage outside the block's range is refused
            CHECK(gpu_build_jobs(L[0], L[1], grid_w, grid_h, block + 0x10000, 0x1000, b.jobs[0], kMaxJobs, &js) == 0 &&
                  js.outside == 4);
            L[1].opacity_q8 = 0;
            CHECK(gpu_build_jobs(L[0], L[1], grid_w, grid_h, block, bytes, b.jobs[0], kMaxJobs, &js) == 1);
        }
        CHECK(disp_bytes == kGpuDisplayBytes);
        // a job whose destination lies beyond the display buffer writes nothing (the descriptor's range)
        {
            memcpy(expect, display, disp_bytes);
            GpuJob *j = b.jobs[1];
            memset(j, 0, sizeof(GpuJob));
            j->dst_off = kGpuDisplayBytes, j->k = 256, j->col_off = (uint32_t)((uint8_t *)b.layer[1][0].col - block);
            run_kernel({block, bytes}, {display, disp_bytes}, (uint32_t)(kGpuJobsOff + kGpuJobsStride), 1);
            CHECK(memcmp(expect, display, disp_bytes) == 0);
        }
        printf("jobs: %u jobs over 4 sets (SDR + HDR, opacity 200/160 and 256), kernel indexing vs blend_layer: %llu"
               " texel differences\n",
               total_jobs, (unsigned long long)bad);
        CHECK(bad == 0 && total_jobs > 0);
        // smaller blocks: the adaptive budgets
        for (uint32_t n : {GTAVI_GPU_TILES_1, GTAVI_GPU_TILES_2})
        {
            GpuBlock c;
            CHECK(gpu_block_init(c, block, GTAVI_GPU_BYTES(n), zone_tiles, gtavi_blend_isa, GTAVI_BLEND_ISA_WORDS) &&
                  c.tiles == n && c.cap[0] + c.cap[1] <= n);
            CHECK((uint8_t *)c.layer[1][1].tile_pos + 2u * c.layer[1][1].capacity <= block + GTAVI_GPU_BYTES(n));
            printf("  block %u tiles: %llu bytes, zones %u + %u\n", n, (unsigned long long)GTAVI_GPU_BYTES(n), c.cap[0],
                   c.cap[1]);
        }
        // every zone split, including one zone without tiles, keeps both layers' storage inside the block
        uint32_t split_cases = 0, split_bad = 0;
        for (uint32_t n : {GTAVI_GPU_TILES_0, GTAVI_GPU_TILES_1, GTAVI_GPU_TILES_2})
        {
            const uint32_t cases[][2] = {{0, 0},     {0, n},      {n, 0},   {56, 0},           {0, 56}, {200, 0},
                                         {0, 200},   {n - 1, 1},  {1, n},   {n / 2, n - n / 2}, {80, 60}, {64, 60},
                                         {n, n},     {1, 0},      {0, 1},   {n + 1, 0}};
            for (const auto &zt : cases)
            {
                GpuBlock c;
                split_cases++;
                const bool ok = gpu_block_init(c, block, GTAVI_GPU_BYTES(n), zt, gtavi_blend_isa, GTAVI_BLEND_ISA_WORDS);
                if (!ok || c.cap[0] + c.cap[1] > n || c.cap[0] > zt[0] || c.cap[1] > zt[1] ||
                    (uint8_t *)c.layer[1][1].tile_pos + 2u * c.layer[1][1].capacity > block + GTAVI_GPU_BYTES(n) ||
                    (zt[0] && zt[1] && (!c.cap[0] || !c.cap[1])))
                {
                    split_bad++;
                    printf("  split FAIL: %u tiles, zones %u + %u -> %u + %u (init %d)\n", n, zt[0], zt[1], c.cap[0],
                           c.cap[1], ok ? 1 : 0);
                }
            }
        }
        printf("  zone splits: %u cases over 110 / 72 / 48 tiles, %u failures\n", split_cases, split_bad);
        CHECK(split_bad == 0);
        GpuBlock c;
        const uint32_t only_left[2] = {56, 0};
        CHECK(gpu_block_init(c, block, GTAVI_GPU_BYTES(GTAVI_GPU_TILES_2), only_left, gtavi_blend_isa,
                             GTAVI_BLEND_ISA_WORDS) &&
              c.cap[0] == 47 && c.cap[1] == 0);
        CHECK(!gpu_block_init(c, block, GTAVI_GPU_BYTES(GTAVI_GPU_TILES_2) - 0x10000, zone_tiles, gtavi_blend_isa,
                              GTAVI_BLEND_ISA_WORDS));
        CHECK(!gpu_block_init(c, block + 0x100, bytes - 0x10000, zone_tiles, gtavi_blend_isa, GTAVI_BLEND_ISA_WORDS));

        // ---- 3. PM4 ----
        Pm4Args a;
        a.code = (uint64_t)(uintptr_t)b.code, a.block = (uint64_t)(uintptr_t)block, a.block_bytes = (uint32_t)bytes;
        a.jobs_off = (uint32_t)(kGpuJobsOff + kGpuJobsStride), a.dst = 0x0000001055c20000ull;
        a.dst_bytes = kGpuDisplayBytes, a.fence = (uint64_t)(uintptr_t)b.fence, a.njobs = 37, a.value = 0x1234;
        a.rsrc1 = GTAVI_BLEND_RSRC1, a.rsrc2 = gpu_kernel_rsrc2(GTAVI_BLEND_RSRC2_LLVM), a.rsrc3 = GTAVI_BLEND_RSRC3;
        // the mode bits every shader proven on this console uses (ps5vk golden/c0, the ps5vk pipelines in this game)
        CHECK((GTAVI_BLEND_RSRC1 & ~0x3Fu) == 0x602C0000u && (GTAVI_BLEND_RSRC1 & 0x3Fu) != 0);
        // the code ends in s_endpgm followed by the s_code_end padding
        CHECK(GTAVI_BLEND_ISA_WORDS * 4u >= GTAVI_BLEND_CODE_BYTES + 192u &&
              gtavi_blend_isa[GTAVI_BLEND_CODE_BYTES / 4u - 1u] == 0xbf810000u &&
              gtavi_blend_isa[GTAVI_BLEND_ISA_WORDS - 1u] == 0xbf9f0000u &&
              gtavi_blend_isa[GTAVI_BLEND_CODE_BYTES / 4u] == 0xbf9f0000u);
        uint32_t want_blk[4], want_dst[4];
        CHECK(gpu_buffer_desc(a.block, a.block_bytes, want_blk) && gpu_buffer_desc(a.dst, a.dst_bytes, want_dst));
        CHECK(want_dst[0] == 0x55c20000u && want_dst[1] == 0x10u && want_dst[2] == 0x01FE0000u &&
              want_dst[3] == 0x31016facu && !gpu_buffer_desc(0, 16, want_dst) &&
              !gpu_buffer_desc(1ull << 48, 16, want_dst) && !gpu_buffer_desc(0x10000, 0, want_dst));
        CHECK(gpu_buffer_desc(a.dst, a.dst_bytes, want_dst));
        uint32_t w[kPm4MaxWords];
        const uint32_t n = gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, a);
        uint32_t packets = 0;
        CHECK(n > 0 && n <= kPm4MaxWords && pm4_well_formed(w, n, &packets));
        // CS_PARTIAL_FLUSH, the barrier (ps5vk_encode_gpu_barrier with the wait on the ME)
        CHECK(w[0] == 0xc0004600u && w[1] == 0x407u);
        CHECK(w[2] == 0xc0064900u && w[3] == 0x0000c52du && w[4] == 0x20000000u && w[5] == (uint32_t)a.fence &&
              w[6] == (uint32_t)(a.fence >> 32) && w[7] == 0x1234u && w[8] == 0 && w[9] == 0);
        CHECK(w[10] == 0xc0079300u && w[11] == 0x06000015u && w[12] == (uint32_t)a.fence && w[14] == 0x1234u &&
              w[16] == 0xffffffffu && w[17] == 0xffffffffu && w[18] == 0x40u);
        // the SH registers the kernel depends on
        bool pgm = false, user = false, thr = false, rs = false, disp = false;
        for (uint32_t i = 0; i < n;)
        {
            const uint32_t h = w[i], cnt = (h >> 16) & 0x3FFFu, op = (h >> 8) & 0xFFu;
            if (op == 0x76u)
            {
                const uint32_t reg = w[i + 1];
                if (reg == 0x20Cu)
                    pgm = w[i + 2] == (uint32_t)(a.code >> 8) && w[i + 3] == (uint32_t)(a.code >> 40);
                if (reg == 0x207u)
                    thr = w[i + 2] == 256u && w[i + 3] == 1u && w[i + 4] == 1u;
                if (reg == 0x212u)
                    rs = w[i + 2] == GTAVI_BLEND_RSRC1 && ((w[i + 3] >> 1) & 0x1Fu) == 12u && (w[i + 3] & 0x80u) &&
                         !(w[i + 3] & 1u) && ((w[i + 3] >> 11) & 3u) == 0u;
                if (reg == 0x240u)
                    user = cnt == 12u && w[i + 2] == 0u && w[i + 3] == 0u &&
                           memcmp(&w[i + 4], want_blk, 16) == 0 && memcmp(&w[i + 8], want_dst, 16) == 0 &&
                           w[i + 12] == a.jobs_off && w[i + 13] == 37u;
            }
            if (op == 0x15u)
                disp = h == 0xc0031500u && w[i + 1] == 37u && w[i + 2] == 1u && w[i + 3] == 1u && w[i + 4] == 0x8041u;
            i += cnt + 2u;
        }
        CHECK(pgm && user && thr && rs && disp);
        CHECK(w[n - 2] == 0xc0004600u && w[n - 1] == 0x407u);
        const uint32_t nb = gpu_build_pm4(w, kPm4MaxWords, PM4_BARRIER_ONLY, a);
        CHECK(nb == 19 && pm4_well_formed(w, nb));
        printf("pm4: blend %u words in %u packets, barrier-only %u words\n", n, packets, nb);
        Pm4Args bad_a = a;
        bad_a.njobs = 0;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        bad_a = a, bad_a.code |= 0x10;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        bad_a = a, bad_a.dst |= 0x100;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        bad_a = a, bad_a.njobs = kMaxJobs + 1;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        bad_a = a, bad_a.jobs_off |= 4;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        bad_a = a, bad_a.block_bytes = a.jobs_off + 36u * 32u;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        bad_a = a, bad_a.dst_bytes = kGpuDisplayBytes - 4u;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        bad_a = a, bad_a.block = 0;
        CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, bad_a) == 0);
        CHECK(gpu_build_pm4(w, n - 1, PM4_BLEND, a) == 0);

        // ---- 3b. the self-test (bring-up stage 2) ----
        {
            std::vector<uint32_t> scratch(kTileTexels);
            SelfTest r;
            gpu_selftest_prepare(b);
            Pm4Args t = a;
            t.dst = (uint64_t)(uintptr_t)(block + kGpuTestDstOff), t.dst_bytes = kGpuTestDstBytes;
            t.jobs_off = (uint32_t)kGpuTestJobsOff, t.njobs = kGpuTestJobs;
            CHECK(gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, t) == n);
            const GpuJob *tj = (const GpuJob *)(block + kGpuTestJobsOff);
            CHECK(tj[0].k == kGpuTestKSdr && !(tj[0].flags & kJobHdr) && tj[1].k == kGpuTestKHdr &&
                  (tj[1].flags & kJobHdr) && tj[1].dst_off == kTileBytes);
            // the dispatch did not run: the tiles hold the patterns, and most texels differ from the blend
            CHECK(!gpu_selftest_verify(b, scratch.data(), r) && r.texels == 2u * kTileTexels);
            const uint32_t changed_sdr = r.sdr_bad, changed_hdr = r.hdr_bad;
            CHECK(changed_sdr > 10000u && changed_hdr > 10000u);
            const Buf tblk = {block, bytes}, tdst = {block + kGpuTestDstOff, kGpuTestDstBytes};
            run_kernel(tblk, tdst, (uint32_t)kGpuTestJobsOff, kGpuTestJobs);
            const bool pass = gpu_selftest_verify(b, scratch.data(), r);
            CHECK(pass && r.sdr_bad == 0 && r.hdr_bad == 0 && r.first_bad == UINT32_MAX);
            // one wrong texel in the HDR tile is found and located
            gpu_selftest_prepare(b);
            run_kernel(tblk, tdst, (uint32_t)kGpuTestJobsOff, kGpuTestJobs);
            ((uint32_t *)(block + kGpuTestDstOff))[kTileTexels + 77u] ^= 0x400u;
            CHECK(!gpu_selftest_verify(b, scratch.data(), r) && r.sdr_bad == 0 && r.hdr_bad == 1 &&
                  r.first_bad == kTileTexels + 77u);
            // the self-test area lies inside the control area, clear of the code, fence, label and job tables
            CHECK(kGpuTestJobsOff >= kGpuJobsOff + 2u * kGpuJobsStride && kGpuTestAlphaOff + kTileTexels <= kGpuTestDstOff &&
                  kGpuTestColOff + kTileBytes <= GTAVI_GPU_CTRL_BYTES && GTAVI_BLEND_ISA_WORDS * 4u <= kGpuFenceOff);
            printf("self-test: %u texels, %u SDR and %u HDR changed by the blend, kernel emulation %s\n", r.texels,
                   changed_sdr, changed_hdr, pass ? "verified" : "MISMATCH");
        }
        const uint32_t one_nop[1] = {0xffff1000u};
        CHECK(pm4_well_formed(one_nop, 1));
        _aligned_free(block), _aligned_free(display), _aligned_free(expect);
    }

    // ---- 4. zone areas against the tile grid ----
    {
        SubsConfig cfg;
        subs_config_defaults(&cfg);
        uint32_t worst = 0, shared = 0;
        for (int variant = 0; variant < 3; variant++)
        {
            SubsConfig c = cfg;
            if (variant == 1)
                c.police_lines = SUBS_POLICE_LINES_MAX;
            if (variant == 2) // the largest text the configuration accepts
                c.police_lines = SUBS_POLICE_LINES_MAX, c.font_px = 96, c.hud_font_px = 72, c.secondary_pct = 100;
            ZoneRect l, r;
            zone_areas(c, 3840, 2160, l, r, nullptr);
            const TileRect tl = gpu_zone_tiles(l, 30, 17), tr = gpu_zone_tiles(r, 30, 17);
            const bool overlap = tl.count() && tr.count() && tl.x0 < tr.x1 && tr.x0 < tl.x1 && tl.y0 < tr.y1 &&
                                 tr.y0 < tl.y1;
            shared += overlap;
            const uint32_t zt[2] = {tl.count(), tr.count()};
            uint32_t cap[2];
            gpu_split_tiles(GTAVI_GPU_TILES_0, zt, cap);
            worst = zt[0] + zt[1] > worst ? zt[0] + zt[1] : worst;
            printf("zones %d: left tiles [%u,%u)x[%u,%u) = %u, right [%u,%u)x[%u,%u) = %u; 110-tile split %u + %u%s\n",
                   variant, tl.x0, tl.x1, tl.y0, tl.y1, tl.count(), tr.x0, tr.x1, tr.y0, tr.y1, tr.count(), cap[0],
                   cap[1], overlap ? " OVERLAP" : "");
        }
        CHECK(shared == 0);
        uint32_t cap[2];
        const uint32_t zt[2] = {80, 60};
        gpu_split_tiles(48, zt, cap);
        CHECK(cap[0] + cap[1] <= 48 && cap[0] <= 80 && cap[1] <= 60 && cap[0] > 0 && cap[1] > 0);
        const uint32_t zt2[2] = {0, 60};
        gpu_split_tiles(48, zt2, cap);
        CHECK(cap[0] == 0 && cap[1] == 47); // the empty zone's one-tile layer storage is kept inside the block
        (void)worst;
    }

    // ---- 5. BlendSets under concurrency ----
    {
        alignas(64) static volatile uint32_t label = 0;
        BlendSets sets;
        sets.init(&label);
        std::atomic<int> writing[2] = {0, 0};
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> violations{0}, flips{0}, blends{0}, publishes{0}, gpu_done{0};
        std::mutex qm;
        std::deque<std::pair<int, uint32_t>> queue; // (set, value) submitted to the "GPU"
        std::thread gpu([&] {
            std::mt19937 r(5);
            while (!stop.load() || !queue.empty())
            {
                std::pair<int, uint32_t> item{-1, 0};
                {
                    std::lock_guard<std::mutex> g(qm);
                    if (!queue.empty())
                        item = queue.front(), queue.pop_front();
                }
                if (item.first < 0)
                {
                    std::this_thread::yield();
                    continue;
                }
                // the GPU reads the set for a while, then writes the label
                for (int i = 0; i < (int)(r() % 200); i++)
                    if (writing[item.first].load())
                        violations++;
                label = item.second;
                gpu_done++;
            }
        });
        std::thread hook([&] {
            uint32_t value = 0;
            while (!stop.load())
            {
                flips++;
                int s;
                uint32_t nj;
                bool hdr;
                if (sets.begin(s, nj, hdr))
                {
                    if (writing[s].load())
                        violations++;
                    value++;
                    {
                        std::lock_guard<std::mutex> g(qm);
                        queue.emplace_back(s, value);
                    }
                    if (writing[s].load())
                        violations++;
                    sets.end(s, value, true);
                    blends++;
                }
                std::this_thread::yield();
            }
        });
        const auto t0 = std::chrono::steady_clock::now();
        uint32_t gen = 0;
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(400))
        {
            int w;
            if (!sets.back_ready(w))
            {
                std::this_thread::yield();
                continue;
            }
            writing[w] = 1;
            for (int i = 0; i < 50; i++)
                std::atomic_signal_fence(std::memory_order_seq_cst);
            writing[w] = 0;
            sets.publish(w, (++gen % 7) ? 5u : 0u, false);
            publishes++;
        }
        stop = true;
        hook.join();
        gpu.join();
        printf("sets: %llu flips, %llu blends, %llu publishes, %llu GPU completions, %llu violations\n",
               (unsigned long long)flips.load(), (unsigned long long)blends.load(),
               (unsigned long long)publishes.load(), (unsigned long long)gpu_done.load(),
               (unsigned long long)violations.load());
        CHECK(violations == 0 && blends > 100 && publishes > 100);
        // a set that a flip used stays unavailable until the label passes its value
        alignas(64) static volatile uint32_t lab2 = 0;
        BlendSets t;
        t.init(&lab2);
        int w;
        CHECK(t.back_ready(w) && w == 0);
        t.publish(0, 3, true);
        int s;
        uint32_t nj;
        bool hdr;
        CHECK(t.begin(s, nj, hdr) && s == 0 && nj == 3 && hdr);
        t.end(s, 10, true);
        CHECK(t.back_ready(w) && w == 1);
        t.publish(1, 2, false);
        CHECK(!t.back_ready(w) && w == 0); // flip 10 still in flight
        lab2 = 9;
        CHECK(!t.back_ready(w));
        lab2 = 10;
        CHECK(t.back_ready(w) && w == 0);
        t.publish(0, 0, false); // nothing to blend
        CHECK(!t.begin(s, nj, hdr) && t.front() == -1);
    }

    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
