// gtavi_subs_mod.cpp - the in-game module of gtavi-subs (GTA VI PPSA38500 01.002.001).
//
// Loaded by gtavi-subs.elf (gtavi_subs_loader.c) through the transient stub (gtavi_threadblob.c); the contract is
// gtavi_handoff.h. module_start copies the handoff, brings up the heap and returns; the module's own threads do the rest:
//
//   main      /data/gtavi-subs/config.ini (created with the defaults when missing), font.otf, subs.raw.bin
//             (SubsDbReader, demand-paged), the GPU block, the renderer; starts the two workers; installs the chained
//             sceAgcDcbSetFlip hook (docs/RENDER_ARCH.md C1-C7) once the loader has restored the GOT; then the
//             watchdog: mailbox heartbeat, stop request, GPU bring-up stages, hook liveness, statistics.
//   tracker   every 110 ms: RageReader (read-only, every game read checked by sceKernelVirtualQuery) -> RageTracker ->
//             SubsChannel (seqlock).
//   renderer  the latest snapshot -> Renderer -> the back layer set in the GPU block -> blend jobs -> BlendSets.
//   hook      (the game's flip thread) forwards every call exactly once; when a set is published it inlines the blend
//             dispatch into the display command buffer (gpu_blend.h).
//
// GPU bring-up runs in three stages so a fault shows before anything can stall the GPU: (0) the completion label
// alone (sceAgcCbReleaseMem writes our memory), (1) the fence barrier alone (our RELEASE_MEM + WAIT_REG_MEM64), (2) the
// blend. Each stage advances only when the label shows the previous one ran; a stage that does not complete within
// 3 s while the game presents disables the GPU path (flips pass through).
//
// Game memory writes: none, except the 256-byte mailbox (claimed only when zero or holding our own stale record) and
// the SetFlip GOT slot (compare-and-swap of a value outside the eboot, C2). No TLS (module threads cannot use
// pthread keys in this process; emutls_simple.cpp in ps5-mvfg), no game function is called.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <new>

#include "../ui/subs_config.h"
#include "../ui/subs_font_stb.h"
#include "../ui/subs_render.h"
#include "gpu_blend.h"
#include "gtavi_blend_isa.h"
#include "gtavi_handoff.h"
#include "gtavi_heap.h"
#include "rage_tracker.h"
#include "subs_db_reader.h"

extern "C"
{
    void _init_env(void *process_parameters);
    int mprotect(void *addr, size_t len, int prot);
    uint64_t sceKernelGetProcessTime(void);
    uint64_t sceKernelGetTscFrequency(void);
    int sceKernelUsleep(uint32_t usec);
    int64_t sceKernelGetDirectMemorySize(void);
    int sceKernelVirtualQuery(const void *addr, int flags, void *info, size_t info_size);
    // as ps5-mvexport imports them: ReleaseMem strongly (it makes libSceAgc.sprx a needed module; the loader refuses
    // a strong import it cannot resolve), Nop weakly (0 when absent: the GPU path stays off)
    uint32_t *sceAgcCbReleaseMem(void *buffer, uint8_t event, int16_t control, uint64_t a, int8_t b, void *c,
                                 uint32_t d, uint64_t e, uint16_t f, uint16_t g, int8_t h, int32_t i);
    uint32_t *sceAgcCbNop(void *cb, uint32_t dwords) __attribute__((weak));
    // never called: its resolved address identifies the platform function the game's GOT slot was bound to (C4, C5)
    uint64_t sceAgcDcbSetFlip(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) __attribute__((weak));
}

using namespace subs;

namespace
{

#define DATA_DIR "/data/gtavi-subs"
constexpr const char *kLogPath = DATA_DIR "/gtavi-subs.log";
constexpr const char *kLogPrev = DATA_DIR "/gtavi-subs-prev.log";
constexpr const char *kConfigPath = DATA_DIR "/config.ini";
constexpr const char *kStopPath = DATA_DIR "/stop";
constexpr const char *kNoBlendPath = DATA_DIR "/no-blend"; // diagnostic: bring-up and self-test only, never blend live
constexpr const char *kFontPath = DATA_DIR "/font.otf";
constexpr const char *kDbPath = DATA_DIR "/subs.raw.bin";
constexpr const char *kVersion = "gtavi-subs 0.3.0";

constexpr uint32_t kTrackerMs = 110u;
constexpr uint32_t kObsMax = 128u;
constexpr uint32_t kDisplayW = 3840u, kDisplayH = 2160u; // the layout's reference size; the buffer is 3840 x 2176
constexpr uint32_t kGridW = 30u, kGridH = 17u;
constexpr uint32_t kStageTimeoutMs = 3000u;
constexpr uint32_t kHookSilentMs = 2000u; // C5

enum State : uint32_t
{
    ST_BOOT = 1,
    ST_CONFIG = 2,
    ST_FONT = 3,
    ST_DB = 4,
    ST_GPU = 5,
    ST_RENDERER = 6,
    ST_THREADS = 7,
    ST_WAIT_GOT = 8,
    ST_RUNNING = 9,
    ST_STOPPED = 10,
    ST_FAILED = 11,
};

// ---------------------------------------------------------------------------------------------------------------------
// the handoff, copied

struct Boot
{
    uint64_t base, got, orig, region, region_bytes, heap, heap_bytes, gpu, gpu_bytes, gpu_type;
    int64_t heap_rc, gpu_rc, avail_rc;
    uint64_t avail_before, avail_after, dms, verified, flags, fn_avail;
    uint64_t rva_wave_pool, rva_active_mask, rva_cursors, rva_bank_pool, rva_mixer, rva_routes;
    uint64_t rva_swapchain, rva_display_cfg, rva_flip_index;
} g_boot;

inline bool in_eboot(uint64_t v)
{
    return v >= g_boot.base && v < g_boot.base + GTAVI_EBOOT_END_RVA;
}

uint32_t now_ms()
{
    return (uint32_t)(sceKernelGetProcessTime() / 1000u);
}

inline uint64_t rdtsc()
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

// ---------------------------------------------------------------------------------------------------------------------
// heap (gtavi_heap.h)

using namespace gtavi; // heap::

// a default-constructed T in the heap; nullptr when the heap is full
template <typename T> T *make()
{
    void *p = heap::aligned(alignof(T), sizeof(T));
    return p ? new (p) T() : nullptr;
}

// ---------------------------------------------------------------------------------------------------------------------
// log

uint32_t g_t0_ms = 0;

void lg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void lg(const char *fmt, ...)
{
    char buf[1024];
    const uint32_t t = now_ms() - g_t0_ms;
    int n = snprintf(buf, sizeof(buf), "[%7u.%03u] ", t / 1000u, t % 1000u);
    if (n < 0)
        n = 0;
    va_list ap;
    va_start(ap, fmt);
    const int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    va_end(ap);
    if (m <= 0)
        return;
    size_t len = (size_t)n + (size_t)m;
    if (len >= sizeof(buf))
        len = sizeof(buf) - 1u, buf[len - 1u] = '\n';
    const int fd = open(kLogPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0)
    {
        (void)!write(fd, buf, len);
        close(fd);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// files

bool file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

// the whole file into the heap (NUL-terminated); nullptr when missing, empty, larger than max or unreadable
uint8_t *load_file(const char *path, size_t max, size_t &size)
{
    size = 0;
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || (uint64_t)st.st_size > max)
        return nullptr;
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return nullptr;
    uint8_t *buf = (uint8_t *)heap::alloc((size_t)st.st_size + 1u);
    size_t got = 0;
    while (buf && got < (size_t)st.st_size)
    {
        const ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);
    if (!buf || got != (size_t)st.st_size)
    {
        heap::release(buf);
        return nullptr;
    }
    buf[got] = 0;
    size = got;
    return buf;
}

bool write_file(const char *path, const char *data, size_t n)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return false;
    size_t done = 0;
    while (done < n)
    {
        const ssize_t w = write(fd, data + done, n - done);
        if (w <= 0)
            break;
        done += (size_t)w;
    }
    close(fd);
    return done == n;
}

// replaces the first `from` in buf (capacity cap, NUL-terminated) with `to`
void replace_once(char *buf, size_t cap, const char *from, const char *to)
{
    char *p = strstr(buf, from);
    if (!p)
        return;
    const size_t fl = strlen(from), tl = strlen(to), rest = strlen(p + fl);
    if ((size_t)(p - buf) + tl + rest + 1u > cap)
        return;
    memmove(p + tl, p + fl, rest + 1u);
    memcpy(p, to, tl);
}

// ---------------------------------------------------------------------------------------------------------------------
// game memory: every read is checked against the mapping sceKernelVirtualQuery reports

struct VQInfo // SceKernelVirtualQueryInfo
{
    uint64_t start, end;
    int64_t offset;
    int32_t protection, memory_type;
    uint8_t flags;
    char name[32];
    uint8_t pad[7];
};
static_assert(sizeof(VQInfo) == 0x48, "SceKernelVirtualQueryInfo is 0x48 bytes");

struct SafeMem
{
    static constexpr uint32_t kRegions = 16;
    struct Region
    {
        uint64_t start, end;
    };
    Region region[kRegions];
    uint32_t nregion = 0, next = 0;
    uint64_t queries = 0, refused = 0;

    bool readable(uint64_t va, uint64_t &end)
    {
        for (uint32_t i = 0; i < nregion; i++)
            if (va >= region[i].start && va < region[i].end)
            {
                end = region[i].end;
                return true;
            }
        VQInfo info;
        memset(&info, 0, sizeof(info));
        queries++;
        if (sceKernelVirtualQuery((const void *)(uintptr_t)va, 0, &info, sizeof(info)) != 0 || va < info.start ||
            va >= info.end || !(info.protection & 1))
            return false;
        region[next] = {info.start, info.end};
        next = (next + 1u) % kRegions;
        nregion = nregion < kRegions ? nregion + 1u : kRegions;
        end = info.end;
        return true;
    }
    bool read(uint64_t va, void *dst, uint32_t n)
    {
        if (va < 0x10000u || va >= 0x0000800000000000ull || n > 0x100000u || va + n < va)
            return false;
        uint64_t at = va, endr = 0;
        while (at < va + n)
        {
            if (!readable(at, endr))
            {
                refused++;
                return false;
            }
            at = endr;
        }
        memcpy(dst, (const void *)(uintptr_t)va, n);
        return true;
    }
    static bool read_cb(void *ctx, uint64_t va, void *dst, uint32_t n)
    {
        return ((SafeMem *)ctx)->read(va, dst, n);
    }
    static void begin_cb(void *ctx)
    {
        ((SafeMem *)ctx)->nregion = 0, ((SafeMem *)ctx)->next = 0;
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// shared state

SubsConfig g_cfg;
SubsDbReader *g_db = nullptr;
SubsChannel *g_channel = nullptr;
GpuBlock g_gpu;
BlendSets g_sets;
Renderer *g_renderer = nullptr;
StbFontSource *g_font = nullptr;
bool g_have_gpu = false, g_have_renderer = false, g_have_tracker = false;
RageReader *g_reader = nullptr;
SafeMem *g_mem = nullptr;
uint32_t g_rsrc2 = 0;

std::atomic<bool> g_stop{false};
std::atomic<uint32_t> g_state{ST_BOOT};
volatile gtavi_mailbox *g_mb = nullptr;

// hook
typedef uint64_t (*fn6_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
std::atomic<uint64_t> g_next{0};
std::atomic<bool> g_passthrough{true};
std::atomic<bool> g_installed{false};
std::atomic<uint64_t> g_owner{0};
std::atomic<uint64_t> g_calls{0}, g_last_call_tsc{0}, g_blends{0}, g_emits{0}, g_bad_cb{0}, g_nop_bad{0};
std::atomic<uint64_t> g_skip_display{0}, g_skip_hdr{0}, g_nested{0};
// GPU bring-up (watchdog_tick): each stage advances only once the label shows the previous one ran on the GPU
enum GpuStage : uint32_t
{
    GS_LABEL = 0,    // the completion label alone (sceAgcCbReleaseMem)
    GS_BARRIER = 1,  // the fence barrier alone (PM4_BARRIER_ONLY)
    GS_SELFTEST = 2, // one PM4_BLEND dispatch into the GPU block's own scratch tiles, verified texel by texel
    GS_LIVE = 3,     // PM4_BLEND onto the game's display buffer
    GS_OFF = 4       // disabled: flips pass through
};
std::atomic<uint32_t> g_stage{GS_LABEL};
std::atomic<uint32_t> g_value{0};      // last fence / label value emitted
std::atomic<uint64_t> g_stage_first{0}; // (stage << 32) | the first value emitted in that stage; 0: none yet
std::atomic<bool> g_display_hdr{false};
std::atomic<uint64_t> g_disp_ok[6] = {};     // display buffer addresses validate_displays() accepted
std::atomic<uint32_t> g_first_live{0};       // the label value of the first live blend
std::atomic<uint32_t> g_selftest_value{0};   // the label value of the self-test dispatch; 0: not emitted yet
std::atomic<bool> g_logged_selftest{false}, g_logged_live{false}, g_logged_refused{false};
uint32_t g_need_prot = 0;                    // protection bits a display buffer's mapping must show
uint32_t *g_selftest_scratch = nullptr;      // one tile, for gpu_selftest_verify
bool g_no_blend = false;

struct agc_cb_head
{
    uint32_t *bottom, *top, *up, *down;
};

uint64_t self_id()
{
    return (uint64_t)(uintptr_t)pthread_self();
}

// libSceAgc's sceAgcDcbSetFlip as the module loader resolved it; 0 when unresolved
uint64_t real_setflip()
{
    return (uint64_t)(uintptr_t)&sceAgcDcbSetFlip;
}

// the display buffer of this flip and its format; false: not one the overlay supports, or an address
// validate_displays() has not accepted
bool display_of(uint32_t index, uint64_t &va, bool &hdr)
{
    const uint8_t *cfg = (const uint8_t *)(uintptr_t)(g_boot.base + g_boot.rva_display_cfg);
    const uint32_t w = *(const volatile uint32_t *)(cfg + 4), h = *(const volatile uint32_t *)(cfg + 8);
    const uint8_t mode = *(const volatile uint8_t *)(cfg + 0x14); // a byte (Phase 2C display.inc)
    const uint32_t count = *(const volatile uint32_t *)(cfg + 0x44);
    va = 0, hdr = false;
    if (index >= 6u || (count && index >= count) || w != kDisplayW || (h != 2160u && h != 2176u))
        return false;
    va = *(const volatile uint64_t *)(uintptr_t)(g_boot.base + g_boot.rva_swapchain + (uint64_t)index * 32u);
    hdr = mode == 0x18u;
    if (!va || (va & 0xFFFFu) || va >= 0x0001000000000000ull)
        return false;
    for (uint32_t i = 0; i < 6u; i++)
        if (g_disp_ok[i].load(std::memory_order_acquire) == va)
            return true;
    return false;
}

void emit_label(void *cb, uint32_t value)
{
    (void)sceAgcCbReleaseMem(cb, 40, 0x30c, 0, 0, (void *)(uintptr_t)g_gpu.label, 1, value, 0, 0, 0, 0);
}

// inlines the words into the command buffer through sceAgcCbNop (mvexport_mod.cpp:514-527)
bool emit_words(void *cb, const uint32_t *w, uint32_t nw)
{
    agc_cb_head *const c = (agc_cb_head *)cb;
    (void)sceAgcCbReleaseMem(cb, 45, 12, 1, 0, nullptr, 0, 0, 0, 1, 0, 0);
    uint32_t *const p = sceAgcCbNop(cb, nw);
    const int64_t delta = p ? (int64_t)(c->up - p) : -1;
    if (!p || (delta != (int64_t)nw && delta != (int64_t)nw + 1))
        return false;
    memcpy(p, w, (size_t)nw * sizeof(uint32_t));
    if (delta == (int64_t)nw + 1)
        p[nw] = 0xffff1000u;
    return true;
}

Pm4Args pm4_common(uint32_t value)
{
    Pm4Args a;
    a.code = (uint64_t)(uintptr_t)g_gpu.code, a.fence = (uint64_t)(uintptr_t)g_gpu.fence, a.value = value;
    a.block = (uint64_t)(uintptr_t)g_gpu.base, a.block_bytes = (uint32_t)g_gpu.bytes;
    a.rsrc1 = GTAVI_BLEND_RSRC1, a.rsrc2 = g_rsrc2, a.rsrc3 = GTAVI_BLEND_RSRC3;
    return a;
}

void flip_work(void *cb, uint32_t index)
{
    const uint32_t stage = g_stage.load(std::memory_order_acquire);
    if (stage >= GS_OFF || !g_have_gpu || !sceAgcCbNop)
        return;
    // the self-test is one dispatch (hook calls are serialised by the owner word); the watchdog checks it once the
    // label passes its value
    if (stage == GS_SELFTEST && g_selftest_value.load(std::memory_order_acquire))
        return;
    agc_cb_head *const c = (agc_cb_head *)cb;
    if (!c || !c->up || c->bottom > c->up || c->up > c->down)
    {
        g_bad_cb.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint32_t value = g_value.load(std::memory_order_relaxed) + 1u;
    if (value >= 0xFFFFFF00u) // the 32-bit fence would wrap
    {
        g_stage.store(GS_OFF, std::memory_order_release);
        return;
    }
    uint32_t w[kPm4MaxWords];
    Pm4Args a = pm4_common(value);
    if (stage == GS_LABEL)
        emit_label(cb, value);
    else if (stage == GS_BARRIER)
    {
        const uint32_t nw = gpu_build_pm4(w, kPm4MaxWords, PM4_BARRIER_ONLY, a);
        if (!nw || !emit_words(cb, w, nw))
        {
            g_nop_bad.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        emit_label(cb, value);
    }
    else if (stage == GS_SELFTEST)
    {
        a.dst = (uint64_t)(uintptr_t)(g_gpu.base + kGpuTestDstOff), a.dst_bytes = kGpuTestDstBytes;
        a.jobs_off = (uint32_t)kGpuTestJobsOff, a.njobs = kGpuTestJobs;
        const uint32_t nw = gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, a);
        if (!nw || !emit_words(cb, w, nw))
        {
            g_nop_bad.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        emit_label(cb, value);
        g_selftest_value.store(value, std::memory_order_release);
        bool no = false;
        if (g_logged_selftest.compare_exchange_strong(no, true))
            lg("gpu: stage 2 self-test dispatch emitted: value %u, %u PM4 words, code %#llx, block %#llx (%u bytes), "
               "jobs +%#x x %u, destination %#llx (%u bytes), RSRC1 %08x RSRC2 %08x\n",
               value, nw, (unsigned long long)a.code, (unsigned long long)a.block, a.block_bytes, a.jobs_off, a.njobs,
               (unsigned long long)a.dst, a.dst_bytes, a.rsrc1, a.rsrc2);
    }
    else
    {
        uint64_t va;
        bool hdr;
        if (!display_of(index, va, hdr))
        {
            g_skip_display.fetch_add(1, std::memory_order_relaxed);
            bool no = false;
            if (g_logged_refused.compare_exchange_strong(no, true))
                lg("gpu: flip buffer %u (address %#llx) is not a validated display buffer; not blended\n", index,
                   (unsigned long long)va);
            return;
        }
        g_display_hdr.store(hdr, std::memory_order_relaxed);
        int set;
        uint32_t njobs;
        bool set_hdr;
        if (!g_sets.begin(set, njobs, set_hdr))
            return;
        bool emitted = false;
        if (set_hdr != hdr)
            g_skip_hdr.fetch_add(1, std::memory_order_relaxed);
        else
        {
            a.dst = va, a.dst_bytes = kGpuDisplayBytes;
            a.jobs_off = (uint32_t)(kGpuJobsOff + (uint64_t)set * kGpuJobsStride), a.njobs = njobs;
            const uint32_t nw = gpu_build_pm4(w, kPm4MaxWords, PM4_BLEND, a);
            if (nw && emit_words(cb, w, nw))
            {
                emit_label(cb, value);
                emitted = true;
                g_blends.fetch_add(1, std::memory_order_relaxed);
                bool no = false;
                if (g_logged_live.compare_exchange_strong(no, true))
                {
                    g_first_live.store(value, std::memory_order_release);
                    lg("gpu: first live blend emitted: display %#llx (flip buffer %u), %u jobs, %s, set %d, code %#llx, "
                       "jobs %#llx, RSRC1 %08x RSRC2 %08x, value %u, %u PM4 words\n",
                       (unsigned long long)va, index, njobs, hdr ? "HDR10" : "SDR", set, (unsigned long long)a.code,
                       (unsigned long long)(a.block + a.jobs_off), a.rsrc1, a.rsrc2, value, nw);
                }
            }
            else
                g_nop_bad.fetch_add(1, std::memory_order_relaxed);
        }
        g_sets.end(set, value, emitted);
        if (!emitted)
            return;
    }
    uint64_t none = 0;
    (void)g_stage_first.compare_exchange_strong(none, ((uint64_t)stage << 32) | value, std::memory_order_relaxed);
    g_value.store(value, std::memory_order_release);
    g_emits.fetch_add(1, std::memory_order_relaxed);
}

// C1: lives in the module's mapping. C3: forwards exactly once with the arguments unchanged.
// C4: the owner word is held across the forward. A call that finds it held by its own thread was reached again from
// inside that forward: the chain loops back to the hook. It forwards straight to the platform function (the chain's
// end), which cuts the loop; every hook on it has run once. A concurrent call from another thread forwards along the
// chain without blending.
extern "C" uint64_t gtavi_flip_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    g_calls.fetch_add(1, std::memory_order_relaxed);
    g_last_call_tsc.store(rdtsc(), std::memory_order_relaxed);
    const uint64_t me = self_id();
    if (g_owner.load(std::memory_order_acquire) == me)
    {
        g_nested.fetch_add(1, std::memory_order_relaxed);
        const uint64_t real = real_setflip();
        const fn6_t to = (fn6_t)(uintptr_t)(real ? real : g_next.load(std::memory_order_acquire));
        return to(a, b, c, d, e, f);
    }
    uint64_t idle = 0;
    const bool owned =
        g_owner.compare_exchange_strong(idle, me, std::memory_order_acq_rel, std::memory_order_relaxed);
    if (owned && !g_passthrough.load(std::memory_order_acquire))
        flip_work((void *)(uintptr_t)a, (uint32_t)c);
    const fn6_t next = (fn6_t)(uintptr_t)g_next.load(std::memory_order_acquire);
    const uint64_t r = next(a, b, c, d, e, f);
    if (owned)
        g_owner.store(0, std::memory_order_release);
    return r;
}

// ---- GOT (C2, C6) ----
bool got_cas(uint64_t expect, uint64_t desired)
{
    const uint64_t page = g_boot.got & ~0x3fffull;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
        return false;
    const bool ok = __atomic_compare_exchange_n((uint64_t *)(uintptr_t)g_boot.got, &expect, desired, false,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x1) != 0)
        lg("got: restoring the read-only protection failed (errno %d)\n", errno);
    return ok;
}

uint64_t got_value()
{
    return __atomic_load_n((const uint64_t *)(uintptr_t)g_boot.got, __ATOMIC_ACQUIRE);
}

bool install_hook()
{
    const uint64_t hook = (uint64_t)(uintptr_t)&gtavi_flip_hook;
    const uint64_t v = got_value();
    if (!v || in_eboot(v) || v == hook)
        return false;
    // next is in place before the slot names the hook; a failed swap puts the previous next back
    const uint64_t prev = g_next.exchange(v, std::memory_order_acq_rel);
    if (!got_cas(v, hook))
    {
        g_next.store(prev, std::memory_order_release);
        return false;
    }
    g_installed.store(true, std::memory_order_release);
    lg("hook: installed at %#llx, next %#llx%s\n", (unsigned long long)hook, (unsigned long long)v,
       v == real_setflip() ? " (the platform sceAgcDcbSetFlip)" : " (another module's hook)");
    return true;
}

void uninstall_hook()
{
    const uint64_t hook = (uint64_t)(uintptr_t)&gtavi_flip_hook;
    g_passthrough.store(true, std::memory_order_release);
    if (!g_installed.load())
        return;
    const uint64_t next = g_next.load(std::memory_order_acquire);
    if (got_value() == hook && got_cas(hook, next))
        lg("hook: removed, GOT holds %#llx again\n", (unsigned long long)next);
    else
        lg("hook: the slot holds %#llx, not the hook; staying mapped in pass-through mode\n",
           (unsigned long long)got_value());
    g_installed.store(false);
}

// ---- mailbox ----
void mb_update(uint32_t flags)
{
    volatile gtavi_mailbox *m = g_mb;
    if (!m)
        return;
    m->seq = m->seq + 1u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    m->heartbeat_ms = now_ms();
    m->flags = flags;
    m->state = g_state.load();
    m->hook = (uint64_t)(uintptr_t)&gtavi_flip_hook;
    m->next = g_next.load();
    m->flips = g_calls.load();
    m->blends = g_blends.load();
    m->gpu_base = g_boot.gpu;
    m->gpu_bytes = g_boot.gpu_bytes;
    m->db_generation = g_db ? g_db->generation() : 0u;
    m->hdr = g_display_hdr.load() ? 1u : 0u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    m->seq = m->seq + 1u;
}

bool mb_claim()
{
    volatile gtavi_mailbox *m = (volatile gtavi_mailbox *)(uintptr_t)(g_boot.base + GTAVI_MAILBOX_RVA);
    const volatile uint8_t *b = (const volatile uint8_t *)m;
    bool zero = true;
    for (uint32_t i = 0; i < GTAVI_MAILBOX_BYTES; i++)
        zero = zero && b[i] == 0;
    if (!zero)
    {
        const uint32_t age = now_ms() - m->heartbeat_ms;
        if (m->magic != GTAVI_MB_MAGIC || (age < 5000u && !(m->flags & GTAVI_MB_F_STOPPED)))
        {
            lg("mailbox: holds %s (heartbeat %u ms ago); not claimed\n",
               m->magic == GTAVI_MB_MAGIC ? "a live gtavi-subs module" : "foreign data", age);
            return false;
        }
        for (uint32_t i = 0; i < GTAVI_MAILBOX_BYTES; i++)
            ((volatile uint8_t *)m)[i] = 0;
    }
    m->version = GTAVI_MB_VERSION;
    m->size = (uint16_t)sizeof(gtavi_mailbox);
    m->module_base = g_boot.region;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    m->magic = GTAVI_MB_MAGIC;
    g_mb = m;
    mb_update(GTAVI_MB_F_OWNER_LIVE);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// threads

int start_thread(void *(*entry)(void *), size_t stack_bytes, const char *what)
{
    void *stack = heap::aligned(0x4000u, stack_bytes);
    if (!stack)
    {
        lg("thread %s: no memory for a %zu-byte stack\n", what, stack_bytes);
        return -1;
    }
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc == 0)
    {
        rc = pthread_attr_setstack(&attr, stack, stack_bytes);
        pthread_t t;
        if (rc == 0)
            rc = pthread_create(&t, &attr, entry, nullptr);
        if (rc == 0)
            pthread_detach(t);
        pthread_attr_destroy(&attr);
    }
    if (rc != 0)
    {
        lg("thread %s: pthread_create failed (%d)\n", what, rc);
        heap::release(stack);
    }
    return rc;
}

void *tracker_main(void *)
{
    RageTracker *tr = make<RageTracker>();
    WaveObs *obs = (WaveObs *)heap::alloc(sizeof(WaveObs) * kObsMax);
    if (!tr || !obs)
    {
        lg("tracker: no memory\n");
        return nullptr;
    }
    TrackerConfig tc;
    tc.radio = g_cfg.radio != 0, tc.music = g_cfg.music != 0, tc.police = g_cfg.police != 0;
    tc.police_hold_ms = g_cfg.police_hold_ms, tc.fade_ms = g_cfg.fade_ms;
    tc.police_cap = g_cfg.police_lines;
    tr->init(g_db, tc);
    uint32_t passes = 0, last_log = now_ms();
    uint64_t obs_total = 0, changes = 0;
    bool logged_timed = false, logged_match = false, last_empty = false;
    while (!g_stop.load(std::memory_order_acquire))
    {
        const uint64_t t_us = sceKernelGetProcessTime();
        const uint32_t t_ms = (uint32_t)(t_us / 1000u);
        const uint32_t n = g_reader->snapshot(t_us, obs, kObsMax);
        for (uint32_t i = 0; !logged_timed && i < n; i++)
            if (obs[i].timed)
            {
                logged_timed = true;
                lg("tracker: first timed wave: slot %u mode %u id %#x index %d, duration %u ms, position %u ms, format "
                   "%#x, voices %u (pass %u, %u observations)\n",
                   obs[i].slot, obs[i].mode, obs[i].stream_id, obs[i].stream_index, obs[i].duration_ms, obs[i].pos_ms,
                   obs[i].format, obs[i].nvoices, passes, n);
            }
        PassResult res;
        changes += tr->observe(obs, n, t_ms, g_reader, &res);
        if (!logged_match && ((res.choice == MC_SELECTED && res.track != G6SB_NONE) || res.police_timed))
        {
            logged_match = true;
            const SubFrameState &st = tr->state();
            lg("tracker: first match: media %s track %u channel %u slot %u position %u ms, cue %u; police timed %u lines "
               "%u (stack %u, newest track %u cue %u)\n",
               res.choice == MC_SELECTED ? "selected" : "none", res.track, res.channel, res.slot, res.pos_ms,
               st.media.cur.cue_idx, res.police_timed, res.police_lines, st.police.count,
               st.police.count ? st.police.lines[0].track_idx : G6SB_NONE,
               st.police.count ? st.police.lines[0].cue_idx : G6SB_NONE);
        }
        // an idle pass repeats an empty state: the renderer has it already (only the clock would differ)
        const SubFrameState &pub = tr->state();
        const bool empty = pub.media.track_idx == G6SB_NONE && !pub.police.count;
        if (!(empty && last_empty))
            g_channel->publish(pub, tr->slab());
        last_empty = empty;
        passes++, obs_total += n;
        if (t_ms - last_log >= 60000u)
        {
            const ReaderStats &rs = g_reader->stats();
            const DbStats &ds = g_db->stats();
            lg("tracker: %u passes, %llu observations, %llu changes; reader active %u adat %u timed %u, read failures "
               "%llu; police queries %llu (memo %llu), page cache %llu hits %llu misses; game reads %llu queries %llu "
               "refused\n",
               passes, (unsigned long long)obs_total, (unsigned long long)changes, rs.active, rs.adat, rs.timed,
               (unsigned long long)rs.read_failures, (unsigned long long)ds.police_queries,
               (unsigned long long)ds.police_memo_hits, (unsigned long long)ds.page_hits,
               (unsigned long long)ds.page_misses, (unsigned long long)g_mem->queries,
               (unsigned long long)g_mem->refused);
            last_log = t_ms;
        }
        const uint32_t spent = (uint32_t)((sceKernelGetProcessTime() - t_us) / 1000u);
        sceKernelUsleep((spent < kTrackerMs ? kTrackerMs - spent : 10u) * 1000u);
    }
    lg("tracker: stopped after %u passes\n", passes);
    return nullptr;
}

bool display_hdr_now()
{
    if (g_cfg.output == SUBS_OUT_SDR)
        return false;
    if (g_cfg.output == SUBS_OUT_HDR)
        return true;
    const uint8_t *cfg = (const uint8_t *)(uintptr_t)(g_boot.base + g_boot.rva_display_cfg);
    return *(const volatile uint8_t *)(cfg + 0x14) == 0x18u; // a byte, as display_of reads it
}

void flush_layer(const TileLayer &L)
{
    if (!L.count)
        return;
    cpu_flush(L.col, (size_t)L.count * kTileBytes);
    if (L.hdr && L.alpha)
        cpu_flush(L.alpha, (size_t)L.count * kTileTexels);
    cpu_flush(L.tile_pos, (size_t)L.count * 2u);
}

void *renderer_main(void *)
{
    SubsSnapshot *snap = (SubsSnapshot *)heap::alloc(sizeof(SubsSnapshot));
    if (!snap)
    {
        lg("renderer: no memory\n");
        return nullptr;
    }
    uint32_t last_seq = 0, renders = 0, publishes = 0, waits = 0, next_due = 0;
    bool last_hdr = false, first = true, logged_content = false, log_after = false;
    uint64_t overflow = 0;
    JobStats js_total;
    uint32_t last_log = now_ms();
    while (!g_stop.load(std::memory_order_acquire))
    {
        const uint32_t seq = g_channel->seq();
        const uint32_t t = now_ms();
        const bool hdr = display_hdr_now();
        const bool due = next_due && (int32_t)(t - next_due) >= 0;
        if (!first && seq == last_seq && hdr == last_hdr && !due)
        {
            sceKernelUsleep(8000);
            continue;
        }
        if (!g_channel->read(*snap))
        {
            sceKernelUsleep(2000);
            continue;
        }
        int w;
        uint32_t spins = 0;
        while (!g_sets.back_ready(w) && !g_stop.load(std::memory_order_relaxed))
        {
            if (++spins == 500u)
            {
                waits++;
                lg("renderer: set %d still in use by the GPU after 500 ms (label %u, front %d)\n", w, g_sets.label(),
                   g_sets.front());
            }
            sceKernelUsleep(1000);
        }
        if (g_stop.load(std::memory_order_relaxed))
            break;
        DbText dt;
        dt.db = g_db, dt.slab = &snap->slab;
        Renderer::Output out;
        TileLayer &L = g_gpu.layer[w][0], &R = g_gpu.layer[w][1];
        if (!logged_content && (snap->st.media.track_idx != G6SB_NONE || snap->st.police.count))
        {
            logged_content = log_after = true;
            lg("renderer: first snapshot with content: media track %u channel %u flags %#x cue %u, police lines %u, "
               "state flags %#x, %s; heap %zu bytes in use; rendering into set %d\n",
               snap->st.media.track_idx, snap->st.media.channel, snap->st.media.flags, snap->st.media.cur.cue_idx,
               snap->st.police.count, snap->st.flags, hdr ? "HDR10" : "SDR", heap::g_used, w);
        }
        g_renderer->render(snap->st, dt.source(), t, hdr, L, R, out);
        renders++;
        if (out.changed[0])
            flush_layer(L);
        if (out.changed[1])
            flush_layer(R);
        overflow += L.overflow + R.overflow;
        const int f = g_sets.front();
        const bool same = f >= 0 && g_gpu.layer[f][0].rendered_hash == L.rendered_hash &&
                          g_gpu.layer[f][1].rendered_hash == R.rendered_hash && g_gpu.layer[f][0].hdr == L.hdr;
        if (!same || first)
        {
            JobStats js;
            const uint32_t nj =
                gpu_build_jobs(L, R, kGridW, kGridH, g_gpu.base, g_gpu.bytes, g_gpu.jobs[w], kMaxJobs, &js);
            cpu_flush(g_gpu.jobs[w], (size_t)nj * sizeof(GpuJob));
            if (log_after)
            {
                log_after = false;
                lg("renderer: first render with content: left %u tiles (overflow %u), right %u tiles (overflow %u), "
                   "%u jobs (outside %u, duplicate %u), %s, glyph misses %u; heap %zu bytes in use (peak %zu); font "
                   "arena peak %zu, %u failures\n",
                   L.count, L.overflow, R.count, R.overflow, nj, js.outside, js.duplicate, hdr ? "HDR10" : "SDR",
                   out.layout.glyph_misses, heap::g_used, heap::g_peak, g_font->arena().peak,
                   g_font->arena().failures);
            }
            g_sets.publish(w, nj, hdr);
            publishes++;
            js_total.jobs += js.jobs, js_total.duplicate += js.duplicate, js_total.outside += js.outside;
        }
        last_seq = seq, last_hdr = hdr, first = false;
        // animations: render again at the frame rate; otherwise at the next event or the next snapshot
        next_due = out.layout.animating ? t + 16u : out.layout.next_event_ms ? out.layout.next_event_ms : 0u;
        if (t - last_log >= 60000u)
        {
            lg("renderer: %u renders, %u publishes, %u jobs (duplicate %u, outside %u), overflow %llu tiles, %u long "
               "waits, glyph misses %u; font arena peak %zu of %zu bytes, %u failures\n",
               renders, publishes, js_total.jobs, js_total.duplicate, js_total.outside, (unsigned long long)overflow,
               waits, out.layout.glyph_misses, g_font->arena().peak, g_font->arena().size, g_font->arena().failures);
            last_log = t;
        }
        sceKernelUsleep(4000);
    }
    g_sets.publish(0, 0, false); // blend nothing from here on
    lg("renderer: stopped after %u renders\n", renders);
    return nullptr;
}

// ---- bring-up ----

void load_config()
{
    size_t n = 0;
    char *text = (char *)load_file(kConfigPath, 256u * 1024u, n);
    if (!text)
    {
        const size_t cap = 16384;
        char *def = (char *)heap::alloc(cap);
        if (def)
        {
            format_default_config(def, cap);
            char from[160], to[160];
            snprintf(from, sizeof(from), "font = %s", SUBS_DEFAULT_FONT_PATH);
            snprintf(to, sizeof(to), "font = %s", kFontPath);
            replace_once(def, cap, from, to);
            snprintf(from, sizeof(from), "subs = %s", SUBS_DEFAULT_SUBS_PATH);
            snprintf(to, sizeof(to), "subs = %s", kDbPath);
            replace_once(def, cap, from, to);
            const bool ok = write_file(kConfigPath, def, strlen(def));
            lg("config: %s missing; wrote the defaults (%s)\n", kConfigPath, ok ? "ok" : "FAILED");
            text = def, n = strlen(def);
        }
    }
    ConfigIssue issues[16];
    const int ni = text ? parse_config(text, n, g_cfg, issues, 16) : 0;
    if (!text)
        subs_config_defaults(&g_cfg);
    for (int i = 0; i < ni && i < 16; i++)
        lg("config: line %u: issue %u\n", issues[i].line, (unsigned)issues[i].kind);
    // the deployed names when the file keeps the compiled defaults (subs_format.h names font.ttf and subs.bin)
    if (!strcmp(g_cfg.font_path, SUBS_DEFAULT_FONT_PATH) && !file_exists(g_cfg.font_path))
        snprintf(g_cfg.font_path, sizeof(g_cfg.font_path), "%s", kFontPath);
    if (!strcmp(g_cfg.subs_path, SUBS_DEFAULT_SUBS_PATH))
        snprintf(g_cfg.subs_path, sizeof(g_cfg.subs_path), "%s", kDbPath);
    lg("config: radio %u music %u police %u, police lines %u, output %u, font %s, subs %s, %d issue(s)\n", g_cfg.radio,
       g_cfg.music, g_cfg.police, g_cfg.police_lines, g_cfg.output, g_cfg.font_path, g_cfg.subs_path, ni);
    heap::release(text);
}

int g_db_fd = -1;
int64_t db_read_at(void *, void *buf, uint32_t n, uint64_t off)
{
    size_t got = 0;
    while (got < n)
    {
        const ssize_t r = pread(g_db_fd, (uint8_t *)buf + got, n - got, (off_t)(off + got));
        if (r < 0)
            return -1;
        if (r == 0)
            break;
        got += (size_t)r;
    }
    return (int64_t)got;
}

bool open_db()
{
    g_db_fd = open(g_cfg.subs_path, O_RDONLY);
    struct stat st;
    if (g_db_fd < 0 || fstat(g_db_fd, &st) != 0)
    {
        lg("db: cannot open %s (errno %d)\n", g_cfg.subs_path, errno);
        return false;
    }
    g_db = make<SubsDbReader>();
    if (!g_db)
        return false;
    DbIo io;
    io.ctx = nullptr, io.read_at = db_read_at, io.size = (uint64_t)st.st_size;
    DbAlloc al;
    al.alloc = heap::db_alloc, al.release = heap::db_release;
    const uint32_t t0 = now_ms();
    const int rc = g_db->open(io, &al, 0);
    const DbStats &s = g_db->stats();
    lg("db: %s, %llu bytes: rc %d in %u ms; %u media keys, %u media tracks, %u cues, %u strings; resident %llu "
       "bytes (peak %llu); content_crc32 %08x\n",
       g_cfg.subs_path, (unsigned long long)st.st_size, rc, now_ms() - t0, s.media_keys, s.media_tracks, s.media_cues,
       s.media_strings, (unsigned long long)s.resident_bytes, (unsigned long long)s.peak_bytes, g_db->generation());
    return rc == G6SB_OK;
}

bool load_font()
{
    size_t n = 0;
    uint8_t *data = load_file(g_cfg.font_path, 64u * 1024u * 1024u, n);
    void *scratch = heap::aligned(16u, StbFontSource::kScratchBytes);
    g_font = make<StbFontSource>();
    if (!data || !scratch || !g_font || !g_font->init(scratch, StbFontSource::kScratchBytes) ||
        g_font->add_face(data, n) < 0)
    {
        lg("font: %s unusable (%zu bytes)\n", g_cfg.font_path, n);
        return false;
    }
    if (g_cfg.latin_font_path[0])
    {
        size_t m = 0;
        uint8_t *latin = load_file(g_cfg.latin_font_path, 16u * 1024u * 1024u, m);
        if (!latin || g_font->add_face(latin, m) < 0)
            lg("font: latin face %s unusable; the main face draws everything\n", g_cfg.latin_font_path);
    }
    lg("font: %s, %zu bytes, %d face(s)\n", g_cfg.font_path, n, g_font->face_count());
    return true;
}

bool init_gpu()
{
    if (!g_boot.gpu || !g_boot.gpu_bytes)
    {
        lg("gpu: no GPU block (the stub's allocation returned %lld)\n", (long long)g_boot.gpu_rc);
        return false;
    }
    if (!sceAgcCbNop)
    {
        lg("gpu: sceAgcCbNop not resolved\n");
        return false;
    }
    ZoneRect l, r;
    zone_areas(g_cfg, kDisplayW, kDisplayH, l, r, g_font);
    const TileRect tl = gpu_zone_tiles(l, kGridW, kGridH), tr = gpu_zone_tiles(r, kGridW, kGridH);
    const uint32_t zt[2] = {tl.count(), tr.count()};
    if (!gpu_block_init(g_gpu, (void *)(uintptr_t)g_boot.gpu, g_boot.gpu_bytes, zt, gtavi_blend_isa,
                        GTAVI_BLEND_ISA_WORDS))
    {
        lg("gpu: block %#llx + %llu unusable\n", (unsigned long long)g_boot.gpu, (unsigned long long)g_boot.gpu_bytes);
        return false;
    }
    if (g_boot.gpu_bytes > 0xFFFFFFFFull)
    {
        lg("gpu: block of %llu bytes exceeds a buffer descriptor's range\n", (unsigned long long)g_boot.gpu_bytes);
        return false;
    }
    g_selftest_scratch = (uint32_t *)heap::aligned(64u, kTileBytes);
    if (!g_selftest_scratch)
    {
        lg("gpu: no memory for the self-test\n");
        return false;
    }
    gpu_selftest_prepare(g_gpu);
    g_rsrc2 = gpu_kernel_rsrc2(GTAVI_BLEND_RSRC2_LLVM);
    g_sets.init(g_gpu.label);
    // the GPU block is mapped CPU + GPU read/write (0x33); when its own mapping reports the GPU-write bit, a display
    // buffer must report it too
    VQInfo vq;
    memset(&vq, 0, sizeof(vq));
    const int vrc = sceKernelVirtualQuery((const void *)(uintptr_t)g_boot.gpu, 0, &vq, sizeof(vq));
    g_need_prot = vrc == 0 && (vq.protection & 0x20) ? 0x20u : 0u;
    lg("gpu: block %#llx, %llu bytes (type %llu, query rc %d: %#llx..%#llx protection %#x type %d): %u tiles a set, "
       "left zone %u of %u, right zone %u of %u; kernel %u bytes + %u x s_code_end, RSRC1 %08x (LLVM %08x) RSRC2 "
       "%08x RSRC3 %08x; display buffers must show protection %#x\n",
       (unsigned long long)g_boot.gpu, (unsigned long long)g_boot.gpu_bytes, (unsigned long long)g_boot.gpu_type, vrc,
       (unsigned long long)vq.start, (unsigned long long)vq.end, vq.protection, vq.memory_type, g_gpu.tiles,
       g_gpu.cap[0], zt[0], g_gpu.cap[1], zt[1], (unsigned)GTAVI_BLEND_CODE_BYTES,
       GTAVI_BLEND_ISA_WORDS - (unsigned)GTAVI_BLEND_CODE_BYTES / 4u, GTAVI_BLEND_RSRC1, GTAVI_BLEND_RSRC1_LLVM,
       g_rsrc2, GTAVI_BLEND_RSRC3, g_need_prot);
    return true;
}

// the mapping of [va, va + bytes): nullptr when every byte is mapped with the protection bits `need`, else the reason
const char *region_check(uint64_t va, uint64_t bytes, uint32_t need, VQInfo &first)
{
    memset(&first, 0, sizeof(first));
    uint64_t q = va;
    for (int piece = 0; piece < 16 && q < va + bytes; piece++)
    {
        VQInfo info;
        memset(&info, 0, sizeof(info));
        if (sceKernelVirtualQuery((const void *)(uintptr_t)q, 0, &info, sizeof(info)) != 0 || q < info.start ||
            q >= info.end)
            return "not mapped";
        if (!piece)
            first = info;
        if (((uint32_t)info.protection & need) != need)
            return "mapped without the GPU-write protection";
        q = info.end;
    }
    return q >= va + bytes ? nullptr : "mapped in more than 16 pieces";
}

// The display buffers the flip hook may write: every swapchain table entry DisplayConfig's count covers, once the
// whole kGpuDisplayBytes from its address is mapped (with g_need_prot). Each new address is checked and logged once;
// the main thread calls this every 100 ms.
void validate_displays()
{
    static uint64_t checked[6] = {}; // the main thread only
    const uint8_t *cfg = (const uint8_t *)(uintptr_t)(g_boot.base + g_boot.rva_display_cfg);
    const uint32_t count = *(const volatile uint32_t *)(cfg + 0x44);
    const uint32_t n = count >= 1u && count <= 6u ? count : 6u;
    for (uint32_t i = 0; i < n; i++)
    {
        const uint64_t va =
            *(const volatile uint64_t *)(uintptr_t)(g_boot.base + g_boot.rva_swapchain + (uint64_t)i * 32u);
        if (!va && checked[i]) // the entry was released: nothing is accepted for it until a new address is checked
            checked[i] = 0, g_disp_ok[i].store(0, std::memory_order_release);
        if (!va || va == checked[i])
            continue;
        checked[i] = va;
        VQInfo info;
        memset(&info, 0, sizeof(info));
        const char *why = (va & 0xFFFFu) || va >= 0x0001000000000000ull
                              ? "not a 64 KiB aligned address"
                              : region_check(va, kGpuDisplayBytes, g_need_prot, info);
        g_disp_ok[i].store(why ? 0u : va, std::memory_order_release);
        lg("display: buffer %u at %#llx: %s (first mapping %#llx..%#llx, protection %#x, type %d, %u bytes needed)\n",
           i, (unsigned long long)va, why ? why : "usable", (unsigned long long)info.start,
           (unsigned long long)info.end, info.protection, info.memory_type, kGpuDisplayBytes);
    }
}

void log_direct_memory(const char *phase)
{
    if (!g_boot.fn_avail)
        return;
    typedef int32_t (*avail_t)(int64_t, int64_t, uint64_t, int64_t *, uint64_t *);
    const int64_t limit = sceKernelGetDirectMemorySize();
    int64_t phys = 0;
    uint64_t bytes = 0;
    const int rc = limit > 0 ? ((avail_t)(uintptr_t)g_boot.fn_avail)(0, limit, 0x4000, &phys, &bytes) : -1;
    lg("direct memory %s: largest free run %llu bytes (rc %d, direct memory size %lld)\n", phase,
       (unsigned long long)bytes, rc, (long long)limit);
}

// the stage machine and C5, every 100 ms
void watchdog_tick(uint32_t &stage_since, uint32_t &last_label, uint32_t &label_since, uint64_t &calls_seen,
                   uint32_t &calls_since, uint32_t &flip_index_seen, uint32_t &present_ms)
{
    const uint32_t t = now_ms();
    // is the game presenting? (its flip index moves)
    const uint32_t fi = *(const volatile uint32_t *)(uintptr_t)(g_boot.base + g_boot.rva_flip_index);
    if (fi != flip_index_seen)
        flip_index_seen = fi, present_ms = t;
    const bool presenting = t - present_ms < 1000u;
    const uint64_t calls = g_calls.load(std::memory_order_relaxed);
    if (calls != calls_seen)
        calls_seen = calls, calls_since = t;

    // GPU stages
    const uint32_t stage = g_stage.load();
    if (g_have_gpu && stage < GS_OFF)
    {
        uint64_t tagged = g_stage_first.load();
        if (tagged && (uint32_t)(tagged >> 32) != stage) // emitted by a flip that still ran the previous stage
        {
            (void)g_stage_first.compare_exchange_strong(tagged, 0);
            tagged = 0;
        }
        const uint32_t label = g_sets.label(), value = g_value.load();
        const uint32_t first = stage == GS_SELFTEST ? g_selftest_value.load() : (uint32_t)tagged;
        // the stall clock runs only while an emitted value is outstanding: an idle stretch without blends does not age it
        if (label != last_label || (int32_t)(value - label) <= 0)
            last_label = label, label_since = t;
        const bool reached = first && (int32_t)(label - first) >= 0;
        if (stage < GS_SELFTEST && reached)
        {
            lg("gpu: stage %u verified (label %u reached %u after %u ms)%s\n", stage, label, first, t - stage_since,
               stage == GS_LABEL ? "; next: the fence barrier" : "; next: the self-test dispatch");
            g_stage.store(stage + 1u, std::memory_order_release);
            g_stage_first.store(0);
            stage_since = t;
        }
        else if (stage == GS_SELFTEST && reached)
        {
            SelfTest r;
            const bool ok = gpu_selftest_verify(g_gpu, g_selftest_scratch, r);
            if (ok)
                lg("gpu: stage 2 self-test verified (%u/%u texels match: SDR k=%u and HDR k=%u tiles, label %u reached "
                   "%u after %u ms)%s\n",
                   r.texels, r.texels, kGpuTestKSdr, kGpuTestKHdr, label, first, t - stage_since,
                   g_no_blend ? "; live blending off (no-blend marker)" : "; next: live blending");
            else
                lg("gpu: stage 2 self-test FAILED: %u SDR and %u HDR texels of %u differ, first at texel %u: got %08x, "
                   "want %08x (label %u reached %u); GPU path disabled\n",
                   r.sdr_bad, r.hdr_bad, r.texels, r.first_bad, r.got, r.want, label, first);
            g_stage.store(ok && !g_no_blend ? GS_LIVE : GS_OFF, std::memory_order_release);
            g_stage_first.store(0);
            stage_since = t;
        }
        else if (stage < GS_LIVE && first && t - stage_since > kStageTimeoutMs && presenting)
        {
            lg("gpu: stage %u did not complete in %u ms (label %u, first value %u, last %u); GPU path disabled\n",
               stage, kStageTimeoutMs, label, first, value);
            g_stage.store(GS_OFF);
        }
        else if (stage < GS_LIVE && !first)
            stage_since = t; // nothing emitted yet (no flips)
        else if (stage == GS_LIVE)
        {
            static bool logged_done = false; // the main thread only
            const uint32_t live = g_first_live.load(std::memory_order_acquire);
            if (!logged_done && live && (int32_t)(label - live) >= 0)
            {
                logged_done = true;
                lg("gpu: first live blend completed (label %u reached %u)\n", label, live);
            }
            if (value && (int32_t)(value - label) > 0 && t - label_since > kStageTimeoutMs && presenting)
            {
                lg("gpu: the label stopped at %u while flips emitted up to %u for %u ms; GPU path disabled\n", label,
                   value, t - label_since);
                g_stage.store(GS_OFF);
            }
        }
    }

    // C5: cut out of the chain. Re-chains only when the slot holds the platform function itself (whoever cut us out
    // restored it), the hook has not run for 2 s and the game presents. Any other value may be a hook that still holds
    // ours as its next and skips it for a while (ps5-mvfg while it composites, for example); chaining above such a
    // hook would close a loop, so the watchdog leaves it alone.
    static uint32_t cut_logged = 0; // the main thread only
    const uint64_t hook = (uint64_t)(uintptr_t)&gtavi_flip_hook, real = real_setflip(), v = got_value();
    if (g_installed.load() && real && v == real && t - calls_since > kHookSilentMs && presenting)
    {
        lg("hook: not called for %u ms and the slot holds the platform function %#llx again; re-chaining\n",
           t - calls_since, (unsigned long long)v);
        if (!install_hook())
            lg("hook: re-chaining failed; retrying after %u ms\n", kHookSilentMs);
        calls_since = t;
    }
    else if (g_installed.load() && v != hook && v != real && t - calls_since > kHookSilentMs && presenting &&
             !(cut_logged++))
        lg("hook: not called for %u ms; the slot holds %#llx (not the platform function); not re-chaining\n",
           t - calls_since, (unsigned long long)v);
    if (t - calls_since <= kHookSilentMs)
        cut_logged = 0;
}

void *main_thread(void *)
{
    g_state.store(ST_BOOT);
    lg("%s: module at %#llx (%llu bytes), heap %#llx (%llu bytes), eboot base %#llx, verified %#llx, flags %#llx\n",
       kVersion, (unsigned long long)g_boot.region, (unsigned long long)g_boot.region_bytes,
       (unsigned long long)g_boot.heap, (unsigned long long)g_boot.heap_bytes, (unsigned long long)g_boot.base,
       (unsigned long long)g_boot.verified, (unsigned long long)g_boot.flags);
    lg("allocation: gpu %#llx %llu bytes type %llu (rc %lld); direct memory largest free run before %llu, after %llu "
       "(rc %lld); direct memory size %llu\n",
       (unsigned long long)g_boot.gpu, (unsigned long long)g_boot.gpu_bytes, (unsigned long long)g_boot.gpu_type,
       (long long)g_boot.gpu_rc, (unsigned long long)g_boot.avail_before, (unsigned long long)g_boot.avail_after,
       (long long)g_boot.avail_rc, (unsigned long long)g_boot.dms);
    log_direct_memory("at start");
    lg("setflip: platform sceAgcDcbSetFlip %#llx, the loader's next %#llx%s\n", (unsigned long long)real_setflip(),
       (unsigned long long)g_boot.orig,
       !real_setflip() ? " (unresolved: C5 re-chaining is off)"
                       : g_boot.orig == real_setflip() ? " (the same)" : " (another module's hook)");
    const uint64_t need = GTAVI_V_IDENTITY | GTAVI_V_BUILD | GTAVI_V_SETFLIP;
    if ((g_boot.verified & need) != need)
    {
        lg("refused: the loader did not verify the build (verified %#llx)\n", (unsigned long long)g_boot.verified);
        g_state.store(ST_FAILED);
        return nullptr;
    }
    if (!mb_claim())
    {
        g_state.store(ST_FAILED);
        return nullptr;
    }

    g_state.store(ST_CONFIG);
    load_config();
    g_state.store(ST_FONT);
    const bool font_ok = load_font();
    g_state.store(ST_DB);
    const bool db_ok = open_db();

    // the game addresses the hook and the renderer read directly: mapped and readable
    g_mem = make<SafeMem>();
    uint8_t cfg_probe[0x48], swap_probe[6u * 32u], probe[8];
    const bool static_ok = g_mem && g_mem->read(g_boot.base + g_boot.rva_display_cfg, cfg_probe, sizeof(cfg_probe)) &&
                           g_mem->read(g_boot.base + g_boot.rva_swapchain, swap_probe, sizeof(swap_probe)) &&
                           g_mem->read(g_boot.base + g_boot.rva_flip_index, probe, 4) &&
                           g_mem->read(g_boot.got, probe, 8) &&
                           g_mem->read(g_boot.base + GTAVI_MAILBOX_RVA, probe, 8);
    if (!static_ok)
        lg("game: the display / flip / GOT addresses are not readable; nothing will be drawn\n");
    else
    {
        uint32_t c4[0x48 / 4];
        uint64_t s8[6u * 4u];
        memcpy(c4, cfg_probe, sizeof(c4));
        memcpy(s8, swap_probe, sizeof(s8));
        lg("display: DisplayConfig width %u height %u mode %#x (byte %#x) count %u; SwapchainTable[0] %#llx %#llx "
           "%#llx %#llx, [1] %#llx %#llx %#llx %#llx\n",
           c4[1], c4[2], c4[5], cfg_probe[0x14], c4[0x11], (unsigned long long)s8[0], (unsigned long long)s8[1],
           (unsigned long long)s8[2], (unsigned long long)s8[3], (unsigned long long)s8[4],
           (unsigned long long)s8[5], (unsigned long long)s8[6], (unsigned long long)s8[7]);
    }
    g_no_blend = file_exists(kNoBlendPath);
    if (g_no_blend)
        lg("gpu: %s found: bring-up and self-test only, no live blending\n", kNoBlendPath);

    // tracker
    if (db_ok && g_mem && (g_boot.verified & (GTAVI_V_WAVES | GTAVI_V_MIXER)) == (GTAVI_V_WAVES | GTAVI_V_MIXER))
    {
        g_reader = make<RageReader>();
        RageLayout lay;
        lay.base = g_boot.base;
        lay.wave_pool = (uint32_t)g_boot.rva_wave_pool, lay.active_mask = (uint32_t)g_boot.rva_active_mask;
        lay.cursors = (uint32_t)g_boot.rva_cursors, lay.bank_pool = (uint32_t)g_boot.rva_bank_pool;
        lay.mixer = (uint32_t)g_boot.rva_mixer, lay.routes = (uint32_t)g_boot.rva_routes;
        GameMem gm;
        gm.ctx = g_mem, gm.read = SafeMem::read_cb, gm.begin_pass = SafeMem::begin_cb;
        g_have_tracker = g_reader && g_reader->init(gm, lay);
        lg("tracker: %s\n", g_have_tracker ? "the wave pool and bank pool check out" : "the wave pool layout check failed");
    }
    g_channel = make<SubsChannel>();

    // GPU and renderer
    g_state.store(ST_GPU);
    g_have_gpu = font_ok && static_ok && init_gpu();
    if (g_have_gpu)
        validate_displays();
    g_state.store(ST_RENDERER);
    if (g_have_gpu)
    {
        const size_t rb = Renderer::required_bytes(g_cfg);
        void *rm = heap::aligned(64u, rb);
        g_renderer = make<Renderer>();
        g_have_renderer = rm && g_renderer && g_renderer->init(rm, rb, g_cfg, g_font, kDisplayW, kDisplayH);
        lg("renderer: %s (%zu bytes)\n", g_have_renderer ? "ready" : "init failed", rb);
    }
    lg("heap: %zu of %zu bytes in use (peak %zu), %u failed allocations\n", heap::g_used, heap::g_size, heap::g_peak,
       heap::g_failures);

    g_state.store(ST_THREADS);
    if (g_have_tracker && g_channel && start_thread(tracker_main, 256u * 1024u, "tracker") != 0)
        g_have_tracker = false;
    if (g_have_renderer && g_have_tracker && g_channel && start_thread(renderer_main, 512u * 1024u, "renderer") != 0)
        g_have_renderer = false;
    const bool overlay = g_have_tracker && g_have_renderer && g_have_gpu;
    lg("start: tracker %s, renderer %s, gpu %s\n", g_have_tracker ? "on" : "off", g_have_renderer ? "on" : "off",
       g_have_gpu ? "on" : "off");

    // C2: install once the loader has put the GOT back (a value outside the eboot)
    g_state.store(ST_WAIT_GOT);
    if (overlay)
    {
        const uint32_t t0 = now_ms();
        g_passthrough.store(false, std::memory_order_release);
        while (!g_stop.load() && !install_hook())
        {
            if (now_ms() - t0 > 60000u)
            {
                lg("hook: the GOT still holds %#llx after 60 s; not installed\n", (unsigned long long)got_value());
                g_passthrough.store(true);
                break;
            }
            sceKernelUsleep(50000);
        }
    }
    else
        lg("hook: not installed (nothing to draw)\n");
    g_state.store(ST_RUNNING);

    uint32_t stage_since = now_ms(), last_label = 0, label_since = now_ms(), calls_since = now_ms();
    uint32_t flip_seen = 0, present_ms = 0, last_stats = now_ms(), tick = 0;
    uint64_t calls_seen = 0;
    while (!g_stop.load())
    {
        sceKernelUsleep(100000);
        tick++;
        if (overlay && !g_passthrough.load())
        {
            validate_displays();
            watchdog_tick(stage_since, last_label, label_since, calls_seen, calls_since, flip_seen, present_ms);
        }
        uint32_t flags = GTAVI_MB_F_OWNER_LIVE;
        flags |= g_installed.load() ? GTAVI_MB_F_HOOKED : 0u;
        flags |= g_stage.load() == GS_LIVE && !g_passthrough.load() ? GTAVI_MB_F_BLENDING : 0u;
        mb_update(flags);
        if (tick % 10u == 0u && file_exists(kStopPath))
        {
            lg("stop: %s found\n", kStopPath);
            unlink(kStopPath);
            g_stop.store(true);
        }
        const uint32_t t = now_ms();
        if (t - last_stats >= 60000u)
        {
            lg("hook: %llu calls, %llu emits, %llu blends, stage %u, label %u, value %u; skipped: display %llu, format "
               "%llu, bad command buffer %llu, nop %llu; loop cuts %llu\n",
               (unsigned long long)g_calls.load(), (unsigned long long)g_emits.load(),
               (unsigned long long)g_blends.load(), g_stage.load(), g_have_gpu ? g_sets.label() : 0u, g_value.load(),
               (unsigned long long)g_skip_display.load(), (unsigned long long)g_skip_hdr.load(),
               (unsigned long long)g_bad_cb.load(), (unsigned long long)g_nop_bad.load(),
               (unsigned long long)g_nested.load());
            last_stats = t;
        }
    }
    // C6
    uninstall_hook();
    g_state.store(ST_STOPPED);
    mb_update(GTAVI_MB_F_STOPPED);
    lg("stopped: %llu flips seen, %llu blends; the module stays mapped (flips pass through)\n",
       (unsigned long long)g_calls.load(), (unsigned long long)g_blends.load());
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------
// allocator entry points: everything in the module allocates from the stub's heap, never from the game's

extern "C" void *malloc(size_t n)
{
    return heap::alloc(n ? n : 1u);
}
extern "C" void free(void *p)
{
    heap::release(p);
}
extern "C" void *calloc(size_t n, size_t s)
{
    if (s && n > (size_t)-1 / s)
        return nullptr;
    void *p = heap::alloc(n * s ? n * s : 1u);
    if (p)
        memset(p, 0, n * s);
    return p;
}
extern "C" void *realloc(void *p, size_t n)
{
    if (!p)
        return heap::alloc(n);
    if (!n)
    {
        heap::release(p);
        return nullptr;
    }
    const size_t have = heap::usable(p);
    if (have >= n)
        return p;
    void *q = heap::alloc(n);
    if (q)
    {
        memcpy(q, p, have);
        heap::release(p);
    }
    return q;
}
extern "C" void *memalign(size_t align, size_t n)
{
    return heap::aligned(align, n ? n : 1u);
}
extern "C" void *aligned_alloc(size_t align, size_t n)
{
    return heap::aligned(align, n ? n : 1u);
}
extern "C" int posix_memalign(void **out, size_t align, size_t n)
{
    if (!out || align < sizeof(void *) || (align & (align - 1u)))
        return EINVAL;
    *out = heap::aligned(align, n ? n : 1u);
    return *out ? 0 : ENOMEM;
}
void *operator new(size_t n)
{
    return heap::alloc(n ? n : 1u);
}
void *operator new[](size_t n)
{
    return heap::alloc(n ? n : 1u);
}
void operator delete(void *p) noexcept
{
    heap::release(p);
}
void operator delete[](void *p) noexcept
{
    heap::release(p);
}
void operator delete(void *p, size_t) noexcept
{
    heap::release(p);
}
void operator delete[](void *p, size_t) noexcept
{
    heap::release(p);
}

// ---------------------------------------------------------------------------------------------------------------------

// the stub calls this as int64_t (*)(void *) and reads all of rax
extern "C" __attribute__((visibility("default"))) int64_t module_start(void *arg, const void *)
{
    const gtavi_handoff *h = (const gtavi_handoff *)arg;
    if (!h || h->magic != GTAVI_HANDOFF_MAGIC || h->version != GTAVI_HANDOFF_VERSION ||
        h->size != sizeof(gtavi_handoff) || !h->heap_base || h->heap_bytes < 4u * 1024u * 1024u || !h->base)
        return 1;
    g_boot.base = h->base, g_boot.got = h->got, g_boot.orig = h->orig_setflip;
    g_boot.region = h->region_base, g_boot.region_bytes = h->image_size;
    g_boot.heap = h->heap_base, g_boot.heap_bytes = h->heap_bytes, g_boot.heap_rc = h->heap_rc;
    g_boot.gpu = h->gpu_base, g_boot.gpu_bytes = h->gpu_bytes, g_boot.gpu_type = h->gpu_type_used;
    g_boot.gpu_rc = h->gpu_rc, g_boot.avail_rc = h->avail_rc;
    g_boot.avail_before = h->avail_before, g_boot.avail_after = h->avail_after, g_boot.dms = h->dms;
    g_boot.verified = h->verified, g_boot.flags = h->flags, g_boot.fn_avail = h->fn_avail_direct;
    g_boot.rva_wave_pool = h->rva_wave_pool, g_boot.rva_active_mask = h->rva_active_mask;
    g_boot.rva_cursors = h->rva_cursors, g_boot.rva_bank_pool = h->rva_bank_pool, g_boot.rva_mixer = h->rva_mixer;
    g_boot.rva_routes = h->rva_routes, g_boot.rva_swapchain = h->rva_swapchain;
    g_boot.rva_display_cfg = h->rva_display_cfg, g_boot.rva_flip_index = h->rva_flip_index;
    if (!g_boot.got || !g_boot.rva_swapchain || !g_boot.rva_display_cfg || !g_boot.rva_flip_index)
        return 2;
    // the heap first: _init_env may allocate (ps5-mvexport: the allocator is set up before it as well)
    heap::init((void *)(uintptr_t)g_boot.heap, (size_t)g_boot.heap_bytes);
    _init_env(nullptr);
    g_t0_ms = now_ms();
    (void)mkdir(DATA_DIR, 0777);
    struct stat st;
    if (stat(kLogPath, &st) == 0 && st.st_size > 0)
    {
        (void)unlink(kLogPrev);
        if (rename(kLogPath, kLogPrev) != 0)
            (void)unlink(kLogPath);
    }
    (void)unlink(kStopPath);
    const uint64_t hz = sceKernelGetTscFrequency();
    (void)hz;
    // module_start returns at once; the main thread does the rest (the stub thread waits for this return)
    return start_thread(main_thread, 256u * 1024u, "main") == 0 ? 0 : 3;
}

extern "C" __attribute__((visibility("default"))) int module_stop(long, const void *)
{
    return 0;
}
