// gpu_blend.h - the GPU half of the overlay: the GPU block layout, the blend jobs, the PM4 the SetFlip hook inlines,
// and the hand-over of layer sets between the renderer thread and the hook.
//
// GPU block (direct memory mapped CPU+GPU read/write, gtavi_handoff.h GTAVI_GPU_*; GPU address == CPU address):
//   +0x00000  kernel ISA (gtavi_blend_isa.h, from subs_blend_cs.ll + subs_blend_math.ll), 256-byte aligned
//   +0x04000  fence (8 bytes): the pre-dispatch barrier's RELEASE_MEM value, waited for by WAIT_REG_MEM64
//   +0x04040  label (8 bytes): the completion RELEASE_MEM value; the renderer reuses a set once it has passed
//   +0x05000  job tables, one per set (kMaxJobs records of 32 bytes)
//   +0x09000  self-test job table (2 records)          +0x0C000  self-test alpha tile (16 KiB)
//   +0x10000  self-test destination: an SDR tile, then an HDR tile (2 x 64 KiB)
//   +0x30000  self-test colour tile (64 KiB)
//   +0x40000  layer set 0, then layer set 1: GTAVI_GPU_SET_BYTES(n) each, the left and right zone's TileLayer storage
//
// The kernel reaches memory only through two buffer descriptors (V#, gpu_buffer_desc): the GPU block, and the
// destination (one display buffer of kGpuDisplayBytes, or the self-test destination). The job records hold byte
// offsets into those two ranges; the hardware discards any access outside a descriptor's size.
//
// Per flip that blends, the hook writes into the game's display command buffer (mvexport_mod.cpp:514-527 pattern):
//   sceAgcCbNop(cb, nw) payload = CS_PARTIAL_FLUSH; RELEASE_MEM (event 45 FLUSH_AND_INV_CB_DATA_TS, GLV_INV | GL1_INV,
//   fence := v) + WAIT_REG_MEM64 on the ME (fence >= v); the COMPUTE_* SH registers; DISPATCH_DIRECT (one workgroup
//   per tile, wave32); CS_PARTIAL_FLUSH          (ps5vk_compute.c ps5vk_dispatch, ps5vk_private.h barrier encoder)
//   then sceAgcCbReleaseMem(cb, 40 BOTTOM_OF_PIPE_TS, 0x30c GL2_WB | GL2_INV | GLV_INV | GL1_INV, label := v)
//                                                (ps5vk_queue.c ps5vk_ps5_build_inline completion)
// and forwards the call. The barrier is what makes the kernel see the game's finished frame: the CB flush alone
// (mvexport's ReleaseMem(45, 12)) does not hold the dispatch back.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <atomic>

#include "../ui/subs_render.h"

namespace subs
{

struct GpuJob
{
    uint32_t dst_off;   // tile byte offset in the destination: (ty * grid_w + tx) * 65536
    uint32_t k;         // opacity 1..256
    uint32_t col_off;   // colour tile: byte offset in the GPU block
    uint32_t alpha_off; // alpha tile (HDR): byte offset in the GPU block; 0 for SDR
    uint32_t flags;     // kJobHdr
    uint32_t reserved[3];
};
static_assert(sizeof(GpuJob) == 32, "GpuJob is the kernel's 32-byte record");
constexpr uint32_t kJobHdr = 1u;

constexpr uint64_t kGpuCodeOff = 0x00000u, kGpuCodeMax = 0x4000u;
constexpr uint64_t kGpuFenceOff = 0x04000u, kGpuLabelOff = 0x04040u;
constexpr uint64_t kGpuJobsOff = 0x05000u, kGpuJobsStride = 0x2000u;
constexpr uint32_t kMaxJobs = (uint32_t)(kGpuJobsStride / sizeof(GpuJob)); // 256 (a set holds at most 110 tiles)
// the self-test (bring-up stage 2): one dispatch of two jobs into the block's own scratch tiles
constexpr uint64_t kGpuTestJobsOff = 0x09000u, kGpuTestAlphaOff = 0x0C000u, kGpuTestDstOff = 0x10000u,
                   kGpuTestColOff = 0x30000u;
constexpr uint32_t kGpuTestJobs = 2u, kGpuTestDstBytes = 2u * kTileBytes, kGpuTestKSdr = 200u, kGpuTestKHdr = 160u;
// one display buffer: the 3840 x 2176 surface in 64KB_R_X tiles, 30 x 17 tiles (the swapchain table's buffers are
// exactly this far apart, docs/PS5_OFFSETS.md)
constexpr uint32_t kGpuDisplayBytes = 30u * 17u * kTileBytes; // 0x01FE0000

struct GpuBlock
{
    uint8_t *base = nullptr;
    uint64_t bytes = 0;
    uint32_t tiles = 0;    // tiles a set holds (both zones)
    uint32_t cap[2] = {};  // of which the left / right zone
    uint32_t *code = nullptr;
    uint32_t code_words = 0;
    volatile uint32_t *fence = nullptr, *label = nullptr;
    GpuJob *jobs[2] = {};
    TileLayer layer[2][2] = {}; // [set][zone]
};

// the GTAVI_GPU_TILES_* a block of this size was allocated for (0: smaller than the smallest)
uint32_t gpu_tiles_for(uint64_t bytes);
// the tiles [x0, x1) x [y0, y1) of the surface grid a zone area (zone_areas) can touch; empty for an empty area
struct TileRect
{
    uint32_t x0, y0, x1, y1;
    uint32_t count() const
    {
        return (x1 - x0) * (y1 - y0);
    }
};
TileRect gpu_zone_tiles(const ZoneRect &r, uint32_t grid_w, uint32_t grid_h);
// Splits a set's tiles between the zones: zone_tiles[z] = tiles zone z's area can touch at most (zone_areas); the
// result never exceeds them and sums to at most `tiles`, shared in proportion when both cannot be met.
void gpu_split_tiles(uint32_t tiles, const uint32_t zone_tiles[2], uint32_t cap[2]);
// Lays the block out, copies the kernel and zeroes the fence, the label and the job tables. false: the block is too
// small for one set of GTAVI_GPU_TILES_2, misaligned (64 KiB), or the kernel is larger than kGpuCodeMax.
bool gpu_block_init(GpuBlock &b, void *base, uint64_t bytes, const uint32_t zone_tiles[2], const uint32_t *isa,
                    uint32_t isa_words);

struct JobStats
{
    uint32_t jobs = 0, outside = 0, duplicate = 0;
};
// One job per tile of the two layers inside grid_w x grid_h, in blend_layer's order (left, then right). A layer whose
// opacity is 0 adds nothing; an HDR layer without alpha storage adds nothing. A tile both layers cover keeps only the
// left zone's job (two workgroups never write one tile; the zones' areas do not share tiles in any configuration the
// layout produces, so this only guards). Returns the job count.
// A tile whose colour or alpha storage is not inside [block, block + block_bytes) is counted as outside.
uint32_t gpu_build_jobs(const TileLayer &left, const TileLayer &right, uint32_t grid_w, uint32_t grid_h,
                        const uint8_t *block, uint64_t block_bytes, GpuJob *out, uint32_t max,
                        JobStats *stats = nullptr);

// ---- buffer descriptors ----
// The raw, byte-addressed storage-buffer V# ps5vk_draw.c writes (word 3 0x31016fac: DST_SEL XYZW, FORMAT 32_FLOAT,
// RESOURCE_LEVEL, OOB_SELECT raw): an access at an offset outside [0, bytes) is discarded. false: address 0 or above
// 48 bits, or bytes 0.
bool gpu_buffer_desc(uint64_t address, uint32_t bytes, uint32_t d[4]);
constexpr uint32_t kBufferDescWord3 = 0x31016facu;

// ---- the self-test (bring-up stage 2) ----
// Writes known SDR and HDR destination patterns, a colour tile, an alpha tile and the two jobs (SDR k = 200 into the
// first destination tile, HDR k = 160 into the second) into the block's scratch area, and writes them back from the
// CPU caches.
void gpu_selftest_prepare(GpuBlock &b);
struct SelfTest
{
    uint32_t texels = 0, sdr_bad = 0, hdr_bad = 0;
    uint32_t first_bad = UINT32_MAX, got = 0, want = 0; // first mismatch: texel index (HDR tile from 16384 on)
};
// After the self-test dispatch completed: evicts the destination tiles from the CPU caches and compares them with
// blend_tile_sdr_scalar / blend_tile_hdr_scalar over the same inputs. scratch: kTileTexels words. true: all match.
bool gpu_selftest_verify(const GpuBlock &b, uint32_t *scratch, SelfTest &r);

// ---- PM4 ----
enum Pm4Stage : uint8_t
{
    PM4_BARRIER_ONLY = 1, // CS_PARTIAL_FLUSH + the fence barrier (bring-up: proves the fence write and the wait)
    PM4_BLEND = 2         // the barrier, the SH registers, the dispatch and the trailing CS_PARTIAL_FLUSH
};
struct Pm4Args
{
    uint64_t code = 0, fence = 0;
    uint64_t block = 0;   // V# s2..s5: the GPU block
    uint32_t block_bytes = 0;
    uint64_t dst = 0;     // V# s6..s9: the destination (a display buffer, or the self-test tiles); 64 KiB aligned
    uint32_t dst_bytes = 0;
    uint32_t jobs_off = 0, njobs = 0, value = 0; // s10, s11
    uint32_t rsrc1 = 0, rsrc2 = 0, rsrc3 = 0;
};
constexpr uint32_t kPm4MaxWords = 96u;
constexpr uint32_t kKernelUserSgprs = 12u; // s0:s1 (unused, 0), the two V#, the job table offset, the job count
// COMPUTE_PGM_RSRC2 for the kernel: LLVM's value with USER_SGPR = 12 (s0..s11) and TGID_X_EN (the workgroup id in s12)
uint32_t gpu_kernel_rsrc2(uint32_t llvm_rsrc2);
// the NOP payload for one flip; 0 when cap is too small or the arguments are invalid
uint32_t gpu_build_pm4(uint32_t *out, uint32_t cap, Pm4Stage stage, const Pm4Args &a);
// walks type-3 packets: true when [words, words + n) is exactly a sequence of whole packets (tests, self-check)
bool pm4_well_formed(const uint32_t *words, uint32_t n, uint32_t *packets = nullptr);

// ---- CPU caches ----
// write back and evict [p, p + n) from the CPU caches (CLFLUSHOPT per 64-byte line, then SFENCE)
void cpu_flush(const void *p, size_t n);
// evict [p, p + n) so the next loads read memory (data the GPU wrote): CLFLUSHOPT per line, then MFENCE
void cpu_invalidate(const void *p, size_t n);
// evict one line so the next load reads memory (a value the GPU wrote), then a full fence
void cpu_invalidate_line(const volatile void *p);

// ---- the set hand-over ----
// The renderer writes the set that is not the front one, publishes it, and from then on the hook blends it. A set is
// writable again once (1) no hook call that read it as the front is still between begin() and end() (Dekker order:
// the hook announces itself, then re-reads the front; the renderer publishes, then looks for announcements), and
// (2) the label shows the GPU finished the last flip that blended it (wrap-safe 32-bit comparison).
class BlendSets
{
  public:
    void init(const volatile uint32_t *label);
    // renderer: the set to write next and whether it may be written now (false: wait and ask again)
    bool back_ready(int &set);
    // renderer: make `set` the front (njobs 0: blend nothing); it must be the set back_ready() returned true for
    void publish(int set, uint32_t njobs, bool hdr);
    // hook: the front set, held until end(); false: nothing to blend (nothing is held)
    bool begin(int &set, uint32_t &njobs, bool &hdr);
    // hook: releases the set; emitted: the flip blended it with label value `value`
    void end(int set, uint32_t value, bool emitted);
    uint32_t label() const;
    int front() const;

  private:
    static constexpr uint64_t kValid = 1ull << 63, kHdr = 1ull << 62;
    std::atomic<uint64_t> front_{0};
    std::atomic<uint32_t> reading_[2] = {};
    std::atomic<uint32_t> last_use_[2] = {};
    const volatile uint32_t *label_ = nullptr;
    int last_published_ = 1;
};

} // namespace subs
