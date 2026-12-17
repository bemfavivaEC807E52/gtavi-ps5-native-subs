# G6SB v1 offline compiler

[build_ps5_subs.py](build_ps5_subs.py) reads the Radio, Music and unified Police databases from [LocalizationPlus 2026.12.7](https://github.com/liusihang/Veyra-LocalizationPlus/releases/tag/localizationplus-db-2026.12.7). Its output targets [subs_format.h](../src/common/subs_format.h) for PPSA38500 01.002.001. SQLite, Python and compressed audio fingerprints stay off the PS5. Only the host runs this tool.

## Build and check

Run the following from the repository root in PowerShell. Keep the data directory outside Git. The fetcher uses curl and Python 3.14's `compression.zstd`. The compiler and Python tests require Python 3.10 or later. LZ4 is needed for compressed images. OpenCC is needed only for the Traditional Chinese build when the release lacks a Traditional Chinese police database.

```powershell
$data = [IO.Path]::GetFullPath('..\ps5-veyra-study\scratch-tmp\gtavi-subs-db')
New-Item -ItemType Directory -Force -Path $data | Out-Null
$env:TEMP = $data
$env:TMP = $data
$env:PYTHONUTF8 = '1'
$env:SOURCE_DATE_EPOCH = '1796601600'
python -B -m pip install --no-cache-dir --target "$data\libs" lz4==4.4.5 opencc-python-reimplemented==0.1.7 fonttools
$env:PYTHONPATH = "$data\libs"
python -B tools\fetch_ps5_subs.py "$data"
python -B tools\build_ps5_subs.py --input-dir "$data" --lz4 --output "$data\subs.bin" --alternate "$data\subs.raw.bin"
python -B tools\build_ps5_subs.py --input-dir "$data" --lang zh-Hant --lz4 --output "$data\subs.hant.bin" --alternate "$data\subs.hant.raw.bin"
.\tests\subs_bin\run_tests.ps1 -DataDir $data -Hant
```

The fetcher verifies the Music and Radio ZIPs against GitHub asset SHA-256 values and extracts just their SQLite files. For Police it reads the ZIP directory and distribution recipe via explicit byte ranges, then checks the compressed and inflated SHA-256 values of all three SQLite members against that recipe. The full ZIP is a fallback for hosts without range support. Only run in a dedicated download directory. For pre-extracted resources, skip the fetcher and pass either `GameSub` or its parent.

`--raw` forces a plain string pool. `--lz4` writes a single LZ4 block without a size prefix. With neither option the compiler uses LZ4 for pools above 16 MiB. `--alternate` emits the opposite encoding from the same tables and timestamp. `SOURCE_DATE_EPOCH` selects the timestamp, otherwise the current Unix time is used. The measured builds use 2026-12-07 00:00 UTC for reproducibility. Each output is written through a temporary file in its destination directory and replaces the named output on success.

## Measured release coverage

| Channel | Wave keys | Tracks | Cues | Unique police records | Tracks referencing police records |
| --- | ---: | ---: | ---: | ---: | ---: |
| Radio | 5,056 | 5,056 | 33,424 | 0 | 0 |
| Music | 798 | 798 | 32,108 | 0 | 0 |
| Police | 1,112,704 | 1,112,690 | 1,112,690 | 52,343 | 839,525 |
| Total | 1,118,558 | 1,118,544 | 1,178,222 | 52,343 | 839,525 |

| File | Bytes | Stored pool bytes | Payload CRC-32 |
| --- | ---: | ---: | --- |
| `subs.bin` | 94,260,461 | 24,697,709 | `28537BE6` |
| `subs.raw.bin` | 136,671,616 | 67,108,864 | `F2D7515B` |

Console delivery uses the uncompressed `subs.raw.bin` read on demand (see Phase 2B SSD lookup budget below) so the game process never inflates the 64 MiB string pool into RAM; `subs.bin` (LZ4) is an optional compact transfer format.

Use [subset_font.py](subset_font.py) to subset an OFL CJK font directly to the exact code-point set of `subs.raw.bin` (4,390 code points / 3,826 CJK ideographs; `SourceHanSansSC-Medium.otf` shrinks from 15.8 MiB to **888,936 bytes** with 100% coverage).

### Text coverage and format limit

`G6SB_STRINGS_MAX` caps the **inflated** pool at 67,108,864 bytes. Full bilingual pools require 138,835,714 bytes for zh-Hans or 138,836,659 bytes for zh-Hant. The default `--sources auto` preserves every available Chinese cue, metadata, title and source-only cue. It then adds source strings in the following order until the remaining space cannot hold each new string. Music precedes radio speech, radio stems, ground officers and other police fragments. Repeated strings reuse their original offsets. The compiler reports skipped source counts. `--sources all` fails before writing if any source line would be omitted.

- zh-Hans includes 32,108 music, 21,470 radio and 985 police source lines. 11,954 radio and 1,111,705 police source lines lack room under the 64 MiB v1 cap.
- In both builds 103 lyric cues have only upstream source text. Display that text when `zh_off` is zero. In original-only mode many police and radio cues have no `src_off`. A complete bilingual image needs a larger reader limit and a corresponding console memory budget.
- The release supplies native zh-Hans and zh-Hant radio and music cue tables. The Police manifest supplies only zh-Hans. The zh-Hant build converts police text and metadata via OpenCC `s2t` (`opencc-python-reimplemented 0.1.7` in measured builds). Synthetic radio track identifiers containing hex stream IDs are omitted from `title_off` so the HUD title pill displays the clean station/program tag.

### Mapping decisions

- Wave identification follows [Zichun18-fk/gta-native-subs](https://github.com/Zichun18-fk/gta-native-subs/blob/main/tools/build_wave_map.py). Stream IDs are masked to 29 bits. Stem lookup uses index zero. Keys are deduplicated and ordered numerically by mode, ID, signed index, milliseconds and track index. Track duration and wave duration come from distinct source fields.
- Radio uses `duration_estimate` and `stream_id`. Four long mixes with zero stream IDs have explicit `stem_id` and `duration_seconds`. The 53 Snapmatic video entries lack wave keys and fall outside the three-channel scope. Adverts use the advert flag and announcer role. Other radio lines use talk and host defaults. The first available station or programme supplies the tag.
- Music uses `game_recording.audio` and the recording's declared wave seconds. All 43 instrumental tracks are title-only. Their 64 repeated instrumental labels are omitted. Other music cues use the singer role. Bracketed sound descriptions set the nonspeech bit.
- Police joins `reference_sources.n` to `tracks.n` and checks that the title equals the source asset ID. Canonical IDs own the cue and metadata. The compiler removes 16,109 duplicate variant keys, retains eight ambiguous stream IDs with `_sNNNNN` suffixes and maps 14 additional source aliases with matching timed captions. One alias, `audio_acffa000_1616d192`, lacks independent timing and is excluded. Police keys use index −1. The compiler does not infer extra streams from the NPC database.
- Police metadata projects accepted UI effects and confirmed grammar parameters. Literal 10-codes come from the English line. Unknown fields have offset zero. Unit names, vehicles, vehicle colors and locations occupy the four remaining offsets. Exact duplicate records share an index. All-empty routine records use `G6SB_NONE`. The 497 aviation additions lack separate metadata rows. Air PA uses the air role and tower captions use the dispatch role. Priority and category are HUD policy derived from reported events, pursuit, visual loss, search, deployment, withdrawal, threats and major events.
- Even with a ±4 ms window the index has ambiguous keys. Across 1,091 mode/ID groups, 529 distinct-track pairs share the same duration and another 7,230 have overlapping tolerance intervals. Resolve all returned candidates or flag ambiguity. Each successful query in the measured 21:32:14 sample had one candidate. Simultaneous streams remain a separate selection problem.

## Test and playback evidence

[run_tests.ps1](../tests/subs_bin/run_tests.ps1) builds [the same test source](../tests/subs_bin/test_subs_bin.cpp) as C11 and C++20 with Clang `-Wall -Wextra -Werror`. It compiles liblz4 1.10.0 from the sibling `ps5-veyra-study/mvexport` directory. Override `LZ4_DIR` for a directory containing `lz4.c` and `lz4.h` and `CLANG_DIR` for the compiler directory. Test binaries go under the selected data directory.

The frozen header exposes `g6sb_validate_header`, `g6sb_crc32_update`, `g6sb_validate_tables`, `g6sb_match_wave` and `g6sb_cue_at`. A host wrapper validates the header, checks the stored CRC, inflates the pool and validates the tables. The header has no combined `g6sb_validate` or `g6sb_find_wave` symbol. The [Python checks](../tests/subs_bin/test_subs_bin.py) additionally check section order, UTF-8 boundaries, deduplication, channel consistency, cue order, whole-table coverage, corruption handling and the pool cap.

Use the following command to check an existing file. Repeat `--check-live` for multiple raw sender reports. The optional `-Capture` parameter of the host runner is specific to the 21:32:14 regression capture.

```powershell
$capture = "$data\runs\ps5_wave_probe-20261217-213214.txt"
python -B tools\build_ps5_subs.py --output "$data\subs.bin" --check-live $capture
.\tests\subs_bin\run_tests.ps1 -DataDir $data -Hant -Capture $capture
```

See [PS5 live evidence](../docs/PS5_OFFSETS.md#phase-2-live-database-matches). The compiler makes no console changes. Keep the binaries, upstream downloads, extracted databases and test outputs outside the repository.

## Phase 2B — SSD lookup budget

The measured zh-Hans v1 raw image is 136,892,176 bytes (130.55 MiB). Header and tables total 69,783,312 bytes (66.55 MiB), including 68,238,416 bytes of police keys, tracks, cues and metadata. The string pool is 67,108,864 bytes. A wholly resident full bilingual image with the same tables would require 208,619,026 bytes (198.95 MiB), including 138,835,714 bytes of strings.

| Resident media data | Exact bytes |
| --- | ---: |
| 5,854 keys × 16 | 93,664 |
| 5,854 tracks × 24 | 140,496 |
| 65,532 cues × 20 | 1,310,640 |
| 95,858 distinct referenced strings including terminators | 3,876,398 |
| Total after packing media strings | **5,421,198** |

Radio alone references 2,296,569 string bytes and music references 1,580,919. Their union accounts for shared text. A 2–3 MiB budget fits the tables with a partial string cache. A complete media working set needs 5.17 MiB before cache management. The highest referenced media string offset is 67,108,859, so loading a prefix of the pool loses text.

**Suggested v1 layout in memory.** Scan the raw image once at startup on a worker. Check sizes, offsets, order, CRC, string boundaries and referenced ranges as the file streams through. Copy the media rows, retain their original indices, and pack their strings with a sorted `(originalOffset, localOffset)` map. Preserve original offsets in `SubFrameState`. The renderer needs an offset resolver with pinned storage for strings referenced by published snapshots. The existing inline full-image validators and direct `pool + offset` access assume a contiguous image. A paged reader needs equivalent checks and a resolver, with no change to the v1 file layout.

Police keys are interleaved with media keys in 1,806 runs. Index the complete table, using the maximum `(mode << 29) | stream_id` per 256-key block. The 4,370 blocks need 17,480 bytes with implicit block positions, or 52,440 bytes with 12-byte descriptors. A separate police-only index would need 4,347 such descriptors (52,164 bytes) and a different physical ordering. Lower-bound the maxima, then read `min(4096, remaining)` at `96 + 4096 × block`. Continue while the maximum equals the query and apply the signed index, wildcard, ±4 ms and deduplication rules across boundaries. These are logical reads starting 96 bytes into the file. Actual SSD page and cache behavior may differ.

Read matched police records by their original track, cue and metadata offsets. Fetch NUL-terminated strings in bounded chunks across page boundaries. The largest referenced police string measured 286 bytes including its terminator. Cache positive and negative lookups by full wave identity and database generation. Keep I/O on the worker and publish only complete snapshots. With four 4 KiB read buffers, 96 bytes of header, the compact index and an 8-byte offset map per distinct media string, the subtotal is **6,222,022 bytes (5.93 MiB)** before snapshot storage, worker stack, allocator overhead and the police string cache.

A Windows host replay used unbuffered seek/read on the actual raw image. It agreed with the full lookup for 129 distinct captured keys (126 single-block reads, three two-block reads) and 1,737 additional boundary queries at 178 same-ID block splits. This checks addressing and matching. PS5 `pread` latency, alignment behavior, frame-time impact and sustained memory consumption remain unmeasured. The existing single LZ4 block lacks random string access. Use the raw file for this design. Raising the inflated-string limit with validated reader support would allow complete bilingual raw data while retaining the v1 layout. Independent compressed blocks would warrant a versioned offset directory.
