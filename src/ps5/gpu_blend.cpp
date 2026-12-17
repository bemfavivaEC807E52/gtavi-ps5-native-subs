// gpu_blend.cpp - see gpu_blend.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu_blend.h"

#include <string.h>

#include <emmintrin.h>

#include "gtavi_handoff.h"

namespace subs
{

namespace
{

// ps5vk_compute.c / ps5vk_private.h: every word below is one the console has run
constexpr uint32_t kRegStart = 0xb810u;      // COMPUTE_START_X/Y/Z
constexpr uint32_t kRegThreads = 0xb81cu;    // COMPUTE_NUM_THREAD_X/Y/Z
constexpr uint32_t kRegProgram = 0xb830u;    // COMPUTE_PGM_LO/HI
constexpr uint32_t kRegResources = 0xb848u;  // COMPUTE_PGM_RSRC1/2
constexpr uint32_t kRegLimits = 0xb854u;     // COMPUTE_RESOURCE_LIMITS
constexpr uint32_t kRegResource3 = 0xb8a0u;  // COMPUTE_PGM_RSRC3
constexpr uint32_t kRegUserData = 0xb900u;   // COMPUTE_USER_DATA_0..
constexpr uint32_t kRegDest = 0xb858u;       // COMPUTE_STATIC_THREAD_MGMT_SE0/1
constexpr uint32_t kRegNoDest = 0xb864u;     // ..._SE2/3
constexpr uint32_t kRegAccum = 0xb890u;      // COMPUTE_USER_ACCUM_0..3
constexpr uint32_t kDispatchHeader = 0xc0031500u;
constexpr uint32_t kDispatchInitiator = 0x8041u; // COMPUTE_SHADER_EN | ORDER_MODE | CS_W32_EN
constexpr uint32_t kEventWriteHeader = 0xc0004600u;
constexpr uint32_t kCsPartialFlush = 0x00000407u;
constexpr uint32_t kReleaseHeader = 0xc0064900u;
constexpr uint32_t kReleaseEvent = 0x0000c52du; // event 45, index 5, GLV_INV | GL1_INV
constexpr uint32_t kReleaseData = 0x20000000u;  // DATA_SEL 32-bit value to memory
constexpr uint32_t kWaitHeader = 0xc0079300u;
constexpr uint32_t kWaitGequalMe = 0x06000115u & ~0x100u; // memory, GEQUAL, cache bypass, the ME (not the PFP)
constexpr uint32_t kWaitPoll = 0x40u;
constexpr uint32_t kThreads = 256u;
constexpr uint32_t kUserSgprs = kKernelUserSgprs;

constexpr bool addr48(uint64_t a)
{
    return a && !(a >> 48);
}

// the self-test patterns: a fixed mix of transparent, opaque, edge and arbitrary texels
uint32_t mix32(uint32_t x)
{
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}
uint32_t test_dst(uint32_t i, bool hdr)
{
    const uint32_t h = mix32(i * 2u + (hdr ? 0x9e3779b9u : 0x85ebca6bu));
    return (i % 61u == 0u) ? 0u : (i % 67u == 0u) ? 0xFFFFFFFFu : h;
}
uint32_t test_col(uint32_t i)
{
    const uint32_t h = mix32(i + 0x27d4eb2fu);
    switch (i % 8u)
    {
    case 0: return 0u;                    // transparent
    case 1: return 0xFFFFFFFFu;           // opaque white
    case 2: return h;                     // arbitrary bits
    default: {                            // premultiplied RGBA8 / any 10:10:10
        const uint32_t a = h >> 24;
        const uint32_t r = ((h & 0xFFu) * a) / 255u, g = (((h >> 8) & 0xFFu) * a) / 255u,
                       b = (((h >> 16) & 0xFFu) * a) / 255u;
        return (a << 24) | (b << 16) | (g << 8) | r;
    }
    }
}
uint8_t test_alpha(uint32_t i)
{
    const uint32_t h = mix32(i + 0x165667b1u) & 0xFFu;
    return (uint8_t)((i % 5u == 0u) ? 0u : (i % 11u == 0u) ? 255u : h);
}

uint32_t *sh_regs(uint32_t *at, uint32_t reg, const uint32_t *values, uint32_t count)
{
    at[0] = 0xc0007600u | (count << 16);
    at[1] = (reg - 0xb000u) / 4u;
    memcpy(at + 2, values, count * sizeof(uint32_t));
    return at + 2 + count;
}

uint32_t *barrier(uint32_t *at, uint64_t fence, uint32_t value)
{
    const uint32_t lo = (uint32_t)fence, hi = (uint32_t)(fence >> 32);
    const uint32_t w[17] = {kReleaseHeader, kReleaseEvent, kReleaseData, lo, hi, value, 0, 0,
                            kWaitHeader,    kWaitGequalMe, lo,           hi, value, 0, UINT32_MAX, UINT32_MAX,
                            kWaitPoll};
    memcpy(at, w, sizeof(w));
    return at + 17;
}

} // namespace

uint32_t gpu_tiles_for(uint64_t bytes)
{
    const uint32_t tries[3] = {GTAVI_GPU_TILES_0, GTAVI_GPU_TILES_1, GTAVI_GPU_TILES_2};
    for (uint32_t n : tries)
        if (bytes >= GTAVI_GPU_BYTES(n))
            return n;
    return 0;
}

TileRect gpu_zone_tiles(const ZoneRect &r, uint32_t grid_w, uint32_t grid_h)
{
    TileRect t = {0, 0, 0, 0};
    if (!(r.x1 > r.x0) || !(r.y1 > r.y0) || r.x1 <= 0.f || r.y1 <= 0.f)
        return t;
    const auto lo = [](float v, uint32_t n) { // floor(v / 128), clamped
        const uint32_t c = v <= 0.f ? 0u : (uint32_t)(v / (float)kTileDim);
        return c < n ? c : n;
    };
    const auto hi = [](float v, uint32_t n) { // ceil(v / 128), clamped
        const float q = v / (float)kTileDim;
        uint32_t c = (uint32_t)q;
        c += (float)c < q ? 1u : 0u;
        return c < n ? c : n;
    };
    t.x0 = lo(r.x0, grid_w), t.x1 = hi(r.x1, grid_w), t.y0 = lo(r.y0, grid_h), t.y1 = hi(r.y1, grid_h);
    if (t.x1 <= t.x0 || t.y1 <= t.y0)
        t = {0, 0, 0, 0};
    return t;
}

void gpu_split_tiles(uint32_t tiles, const uint32_t zone_tiles[2], uint32_t cap[2])
{
    const uint64_t want = (uint64_t)zone_tiles[0] + zone_tiles[1];
    if (want <= tiles)
        cap[0] = zone_tiles[0], cap[1] = zone_tiles[1]; // both areas fit; the rest of the block stays unused
    else
    {
        cap[0] = (uint32_t)((uint64_t)tiles * zone_tiles[0] / want);
        cap[1] = tiles - cap[0] < zone_tiles[1] ? tiles - cap[0] : zone_tiles[1];
        // a zone that can show anything keeps at least one tile when the other leaves room
        if (zone_tiles[0] && !cap[0] && cap[1])
            cap[0] = 1, cap[1]--;
    }
    // gpu_block_init gives an empty zone's layer storage for one tile: both layers' storage must fit the block
    while ((cap[0] ? cap[0] : 1u) + (cap[1] ? cap[1] : 1u) > tiles && (cap[0] || cap[1]))
    {
        if (cap[0] >= cap[1])
            cap[0]--;
        else
            cap[1]--;
    }
}

bool gpu_block_init(GpuBlock &b, void *base, uint64_t bytes, const uint32_t zone_tiles[2], const uint32_t *isa,
                    uint32_t isa_words)
{
    b = GpuBlock{};
    const uint32_t n = gpu_tiles_for(bytes);
    if (!base || ((uintptr_t)base & 0xFFFFu) || !n || !isa || !isa_words || isa_words * 4ull > kGpuCodeMax)
        return false;
    b.base = (uint8_t *)base, b.bytes = bytes, b.tiles = n;
    gpu_split_tiles(n, zone_tiles, b.cap);
    memset(b.base, 0, GTAVI_GPU_CTRL_BYTES);
    b.code = (uint32_t *)(b.base + kGpuCodeOff);
    memcpy(b.code, isa, isa_words * 4ull);
    b.code_words = isa_words;
    b.fence = (volatile uint32_t *)(b.base + kGpuFenceOff);
    b.label = (volatile uint32_t *)(b.base + kGpuLabelOff);
    for (int s = 0; s < 2; s++)
    {
        b.jobs[s] = (GpuJob *)(b.base + kGpuJobsOff + (uint64_t)s * kGpuJobsStride);
        uint8_t *set = b.base + GTAVI_GPU_CTRL_BYTES + (uint64_t)s * GTAVI_GPU_SET_BYTES(n);
        const uint8_t *const end = set + GTAVI_GPU_SET_BYTES(n);
        for (int z = 0; z < 2; z++)
        {
            const uint32_t cap = b.cap[z] ? b.cap[z] : 1u; // a layer always has storage (count stays 0)
            const size_t lb = layer_bytes(cap);
            if (set + lb > end || !layer_init(b.layer[s][z], set, lb, cap, (uint8_t)z))
                return false;
            set += lb;
        }
    }
    cpu_flush(b.base, GTAVI_GPU_CTRL_BYTES);
    return true;
}

uint32_t gpu_build_jobs(const TileLayer &left, const TileLayer &right, uint32_t grid_w, uint32_t grid_h,
                        const uint8_t *block, uint64_t block_bytes, GpuJob *out, uint32_t max, JobStats *stats)
{
    JobStats st;
    if (!out || !block || block_bytes > 0xFFFFFFFFu || (uint64_t)grid_w * grid_h > 0xFFFFu) // offsets are 32 bits
        return 0;
    const auto offset_of = [&](const void *p, uint32_t bytes, uint32_t &off) {
        const uintptr_t a = (uintptr_t)p, b = (uintptr_t)block;
        if (!p || a < b || a - b > block_bytes || block_bytes - (a - b) < bytes)
            return false;
        off = (uint32_t)(a - b);
        return true;
    };
    uint32_t seen[(0xFFFFu + 31u) / 32u];
    memset(seen, 0, sizeof(seen));
    uint32_t n = 0;
    const TileLayer *layers[2] = {&left, &right};
    for (const TileLayer *L : layers)
    {
        const uint32_t k = L->opacity_q8 > 256u ? 256u : L->opacity_q8;
        if (k == 0u || (L->hdr && !L->alpha))
            continue;
        for (uint32_t i = 0; i < L->count; i++)
        {
            const uint32_t tx = L->tx(i), ty = L->ty(i);
            if (tx >= grid_w || ty >= grid_h || tx >= L->grid_w || ty >= L->grid_h || L->grid_w != grid_w)
            {
                st.outside++;
                continue;
            }
            const uint32_t t = ty * grid_w + tx;
            if (seen[t >> 5] & (1u << (t & 31u)))
            {
                st.duplicate++;
                continue;
            }
            uint32_t col_off = 0, alpha_off = 0;
            if (n >= max || !offset_of(L->tile_col(i), kTileBytes, col_off) ||
                (L->hdr && !offset_of(L->tile_alpha(i), kTileTexels, alpha_off)))
            {
                st.outside++;
                continue;
            }
            seen[t >> 5] |= 1u << (t & 31u);
            GpuJob &j = out[n++];
            j.dst_off = t * kTileBytes;
            j.k = k;
            j.col_off = col_off;
            j.alpha_off = alpha_off;
            j.flags = L->hdr ? kJobHdr : 0u;
            j.reserved[0] = j.reserved[1] = j.reserved[2] = 0;
        }
    }
    st.jobs = n;
    if (stats)
        *stats = st;
    return n;
}

bool gpu_buffer_desc(uint64_t address, uint32_t bytes, uint32_t d[4])
{
    if (!addr48(address) || !bytes)
        return false;
    d[0] = (uint32_t)address;
    d[1] = (uint32_t)(address >> 32) & 0xFFFFu; // BASE_ADDRESS_HI; STRIDE 0, no swizzle
    d[2] = bytes;                               // NUM_RECORDS: bytes (stride 0, raw)
    d[3] = kBufferDescWord3;
    return true;
}

void gpu_selftest_prepare(GpuBlock &b)
{
    if (!b.base)
        return;
    uint32_t *const dst = (uint32_t *)(b.base + kGpuTestDstOff);
    uint32_t *const col = (uint32_t *)(b.base + kGpuTestColOff);
    uint8_t *const alpha = b.base + kGpuTestAlphaOff;
    for (uint32_t i = 0; i < kTileTexels; i++)
    {
        dst[i] = test_dst(i, false);
        dst[kTileTexels + i] = test_dst(i, true);
        col[i] = test_col(i);
        alpha[i] = test_alpha(i);
    }
    GpuJob *const j = (GpuJob *)(b.base + kGpuTestJobsOff);
    memset(j, 0, kGpuTestJobs * sizeof(GpuJob));
    j[0].dst_off = 0, j[0].k = kGpuTestKSdr, j[0].col_off = (uint32_t)kGpuTestColOff;
    j[1].dst_off = kTileBytes, j[1].k = kGpuTestKHdr, j[1].col_off = (uint32_t)kGpuTestColOff;
    j[1].alpha_off = (uint32_t)kGpuTestAlphaOff, j[1].flags = kJobHdr;
    cpu_flush(b.base + kGpuTestJobsOff, kGpuTestColOff + kTileBytes - kGpuTestJobsOff);
}

bool gpu_selftest_verify(const GpuBlock &b, uint32_t *scratch, SelfTest &r)
{
    r = SelfTest{};
    if (!b.base || !scratch)
        return false;
    const uint32_t *const got = (const uint32_t *)(b.base + kGpuTestDstOff);
    const uint32_t *const col = (const uint32_t *)(b.base + kGpuTestColOff);
    const uint8_t *const alpha = b.base + kGpuTestAlphaOff;
    cpu_invalidate(got, kGpuTestDstBytes);
    for (int hdr = 0; hdr < 2; hdr++)
    {
        for (uint32_t i = 0; i < kTileTexels; i++)
            scratch[i] = test_dst(i, hdr != 0);
        if (hdr)
            blend_tile_hdr_scalar(scratch, scratch, col, alpha, kGpuTestKHdr);
        else
            blend_tile_sdr_scalar(scratch, scratch, col, kGpuTestKSdr);
        const uint32_t *const g = got + (hdr ? kTileTexels : 0u);
        for (uint32_t i = 0; i < kTileTexels; i++)
        {
            r.texels++;
            if (g[i] == scratch[i])
                continue;
            (hdr ? r.hdr_bad : r.sdr_bad)++;
            if (r.first_bad == UINT32_MAX)
                r.first_bad = i + (hdr ? kTileTexels : 0u), r.got = g[i], r.want = scratch[i];
        }
    }
    return r.sdr_bad == 0 && r.hdr_bad == 0;
}

uint32_t gpu_kernel_rsrc2(uint32_t llvm_rsrc2)
{
    return (llvm_rsrc2 & ~(0x1Fu << 1)) | (kUserSgprs << 1) | (1u << 7);
}

uint32_t gpu_build_pm4(uint32_t *out, uint32_t cap, Pm4Stage stage, const Pm4Args &a)
{
    if (!out || !a.fence || (a.fence & 7u))
        return 0;
    uint32_t w[kPm4MaxWords];
    uint32_t *at = w;
    at[0] = kEventWriteHeader, at[1] = kCsPartialFlush, at += 2;
    at = barrier(at, a.fence, a.value);
    if (stage == PM4_BLEND)
    {
        uint32_t blk[4], dst[4];
        if (!addr48(a.code) || (a.code & 0xFFu) || !a.njobs || a.njobs > kMaxJobs || (a.jobs_off & 31u) ||
            (uint64_t)a.jobs_off + (uint64_t)a.njobs * sizeof(GpuJob) > a.block_bytes || (a.dst & 0xFFFFu) ||
            !a.dst_bytes || (a.dst_bytes % kTileBytes) || !gpu_buffer_desc(a.block, a.block_bytes, blk) ||
            !gpu_buffer_desc(a.dst, a.dst_bytes, dst))
            return 0;
        const uint32_t start[3] = {0, 0, 0};
        const uint32_t threads[3] = {kThreads, 1, 1};
        const uint32_t program[2] = {(uint32_t)(a.code >> 8), (uint32_t)(a.code >> 40)};
        const uint32_t resources[2] = {a.rsrc1, a.rsrc2};
        const uint32_t limits[1] = {0};
        const uint32_t resource3[1] = {a.rsrc3};
        const uint32_t user[kUserSgprs] = {0,      0,      blk[0], blk[1], blk[2],     blk[3],
                                           dst[0], dst[1], dst[2], dst[3], a.jobs_off, a.njobs};
        const uint32_t dest[2] = {0xffffffffu, 0xffffffffu};
        const uint32_t nodest[2] = {0, 0};
        const uint32_t accum[4] = {0, 0, 0, 0};
        at = sh_regs(at, kRegStart, start, 3);
        at = sh_regs(at, kRegThreads, threads, 3);
        at = sh_regs(at, kRegProgram, program, 2);
        at = sh_regs(at, kRegResources, resources, 2);
        at = sh_regs(at, kRegLimits, limits, 1);
        at = sh_regs(at, kRegResource3, resource3, 1);
        at = sh_regs(at, kRegUserData, user, kUserSgprs);
        at = sh_regs(at, kRegDest, dest, 2);
        at = sh_regs(at, kRegNoDest, nodest, 2);
        at = sh_regs(at, kRegAccum, accum, 4);
        at[0] = kDispatchHeader, at[1] = a.njobs, at[2] = 1, at[3] = 1, at[4] = kDispatchInitiator, at += 5;
        at[0] = kEventWriteHeader, at[1] = kCsPartialFlush, at += 2;
    }
    else if (stage != PM4_BARRIER_ONLY)
        return 0;
    const uint32_t n = (uint32_t)(at - w);
    if (n > cap)
        return 0;
    memcpy(out, w, n * sizeof(uint32_t));
    return n;
}

bool pm4_well_formed(const uint32_t *words, uint32_t n, uint32_t *packets)
{
    uint32_t i = 0, p = 0;
    while (i < n)
    {
        const uint32_t h = words[i];
        if ((h >> 30) != 3u)
            return false;
        const uint32_t count = (h >> 16) & 0x3FFFu;
        if (count == 0x3FFFu) // the one-word NOP
            i += 1;
        else
            i += count + 2u;
        p++;
    }
    if (packets)
        *packets = p;
    return i == n;
}

void cpu_flush(const void *p, size_t n)
{
    if (!p || !n)
        return;
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63u;
    const uintptr_t e = (uintptr_t)p + n;
#if defined(GTAVI_PS5)
    for (; a < e; a += 64u)
        __asm__ volatile("clflushopt (%0)" ::"r"(a) : "memory");
    __asm__ volatile("sfence" ::: "memory");
#else
    for (; a < e; a += 64u)
        _mm_clflush((const void *)a);
    _mm_mfence();
#endif
}

void cpu_invalidate(const void *p, size_t n)
{
    if (!p || !n)
        return;
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63u;
    const uintptr_t e = (uintptr_t)p + n;
#if defined(GTAVI_PS5)
    for (; a < e; a += 64u)
        __asm__ volatile("clflushopt (%0)" ::"r"(a) : "memory");
    __asm__ volatile("mfence" ::: "memory");
#else
    for (; a < e; a += 64u)
        _mm_clflush((const void *)a);
    _mm_mfence();
#endif
}

void cpu_invalidate_line(const volatile void *p)
{
#if defined(GTAVI_PS5)
    __asm__ volatile("clflushopt (%0)\n\tmfence" ::"r"((uintptr_t)p & ~(uintptr_t)63u) : "memory");
#else
    _mm_clflush((const void *)((uintptr_t)p & ~(uintptr_t)63u));
    _mm_mfence();
#endif
}

// ---- BlendSets ----

void BlendSets::init(const volatile uint32_t *label)
{
    label_ = label;
    front_.store(0, std::memory_order_relaxed);
    for (int s = 0; s < 2; s++)
        reading_[s].store(0, std::memory_order_relaxed), last_use_[s].store(0, std::memory_order_relaxed);
    last_published_ = 1;
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

uint32_t BlendSets::label() const
{
    if (!label_)
        return 0;
    cpu_invalidate_line(label_);
    return *label_;
}

int BlendSets::front() const
{
    const uint64_t f = front_.load(std::memory_order_acquire);
    return (f & kValid) ? (int)(f & 1u) : -1;
}

bool BlendSets::back_ready(int &set)
{
    set = 1 - last_published_;
    if (reading_[set].load(std::memory_order_seq_cst) != 0)
        return false;
    const uint32_t used = last_use_[set].load(std::memory_order_acquire);
    return used == 0u || (int32_t)(label() - used) >= 0;
}

void BlendSets::publish(int set, uint32_t njobs, bool hdr)
{
    const uint64_t f = njobs ? (kValid | (hdr ? kHdr : 0u) | ((uint64_t)(njobs & 0xFFFFu) << 32) | (uint64_t)(set & 1))
                             : 0u;
    front_.store(f, std::memory_order_seq_cst);
    last_published_ = set & 1;
}

bool BlendSets::begin(int &set, uint32_t &njobs, bool &hdr)
{
    for (int tries = 0; tries < 2; tries++)
    {
        const uint64_t f = front_.load(std::memory_order_seq_cst);
        if (!(f & kValid))
            return false;
        const int s = (int)(f & 1u);
        reading_[s].fetch_add(1, std::memory_order_seq_cst);
        if (front_.load(std::memory_order_seq_cst) == f)
        {
            set = s, njobs = (uint32_t)(f >> 32) & 0xFFFFu, hdr = (f & kHdr) != 0;
            return true;
        }
        reading_[s].fetch_sub(1, std::memory_order_seq_cst);
    }
    return false;
}

void BlendSets::end(int set, uint32_t value, bool emitted)
{
    if (emitted)
        last_use_[set].store(value, std::memory_order_release);
    reading_[set].fetch_sub(1, std::memory_order_seq_cst);
}

} // namespace subs
