# Third-Party Notices

`gtavi-ps5-native-subs` is licensed under **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** (see `LICENSE`).
It builds on and credits the following open-source projects and upstream communities:

## 1. Veyra-LocalizationPlus & GTAVI-Radio-ZH
- Upstream repositories:
  - [`liusihang/Veyra-LocalizationPlus`](https://github.com/liusihang/Veyra-LocalizationPlus) (`GPL-3.0`, authored by Richard Lew / `@liusihang`, with lyric-layout contributions by `@zeke-chin`)
  - [`liusihang/GTAVI-Radio-ZH`](https://github.com/liusihang/GTAVI-Radio-ZH)
- Role: Upstream Radio, Music Lyrics, and Unified Police Dispatch Chinese/bilingual subtitle databases (`localizationplus-db-*`) consumed by our offline `subs.bin` compiler. This repository redistributes no copyrighted game audio or raw upstream database archives.

## 2. GTA Native Subs (`Zichun18-fk/gta-native-subs`)
- Upstream repository: [`Zichun18-fk/gta-native-subs`](https://github.com/Zichun18-fk/gta-native-subs) (`GPL-3.0-or-later`)
- Role: Reference design for read-only RAGE active wave-slot tracking (`WaveAudioTracker.cpp`) and compact wave-to-subtitle mapping (`tools/build_wave_map.py`) originally validated on Xbox/GDK `1.0.2.1`.

## 3. PS5 Payload Toolchain & Display-Buffer Compositing References
- [`Swordpdf/ps5-mvfg`](https://github.com/Swordpdf/ps5-mvfg) (`GPL-3.0`) — PS5 `64KB_R_X` display-buffer tiling, 2:10:10:10 PQ BT.2020 HDR10 compositing, and `ps5-payload-sdk` build conventions.
- [`ps5-payload-dev/sdk`](https://github.com/ps5-payload-dev/sdk) (`GPL-3.0`) — PS5 userland payload SDK and `<ps5/mdbg.h>` read-only memory APIs.
