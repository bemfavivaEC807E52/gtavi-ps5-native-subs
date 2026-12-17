# GTA VI PS5 Native Subtitles (`gtavi-ps5-native-subs`) — Architecture & Phase 1 Spec (`v0.1`)

## 1. Project Goal & Hard Requirements
Build a **100% standalone, zero-PC-required** native Chinese/bilingual subtitle mod for **Grand Theft Auto VI on jailbroken PS5 (`PPSA38500` `v01.002.001`)**:
- **Zero PC required at runtime**: Runs entirely on the PS5 console (installed via `/data/gtavi-subs/` + ELF payload / auto-launcher).
- **Zero audio capture & zero runtime ASR**: Preserves **100% Dolby Atmos** output AND **100% DualSense controller speaker** police dispatch audio untouched.
- **Scope (3 channels only — NO pedestrian NPC chatter)**:
  1. **Radio** (in-vehicle radio DJs, talk shows, podcasts, commercials)
  2. **Music** (in-vehicle song lyrics + track title tag)
  3. **Police** (police scanner dispatch tactical HUD)
- **Visual placement & HDR10**:
  - Dedicated non-overlapping zones (**Left**: Radio / Music lyrics + title; **Right**: Police dispatch tactical HUD) so native bottom story/mission subtitles are never obscured.
  - True **HDR10 PQ BT.2020** paper-white brightness mapping (default ~203–250 cd/m², configurable via `/data/gtavi-subs/config.ini`) + automatic SDR fallback.
- **Safety, reversibility & coexistence**:
  - Must NOT require the `-1 GiB` GPU direct-memory game patch (`ps5-mvexport` / `ps5-mvfg` users and stock 30/40/60 FPS / `VI-Patch` users must both be supported).
  - Must coexist cleanly with `VI-Patch`, `gtavi-ps5-qol-payloads`, `ps5-mvexport`, and `ps5-mvfg` (never clobber `.text` caves or `sceVideoOut` hooks).
- **License & attribution**: `GPL-3.0-or-later`, crediting upstream `liusihang/Veyra-LocalizationPlus`, `liusihang/GTAVI-Radio-ZH`, `Zichun18-fk/gta-native-subs`, and `Swordpdf/ps5-mvfg`. No proprietary game assets or raw upstream DB binaries committed to git.

## 2. Target Environment & Verified Reference Paths
- **Target game**: GTA VI (`PPSA38500`, `v01.002.001`) on Base PS5 & PS5 Pro (`eboot.bin` is NOT on PC disk — offsets must be discovered/verified live via PS5 `<PS5_IP>:9021` `elfldr` using read-only `mdbg_copyout`).
- **PS5 Build Toolchain (already installed locally)**:
  - MSYS2 bash: `<WORKSPACE_ROOT>\tools\msys64\usr\bin\bash.exe`
  - PS5 Payload SDK: `<WORKSPACE_ROOT>\ps5-mvfg\toolchain\ps5-payload-sdk` (`prospero-clang`, `prospero-clang18`, `ps5-native-tool`)
  - Reference ELF sender: `<WORKSPACE_ROOT>\ps5-mvfg\native\tools\send_elf.py`
  - Reference `mdbg_copyout` daemon: `<WORKSPACE_ROOT>\gtavi-ps5-qol-payloads\gfx-unlock\src\gfx_unlock.c`
  - Reference PS5 display-buffer / HDR / `64KB_R_X` tile renderer: `<WORKSPACE_ROOT>\ps5-mvfg\native\m3b3\menu_draw.h`, `menu.inc`, `reghook.c`, `<WORKSPACE_ROOT>\ps5-pc-mvfg\ps5-mvexport\mvexport_mod.cpp`, `mvexport_ui.h`
- **Upstream RAGE Audio Wave Tracker Reference (Xbox `1.0.2.1`)**:
  - Local snapshot: `docs\upstream-ref\WaveAudioTracker.xbox.cpp`
  - Upstream repo: `Zichun18-fk/gta-native-subs` (`src/WaveAudioTracker.cpp`, `tools/build_wave_map.py`)
  - Upstream subtitle databases: `liusihang/Veyra-LocalizationPlus` (`localizationplus-db-2026.12.7`: Radio 36 MB, Music 50 MB, Police 2.0 GB — only SQLite metadata + cues needed; drop all audio fingerprints & DCT templates).

## 3. Directory Ownership & Interface Contracts
```text

├── docs/
│   ├── SPEC-v0.1.md                 (PM frozen spec)
│   ├── RENDER_ARCH.md               (seat-arch: PS5 rendering & HDR10 + coexistence design)
│   ├── PS5_OFFSETS.md               (seat-core: verified live PS5 RAGE audio RVAs & struct layout)
│   └── upstream-ref/                (reference copies)
├── probe/                           (seat-core: read-only PS5 memory probe ELF for RAGE audio globals)
├── tools/                           (seat-core: build_ps5_subs.py offline compiler -> subs.bin + tests)
├── src/
│   ├── common/subs_format.h         (FROZEN shared binary contract for subs.bin & active-wave events)
│   ├── ps5/                         (seat-core: wave scanner, subs.bin loader/lookup, PS5 payload/daemon)
│   └── ui/                          (seat-arch: layout engine, HDR10 PQ renderer, Police HUD, PC previewer)
└── tests/                           (host unit tests for subs_format, wave matching, UI layout/PQ preview)
```

### Frozen Binary Contract Sketch (`src/common/subs_format.h`)
- **`subs.bin`** (little-endian, `mmap` / direct read on PS5, zero SQLite dependency on PS5):
  - Header: `magic = "G6SB"`, `version = 1`, `flags` (bit 0: zh-Hans, bit 1: zh-Hant), counts & section offsets.
  - Sorted `WaveKey` index (`mode:u8, channel:u8, stream_index:i16, stream_id:u32, duration_ms:u32, track_idx:u32`) for `O(log N)` binary search with `±4 ms` duration tolerance (`stream_index == -1` wildcard for Police).
  - `TrackEntry` table (`channel:u8, flags:u8, cue_start:u32, cue_count:u16, duration_ms:u32, title_off:u32, meta_off:u32`).
  - `CueEntry` table (`start_ms:u32, end_ms:u32, src_off:u32, zh_off:u32, role_flags:u16, reserved:u16`).
  - UTF-8 string pool (optionally LZ4-compressed sections or raw UTF-8 if < 16 MiB uncompressed).
- **Active Subtitle State (`SubFrameState`, produced by wave tracker, consumed by UI renderer)**:
  - `Radio/Music` slot: channel (`RADIO` / `MUSIC`), track title, station/artist tag, active cue `(zh, en, start_ms, end_ms, pos_ms)`.
  - `Police` slot: tactical dispatch stack (up to 3–4 recent active lines with timestamps, dispatch code/unit/vehicle/color/location metadata if present in DB, fade-out timer).

## 4. Phase 1 Milestones (Parallel Execution)
1. **`seat-core` (Codex `gpt-6.3-astra`, `xhigh`)**:
   - Build a **100% read-only** PS5 probe ELF (`probe/ps5_wave_probe.c` + `probe/build_probe.ps1`) modeled after `gfx_unlock.c` (`mdbg_copyout`) and deploy/run it against live PS5 `<PS5_IP>:9021` to discover and verify the exact PS5 `PPSA38500` `01.002.001` offsets and struct layouts for `WavePool`, `ActiveMask`, `Cursors`, `BankPool`, and live `ADAT` headers (`0x54414441`, `0xFF020001`, `0xFF250001`). Document raw live findings in `docs/PS5_OFFSETS.md`.
   - Note: Never modify PS5 game memory during probing. Put build intermediates under `<SCRATCH_DIR>\gtavi-subs-probe\` (do NOT run recursive force delete commands; list temp paths at the end for PM cleanup).
2. **`seat-arch` (Claude Opus 5.5, `xhigh`)**:
   - Inspect `<WORKSPACE_ROOT>\ps5-mvfg\native\m3b3\menu_draw.h`, `menu.inc`, `reghook.c`, `<WORKSPACE_ROOT>\ps5-pc-mvfg\ps5-mvexport\mvexport_mod.cpp`, `mvexport_ui.h`, and `<WORKSPACE_ROOT>\Veyra-aux-v225\qml\Veyra\overlay\PoliceChannelOverlay.qml` directly.
   - Produce:
     1. **`docs/RENDER_ARCH.md`**: Concrete, evidence-backed pure-PS5 rendering architecture (zero PC required, zero `-1 GiB` VRAM patch, HDR10 PQ 203-nit + SDR support, coexistence with `VI-Patch` / `ps5-mvexport` / `ps5-mvfg`, font rasterization & memory budget for CJK glyphs on PS5).
     2. **`src/common/subs_format.h`**: Finalized C/C++ shared header for `subs.bin` + `SubFrameState` + `config.ini` schema.
     3. **`src/ui/`**: First complete, compilable host-testable C++ UI layout & tile/HDR10 PQ subtitle renderer (`subs_layout.h/.cpp`, `subs_render.h/.cpp` with `stb_truetype` or clean glyph cache interface + PC PNG preview test harness) for **Left Radio/Music + Right Police Tactical HUD**.
3. **Cross-Audit Gate**: After Phase 1 returns, `seat-core` audits `seat-arch`'s architecture/format/UI code, and `seat-arch` audits `seat-core`'s PS5 probe & live offset findings before Phase 2 integration.
