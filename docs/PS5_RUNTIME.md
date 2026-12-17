# PS5 Standalone Runtime (Phase 3)

The console-only subtitle runtime for GTA VI `PPSA38500` `01.002.001`: a loader payload, a transient in-game stub and an
in-game module that tracks the game's audio read-only, renders the subtitle layers on the CPU and blends them into the
display buffer with an inlined GPU compute dispatch at `sceAgcDcbSetFlip`. No PC is involved at run time.

Status at the time of writing: every component builds with the workspace PS5 toolchain with 0 errors, and the host
tests below pass. Nothing has been executed on a console. Section 9 lists what only a console run can establish.

## 1. Components

| File | Role |
|---|---|
| `src/ps5/gtavi_handoff.h` | Contract between loader, stub and module: handoff record at `base + 0x0E7C5C00`, 256-byte mailbox at `base + 0x0E7C5B00`, GPU block size macros. |
| `src/ps5/gtavi_subs_loader.c` | `gtavi-subs.elf`. Verifies the game, installs the stub, hands over the relocated module, tears the stub down. |
| `src/ps5/gtavi_subs_auto.c` | `gtavi-subs-auto.elf`. Watches for a fresh `PPSA38500` launch and starts the loader. It writes nothing to game memory. |
| `src/ps5/gtavi_threadblob.c`, `.ld` | Transient stub. On the game's flip thread it allocates the module region, the CPU heap and the GPU block, then loads the module and calls `module_start`. |
| `src/ps5/gtavi_subs_mod.cpp` | In-game module (threads, hook, watchdog). |
| `src/ps5/gtavi_heap.h` | Module allocator over the stub's 16 MiB heap. The module defines `malloc`, `free` and `new` on top of it. |
| `src/ps5/subs_db_reader.h/.cpp` | Demand-paged `subs.raw.bin` reader. |
| `src/ps5/rage_tracker.h/.cpp` | Read-only audio state reader, Phase 2B selection policy, and the `SubsChannel` seqlock. |
| `src/ps5/gpu_blend.h/.cpp` | GPU block layout, blend jobs, PM4 builder, CPU cache maintenance, `BlendSets` hand-over. |
| `src/ps5/subs_blend_cs.ll`, `subs_blend_math.ll` | Blend kernel as LLVM IR, compiled offline for gfx1030 wave32. |
| `src/ps5/subs_blend.comp` | The same kernel in GLSL. It is the readable specification and is compiled to SPIR-V as a check only. |
| `src/ps5/blend_kernel.inc.sh` | Offline kernel build. Produces `gtavi_blend_isa.h` and enforces the kernel invariants. |
| `src/ps5/build_payloads.inc.sh` | Stub, loader and auto-launcher build. |
| `src/ps5/build_ps5.sh` | Full PS5 build. |
| `tests/ps5/build_host.sh` | Host tests: `test_db_reader`, `test_blend_math`, `test_module_heap`. |

## 2. Deployment layout (`/data/gtavi-subs/`)

| File | Source | Notes |
|---|---|---|
| `subs.raw.bin` | `tools/build_ps5_subs.py`, raw string pool | Required. 136,671,616 bytes for the current zh-Hans build. The LZ4 variant is refused (`DB_ERR_FORMAT`), because the paged reader needs the raw pool. |
| `font.otf` | the 868 KB subset font | Required. |
| `config.ini` | written by the module when missing | Written with the defaults of `docs/RENDER_ARCH.md` section 7, with `font = /data/gtavi-subs/font.otf` and `subs = /data/gtavi-subs/subs.raw.bin`. |
| `gtavi-subs.log` | module | The previous run is kept as `gtavi-subs-prev.log`. |
| `gtavi-subs-loader.log` | loader | |
| `module.img` | loader, transient | Deleted by the loader after the stub has read it. |
| `stop` | operator | Creating this file stops the module within 1 s: the hook is uninstalled (C6), or switched to pass-through when another hook is chained above. |

## 3. Start-up sequence

1. **Loader checks.** The loader verifies, read-only and out of process:
   - the title and the eboot base;
   - both build signatures (`0x03F72D29`, `0x03F73F11`);
   - the wave, mask, cursor and bank cross-references;
   - the mixer anchors;
   - that the SetFlip PLT stub resolves to the GOT slot.

   It refuses if the mailbox shows a live module or the handoff range is not zero. It resolves every module import before writing anything to the game.
2. **Stub install.** The loader places the stub in `.text` padding at `0x08F69300..0x08F69FE0` (`cave_layout.h` rules, verified zero), writes the handoff record, and points the GOT at the stub.
3. **Allocation on the flip thread.** The stub's first hook call allocates:
   - the module region;
   - the 16 MiB heap;
   - the GPU block, trying 110, 72 and then 48 tiles per set, with direct-memory type 0 first and type 12 as the alternative (section 5).

   It then starts the stub thread. The loader relocates the module for its region and writes `module.img`. The stub thread reads the image and reports its FNV-1a checksum; the loader compares it, makes the region executable, and the stub runs `init_array` and calls `module_start(handoff)`.
4. **Module start.** `module_start` copies the handoff, initialises the heap, calls `_init_env(nullptr)` (as ps5-mvexport does), starts the main thread and returns 0.
5. **Teardown and hook install.** The loader restores the GOT and removes the stub and the handoff record. The module installs its own hook only once the GOT holds a value outside the eboot, i.e. after this restore (C2).

## 4. Module threads

| Thread | Work |
|---|---|
| main | <ul><li>config, font and database</li><li>static address checks (`sceKernelVirtualQuery` on DisplayConfig, SwapchainTable, flip index, GOT, mailbox)</li><li>reader and GPU block initialisation, renderer, workers, hook install</li><li>then every 100 ms: mailbox heartbeat, stop-file check, GPU stage machine, C5 liveness, statistics every 60 s</li></ul> |
| tracker | Every 110 ms: `RageReader::snapshot` → `RageTracker::observe` → `SubsChannel::publish`. A pass whose state is empty (no media track, no police line) after an empty pass is not published: the renderer already holds it, and only the clock would differ. |
| renderer | <ol><li>Waits for a new snapshot, a pending animation frame or a format change.</li><li>Renders into the back layer set once `BlendSets::back_ready` allows it.</li><li>Writes back the rewritten layers from the CPU caches.</li><li>Builds the job table and publishes the set.</li></ol> |
| hook (game flip thread) | Forwards every call exactly once. When a set is published and the display format matches, it inlines the blend. |

Every game read on the tracker path goes through `SafeMem`: a per-pass cache of mappings reported readable by `sceKernelVirtualQuery`. Nothing is dereferenced unchecked. The hook and the watchdog read only the DisplayConfig, SwapchainTable, flip-index and GOT words, which the main thread checked once at start.

The module uses no thread-local storage (pthread key storage faults for module threads in this process; see
`ps5-mvfg/native/m3b3/emutls_simple.cpp`). The build fails if `__emutls_get_address` or `__tls_get_addr` is referenced.
It links no libc++; its only imports are libkernel and libc functions plus `sceAgcCbReleaseMem` (strong) and
`sceAgcCbNop` (weak), as in ps5-mvexport.

## 5. Memory

CPU heap (16 MiB, `GTAVI_HEAP_BYTES`), measured on the host with the current database and the default configuration:

| Consumer | Bytes |
|---|---|
| `SubsDbReader` (resident = peak) | 6,749,560 |
| Renderer (default 1536 KiB glyph atlas; 4,632,832 at the 4096 KiB maximum) | 1,931,648 |
| `font.otf` | 888,852 |
| stb_truetype scratch | 524,288 |
| `RageReader` | 274,592 |
| Observations (128 × 1,228) | 157,184 |
| Thread stacks (main 256 KiB, tracker 256 KiB, renderer 512 KiB) | 1,048,576 |
| Tracker, channel, snapshot copy (3 × ~12.9 KB) | ~39,000 |
| **Total** | **~11.1 MiB** (11.6 million bytes; about 13.7 MiB at the largest atlas) |

The reader's 7 MiB budget is measured both by its allocator and by the process private-bytes delta (+6.61 MiB) in
`test_db_reader`.

GPU block (`GTAVI_GPU_BYTES(n)`, direct memory mapped CPU+GPU read/write, `prot 0x33`, 64 KiB aligned):

| Tiles per set | Bytes | Default zone split (left + right) |
|---|---|---|
| 110 | 18,350,080 | 56 + 54 (the full areas of the default layout) |
| 72 | 12,124,160 | 37 + 35 |
| 48 | 8,192,000 | 24 + 24 |

The module logs the following to `gtavi-subs.log`:
- the block address, its size, the memory type used and the allocation result;
- the largest free direct-memory run before and after the stub's allocations;
- a fresh `sceKernelAvailableDirectMemorySize` reading at start.

Tiles beyond a zone's capacity are counted as overflow and not drawn.

**Deviation from the brief (memory type).** The brief names type 12. The stub tries type 0 first, which is ps5vk's device-memory type in this game (`ps5vk_private.h`). It tries type 12 only when type 0 is refused, because ps5vk documents type 12 as the display pool, with refusals and black screens on other firmware. The type actually used is logged.

## 6. GPU path

Kernel. `blend_kernel.inc.sh` builds the kernel in two steps:
1. It links `subs_blend_cs.ll` with `subs_blend_math.ll`, inlines and optimises them (`opt -O2`), and compiles for `amdgcn-mesa-mesa3d` gfx1030.
2. It extracts `.text` and the `.AMDGPU.config` registers into `gtavi_blend_isa.h`, then appends `s_code_end` (`0xBF9F0000`): up to a 64-byte boundary, and then 48 more. That is the GFX10 instruction-prefetch padding LLVM's code-object writer emits; the proven shaders end with `s_endpgm` + 5 × `s_code_end`. The result is 2,236 bytes of code + 49 × `s_code_end` and 50 VGPRs.
3. It programs COMPUTE_PGM_RSRC1 `0x602C0006`. That is the mode word of every shader proven on this console, with LLVM's VGPR granule. The proven words are ps5vk golden/c0 `0x602C0001` and the ps5vk pipelines inside this game `0x602C0003`. They set `WGP_MODE | MEM_ORDERED | DX10_CLAMP`, `FLOAT_MODE 0xC0`, `IEEE_MODE 0` and `FWD_PROGRESS 0`. LLVM's own word `0xE0AF0006` is logged for comparison. The kernel contains no floating-point instruction, so the mode bits cannot change a result.

The build refuses any kernel that:
- defines a symbol other than `main` at offset 0;
- has relocations;
- accesses memory other than through MUBUF `buffer_load` / `buffer_store`: no FLAT, GLOBAL, SCRATCH, image or LDS instructions, and no scalar memory loads (the scalar cache is not invalidated in front of the dispatch);
- contains floating-point instructions;
- reports a USER_SGPR count other than 2 in LLVM's RSRC2, which means the first argument would not be in s2;
- is not wave32, does not end in `s_endpgm`, or exceeds 16 KiB with the padding.

Kernel interface:
- one workgroup of 256 threads per 64 KiB tile;
- memory is reached only through two buffer descriptors (V#) in user SGPRs. These use the storage-buffer form ps5vk_draw.c writes: address, size in bytes, and word 3 `0x31016FAC` (raw, byte-addressed, range-checked):
  - s2..s5 cover the GPU block;
  - s6..s9 cover the destination: one display buffer of `0x01FE0000` bytes (3840 × 2176 in 64KB_R_X tiles, the exact spacing of the swapchain table's buffers), or the self-test tiles.

  The hardware discards an access outside a descriptor's size; a load returns 0. A wrong offset therefore cannot reach memory outside the GPU block or outside one display buffer.
- s10 holds the job table's offset in the block, s11 the job count, and s12 the workgroup id (`USER_SGPR` 12, `TGID_X_EN`);
- the 32-byte job record holds byte offsets, not addresses: `dst_off`, `k`, `col_off`, `alpha_off`, `flags`;
- everything read from the block is loaded with `GLC | DLC`.

**Correction (2026-12-18).** The first console build used `global_load_dwordx4` / `global_store_dwordx4` with 64-bit addresses and RSRC1 `0xE0AF0006`, without `s_code_end`. No shader proven on this console uses that form. Both reference shaders use MUBUF with descriptors (llvm-mc disassembly of `golden_c0.h` and `ps5_ps5-isa-all.txt`). The first live blend dispatch coincided with the game's exit.

Per blended flip, the hook writes the following into the game's display command buffer:
1. `sceAgcCbReleaseMem(cb, 45, 12, 1, 0, nullptr, 0, 0, 0, 1, 0, 0)`. This is the proven ps5-mvexport call.
2. `sceAgcCbNop(cb, nw)`, whose payload is replaced by 78 words:
   - `CS_PARTIAL_FLUSH`;
   - `RELEASE_MEM` (event 45, `GLV_INV | GL1_INV`, fence := v) followed by `WAIT_REG_MEM64` on the ME (fence ≥ v): the ps5vk barrier encoder words;
   - the `COMPUTE_*` SH registers in ps5vk's order, the same register set and values ps5vk_compute.c records (and ps5-mvexport inlines): START, NUM_THREAD, PGM_LO/HI, RSRC1/2, RESOURCE_LIMITS 0, RSRC3, USER_DATA_0..11, STATIC_THREAD_MGMT SE0/1 `0xFFFFFFFF` and SE2/3 0, USER_ACCUM 0;
   - `DISPATCH_DIRECT` (`0xC0031500`, n × 1 × 1, initiator `0x8041`);
   - `CS_PARTIAL_FLUSH`.

   A returned span one word longer than requested gets the one-word NOP `0xFFFF1000`.
3. `sceAgcCbReleaseMem(cb, 40, 0x30c, 0, 0, label, 1, v, 0, 0, 0, 0)`. This is the completion packet of ps5vk's inline stream.

**Deviation from the brief (added wait).** The brief's sequence relies on `ReleaseMem(45, 12)`. That packet flushes the colour caches at end of pipe but does not hold back the dispatch that follows it. The added fence and `WAIT_REG_MEM64` make the kernel read the game's finished frame. The wait runs on the ME: ps5vk measured PFP waits being held until the next vblank on console.

**Bring-up.** The GPU path starts in stages. A stage advances only when the label shows the previous one ran on the GPU. A stage that does not complete within 3 s while the game presents disables the GPU path, and flips then pass through.

| Stage | What the hook emits | What it proves |
|---|---|---|
| 0 | the completion label alone | `sceAgcCbReleaseMem` writes the module's memory and the CPU reads it back |
| 1 | the fence barrier alone, then the label | the hand-written `RELEASE_MEM` and `WAIT_REG_MEM64` pass |
| 2 | one `PM4_BLEND` dispatch of two jobs into the GPU block's own scratch tiles, once | the kernel ISA, RSRC1/2/3, the descriptors and the dispatch run on the console, without touching the game's display buffer |
| 3 | `PM4_BLEND` onto the game's display buffer | live blending |
| 4 | nothing | disabled (pass-through) |

Stage 2 runs about 0.3 s after the hook is installed, even while the game is paused.
- **Scratch area.** It lies in the control area: jobs at `+0x9000`, alpha tile at `+0xC000`, an SDR and an HDR destination tile at `+0x10000`, and the colour tile at `+0x30000`.
- **Inputs.** Fixed patterns covering transparent, opaque, edge and arbitrary texels; the SDR job uses k = 200 and the HDR job k = 160.
- **Verification.** Once the label passes the dispatch's value, the watchdog evicts the destination tiles from the CPU caches. It compares all 32,768 texels with `blend_tile_sdr_scalar` / `blend_tile_hdr_scalar` over the same inputs.
- **Result.** The log line is `gpu: stage 2 self-test verified (32768/32768 texels match ...)`, or `FAILED` with the counts and the first mismatch, which disables the path.
- **No-blend marker.** The file `/data/gtavi-subs/no-blend` runs stages 0 to 2 and then stops before stage 3. The tracker and renderer still run, and nothing is written to the game's display buffer.

**Display buffer validation.** The hook blends only onto an address the main thread has accepted.
- **When.** At start and every 100 ms, each new swapchain table entry within DisplayConfig's count is checked once with `sceKernelVirtualQuery`.
- **Requirement.** The whole `0x01FE0000` bytes from the address must be mapped. When the GPU block's own mapping reports the GPU-write bit `0x20`, the display mapping must report it too.
- **Logging.** The result, protection and memory type are logged per buffer. A flip onto any other address is skipped and logged once.

In stage 3, a label that stops advancing for 3 s while an emitted value is outstanding also disables the path. The clock restarts whenever the label moves or nothing is outstanding, so a stretch without subtitles does not count against the next blend.

**Milestones.** Each of these is logged once, when it first occurs. Every log line is opened, appended and closed, so it is on disk before the next statement runs.
- start: DisplayConfig width, height, mode (32-bit and byte), count, and SwapchainTable records 0 and 1;
- the first timed wave (slot, mode, id, index, duration, position, format);
- the first tracker match (media track, channel, position, cue; police lines);
- the first snapshot with content before rendering (track, cue, police lines, heap in use);
- the first render with content after the job build (tiles per zone, overflow, jobs, format, heap in use and peak);
- the self-test dispatch;
- the first live blend emitted (display address, flip buffer, jobs, format, code and job table addresses, RSRC1/2, value);
- the first live blend completed (the label).

**Set hand-over (`BlendSets`).** The renderer writes only the set that is not the front set. It writes that set only when both conditions hold:
- no hook call that read it as the front is still in progress (Dekker order with sequentially consistent atomics);
- the label has reached the value of the last flip that blended it.

The CPU writes back every rewritten layer and job table with `CLFLUSHOPT` followed by `SFENCE`, and evicts the label line before reading it. The completion packet's `GL2_WB | GL2_INV` keeps GPU-side caches from holding stale set data across rewrites.

## 7. Hook chaining (`docs/RENDER_ARCH.md` C1–C7)

| Rule | Implementation |
|---|---|
| C1 | `gtavi_flip_hook` lives in the module region, outside `[base, base + 0x0E7C8000)`. |
| C2 | Installs only when the slot holds a nonzero value outside the eboot. `next` is exchanged first, then a 64-bit CAS replaces the value with the hook. A failed CAS puts the previous `next` back. Page protection is 3 around the write and 1 afterwards. |
| C3 | Each call forwards once with the unmodified arguments and returns the return value. |
| C4 | An owner word (`pthread_self`, no TLS) is claimed by CAS and held across the forward. A call that finds it held by its own thread is a loop back to the hook. It forwards directly to the platform `sceAgcDcbSetFlip` (the module's own weak import), which ends the loop. Those calls are counted as `loop cuts` in the 60 s statistics. A concurrent call from another thread forwards along the chain without blending. |
| C5 | Re-chains only when three conditions hold: the slot holds the platform `sceAgcDcbSetFlip` itself, the hook has not run for 2 s, and the game's flip index moves. Any other value is left alone and logged once. It may be a hook that still holds ours as its `next` and is skipping it for a while (ps5-mvfg compositing), and chaining above it would close a loop. A failed attempt is retried 2 s later. |
| C6 | Stop: CAS hook → `next` only while the slot holds the hook; otherwise pass-through. The module stays mapped. |
| C7 | Any order is accepted. At start the log records the platform `sceAgcDcbSetFlip` address and the loader's `next`. When the hook is installed, the log records whether `next` is the platform function or another module's hook. |

**Coexistence with ps5-mvexport.** The two modules share nothing in game memory:

| | ps5-mvexport | gtavi-subs |
|---|---|---|
| Shared record (`.bss`) | `alloc_shared` at `0x0E7C7000` | `0x0E7C5B00..0x0E7C5E30` |
| Transient stub (`.text` padding) | `0x08F6B000..0x08F6B814` | `0x08F69300..` |

Neither module writes the other's direct memory. SetFlip is chained through the GOT in either order.

## 8. Build and host verification

```
<WORKSPACE_ROOT>/tools/msys64/usr/bin/bash.exe -c 'cd <WORKSPACE_ROOT>/gtavi-ps5-native-subs && exec /usr/bin/bash src/ps5/build_ps5.sh'
bash tests/ps5/build_host.sh
```

`build_ps5.sh` writes `gtavi-subs.elf` and `gtavi-subs-auto.elf` to `<SCRATCH_DIR>\gtavi-subs-ps5\`,
intermediates to `obj/` and `payloads-obj/` there. It completes with 0 errors and every project source compiled with
`-Werror`.

Host results (`tests/ps5/build_host.sh`):

**`test_db_reader` (117 checks).**
- CRC-32 slicing-by-8 equals `g6sb_crc32_update`.
- Open: 524 reads, resident and peak 6.44 MiB (< 7 MiB); fast open gives identical tables.
- The reference validation of the whole image and the reader agree on the header and the CRC. Every media track, cue and string, and every 37th police track with its cue, metadata and strings, equal the image.
- `read_string` cuts at UTF-8 boundaries and refuses inner offsets.
- `match_media` and `match_police` equal `g6sb_match_wave_closest` over the channel-filtered key table for 1,718,558 queries (every key plus perturbed and random queries), including 178 identity runs split across index blocks.
- The Phase 2 captures `212629` and `213214` reproduce `matches.log`: 39 of 39 entries, with the channel, track index and cue text of every single match.
- The five Phase 2B audible captures replayed through `RageTracker` reproduce the published display selection and police counts. Windows shown as music / radio / nothing, then timed police matches:

  | Capture | Music | Radio | Nothing | Police |
  |---|---|---|---|---|
  | 222013 | 64 | 0 | 0 | 9 |
  | 222045 | 63 | 0 | 1 | 0 |
  | 222152 | 120 | 0 | 0 | 21 |
  | 222448 | 49 | 70 | 1 | 29 |
  | 222723 | 120 | 0 | 0 | 27 |

- TextSource parity: layout hashes and rendered SDR and HDR layers are identical from the contiguous pool and from the paged reader plus slab, for a replayed snapshot and a synthetic 4-line police snapshot with the real font.
- Corrupted headers and rows, read failures in every section and allocation failure at each of 82 allocations fail cleanly with nothing left allocated.
- The seqlock yields no torn snapshot under a concurrent writer.

**`test_blend_math` (69 checks).**
- The kernel arithmetic (the IR compiled for the host) equals `blend_tile_*_scalar` on 1,966,080 texels and on every alpha × opacity 0..256 pair, SDR and HDR.
- Job tables executed with the kernel's own indexing equal `blend_layer` in the real GPU block layout.
- The PM4 words, the zone tiling of three configurations (no shared tiles) and the adaptive budgets are checked.
- 48 zone splits over 110, 72 and 48 tiles, including a zone without tiles, keep both layers' storage inside the block.
- The kernel emulation applies the descriptors' range check. A job whose destination lies past the display buffer writes nothing, and tile storage outside the block is refused when the jobs are built.
- The PM4 carries both descriptors (`0x31016FAC`), the job table offset and the job count in USER_DATA_2..11, with USER_SGPR 12. RSRC1 has the proven mode bits, and the ISA ends in `s_endpgm` followed by the `s_code_end` padding.
- Self-test: with the dispatch not run, 14,245 SDR and 12,973 HDR texels differ and are reported. After the kernel emulation runs over the two self-test jobs, all 32,768 texels verify. A single flipped bit in the HDR tile is found at its texel.
- `BlendSets`: 1.5 million concurrent blends against a simulated GPU with 0 violations.

**`test_module_heap`.**
- 385,030 random operations: no overlap, corruption, misalignment or out-of-arena block.
- Freeing everything coalesces back to one 16 MiB block.
- Exhaustion and foreign or double frees are handled.
- 4 threads × 100,000 operations run without corruption.

## 9. Not verified without a console

- The direct-memory allocations in the game process, and which memory type the GPU block receives.
- That `sceAgcCbReleaseMem` writes the label into the GPU block and that the hand-written barrier passes (bring-up stages 0 and 1 test this before any dispatch).
- The dispatch itself: the MUBUF kernel with the proven RSRC1 mode bits executing with the SH register values given. Stage 2 (the self-test into the GPU block) answers this on the first launch, before any write to the game's display buffer.
- Correct output in the 64KB_R_X display buffer in SDR and HDR10 (stage 3), and whether the display buffers' mappings pass `validate_displays` (the `display: buffer` lines).
- Whether `DisplayConfig +0x08` reports 2160 or 2176; both are accepted.
- `SafeMem` behaviour against the live game heap: `sceKernelVirtualQuery` cost per pass, and refusals.
- Tracker timing at 110 ms, and police and media selection on live audio beyond the recorded captures.
- Coexistence with ps5-mvexport in both launch orders, and C5 re-chaining after mvexport stops.
- That the module's weak `sceAgcDcbSetFlip` import resolves to the value the game's GOT slot was bound to (`libSceAgc.sprx` + `0x7390` in `docs/PS5_OFFSETS.md`). The start line `setflip:` records both. If the import stays unresolved, C5 re-chaining is off and C4 loop cuts forward to `next`.
- The auto-launcher's interaction with mvexport-auto on port 9021.

Suggested first live run:
1. Start the game, then `gtavi-subs.elf`, with mvexport not running.
2. Inspect `gtavi-subs-loader.log` and `gtavi-subs.log` for:
   - the allocation line;
   - the `setflip:` line, which should report the platform address and the loader's `next` as the same;
   - `display: DisplayConfig ...` and the `display: buffer 0/1 ... usable` lines;
   - `gpu: stage 0 verified`, `gpu: stage 1 verified`, `gpu: stage 2 self-test dispatch emitted` and `gpu: stage 2 self-test verified (32768/32768 texels match ...)`;
   - when subtitles play: `tracker: first timed wave`, `tracker: first match`, `renderer: first snapshot with content`, `renderer: first render with content`, `gpu: first live blend emitted` and `gpu: first live blend completed`;
   - the 60 s hook statistics, where blends > 0 and the skipped counters and `loop cuts` stay at 0.
3. Then repeat with mvexport loaded first, and with it loaded afterwards.

## 10. Known limitations

- Memory allocated by the stub is not released when a load fails after allocation, or after a stop. The contract has no release call; the game process owns it until exit.
- Tiles a zone cannot fit are dropped and counted as overflow. With the 48-tile budget a full four-line police stack can exceed the right zone's capacity.
- If the GPU path is disabled by the stage machine, it stays disabled until the module is reloaded with a new game launch.
