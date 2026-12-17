# GTA VI PS5 Native Subtitles (`PPSA38500` `v01.002.001`)

[![Release](https://img.shields.io/github/v/release/bemfavivaEC807E52/gtavi-ps5-native-subs)](https://github.com/bemfavivaEC807E52/gtavi-ps5-native-subs/releases/latest)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)

> **中文** | **[English](#english)**

面向**无电脑端主机玩家**的 PS5 原生 **Grand Theft Auto VI（`PPSA38500` `v01.002.001`）** 中文 / 中英双语实时字幕插件：**100% 运行在 PS5 本地（无需 PC、无需采集卡、无需录屏识别），零音频劫持（完整保留 Dolby Atmos 全景声与 DualSense 手柄扬声器），零游戏本体文件改动、存档安全、支持无需重启游戏一键停用与还原。**

![GTA VI PS5 4K HDR10 Live Subtitle Preview](docs/images/ps5-live-preview.jpg)
*PS5 真机 4K HDR10 实拍：左下区双语电台 / 歌词字幕与右上区独立警方战术调度 HUD，与原版底部主线字幕、小地图、通缉星级及现金栏互不遮挡。*

---

## 直接下载 / Direct Downloads (`v1.0.1`)

前往 **[GitHub Releases](https://github.com/bemfavivaEC807E52/gtavi-ps5-native-subs/releases)** 下载整包或单独 Payload：

| 文件 | 说明（中文 / English） | 大小 | SHA-256 | 直接下载 |
| --- | --- | ---: | --- | --- |
| `gtavi-subs-v1.0.1-ps5-zh-Hans.zip` | **PS5 一键整包（简体中文 + 双语）**：含 `gtavi-subs.elf`、`gtavi-subs-auto.elf`、`subs.raw.bin`、子集化思源黑体 `font.otf`、默认 `config.ini` 与安装说明 | `39,116,194 B` | `32734a84acfcf62337d4673d1f78e733afda6ddc5bc107af28c86ddf23614693` | [Download (v1.0.1)](https://github.com/bemfavivaEC807E52/gtavi-ps5-native-subs/releases/download/v1.0.1/gtavi-subs-v1.0.1-ps5-zh-Hans.zip) |
| `gtavi-subs.elf` | 手动加载 Payload（进游戏后通过 `elfldr` 或 Payload Manager 启动） | `335,240 B` | `dbf056309c645255215d61a243f5a97e3acffd1d9232de5298531098c7d68c8c` | [Download (v1.0.1)](https://github.com/bemfavivaEC807E52/gtavi-ps5-native-subs/releases/download/v1.0.1/gtavi-subs.elf) |
| `gtavi-subs-auto.elf` | 自动守护 Payload（放入 etaHEN / Payload Manager 自启动，自动等待 GTA VI 启动挂载） | `113,120 B` | `d1f35fba562311dee413c5bb8b127a72d00fb37549e8fcbdf549fc5a7a88e4b6` | [Download (v1.0.1)](https://github.com/bemfavivaEC807E52/gtavi-ps5-native-subs/releases/download/v1.0.1/gtavi-subs-auto.elf) |

---

## 中文说明

### 核心特性

1. **三大专属频道（不包含路人杂音）**
   - **电台（Radio）**：全部电台 DJ 串词、脱口秀、播客（如 WKTT 洞若观火《铁砖秀》《理查德·巴斯汀秀》《终结之篇》等）、新闻与广告（5,056 条音轨）。
   - **音乐（Music）**：车载电台与步行耳机点播的实时同步中英双语歌词与歌名标识（798 首曲目）。
   - **警方调度（Police）**：独立右上角战术 HUD，实时显示警方无线电调度与现场警员语音（1,112,690 条警方音轨与 52,343 条结构化代码/单位/车型元数据）。
2. **原生 RAGE 内存直读 + 精准声学过滤**
   - 直接读取 RAGE 音频槽位与混音器路由表（无录音、无语音识别、不破坏 Dolby Atmos 全景声与 DualSense 手柄声道）。
   - **精确识别玩家真正收听的音频**：
     - 直接校验游戏引擎玩家电台/耳机状态（`g_RadioAudioEntity`，`base + 0x0DCEC6C0`、`cur = +0xF68`、`cur + 0x08 == wave + 0x34`）并结合混音器下游引用（车内 `0/2/1`、步行耳机 `0/2/0`），彻底杜绝路人车、酒吧、商铺等 3D 外放音响误出字幕；
     - **DualSense 蓝牙手柄警台精准门控**：仅放行警用无线电专用子总线（`SpchDsp_0..7`，`bus 119..126`）中实际输出至 DualSense 手柄扬声器的内容（响亮调度 `peak >= 1.0` 首帧放行；较轻的手柄警员无线电回复如 `peak ~ 0.5` 直接核对 `bus 128 ("Pad")` / `M + 0x3CD48` 硬件输出缓冲与当前总线 PCM 信号），彻底过滤后台无声警台空转与不走手柄扬声器的 3D 街头喊话（`bus 5 → 1 "Speech"`）；
     - 媒体匹配采用 15 ms 最近时长容差，兼容上游 0.01 秒量化时长估值的长篇脱口秀/播客节段。
3. **4K HDR10 / SDR 原生 GPU 计算着色器合成**
   - 通过独立 `sceAgcDcbSetFlip` GOT 钩子注入 RDNA 2 MUBUF 计算着色器，直接按 PS5 `64KB_R_X` 瓦片布局合成到游戏交换链，自动识别 **HDR10（PQ BT.2020 2:10:10:10，默认纸白 203 nits）** 与 **SDR（sRGB）**。
   - **双区防遮挡布局**：左下区小地图上方 2 排堆叠显示电台/歌词（上排淡显上一句、下排高亮当前句，4K 默认 `38 px`），右上区位于通缉星级与现金栏下方（`right_x=48, right_top=600`），底部中区完全让位给游戏原版主线对话字幕。
   - **启动内置 GPU 自检**：进入实时混合前自动在显存内完成 32,768 像素 SDR+HDR 位精确自检，零画面异常。
4. **全生态零冲突共存**
   - 引导期临时代码洞仅占用 `1,031 B`（`0x08F69BC0..0x08F69FC7`），模块启动后即刻清零归还；`SetFlip` 钩子自动链式转发既有模块。
   - 已在 PS5 真机上实测与 `VI-Patch`（`40 FPS` / `120 Hz`）、[`gtavi-ps5-qol-payloads`](https://github.com/bemfavivaEC807E52/gtavi-ps5-qol-payloads) 全家桶、以及 `ps5-mvexport` + PC 端 Veyra 原生运动矢量 3× DLSS 帧生成 / 超分 / 神经渲染 **长期四方稳定共存（零报错、零掉帧）**。

### 快速安装与使用（运行期零电脑）

1. 下载发行版里的 **`gtavi-subs-v1.0.1-ps5-zh-Hans.zip`** 并解压。
2. 将压缩包里的 `data/gtavi-subs/` 整个目录复制到 PS5 的 **`/data/gtavi-subs/`**（可通过 U 盘 + PS5-Xplorer、PS5Upload 或 FTP `2121` 端口）：
   - `/data/gtavi-subs/subs.raw.bin`
   - `/data/gtavi-subs/font.otf`
   - `/data/gtavi-subs/config.ini`
3. 启动 GTA VI（`PPSA38500` `v01.002.001`），然后二选一：
   - **手动加载**：通过 `elfldr`（`<PS5_IP>:9021`）或 Payload Manager 运行 `gtavi-subs.elf`；
   - **开机自启**：将 `gtavi-subs-auto.elf` 放入 etaHEN / Payload Manager 自动加载目录（后台低占用等待游戏启动并自动挂载）。
4. **自定义样式**：直接编辑 `/data/gtavi-subs/config.ini`（完整注释参考 [config/config.ini.example](config/config.ini.example)），可自由开关三大频道、切换双语 / 仅中文 / 仅原文、调整字号、HDR 纸白亮度与字幕位置。
5. **无需重启游戏一键停用 / 还原**：在 PS5 上创建任意空文件 **`/data/gtavi-subs/stop`**，约 2 秒内插件会自动摘除钩子、释放所有常驻线程并清理标记；如需彻底卸载，删除 `/data/gtavi-subs/` 目录即可。

### 已知说明与词库覆盖

- 字幕词库由开源社区项目 [`liusihang/Veyra-LocalizationPlus`](https://github.com/liusihang/Veyra-LocalizationPlus)（`GPL-3.0`）与 [`liusihang/GTAVI-Radio-ZH`](https://github.com/liusihang/GTAVI-Radio-ZH) 编译生成；如遇到极少数未收录的新增曲目或对白，可使用本仓库 `tools/fetch_ps5_subs.py` + `tools/build_ps5_subs.py` 从最新上游数据库重新离线编译 `subs.raw.bin`。
- 繁体中文（`zh-Hant`）支持通过 `tools/build_ps5_subs.py --lang zh-Hant` 与 `tools/subset_font.py` 离线编译生成专属词库与字库。

### 关联项目

- **[gtavi-ps5-qol-payloads](https://github.com/bemfavivaEC807E52/gtavi-ps5-qol-payloads)**：GTA VI PS5 伴随插件合集（Mandy 替换脸模、徒步自由换装/换枪、枪械断肢爆头、Base PS5 画质预设解锁），与本插件 100% 零冲突共存。
- **[PS5-PC-MVFG](https://github.com/bemfavivaEC807E52/ps5-pc-mvfg)**：利用 PS5 游戏引擎原生运动矢量与深度数据，结合 RTX 电脑为真机 PS5 GTA VI 提供 NVIDIA DLSS 帧生成与神经渲染增强，已实测与本插件稳定共存。

---

<a id="english"></a>

## English

Standalone native Chinese / bilingual subtitle overlay for **Grand Theft Auto VI (`PPSA38500`, `v01.002.001`)** on PS5 — **100% console-native with zero PC required at runtime, zero audio capture (preserves 100% Dolby Atmos & DualSense speaker output), zero game-file modifications, save-safe, and cleanly reversible without restarting the game.**

### Key Features

1. **Three Dedicated Channels (No Ambient Pedestrian Chatter)**
   - **Radio**: DJ banter, talk radio, podcasts (e.g., WKTT Talk Radio *Hit The Bricks*, *The Richard Bastion Show*, *Final Act*), news, and commercials (5,056 tracks).
   - **Music**: Real-time synchronized bilingual lyrics and track title pills for in-car radio and on-foot headphones (798 tracks).
   - **Police**: Independent top-right tactical HUD for police radio dispatch and officer speech (1,112,690 tracks with 52,343 structured code/unit/vehicle metadata entries).
2. **Read-Only RAGE Audio Tracking & Acoustic Gating**
   - Reads RAGE active wave slots and mixer routing tables directly without touching audio output or running ASR.
   - **Player-focused media filter**: Gates media candidates on the engine's active player radio/headphone station (`g_RadioAudioEntity` at `base + 0x0DCEC6C0`, `cur = +0xF68`, matching `*(u16 *)(cur + 0x08) == *(u16 *)(wave + 0x34)`) combined with `refs[1] >= 2 && refs[1] > refs[2]` (`0/2/1` in-car, `0/2/0` on-foot headphones), eliminating nearby NPC car, club, and world stereo false positives.
   - **DualSense hardware-verified police radio filter**: Strictly admits police radio transmissions on `SpchDsp_0..7` (buses `119..126`) routed to the DualSense speaker (`peak >= 1.0` for dispatches, or live PCM verification on both the active `SpchDsp` bus and DualSense hardware output `bus 128 ("Pad")` / `M + 0x3CD48` for quieter officer radio replies around `peak ~ 0.5`), blocking silent virtual/background scanner loops and 3D street speech (`bus 5 -> 1`).
   - **15 ms media closest-match floor**: Accurately matches 10 ms-quantized upstream talk-radio/podcast durations against exact PS5 sample counts while keeping police at strict header tolerance (`4 ms`).
3. **Native 4K HDR10 / SDR GPU Compute Compositing**
   - Hooks `sceAgcDcbSetFlip` via GOT chaining and dispatches an RDNA 2 hardware-bounds-checked MUBUF compute shader directly onto PS5 `64KB_R_X` tiled swapchains, automatically adapting to **HDR10 (PQ BT.2020 2:10:10:10, 203 nits paper white)** and **SDR (sRGB)**.
   - **Dual-zone non-overlapping layout**: 2-row stacked Radio/Music subtitles above the bottom-left minimap (dimmed previous cue + full-brightness current cue, default `38 px` at 4K) and Police tactical HUD on the right below wanted stars & cash (`right_x=48, right_top=600`), keeping bottom-center native dialogue subtitles completely unobstructed.
   - Includes a startup **32,768-texel in-memory GPU self-test** (SDR + HDR bit-exact check) before enabling live blending.
4. **Full Ecosystem Coexistence**
   - Uses a transient `1,031 B` loader stub (`0x08F69BC0..0x08F69FC7`) that self-zeros immediately after module startup and chains cleanly with existing `SetFlip` hooks.
   - Hardware-verified coexisting with `VI-Patch` (`40 FPS` / `120 Hz`), [`gtavi-ps5-qol-payloads`](https://github.com/bemfavivaEC807E52/gtavi-ps5-qol-payloads), and `ps5-mvexport` + PC Veyra native-MV 3× DLSS Frame Generation / SR / Neural Rendering.

### Quick Installation (Zero PC Needed at Runtime)

1. Download and extract **`gtavi-subs-v1.0.1-ps5-zh-Hans.zip`** from [Releases](https://github.com/bemfavivaEC807E52/gtavi-ps5-native-subs/releases/latest).
2. Copy `data/gtavi-subs/` to **`/data/gtavi-subs/`** on your PS5 (via USB + PS5-Xplorer, PS5Upload, or FTP port `2121`):
   - `/data/gtavi-subs/subs.raw.bin`
   - `/data/gtavi-subs/font.otf`
   - `/data/gtavi-subs/config.ini`
3. Start GTA VI (`PPSA38500` `v01.002.001`), then run either:
   - **`gtavi-subs.elf`** manually via `elfldr` (`<PS5_IP>:9021`) or Payload Manager, OR
   - **`gtavi-subs-auto.elf`** in etaHEN / Payload Manager autoload to attach automatically when GTA VI launches.
4. **Configuration**: Edit `/data/gtavi-subs/config.ini` (see [config/config.ini.example](config/config.ini.example)) to toggle channels, switch `bilingual` / `zh_only` / `src_only`, or adjust font sizes, HDR paper white, and zone placement.
5. **Clean Stop / Uninstall (No Game Restart Needed)**: Create any empty file at **`/data/gtavi-subs/stop`**. Within ~2 seconds the module unhooks cleanly, restores the previous `SetFlip` target, and exits. Delete `/data/gtavi-subs/` to remove all files.

---

## Development, Build & Testing Tools

- **PS5 Cross-Compilation & GPU Shader Pipeline** ([src/ps5/build_ps5.sh](src/ps5/build_ps5.sh)):
  - `prospero-clang18` (`-std=c++20 -O2 -march=znver2 -Werror -fno-exceptions -fno-rtti`), LLVM `llc` (`-mcpu=gfx1030` AMDGPU ISA), `lld`, `ps5-payload-sdk`, and `ps5-native-tool`.
- **Offline Database & Font Compiler** ([tools/README.md](tools/README.md)):
  - Python 3 (`tools/fetch_ps5_subs.py`, `tools/build_ps5_subs.py`, `tools/subset_font.py`, `tools/check_audible.py`).
- **Self-Written Host Verification Suites** (built with MSYS2 `clang++` `-mavx2 -mfma -Werror`):
  - [tests/ui/test_ui.cpp](tests/ui/test_ui.cpp) (`tests/ui/build_host.sh`): **557/557 checks passing** (PQ/BT.2020 color math, `64KB_R_X` swizzle & AVX2 blending, glyph LRU cache, kinsoku wrapping, 600 randomized layout fuzz cases).
  - [tests/ps5/test_db_reader.cpp](tests/ps5/test_db_reader.cpp) (`tests/ps5/build_host.sh`): **108/108 checks passing** (G6SB v1 validation, 1.7M wave-key match parity, real PS5 capture replay, seqlock concurrency, allocation-failure injection).
  - [tests/ps5/test_blend_math.cpp](tests/ps5/test_blend_math.cpp): **69/69 checks passing** (1.96M SDR+HDR texel parity, PM4 packet builder, 32,768-texel GPU kernel emulation).
  - [tests/ps5/test_module_heap.cpp](tests/ps5/test_module_heap.cpp): **192,949/192,949 checks passing** (freelist allocator stress and 4-thread concurrency).

## Documentation & Architecture

- [docs/SPEC-v0.1.md](docs/SPEC-v0.1.md) — Project specification and G6SB v1 contract
- [docs/PS5_OFFSETS.md](docs/PS5_OFFSETS.md) — `PPSA38500` `v01.002.001` RAGE wave pool, mixer graph, and `SetFlip` signatures
- [docs/PS5_RUNTIME.md](docs/PS5_RUNTIME.md) — Loader handoff, compact transient stub, GPU self-test, and hot-swap lifecycle
- [docs/RENDER_ARCH.md](docs/RENDER_ARCH.md) — Dual-zone HDR10/SDR renderer, glyph cache, and `config.ini` schema

## License & Credits

Licensed under **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Special thanks to [`liusihang/Veyra-LocalizationPlus`](https://github.com/liusihang/Veyra-LocalizationPlus), [`liusihang/GTAVI-Radio-ZH`](https://github.com/liusihang/GTAVI-Radio-ZH), [`Zichun18-fk/gta-native-subs`](https://github.com/Zichun18-fk/gta-native-subs), [`Swordpdf/ps5-mvfg`](https://github.com/Swordpdf/ps5-mvfg), and [`ps5-payload-dev/sdk`](https://github.com/ps5-payload-dev/sdk).
