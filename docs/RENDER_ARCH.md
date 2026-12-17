# Pure-PS5 subtitle rendering architecture (`RENDER_ARCH`, v0.2)

Target: GTA VI `PPSA38500` `01.002.001`, base PS5 and PS5 Pro, no PC at runtime. Owner: `seat-arch`. Companion contracts:
[`src/common/subs_format.h`](../src/common/subs_format.h) (subs.bin, `SubFrameState`, `SubsConfig`) and the renderer in
[`src/ui/`](../src/ui/). Live audio offsets are in [PS5_OFFSETS.md](PS5_OFFSETS.md) (`seat-core`).

## 1. Scope, status and evidence classes

| Item | Status at the end of Phase 2 (v0.2) |
| --- | --- |
| Rendering path selection (sections 3–5) | Decided on workspace evidence. The selected GPU path is **not implemented**. Of its console prerequisites (section 12), R1 is answered by the Phase 2C read-only probe (fact 9) and R2 is confirmed as the main risk (fact 10, section 11). R3–R6 are open. |
| Coexistence rules (section 6) | Specified from the source of VI-Patch's known pieces, `gtavi-ps5-qol-payloads`, `ps5-mvexport` and `ps5-mvfg`. Not yet exercised on a console. The proposed mailbox range read all zero on a live session (fact 9). |
| `subs_format.h` | Complete. Used by `tools/build_ps5_subs.py` and `tests/subs_bin/` (`seat-core`). v0.2 adds header target checks, closest-duration matching and the police ambiguity flag without a layout change (section 8.4). |
| Renderer (`src/ui/`) | Complete and host-verified: 557 checks pass, also under UndefinedBehaviorSanitizer; SDR and HDR previews rendered. The cross-audit findings B1–B5 and A1–A5 are fixed (section 10.1). Compiles warning-free with the PS5 toolchain; its only external references are `memcpy`, `memset`, `strcmp`, `strlen`. |
| `config.ini` (section 7) | Parser, defaults and range checks implemented and tested. Hostile geometry is resolved by the zone invariants of section 4.7. |

v0.2 changes: Phase 2C platform facts 9 and 10; per-layer render records for double-buffered sets (section 4.4); zone invariants (section 4.7); header target validation and ranked wave matching (sections 8.3, 8.4); font subset and unsupported-script rules (section 9.1); cross-audit fixes and current measurements (sections 10, 11).

Every quantitative statement carries one of these marks:

- **[M]** measured in this workspace (host: AMD Ryzen 7 9850X3D, Windows 11, MSYS2 clang 23.1.6 `-O2 -mavx2`).
- **[W]** stated by the source code or notes of another project in this workspace (file cited).
- **[E]** an engineering estimate derived in this document; to be measured in Phase 2.
- **[U]** unverified; a research item.

### 1.1 Requirements

| Id | Requirement |
| --- | --- |
| T1 | No PC at runtime. |
| T2 | No `-1 GiB` GPU direct-memory game patch. |
| T3 | No flicker: every scanned-out frame carries either the complete previous overlay or the complete new one. |
| T4 | Less than 0.2 ms added to the game's frame (CPU render thread and GPU). |
| T5 | HDR10 (2:10:10:10, PQ, BT.2020, configurable paper white, default 203 cd/m²) and SDR (premultiplied RGBA8). |
| T6 | Coexistence with VI-Patch, `gtavi-ps5-qol-payloads`, `ps5-mvexport` and `ps5-mvfg`. |
| T7 | Native story subtitles are never covered (left zone: radio / music; right zone: police dispatch). |

## 2. Platform facts used by the design

1. **Flip call.** The game presents through `sceAgcDcbSetFlip(void *dcb, uint32_t video, int buffer_index, uint32_t mode, int64_t marker)` ([W] `ps5-mvfg/driver/ps5vk_private.h:2613`), called through the GOT slot at eboot `+0xa3eb6c0` ([W] `ps5-mvexport/mvexport_mod.cpp:75`, `ps5-mvfg/native/m3b3/m3b3c.c:60`). The call appends a flip packet to the game's draw command buffer (DCB). The flip executes when the GPU reaches that packet, not when the CPU makes the call. At call time the frame is typically not yet rendered.
2. **Precedent for in-DCB GPU work.** `ps5-mvexport` hooks this slot, records compute work into the game's DCB ahead of the flip ("inlines the selected grid and optional VGA4/VGA5 UI dispatch, stamps a separate GPU completion label, then forwards original sceAgcDcbSetFlip untouched") ([W] `mvexport_mod.cpp:1-15`). This is the mechanism the selected path reuses.
3. **Display buffers.** At 4K output: 3840 × 2176 texels (2160 visible + 16 padding rows), 4 bytes a texel, `64KB_R_X` tiling: 128 × 128 texel tiles of 64 KiB, 30 × 17 tiles, 33,423,360 bytes ([W] `ps5-mvfg/native/m3b3/menu_draw.h`). Inside a tile a 64-byte line holds a 4 × 4 texel block. The swizzle in [`subs_tile.h`](../src/ui/subs_tile.h) matches the `menu_draw.h` text [M].
4. **Pixel formats.** SDR 8-bit RGBA, or HDR 2:10:10:10 with PQ in BT.2020. `ps5-mvfg` distinguishes them by the top byte of the registered pixel format, 0x80 (8-bit) or 0x81 (10-bit) ([W] `loop_label_inline.inc`).
5. **Memory types.** The game makes one 6228 MiB type-1 (WC_GARLIC) allocation and about 6414 MiB of type-11 blocks. "Type 11 ... is NOT CPU-cached: ... CPU-copied 33 MB into/out of a type-11 pool in ~94 ms (~350 MB/s; 11.40 type 12: ~3.5 ms)" ([W] `ps5-mvfg/native/m2r/reg_shared.h:18-46`). Type 12 is GPU host-visible and CPU-cached.
6. **Late direct-memory allocation fails.** "the module's own direct-memory heap gets no chunks late in the game (2026-11-30: 79 tries, 0 chunks)" ([W] `m3b3/menu.inc:27-29`). Late allocation of the module region "EAGAINs on 13.00 despite free memory" ([W] `reg_shared.h:9-12`). `ps5-mvfg` therefore takes its memory at the game's startup `sceVideoOutRegisterBuffers2`. `ps5-mvexport` uses that pool, and both are used with the `-1 GiB` patch. This is the main platform risk for any GPU path without that patch (R2).
7. **`ps5-mvfg` owns the flips while its loop runs.** It replaces the game's flips with `sceVideoOutSubmitFlip` of its own buffers, and forwards the game's flips only when paused or stopped ([W] `m3b3/loop_label.inc:6-12`, `loop_label_inline.inc:1810,1846`). Its menu is blended on the CPU into every shown frame during the copy that `show()` makes anyway ([W] `menu.inc:20-22`).
8. **Scan-out planes.** The SDK's `libSceVideoOut` stub exports 169 functions [M]. Apart from the flip path, the only plane-related exports are the hardware cursor (`sceVideoOutCursorEnable`, `...SetImageAddress`, `...Set2xMagnify`, `sceVideoOutSysCursor*`) and functions with no documentation or workspace user (`sceVideoOutConfigureLayout`, `sceVideoOutSetAlphaControl`, `sceVideoOutSetGlobalBlendSpace`).
9. **The game's own display buffer table (Phase 2C, R1).** A read-only probe of a live `01.002.001` session ([M] by `seat-core`, [PS5_OFFSETS.md](PS5_OFFSETS.md) section "Phase 2C") found the swapchain state in the game's `.bss`, independent of `ps5-mvfg`:
   - Display configuration at eboot `+0x0E7BBA80`: `+0x04` width 3840, `+0x08` height 2160, `+0x14` mode `0x18` (HDR10), `+0x44` buffer count 2.
   - Buffer table at `+0x0E3BEE20`, six 32-byte records; word 0 of record *i* is buffer *i*'s address. Observed `0x1055C20000` and `0x1057C00000`: `0x1FE0000` = 33,423,360 B apart, exactly one 3840 × 2176 × 4 B buffer (fact 3).
   - Index of the buffer being presented at `+0x0E7BB968`: it alternated 0 ↔ 1 58 times in 1.48 s.
   - The proposed mailbox range `+0x0E7C5B00` (256 B) read all zero.

   The flip hook can therefore resolve `buffer_index` to an address, size and format from game memory alone. The mode value of an SDR session and the PS5 Pro layout are not yet recorded [U].
10. **Late direct memory is not available (Phase 2C, R2).** `sceKernelGetDirectMemorySize` reported `0x309600000` (≈ 12.15 GiB). A late `sceKernelAvailableDirectMemorySize` call from an external payload process returned `0x8002000C` (`ENOMEM`). Inside the game process of a session launched **with** the `-1 GiB` patch, `ps5-mvexport`'s module saw a largest free block of 866,123,776 B, yet its late SetFlip pool allocation still failed (`sf_pool_rc=-111`) ([M] by `seat-core`, `<SCRATCH_DIR>\gtavi-subs-probe\phase2c\export-evidence.txt`). A late in-game allocation of the layer memory cannot be assumed on a stock launch (section 11).

## 3. Rendering paths compared

### 3.1 Summary

| Path | Mechanism | Game-thread CPU / GPU cost | T3 flicker | T5 HDR + SDR | Extra memory | Verdict |
| --- | --- | --- | --- | --- | --- | --- |
| **A** | Chained `sceAgcDcbSetFlip` hook records a small compute blend into the game's DCB ahead of the flip | CPU < 5 µs [E]; GPU 0.03–0.12 ms [E] | None by construction (section 4.4) | Both; same integer blend as `ps5-mvfg` | ≈ 17.2 MiB GPU-visible at defaults (section 11) | **Selected baseline** (prerequisites R1–R6; R1 located, R2 high risk) |
| **B** | `ps5-mvfg` composites our tile layers in `md_copy_frame` | Runs on mvfg's present thread; 2.5–3.5 µs a tile on host [M] | None (mvfg's own present path) | Both (mvfg's formats) | None beyond A's layers | **Selected while mvfg's loop runs**; needs an mvfg-side change (section 5) |
| C | Draw into GTA VI's 3840 × 2176 RGBA8 UI layer before the game composites it | GPU, comparable to A [E] | None if ordered before the composite | Inherits the game's own UI HDR mapping | Comparable to A | Research (R15) |
| D | CPU read-modify-write of the display buffer | ≥ 11.6 ms of reads for the sample scene (section 3.2) | Races the GPU | — | — | Rejected |
| E | CPU write-only stores (opaque plates, no read-back) | Small store cost | Races the GPU | Loses translucency | — | Rejected |
| F | Own flip buffer: copy each frame, overlay, `sceVideoOutSubmitFlip` | Full 33.4 MB copy every frame | Flip ownership alters pacing | Both | ≥ 2 × 33.4 MB registered at startup | Rejected |
| G | Hardware scan-out plane (cursor or other layer) | None | None | Unknown | Small | Rejected / research |
| H | Separate `ps5vk` queue synchronized to the game's flip | ps5vk runtime + device pool | Cross-queue waits risk stalls | Both | ps5vk pool (≈ 1 GiB in mvexport / mvfg) | Rejected |

### 3.2 CPU access to display memory (paths D, E)

Two independent facts rule out CPU compositing at the flip hook.

1. **Timing.** The hook runs when the game records the flip. The GPU writes the frame later. Changing the frame on the CPU requires the GPU's completion, which means blocking the game's render thread or holding the flip on another thread. Holding the flip is path F, which is `ps5-mvfg`'s architecture.
2. **Read bandwidth.** Uncached type-11 reads ran at about 350 MB/s ([W] fact 5). Translucent compositing must read every destination texel under the layer:

| Pixels read back (4 B a texel) | Bytes | Read time at 350 MB/s |
| --- | ---: | ---: |
| One 128 × 128 tile | 64 KiB | 0.19 ms |
| One 1400 × 280 text band | 1.5 MiB | 4.5 ms |
| Sample scene, 62 tiles [M] | 3.9 MiB | 11.6 ms |
| Worst-case scene, 108 tiles [M] | 6.75 MiB | 20.2 ms |

The 0.2 ms budget allows about 70 KB of uncached reads: one tile. A cacheable mapping with explicit invalidation (`ps5-mvfg`'s `frame_copy` flushes the source with `CLFLUSHOPT` first, [W] `loop_label_inline.inc:342-378`) would remove the bandwidth limit but not the timing problem. The stock game's display buffer memory type is not established [U]. Write-only stores (E) avoid the read but still race the GPU. They also cannot produce the translucent veil and plates (T3, T5). Neither D nor E is used, and no component of this project reads a display buffer from the CPU.

### 3.3 Path F: an extra flip buffer

Each frame would be copied into a registered buffer of our own, overlaid, then flipped with `sceVideoOutSubmitFlip`. The copy moves 33.4 MB per frame, multiple milliseconds per frame on the CPU and much more than T4 allows. The buffers must be registered with `sceVideoOutRegisterBuffers2`, which needs ≥ 67 MB of direct memory at the game's startup. That is the allocation context `ps5-mvfg` relies on (fact 6). Owning the flips also excludes `ps5-mvfg`, which owns them during its loop. Rejected.

### 3.4 Path G: hardware planes

The cursor plane holds a small image; the exported 2× magnify control points the same way. AMD display engines typically limit hardware cursors to 256 × 256 texels or less [E], against the left zone's 1716 × 376 at 4K. The layout and alpha-control exports (fact 8) may concern the system compositor's own planes, but their parameters, privilege requirements and HDR blend behavior are undocumented and unused in the workspace [U]. A plane would remove all frame cost and is recorded as research item R16. It is not a Phase 2 baseline.

### 3.5 Path H: a separate ps5vk queue

`ps5vk` runs inside the game for `ps5-mvexport` and `ps5-mvfg`. It needs a device-memory pool (mvexport's comes from mvfg's 1.25 GiB startup pool, [W] `reg_shared.h:13-15`, `mvexport_mod.cpp:1762`) and a 32 MiB shader-compiler arena ([W] `mvexport_mod.cpp:1768`). Ordering its own queue after the game's frame and before scan-out requires the game's queue to wait on ours, or a CPU wait. Both risk stalls and contradict T2 and T4. `ps5vk` remains useful **offline**, as a source for the blend shader's binary (R3).

### 3.6 Path A: GPU blend in the game's command buffer

The hook writes a cache flush, a compute dispatch and a completion label into the game's DCB, then forwards the call, which appends the flip. The GPU executes these after the game's last write to the display buffer and before the flip, so the overlay and the frame cannot diverge (T3). The work is a few hundred bytes of commands on the CPU and a memory-bound element-wise pass on the GPU (section 4.5). It is the only path that meets T3 and T4 without owning the flips. This is mvexport's verified technique, applied to a different shader. Section 4 specifies it.

### 3.7 Path C: the game's UI layer

`ps5-mvexport` reads GTA VI's UI layer, a 3840 × 2176 RGBA8 target at mode-dependent GPU addresses, for its UI mask ([W] `mvexport_ui.h`). Blending subtitles into that layer before the game composites it would bring three benefits:

- The game's own HDR UI mapping would apply.
- `ps5-mvexport`'s UI mask and `ps5-mvfg`'s HUD handling would include the subtitles automatically, which prevents frame-generation warping.
- SDR and HDR would share one RGBA8 format.

At `sceAgcDcbSetFlip` time the composite has already been recorded, so C needs a hook point between the UI pass and the composite, at the DCB-submission level, plus per-mode address discovery. It is research item R15. The tile layer format is format-agnostic RGBA8 in SDR mode, so C can reuse the renderer unchanged.

## 4. Selected design: GPU blend at the flip (path A)

### 4.1 Components and threads (inside the game process)

| Component | Thread | Owner | Function |
| --- | --- | --- | --- |
| Wave tracker | Own low-priority thread, about 50–250 ms period | `seat-core` (`src/ps5`) | Reads the RAGE wave slots directly ([PS5_OFFSETS.md](PS5_OFFSETS.md)), matches subs.bin, publishes `SubFrameState` (seqlock). |
| Renderer | Own low-priority thread, woken by a state change or `next_event_ms` | `seat-arch` (`src/ui`) | `Renderer::render` → two sparse tile layers in the display format, written into the back layer set. Flushes CPU cache lines and publishes the set. |
| Flip hook | The game's render thread, inside `sceAgcDcbSetFlip` | Phase 2 | Picks the newest published set, writes the blend commands into the DCB, records the label value, forwards. |
| Watchdog | Tracker thread, 1 Hz | Phase 2 | GOT liveness and re-chaining (section 6.2), config reload. |

Running in the game process lets the tracker read game memory with plain loads, as `ps5-mvexport` and `ps5-mvfg` do with their in-game modules. In-game file I/O on `/data` is demonstrated by `ps5-mvexport` (`fopen("/data/ps5-mv-udp.txt")`, `mvexport_mod.cpp:604`). The renderer allocates nothing after `init` (one block, `Renderer::required_bytes`) and calls no OS function.

### 4.2 Layer format

A layer is a sparse list of 128 × 128 tiles in the display buffer's own `64KB_R_X` texel order (`TileLayer` in [`subs_tile.h`](../src/ui/subs_tile.h)):

- `col`: 64 KiB a tile. SDR: premultiplied sRGB RGBA8 (R in the low byte, A in the top byte). HDR: premultiplied 2:10:10:10 PQ BT.2020 codes.
- `alpha`: 16 KiB a tile, 8-bit coverage. HDR only, because the 2-bit alpha field cannot carry coverage.
- `tile_pos`: 16 bits a tile, `(ty << 8) | tx`.
- `opacity_q8`: zone-wide fade, 0..256.

Because the layer is in tile order, the blend is element-wise: destination dword *i* of tile (tx, ty) combines with layer dword *i*. The GPU shader needs no swizzle arithmetic, and `ps5-mvfg`'s tile-parallel `md_copy_frame` can consume the same layers (path B). The tile list omits every tile in which no texel's coverage rounds to a non-zero 8-bit alpha. The sample scene uses 30 + 32 tiles and the worst-case scene 52 + 56 tiles [M] (section 10).

### 4.3 Blend arithmetic

The blend is identical on CPU and GPU, and per texel matches `ps5-mvfg`'s menu blend:

- SDR, per 8-bit channel: `dst = sat(layer + (dst × (256 − a − a/128)) >> 8)`.
- HDR, per 10-bit channel: the same form in PQ code space, with `a` from the alpha plane. The destination's top 2 bits are preserved.
- Zone opacity *k* (0..256) scales both the layer and *a* first.

The scalar and AVX2 forms in [`subs_tile.cpp`](../src/ui/subs_tile.cpp) are bit-identical for k = 256, 160, 37 and 0 [M]. The GPU shader must reproduce `blend_tile_sdr_scalar` / `blend_tile_hdr_scalar` bit-exactly; the Phase 2 read-back test checks this (R3).

Blending in PQ code space is the convention of `ps5-mvfg`, and the design keeps it so paths A and B produce the same picture. It is not linear-light compositing: partially covered edge texels over bright backgrounds come out slightly darker than a linear blend. The shader could decode and re-encode PQ to blend in linear light at negligible GPU cost. That is deliberately not done in v0.1, so paths A and B stay identical and A stays testable against the CPU reference.

### 4.4 Command sequence, synchronization and buffering

Per flip, when the overlay is visible and the buffer address is known (R1, fact 9: the hook reads record `buffer_index` of the game's buffer table and the display configuration, and checks the index against the buffer count):

1. **Pre-blend flush.** The cache-flush / wait sequence `ps5-mvexport` emits before its own dispatch (`sceAgcCbReleaseMem` with its flush arguments). It makes the game's render-target writes to the display buffer complete and visible to compute. R4 verifies the exact cache actions.
2. **Shader setup.** Compute shader address and resource registers (from the R3 blob), and user data: layer set descriptor address, display buffer base, HDR flag.
3. **Dispatch.** `DISPATCH_DIRECT` with one workgroup a tile for left + right tile counts. Each workgroup reads its tile's `tile_pos`, then blends 16,384 dwords.
4. **Completion label.** `sceAgcCbReleaseMem` end-of-pipe write of a 64-bit frame counter to a label owned by the module, as `ps5-mvexport` does for its own label.
5. **Forward.** Call the next `sceAgcDcbSetFlip` in the chain with the unmodified arguments and return its result. The flip packet follows the blend in the same DCB, so the flip's own end-of-frame write-back covers the blended texels (verified in R4).

**Buffering.** Two layer sets, S0 and S1, live in GPU-visible memory. A set is in one of these states:

- `FREE`
- `WRITING` (renderer)
- `READY(seq)`
- `IN_FLIGHT(last_label)`

The hook takes the highest `READY` sequence and stamps the set `IN_FLIGHT` with the label value it records. The renderer writes only a set that is `FREE`, or `IN_FLIGHT` with `label ≥ last_label`. The GPU never reads a set while the CPU writes it, and a flip carries either the previous complete overlay or the new one (T3).

**Per-layer render records.** Each `TileLayer` records what it holds: the draw-list hash, the zone, the format and the renderer's configuration generation (`rendered_hash`, `rendered_zone`, `hdr`, `rendered_gen`; `rendered_gen = 0` means no content). `Renderer::render` skips a zone only when the layer passed for it already holds exactly the current content. A set that was in flight while the other set was updated is therefore brought up to date on its own turn, and alternating S0 / S1 never presents an empty or two-states-old zone. `layer_init` and `TileLayer::reset` clear the record; `Renderer::set_config` and `init` advance the generation, so every layer of every set is rewritten once after a configuration change. A layer belongs to one `Renderer`.

**Cache coherency.** Layer memory is CPU-written and GPU-read. With a CPU-cached mapping (type 12), the renderer writes back the dirty lines (`CLFLUSHOPT` + `SFENCE`, as `ps5vk_flush_cpu_cache` does) before publishing.

**Skip conditions.** The hook records no blend when:

- `SubFrameState` has `SUBS_STATE_F_HIDE`,
- both layers are empty,
- `buffer_index < 0`,
- the address or format of the flipped buffer is unknown,
- the zone opacity is 0.

Skipping never drops or delays the flip.

**Repeated flips.** If the game ever flips a buffer it did not re-render, a second blend would darken the overlay. GTA VI is expected to redraw the whole buffer every frame, which R8 verifies (pause menu, loading screens, photo mode). A per-index "frames since last blend" counter in the hook allows a fallback if the assumption fails.

### 4.5 Frame cost (T4)

| Cost | Sample scene (62 tiles) | Worst case (108 tiles) | Basis |
| --- | ---: | ---: | --- |
| Hook CPU time (copy ≤ 128 dwords, set bookkeeping) | < 5 µs | < 5 µs | [E] |
| GPU memory traffic (HDR: 64 KiB dst read + 64 KiB dst write + 64 KiB layer + 16 KiB alpha a tile) | 12.6 MiB | 21.9 MiB | [E] |
| GPU time at an assumed 224 GB/s effective (half of base PS5's 448 GB/s peak) | 0.06 ms | 0.10 ms | [E] |
| Fixed flush + dispatch overhead | 0.01–0.03 ms | 0.01–0.03 ms | [E] |
| **Total added to the frame** | **≈ 0.07–0.09 ms** | **≈ 0.11–0.13 ms** | [E], to be measured (R6) |

Rendering does not run on the game's threads. On the host it takes 7.1–9.2 ms after a content change (206 glyphs rasterized cold), 3.3–4.2 ms warm, and 0.21–0.26 ms for an unchanged frame (layout and hash only) [M], over three runs on a host with varying background load. PS5's Zen 2 cores are expected to be 2–3× slower [E]. Content changes come at cue boundaries, seconds apart. During a fade (220 ms default) the renderer re-renders on its own thread at up to the display rate; frames it cannot finish in time keep the previous set (no flicker, a coarser fade).

R6 measures the GPU cost with end-of-pipe timestamps written before and after the dispatch. Acceptance requires ≤ 0.2 ms at the worst-case scene on base PS5.

### 4.6 HDR and output format

- `output = auto` follows the display mode in the game's display configuration (fact 9: `0x18` is HDR10) or, where known, the flipped buffer's pixel format (R1). `sdr` and `hdr` force one, for diagnostics or when detection is unavailable.
- HDR pipeline: sRGB-encoded design colour → linear BT.709 → BT.2020 (BT.2087 matrix) → × `paper_white_nits` → PQ (SMPTE ST 2084) → 10-bit code, premultiplied as `(pq × a + 127) / 255`.
- The PQ LUT has 4096 entries indexed by √linear × 4095. At paper white 203 it equals `ps5-mvfg`'s `g_mf_pq` in all 4096 entries [M]. The worst PQ round-trip relative error from 0.005 to 10,000 cd/m² is 1.64 × 10⁻¹³ [M].
- At the default 203 cd/m² (BT.2408 graphics white), the brightest overlay texel, text `#FAFAFA`, is PQ code 589 ≈ 193.6 cd/m² [M]. The game's own HUD brightness is set by its HDR calibration. Users match it with `paper_white_nits` (80–1000).

### 4.7 Placement and resolution

All geometry is in reference pixels of a 3840 × 2160 screen and scales by `height / 2160`. The right zone's height is bounded by the tallest plate the loaded faces can produce: two primary lines, one source line and one metadata line, measured with each face's own line metrics. `zone_areas(cfg, w, h, left, right, fonts)` takes the faces; without them it assumes nominal metrics (CJK face 1.0 em, Latin face 1.4 em ascent + descent). Zones at the defaults [M]:

| Target | Left zone [x0 y0 x1 y1] | Right zone (nominal metrics) | Native subtitle band |
| --- | --- | --- | --- |
| 3840 × 2160 | [0 1184 1716 1560] | [2716 420 3772 1100] | y ≥ 1760 |
| 2560 × 1440 | [0 789 1144 1040] | [1811 280 2515 732] | y ≥ 1173 |
| 1920 × 1080 | [0 593 858 780] | [1358 210 1886 549] | y ≥ 880 |

With the preview faces (Source Han Sans SC Medium, Roboto Condensed Medium) the right zone at 3840 × 2160 is [2716 420 3772 1059] [M]. `build_layout` resolves the zones once per frame with the `GlyphCache`'s faces, and enforces three invariants whatever `config.ini` requests (T7):

1. **Native band.** No draw command reaches y ≥ `height − native_safe_top × height / 2160`. The left zone is lifted above the band together with its veil padding, and is kept on screen. The right zone is moved up as far as `right_top` allows. If it is still too tall, it keeps the header and as many plates as fit (`LayoutResult::right_lines`); the oldest lines are not shown. If not even one plate fits, the right zone is not drawn.
2. **No shared display tile.** Where the two zones' tile rows meet, their tile columns are separated in this order: the right zone narrows, not below 560 (the `right_width` minimum), so that the left text keeps its width; then the left zone ends before the right zone's first tile column, veil first, then text, not below 480 (the `left_width` minimum). If both minimums do not fit side by side, the right zone keeps its width and moves above or below the left zone, whichever leaves more room. Every edge carries a one-pixel margin for anti-aliased rims.
3. **Containment.** Every draw command of a zone lies inside that zone's area (`LayoutResult::left_area` / `right_area`). The layout keeps to it by construction: plates that would cross the area bottom are not drawn, and the title pill's text widths are bounded by the zone width. A command that would still cross it is cut (rectangles) or left out (glyphs) and counted in `LayoutResult::clipped`; the veil's own cut at its area is by design and not counted.

The tests cover the two audit configurations (`native_safe_top = 1080`, `right_top = 1800`, `hud_font_px = 72`, `lines = 4`; and `right_x = 1800`, `right_top = 1200`, `right_width = 1600`), a configuration that needs the vertical fallback, and 300 random configurations at 2160 and 1080 lines (600 cases). They check the band, tile disjointness from the draw list and from rendered layers, a composite with no texel in the band, and `clipped = 0`.

The right zone sits below the wanted level and cash readout and above the minimap row. The left zone sits above the minimap. With VI-Patch's ultrawide pieces the picture area may be letterboxed, and aspect-aware placement is R12. The buffer size comes from the game's display configuration (fact 9), R13.

## 5. Frame generation and capture interop

### 5.1 `ps5-mvfg` (on-console frame generation): path B

While `ps5-mvfg`'s loop runs, a SetFlip hook installed **below** it is not called (fact 7), so path A shows nothing. A hook installed **above** it blends into the game's real frames before mvfg copies them. The text is then visible, but mvfg's generated frames interpolate it with the background motion. The amount of resulting warping is unmeasured [U].

The artifact-free form is path B. mvfg adds our two layers to the `md_layer` list it already blends into every shown frame (real and generated) during `md_copy_frame`. The formats, tile order and blend formula are the same (section 4.3). In that mode our hook stops blending. Path B requires a change in `ps5-mvfg`, which this project does not own. The proposed rendezvous is a mailbox:

| Field | Meaning |
| --- | --- |
| Location | eboot `+0x0E7C5B00`, 256 bytes: inside the free `.bss` gap `0x0E7C5A70..0x0E7C6000`, between gfx-unlock's block (ends `0x0E7C5A70`) and mvfg's `reg_shared` (`0x0E7C6000`), with ≥ 32-byte margins. gfx-unlock reports `0x0E7C5908..0x0E7C6000` as verified free before its own claim. |
| Claim | Read 256 bytes. Require all zero, or our magic with a stale heartbeat. Write the body, then the magic last. |
| Body | `magic 'G6MB'`, `version`, `size`, `seq` (seqlock), `heartbeat_ms`, `flags` (`OWNER_LIVE`, `CONSUMER_COMPOSITES`), per zone `{col_va, alpha_va, pos_va, count, opacity_q8}` for the current `READY` set, `hdr`, `consumer_seq` (consumer's last-read set, keeps that set out of reuse). |
| Status | **Provisional**: requires agreement with the `ps5-mvfg` and `gtavi-ps5-qol-payloads` maintainers before use. |

Without mvfg's cooperation the rule is: install above mvfg and accept possible generated-frame warping. Subtitles stay visible on real frames.

### 5.2 `ps5-mvexport` (PC frame generation)

`ps5-mvexport` derives its UI mask from the game's UI layer, which does not contain our overlay. PC-side frame generation may therefore treat subtitle text as scene content. Two remedies are proposed to its maintainers:

- Read our layers' alpha through the same mailbox and add it to the mask.
- Path C over the long term.

Neither affects correctness on the console.

## 6. Coexistence rules

### 6.1 Resources

Addresses are eboot-relative (add the module base, observed `0x400000`).

| Resource | VI-Patch | QoL payloads | `ps5-mvexport` | `ps5-mvfg` | gtavi-subs |
| --- | --- | --- | --- | --- | --- |
| `sceAgcDcbSetFlip` GOT `+0xa3eb6c0` | — | — | Hook; forwards; refuses an original inside the eboot; restores its saved original at stop | Hook; replaces flips while its loop runs; refuses a GOT value that is 0, its cave, or inside the eboot | **Chained hook (rules below)** |
| `scePadReadState` GOT `+0xa3ea780` | — | — | Optional anti-lag hook | Menu pad hook | Not used |
| `sceVideoOutRegisterBuffers2` GOT `+0xa3eaa28` | — | — | — | Startup reghook | Not used (except R1 option c) |
| `sceAgcDriverSubmitDcb` GOT | — | — | — | `dcbprobe` (UI layer search) | Not used |
| Fallback upscaler vtable (`MV_VT_FALLBACK`, `+0xa34c4e0`), slot 13 | — | — | Hook | — | Not used |
| `.text` padding `0x8f69300..0x8f6c000` | Ultrawide `0x8f6a220`/76, FOV `0x8f6a270`/302 and `0x8f6bfa8`/80, Weather `0x8f6a400`/506, Hidden settings `0x8f6b880`/79 | mandy `0x08F6A980`/500; easy-gun `0x08F6AE70..0x08F6AF6B`; gfx-unlock `0x08F6BC70`/346 | — | reghook `0x8f6a000`/3877, stubs `0x8f6af80`/`0x8f6afa0`, threadblob `0x8f6b000`/2068 (relocatable, `cave_layout.h`) | **Nothing resident** |
| `.bss` tail `0x0E7C54E8..0x0E7C8000` | — | mandy `0x0E7C5600`; gfx-unlock `0x0E7C5910..0x0E7C5A70` | — | `reg_shared` `0xe7c6000`, `alloc_shared` `0xe7c7000` | Mailbox `0x0E7C5B00`/256 (provisional) |
| Direct memory | — | — | 16 KiB late type 12 + mvfg pool | 1.25 GiB pool + buffers at startup (with the `-1 GiB` patch) | ≈ 17.2 MiB GPU-visible (R2); no `-1 GiB` patch |

Sources: `ps5-mvfg/native/one/cave_layout.h` (VI-Patch and mvfg pieces), `gtavi-ps5-qol-payloads/README.md` and `gfx-unlock/REVERSE_ENGINEERING.md:114`, `mvexport_mod.cpp:1-15,75-83,1522,1906,1919`, `m3b3c.c:448-468`, `menu.inc:7`.

### 6.2 `sceAgcDcbSetFlip` chaining protocol

- **C1. Location.** The hook entry lives in the module's own mapping, outside `[base, base + 0xe7c8000)`. `ps5-mvexport` (`mvexport_mod.cpp:1919`) and `ps5-mvfg` (`m3b3c.c:466`) both refuse to chain onto a value inside the eboot, so this is what lets either install after us.
- **C2. Install.** Read the slot value *v*. Reject 0 and values inside the eboot (lazy PLT stub, as `ps5-mvfg` does). Store *v* as `next`, then publish with a 64-bit compare-and-swap of *v* → hook; if the swap fails, the previous `next` is put back. Toggle page protection only around the write and restore it afterwards, as mvexport does.
- **C3. Forwarding.** Forward exactly once per call, with the unmodified arguments, and return `next`'s return value. A flip is never dropped, delayed or duplicated.
- **C4. Re-entrancy.** An owner word (the thread's `pthread_self`; no TLS, which faults for module threads in this process) is claimed by CAS and held across the forward. A call that finds the word held by its own thread was reached again from inside that forward, so the chain loops back to the hook. That call forwards directly to the platform `sceAgcDcbSetFlip`, the chain's end. This cuts the loop, and every hook on it has run once. A concurrent call from another thread forwards along the chain without blending.
- **C5. Liveness re-chaining.** The watchdog counts hook invocations. The slot may hold the platform `sceAgcDcbSetFlip` itself (the module's own import of that symbol gives the address) **and** the hook may not have run for 2 s while the game presents. Then we were cut out, for example by `ps5-mvexport` restoring its saved original at stop, and the watchdog re-installs with C2. The watchdog never chains above any other value. Such a value may be a hook that still holds ours as its `next` and only skips it for a while, as `ps5-mvfg` does while it composites. Chaining above that hook would close a loop. This rule replaces the mailbox `CONSUMER_COMPOSITES` condition, which is not visible to this module.
- **C6. Uninstall.** CAS hook → `next` only if the slot still holds the hook. Otherwise switch the hook to pass-through: it forwards, never blends, and stays mapped until process exit. Code that may sit inside another hook's chain is never unmapped.
- **C7. Preferred order.** VI-Patch and QoL payloads (static), then `ps5-mvexport` / `ps5-mvfg`, then gtavi-subs. Any order is safe under C2–C6.

### 6.3 Other rules

- **K1.** No resident bytes in `.text` padding. If the injection method needs a transient loader piece, as `ps5-mvfg`'s threadblob does, its placement follows `cave_layout.h`'s `cl_place` rules: CL_LO..CL_HI, every non-padding byte taken, the five VI-Patch pieces taken whole, the QoL ranges above passed as extra taken ranges, 32-byte margins, 0x40 alignment. The piece is verified zero before writing and zeroed after use.
- **K2.** No write to game data. The tracker reads the RAGE wave pool read-only. The only `.bss` write is the mailbox (when adopted, verify-zero first).
- **K3.** No `sceVideoOut*` call that changes state: no buffer registration, flip rate, output mode or submit. No `scePadReadState`, `SubmitDcb`, upscaler or allocator hook.
- **K4.** No audio interaction: Dolby Atmos output and DualSense speaker audio are untouched (T1, SPEC section 1).
- **K5.** No allocation from the game's own pools or heaps beyond the module's declared budget (section 11). No `-1 GiB` patch.
- **K6.** Every failure (address unknown, allocation refused, GOT unexpected) degrades to "no overlay, flips forwarded". Nothing fails toward the game.

## 7. `/data/gtavi-subs/config.ini`

`parse_config` in [`subs_config.cpp`](../src/ui/subs_config.cpp) implements the schema below.

**Syntax.** INI: `[section]` and `key = value` lines. Section and key names are case-insensitive. Full-line comments start with `;` or `#`; an inline comment is `;` or `#` preceded by a blank. A UTF-8 BOM is accepted. Booleans are `on/off`, `true/false`, `yes/no` or `1/0`. Numbers are decimal integers. An absent key keeps its default.

**Error handling.** Unknown sections, unknown keys, bad values and over-long paths are reported (`ConfigIssue`: line and kind) and ignored. A number outside its range is clamped and reported. The parser never fails as a whole.

**Geometry.** Geometry keys are reference pixels of 3840 × 2160, scaled by `height / 2160` (section 4.7).

| Section | Key | Type / range | Default | Meaning |
| --- | --- | --- | --- | --- |
| `channels` | `radio` | bool | `on` | Radio DJs, talk, adverts (left zone) |
| | `music` | bool | `on` | Song lyrics + title pill (left zone) |
| | `police` | bool | `on` | Police dispatch HUD (right zone) |
| `text` | `mode` | `bilingual` \| `zh` \| `src` | `bilingual` | Chinese line with the original line under it, Chinese only, or original only. A missing Chinese line falls back to the original line. |
| | `script` | `hans` \| `hant` | `hans` | Script the installed subs.bin was built for (`G6SB_F_ZH_HANS` / `_HANT`); a mismatch is reported. The renderer does not convert scripts. |
| `style` | `font_px` | 24–96 | 54 | Chinese line size (the original line is `secondary_pct` of it) |
| | `secondary_pct` | 50–100 | 72 | Original-line size, % of `font_px` |
| | `hud_font_px` | 20–72 | 34 | Police HUD text size |
| | `backdrop_opacity` | 0–100 | 60 | Veil and plate opacity, % (60 = the design value) |
| | `text_opacity` | 10–100 | 100 | Text opacity, % |
| | `show_title` | bool | `on` | Station / song title pill |
| `hdr` | `paper_white_nits` | 80–1000 | 203 | Luminance of design white in HDR (BT.2408 default) |
| | `output` | `auto` \| `sdr` \| `hdr` | `auto` | Follow the display buffer format, or force one |
| `layout` | `left_x` | 0–1800 | 96 | Left zone text start from the left edge |
| | `left_bottom` | 0–2000 | 640 | Left zone bottom above the screen bottom (raised to ≥ `native_safe_top` + 40; lowered to keep the zone on screen) |
| | `left_width` | 480–1900 | 1400 | Left zone wrap width (narrowed, not below 480, where the zones would share a display tile) |
| | `right_x` | 0–1800 | 96 | Right zone margin from the right edge |
| | `right_top` | 0–1800 | 420 | Right zone top (moved up so the zone ends above the native band; plates that still do not fit are not shown) |
| | `right_width` | 560–1600 | 1000 | Right zone width (narrowed, not below 560, where the zones would share a display tile) |
| | `native_safe_top` | 0–1080 | 400 | Height of the native subtitle band at the bottom; never drawn over |
| `police` | `lines` | 1–4 | 3 | Dispatch plates shown at once (newest on top) |
| | `hold_ms` | 500–30000 | 5000 | Time a plate stays after its audio ends |
| `timing` | `title_hold_ms` | 0–60000 | 6000 | Title pill display after a track starts |
| | `fade_ms` | 0–2000 | 220 | Fade duration (police plates enter in `fade_ms` + `fade_ms`/2) |
| | `cue_linger_ms` | 0–5000 | 600 | Time a finished lyric / radio line stays when no next cue follows |
| `memory` | `glyph_cache_kib` | 512–4096 | 1536 | Glyph atlas size (section 9.2) |
| `paths` | `font` | path, < 96 bytes | `/data/gtavi-subs/font.ttf` | CJK font (TrueType, OpenType CFF or TTC) |
| | `latin_font` | path | (empty) | Optional Latin face for the original-language lines |
| | `subs` | path | `/data/gtavi-subs/subs.bin` | Subtitle database |

`format_default_config` produces the default file. The tests check that it round-trips through the parser to the defaults:

```ini
; gtavi-ps5-native-subs configuration (docs/RENDER_ARCH.md section 7)

[channels]
radio = on
music = on
police = on

[text]
mode = bilingual
script = hans

[style]
font_px = 54
secondary_pct = 72
hud_font_px = 34
backdrop_opacity = 60
text_opacity = 100
show_title = on

[hdr]
paper_white_nits = 203
output = auto

[layout]
left_x = 96
left_bottom = 640
left_width = 1400
right_x = 96
right_top = 420
right_width = 1000
native_safe_top = 400

[police]
lines = 3
hold_ms = 5000

[timing]
title_hold_ms = 6000
fade_ms = 220
cue_linger_ms = 600

[memory]
glyph_cache_kib = 1536

[paths]
font = /data/gtavi-subs/font.ttf
latin_font = 
subs = /data/gtavi-subs/subs.bin
```

The file is read at start. The watchdog may re-read it when its modification time changes; `Renderer::set_config` applies a new configuration at the next render. A change of `glyph_cache_kib` or the font paths requires a restart of the module.

## 8. Data flow

### 8.1 `SubFrameState`

The fixed 312-byte, position-independent snapshot defined in `subs_format.h`:

- **Media slot** (left zone): channel, track, title / meta strings, position, current and previous cue, timing stamps.
- **Police slot** (right zone): up to 4 lines, newest first, each with its dispatch code, unit, location, vehicle, colour, role, priority, flags (`SUBS_POLICE_F_ACTIVE`, `SUBS_POLICE_F_AMBIGUOUS`) and first-seen / last-seen stamps. The slot carries the stack's priority and category (header tone and category tag).

**Publishing.** Seqlock: the writer stores `seq` odd, writes the body, then stores `seq + 1` with release order. The reader copies between two acquire loads and retries when they differ or are odd.

**Clock.** All times use one monotonic u32 millisecond clock, compared as `(int32_t)(a − b)`. The renderer evaluates fades at its own frame time on that clock. `SUBS_STATE_F_PAUSED` freezes animation at `now_ms`.

**Visibility.** `SUBS_STATE_F_HIDE` hides both zones. Detection of the pause menu, map, cutscenes and loading screens belongs to the tracker (R7).

**Strings.** Every `*_off` is an offset into the subs.bin string pool identified by `db_generation` (its `content_crc32`).

### 8.2 Renderer entry point

`Renderer::render(state, TextSource, now_ms, hdr, left, right, out)` builds the layout, which is a pure function of state, configuration and time. It hashes each zone's draw list, and re-rasterizes and packs only a zone whose hash or format changed. `out` reports the following:

- `changed[2]`: whether each zone's layer was rewritten.
- Tile counts per zone.
- `animating`: a fade or slide is in progress, so render again next frame.
- `next_event_ms`: when a still picture starts changing.
- Glyph misses.

### 8.3 subs.bin residency

`seat-core`'s compiler output for the 2026.12.7 databases ([W] `tools/README.md`):

| Image | File size | Header + tables | String pool (inflated) |
| --- | ---: | ---: | ---: |
| `subs.bin` (LZ4 pool) | 94,416,985 B | 69,783,312 B (66.6 MiB) | 67,108,864 B (64 MiB, the `G6SB_STRINGS_MAX` cap) |
| `subs.raw.bin` (raw pool) | 136,892,176 B | same | same |

Loading either image whole costs 130.6 MiB of memory, which is not acceptable inside the game process (fact 6, section 11). The police channel dominates: 1,112,704 wave keys, 1,112,690 tracks, 1,112,690 cues. The LZ4 image saves disk space only, because its single-block pool must be inflated whole.

The console reader therefore works **on demand from the raw image**:

- **Wave keys.** A resident sparse index (every 256th key's `(mode, stream_id)`: 4,370 entries × 8 B ≈ 34 KiB), then one 4 KiB `pread` per lookup.
- **Tracks, cues and police metadata.** Read per match. A track's cue group is at most a few KiB.
- **Strings.** Fetched by offset with a small block cache (proposed 256 KiB–1 MiB LRU of 4 KiB blocks).
- **Validation.** CRC and table validation run once at start as a streamed pass with a fixed buffer (the header's inline validators assume an in-memory image, so `src/ps5` needs a streamed form). `g6sb_validate_header` (O(1), 96 bytes) also rejects an image built for another target with `G6SB_ERR_TARGET`: `title_id` other than `"PPSA38500"` NUL-padded to 12 bytes, `game_version` 0, or `duration_tol_ms` above `G6SB_DURATION_TOL_MAX` (1000; v1 builds use 4). The loader additionally compares `game_version` with the running executable's version. All current images (`subs.bin`, `subs.raw.bin`, `subs.hant.bin`, `subs.hant.raw.bin`) pass [M].

The renderer supports this without a resident pool. `TextSource` gives it either a contiguous pool or a `fetch(ctx, off)` callback, and the strings of one snapshot must stay valid for the duration of one `render` call. The test suite checks that both forms produce identical draw lists. A file mapping (`mmap` of the pool range) is an alternative if available in the game process (R11).

### 8.4 Wave matching and ambiguity

`g6sb_match_wave` returns every track a live wave can be (same mode and stream id, stream index equal or wildcard, duration within the header's tolerance) in table order. The police channel has many such collisions: 443 of 529 same-duration pairs and 6,513 of 7,230 tolerance-overlapping pairs carry different text ([M], `docs/AUDIT-seat-core-p1p2.md` M2). `g6sb_match_wave_closest` ranks the same candidates for a pick:

- order: ascending |key duration − wave duration|, ties in table order, each track once at its closest key (the first 16 distinct candidates in rank order are exact);
- outputs: track indices, optionally their duration differences, and a verdict: `G6SB_MATCH_NONE`, `_UNIQUE`, `_NEAR` (several, the first strictly closest) or `_TIED` (at least two equally close: the pick is a guess).

With `_NEAR` or `_TIED` the producer shows the first candidate and sets `SUBS_MEDIA_F_AMBIGUOUS` or `SUBS_POLICE_F_AMBIGUOUS` (`0x02`, a free bit of the existing flags byte: `SubPoliceLine` stays 48 bytes and `SubFrameState` 312). The existing `g6sb_match_wave` is unchanged.

**Proposals for `G6SB` v2 (contract owners: `seat-arch` + `seat-core`, not applied in v1).**

- Chunked LZ4 pool: 64 KiB independently compressed chunks plus a chunk offset table, for random access to a compressed pool.
- Lift `G6SB_STRINGS_MAX` for demand-paged readers, so full bilingual pools fit: 138.8 MB measured ([W] `tools/README.md`).

## 9. Text, fonts and the glyph cache

### 9.1 Font loading and rasterization

- **No pre-baked bitmaps.** The font file is the only text asset. Glyphs are rasterized on demand with `stb_truetype` v1.26 (MIT / public domain). It is a byte-identical copy of imgui's `imstb_truetype.h`, SHA-256 `941a95c9…6780`, provenance in [`third_party/README.md`](../src/ui/third_party/README.md). Its allocator, math and assert hooks are bound to a 512 KiB arena and to the project's libm-free math. TrueType (`glyf`), OpenType CFF and TTC collections are supported. The preview rasterizes Source Han Sans SC Medium (CFF, 15.8 MiB) with a peak arena use of 29.8 KiB [M].
- **Input checks.** `stb_truetype` is not hardened against malformed fonts. `sfnt_sane` first validates the table directory bounds and requires `cmap`, `head`, `hhea` and `hmtx`. The font is a local file chosen by the console owner, and the remaining parser risk is accepted on that basis.
- **Face assignment.** Face 0 is the CJK font (`paths.font`), face 1 the optional Latin font (`paths.latin_font`). Latin script prefers face 1 when present. A code point missing from the preferred face falls back to the other.
- **Unsupported scripts.** A source-language line, title, artist, chip or metadata item that contains a code point neither face has (`text_renderable`; controls, zero-width characters and variation selectors excepted) is treated as absent, so it is left out whole instead of being drawn with holes. In source-only mode the Chinese line is shown instead. With the default faces 114 such code points occur, all in source lines: Devanagari 51 (1,033 uses), Thai 35 (131), Arabic 13 (25), Ethiopic 15 (28) ([M], AUDIT-seat-core-p1p2 A4). A Chinese line is drawn even if one of its code points is missing, because the recommended subset covers all of them.
- **Recommended font file.** A subset of an OFL CJK face (for example Source Han Sans SC Medium) generated from the installed image's own code points, not from a character list: the 2026.12.7 image's Chinese text uses 3,806 distinct ideographs, 71 of them outside GB 2312 (1,143 occurrences, including traditional forms) ([M], AUDIT-seat-core-p1p2 A3). `tools/subset_font.py` (`seat-core`) collects the string pool's code points plus a fixed UI list; it reduces the face from 15.8 MiB to 888,936 bytes [W] `tools/README.md`. The fixed list must contain `SUBS_UI_FIXED_TEXT` from [`subs_layout.h`](../src/ui/subs_layout.h): every code point the layout draws on its own (role badges, header label, `DISPATCH`, category tags, separators, the ellipsis). A test checks that the layout draws no other fixed code point. The full face, 15.8 MiB [M], also works at that memory cost. Fonts are user-installed and not distributed with the binaries.

### 9.2 LRU glyph atlas

Each glyph is stored as two 8-bit planes: fill coverage and a halo (outline) plane, a dilated anti-aliased disc of radius `clamp((px × 6 + 50) / 100, 1, 8)`. Glyphs live in 64 KiB pages of one cell-size class each:

| Cell class (px) | 24 | 32 | 48 | 64 | 96 | 128 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Cells a page | 56 | 32 | 14 | 8 | 3 | 2 |
| Default uses (2160 lines) | — | Title pill (28 px) | Original line (39 px), HUD (34 px) | Chinese line (54 px) | Larger `font_px` | Largest `font_px` |

A request takes a cell in this order:

1. A free cell of its class.
2. A free page.
3. The least recently used cell of its class not used in the current frame.
4. The least recently used page of another class (page steal).

Glyphs used in the current frame are never evicted. When nothing is evictable the glyph is reported as a miss and not drawn. Lookup is an open-addressing hash with backward-shift deletion.

**Budget.** The default 1536 KiB (24 pages) held the sample scene in 14 pages (204 glyphs) and the worst-case scene (two-line lyric, four two-line dispatch plates) with 0 misses [M]. A stress test of 15,313 misses, 15,193 evictions and 3 page steals stays consistent [M]. The configurable range is 512–4096 KiB.

### 9.3 Line breaking

The input is validated UTF-8. CJK text breaks between any two characters except where kinsoku rules forbid it: no break before closing punctuation such as `，。！？）」』`, and none after opening punctuation such as `（「『`. Latin text breaks at spaces and after hyphens, with an emergency character break for over-long words. A forced `\n` is honoured.

A balanced wrap finds by binary search the narrowest width that keeps the greedy line count, so a two-line lyric splits evenly. Text beyond `max_lines` is truncated with an ellipsis. Same-face Latin pairs are kerned.

## 10. Renderer implementation and host verification

| File | Content |
| --- | --- |
| `subs_math.h` | libm-free `sqrt` / `floor` / `exp2` / `log2` / `pow` / `cos` / `acos` (worst relative error 5.68 × 10⁻¹⁴; cos 7.77 × 10⁻¹⁶) [M] |
| `subs_color.*` | sRGB, BT.709 → BT.2020, PQ encode / decode, `ColorLut`, SDR / HDR packing |
| `subs_tile.*` | `64KB_R_X` swizzle, `TileLayer`, scalar + AVX2 tile blends (bit-identical), detile helpers |
| `subs_glyph.*` | `GlyphSource` interface, LRU atlas |
| `subs_font_stb.*` | `stb_truetype` source with arena, TTC / CFF support, sanity checks |
| `subs_text.*` | UTF-8, script classes, kinsoku, wrapping, balancing, ellipsis, kerning, `text_renderable` |
| `subs_draw.h`, `subs_raster.cpp` | Draw list (rounded rect with stroke, veil ramp, glyph), per-tile rasterizer to premultiplied RGBA16, tile packing |
| `subs_layout.*` | Zone resolution and invariants (section 4.7), left-zone layout (veil, title pill, cue cross-fade), right-zone layout (header card, plates, enter / hold / fade), `TextSource`, `SUBS_UI_FIXED_TEXT` |
| `subs_render.*` | `Renderer`: one memory block, per-layer change detection (section 4.4), layers |
| `subs_config.*` | `config.ini` parser and default writer |

**Visual design.** Restrained dark glass, following the reference overlays (`PoliceChannelOverlay.qml` and the lyric overlay).

Left zone (radio / music):

- No plate. A soft horizontal veil from 0.24 opacity to 0 towards the screen centre.
- `#FAFAFA` text with a dark halo outline (3 px at the default 54 px size) and a soft drop shadow.
- Title pill with an accent bar (amber for radio, pink for music) and an equalizer or live-dot mark.

Right zone (police):

- Translucent `#101113` plates (0.60 at the default `backdrop_opacity`) with a 1.5 px (reference) white outline at 0.18.
- Role rails and badges in the reference's role colours (dispatch `#E9E0C6`, officer `#91B6DF`, air `#7FC7D0`).
- A header card with the dispatch code and unit chips, a priority-toned outline and a critical `#ED2939` chip. The stack's category (报案, 追捕, 搜索, 增援, 解除; none for the general category) is a quiet outlined tag in the priority tone after `DISPATCH`. A narrow header drops the unit chip first, then the tag, then the code chip.
- Metadata row: location, then colour and vehicle. Colour and vehicle are joined directly when both sides are CJK and with a space otherwise (`black SUV`, `黑色 SUV`, `黑色双门跑车`).
- At most `lines` plates, newest on top. A new plate first opens its slot (`fade_ms` / 2), then fades in, so it never overlaps the older plates (tested).

**Host results** (`bash tests/ui/build_host.sh`, 557 checks, 0 failed) [M]:

- PQ:
  - Round trip as in section 4.6.
  - All 1024 codes survive code → cd/m² → code.
  - Paper white 203 → code 594 = LUT top.
  - LUT matches `ps5-mvfg`'s `g_mf_pq` in 4096 of 4096 entries; `g_mf_srgb_lin` worst difference 7.5 × 10⁻⁸.
- Swizzle matches `menu_draw.h`. AVX2 blend equals scalar.
- Host blend (cached memory): about 3.7–4.0 µs a tile HDR and 2.8 µs SDR in unloaded runs; 62 tiles in 0.17–0.21 ms.
- Layout:
  - No zone overlaps another zone or the native band at 2160, 1440 or 1080 lines, including under the hostile and random configurations of section 4.7.
  - Each zone's draw commands stay inside its reserved area.
  - Modes, channel switches and fades behave as specified.
  - The callback `TextSource` equals the contiguous pool.
- Preview (Source Han Sans SC Medium + Roboto Condensed Medium, 3840 × 2160):
  - Sample scene: 30 + 32 tiles, 737 draw commands, 0 glyph misses, 0 tile overflow.
  - Worst case: 52 + 56 tiles (8.44 MiB HDR), 1458 draw commands, 0 glyph misses.
- UndefinedBehaviorSanitizer (`-fsanitize=undefined -fno-sanitize-recover=all`, clang 23.1.6, static UBSan runtime): the test binary (557 checks) and the preview with both real faces run with 0 reports. A deliberate signed-overflow probe aborts under the same flags, so the runtime is active.

**PS5 compile** (`tests/ui/check_ps5_compile.sh`) [M]:

- All nine objects compile with `-Werror` through `prospero-clang18` (target `x86_64-sie-ps5`, SDK sysroot). That wrapper drives the installed clang 23.1.6, the same arrangement as `ps5-mvexport`'s build.
- Totals: 75.4 KB `.text`, 10.0 KB read-only and initialized data, no `.bss`, no TLS.
- External symbols: `memcpy`, `memset`, `strcmp`, `strlen` only.
- `subs_format.h` compiles as C11 with `-Wpedantic -Werror`.

### 10.1 Cross-audit fixes

The findings of `docs/AUDIT-seat-arch-p1.md` (B1–B5, by `seat-core`) and the `seat-arch` follow-ups of `docs/AUDIT-seat-core-p1p2.md` (A1–A5):

| Id | Finding | Fix | Regression test (`test_ui.cpp`, section "audit fixes") |
| --- | --- | --- | --- |
| B1 | Change detection was per renderer, so alternating layer sets skipped zones the other set held, leaving them empty or stale | Per-layer render records and a configuration generation (section 4.4) | S0 / S1 sequence initial → left only → right hidden → same state, then a format switch, `set_config` and a layer reset: every step rewrites exactly the stale layers, and S1's right layer equals S0's tile for tile |
| B2 | `draw_glyph` formed a row pointer before the canvas when a glyph entered a tile from the left (`gx < 0`) | Row start, then column `gx + i ≥ 0` | Glyph clipped at negative x, negative y and both, compared with an unclipped raster; UBSan clean. With the old line restored the same test aborts under UBSan |
| B3 | The HDR run cache used `~0` as "no previous texel", which is opaque white in RGBA16, so white packed as alpha 0 | Explicit `has_last` flag | A solid-white tile packs to `alpha = 255` and the white code; a mixed tile packs every white texel. With the old line restored it fails |
| B4 | Hostile geometry could put the right zone into the native band or let the zones share tiles | Zone invariants (section 4.7) | The two audit configurations, the vertical fallback and 300 random configurations at two resolutions (band, tile disjointness, rendered composite, `clipped = 0`) |
| B5 | `g6sb_validate_header` accepted another title, `game_version` 0 and any tolerance | `G6SB_ERR_TARGET` (section 8.3) | Wrong, empty, unterminated, unpadded and truncated `title_id`, `game_version` 0, tolerance 1000 / 1001 / `0xFFFFFFFF` / 0, the audit's combined corruption; the earlier error codes are unchanged |
| A1 | `G6sbPoliceMeta.category` was not shown | Category tag in the header (section 10) | Tag present for pursuit and stand-down, absent for general |
| A2 | No ranked match or ambiguity signal | `g6sb_match_wave_closest`, `G6SB_MATCH_*`, `SUBS_POLICE_F_AMBIGUOUS` (section 8.4) | Ranking, ties, one-slot output, unique and empty results, 40 distinct candidates against a brute-force ranking, same candidate set as `g6sb_match_wave`, unchanged struct sizes |
| A3 | The font recommendation named GB 2312 / Tongyong lists | Subset from the image plus `SUBS_UI_FIXED_TEXT` (section 9.1) | Every fixed code point the layout draws, over all roles and categories with the ellipsis exercised, is in `SUBS_UI_FIXED_TEXT` |
| A4 | Source lines in scripts no face covers were drawn with holes | `text_renderable`; such strings are absent (section 9.1) | Source lines with an uncovered code point are left out in both zones while the Chinese lines stay; source-only mode falls back to Chinese; an uncovered title leaves the artist |
| A5 | Latin colour and vehicle were joined without a space (`blackSUV`) | Space unless both sides are CJK | Glyph advance between the two words: one CJK advance for `黑色双门跑车`, a space for `olive Wagon` |

`tests/subs_bin/test_subs_bin.cpp` (`seat-core`) compiles as C11 and C++20 with `-Wall -Wextra -Wpedantic -Werror` against the v0.2 header and passes on `subs.hant.raw.bin` and `subs.hant.bin` [M].

**Preview images** (`<SCRATCH_DIR>\gtavi-subs-ui\`):

- `preview-sdr.png` (3840 × 2160)
- `preview-sdr-1080.png`
- `preview-hdr-tonemapped.png` (HDR render decoded from PQ)
- `preview-crop-left.png`
- `preview-crop-right.png`
- `preview-radio-1080.png`
- `preview-police-timeline.png`
- `preview-worstcase-1080.png`

The previews use a synthetic background, mock HUD and original sample text. No game asset is used.

## 11. Memory budget (in-game module)

| Item | Kind | Size | Basis |
| --- | --- | ---: | --- |
| `src/ui` code + constant data | Executable / read-only | 75.4 KB + 10.0 KB | [M] |
| Tracker, hook, loader (`src/ps5`) | Executable | to be determined | `seat-core` |
| Renderer block (atlas 1536 KiB, cache tables, PQ / sRGB LUT, draw list, 128 KiB tile canvas) | CPU heap | 1.84 MiB | [M] |
| Font source scratch arena (`StbFontSource::kScratchBytes`, caller-provided; peak use 29.8 KiB) | CPU heap | 512 KiB | [M] |
| Font files | CPU heap or file mapping | 2–4 MiB subset (full face 15.8 MiB; Latin face 0.45 MiB) | [E] / [M] |
| subs.bin reader (sparse index + block cache) | CPU heap | ≤ 1.1 MiB | [E], section 8.3 |
| Tile layers, two sets × 110 tiles × 80 KiB (default zones with the preview faces: left 14 × 4 + right 9 × 6 tiles) | GPU-visible, CPU-writable | 17.19 MiB HDR; 13.75 MiB SDR without the alpha plane (planned) | [M] tile bound (`preview`), [E] format |
| PM4 template, shader binary, labels | GPU-visible | < 64 KiB | [E] |
| **CPU heap total** | | **≈ 5.5–7.5 MiB** with a subset font | [E] |
| **GPU-visible total** | | **≈ 17.3 MiB** (police `lines = 4`: 119 tiles, 18.6 MiB) | |

The preview reports the bound with the loaded faces: 92 tiles at `lines = 2`, 110 at `lines = 3` and 119 at `lines = 4` (right zone 9 × 4, 9 × 6, 9 × 7) [M]. The measured worst-case scene uses 108 tiles.

**Acquiring the GPU-visible memory is item R2, confirmed as the main platform risk.** Facts 6 and 10: late allocation failed for `ps5-mvfg`'s module heap, for `ps5-mvexport`'s SetFlip pool (`sf_pool_rc=-111`) even with the `-1 GiB` patch applied, and an external late query returned `ENOMEM`. A late type-12 allocation is therefore not a Phase 3 baseline. The plan:

1. **Early allocation.** An auto-launcher (`gtavi-subs-auto.elf`) loads the module at the game's startup, and the module allocates its whole GPU-visible block (layers, PM4 template, shader, labels) in one type-12 allocation before the game claims its pools, chained after `ps5-mvfg`'s reghook rules (section 6). The block is never grown later; a failed allocation degrades to "no overlay" (K6).
2. **Measured headroom.** On a stock launch without the `-1 GiB` patch, the module logs the in-process `sceKernelAvailableDirectMemorySize` at startup and at the first flip. R2's acceptance applies.
3. **Smaller footprint**, applied in this order if the allocation does not fit [E]:

| Step | GPU-visible layer memory | Trade-off |
| --- | ---: | --- |
| Baseline: two sets × 110 tiles × 80 KiB, HDR | 17.19 MiB | — |
| Caps from `zone_areas` with the installed faces and configuration (in place: `lines`, `hud_font_px`, `font_px` and the widths set the bound) | `lines = 2`: 92 tiles, 14.38 MiB [M] | Fewer or smaller plates |
| SDR sessions allocate no alpha plane (64 KiB a tile) | 13.75 MiB | An SDR ↔ HDR switch needs the HDR size reserved or a restart |
| One tile pool shared by both sets, sized for one full set plus the larger zone (110 + 56 tiles); a zone unchanged between the sets shares its tiles, which the per-layer records identify (section 4.4). When a change of both zones does not fit, the renderer waits one flip for the in-flight set to retire | 12.97 MiB | A full change of both zones appears one flip later |
| In `ps5-mvfg` sessions, layers in mvfg's pool through the mailbox (section 5.1) | 0 own | Requires the mvfg change |

The first three rows need no renderer change: the caller sizes each layer with `layer_bytes(max_tiles)`, and tiles beyond a cap are counted in `TileLayer::overflow` and never blended. The shared pool needs a layer form whose tiles are pool indices (Phase 3 work if adopted).

## 12. Phase 2 work items and acceptance

| Id | Item | Acceptance |
| --- | --- | --- |
| R1 | Address, size and pixel format of the flipped buffer per `buffer_index`. **Phase 2C: located in the game's own `.bss` (fact 9: configuration `+0x0E7BBA80`, buffer table `+0x0E3BEE20`, presented index `+0x0E7BB968`), base PS5, HDR10.** Earlier options (`reg_shared`, `sceVideoOutGetBufferInformation`, a `RegisterBuffers2` capture, the DCB's final colour target) are fallbacks. Open: SDR mode value, PS5 Pro, read-back. | Address and format match a GPU read-back of a known pixel on base and Pro, SDR and HDR. |
| R2 | GPU-visible memory without the `-1 GiB` patch. **Phase 2C: late allocation is not available (fact 10); plan in section 11 (early allocation, measured headroom, footprint steps).** | 17.3 MiB (or the reduced size of section 11) obtained in ≥ 20 consecutive launches with no game allocation failure (klog clean). |
| R3 | Blend shader binary and register setup: preferred, capture `ps5vk`'s output for an equivalent SPIR-V; alternative, LLVM AMDGPU with the console's GFX10-family target validated. | GPU blend of test layers is bit-identical to `blend_tile_*_scalar` (read-back compare, SDR and HDR, k ∈ {256, 160, 37, 0}). |
| R4 | Pre- and post-dispatch cache actions. | No stale texels in a 10 min torture pattern (layer toggled every frame). |
| R5 | Module injection and code mapping outside the eboot; cave use per K1. | Installs and uninstalls with VI-Patch, all QoL payloads, `ps5-mvexport` and `ps5-mvfg` in each launch order (C7). |
| R6 | GPU cost with end-of-pipe timestamps. | ≤ 0.2 ms worst-case scene, base PS5, HDR. |
| R7 | Hide state: pause menu, map, phone, cutscenes, loading. | Overlay hidden within one frame of each. |
| R8 | Repeated flips of a buffer without re-rendering. | No double blend in pause menu, loading and photo mode. |
| R9 | `ps5-mvfg` interop (mailbox, mvfg change). | Overlay stable on generated frames. |
| R10 | `ps5-mvexport` UI-mask interop. | Agreement with its maintainers. |
| R11 | File mapping or `pread` in the game process for subs.bin and the font. | Reader within the section 11 budget; lookup < 2 ms. |
| R12 | Ultrawide (VI-Patch 21:9 / 32:9) placement. | Zones inside the visible picture. |
| R13 | Non-4K outputs (1080p / 1440p). | Layout from the registered buffer size. |
| R14 | Renderer timing on Zen 2 (cold, warm, unchanged) at low thread priority. | No measurable change in the game's frame time. |
| R15 | Path C hook point (UI layer before composite). | Research report. |
| R16 | Scan-out layer APIs (section 3.4). | Research report. |

## 13. File map

| Path | Role |
| --- | --- |
| `docs/RENDER_ARCH.md` | This document |
| `src/common/subs_format.h` | subs.bin v1, `SubFrameState` v1, `SubsConfig` v1 (C11 / C++20, static-asserted layout) |
| `src/ui/*.h`, `src/ui/*.cpp` | Renderer (section 10) |
| `src/ui/third_party/stb_truetype.h`, `README.md` | Rasterizer and its provenance |
| `tests/ui/test_ui.cpp` | Unit tests. Optional argument: the `ps5-mvfg/native/m3b3` directory for the `menu_font.h` / `menu_draw.h` cross-checks. |
| `tests/ui/preview.cpp`, `scene.h`, `synth_font.h`, `png_write.h` | Preview renderer, synthetic scenes, deterministic test font, PNG writer |
| `tests/ui/build_host.sh` | Host build + tests + previews (outputs under `<SCRATCH_DIR>\gtavi-subs-ui\`) |
| `tests/ui/check_ps5_compile.sh` | PS5 toolchain compile and external-symbol audit (run under MSYS2 bash) |
