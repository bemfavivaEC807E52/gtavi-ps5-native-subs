# PS5 RAGE wave slots for PPSA38500 01.002.001

The live process exposed all four globals. Phase 1 verified four advancing speech streams. [Phase 2](#phase-2-live-database-matches) verified advancing music and radio stems and matched all three database channels. Several songs advanced at once. [Phase 2B](#phase-2b-audible-slot-disambiguation) separated the connected V-Rock mixer path. Independent confirmation of the audible station is pending.

Captures were taken on 2026-12-17 (UTC+08:00) via `<PS5_IP>:9021`. The game remained at PID 111 throughout the observations. `sceKernelGetAppInfo` matched `PPSA38500` and the runtime module query returned `eboot.bin` base `0x00400000`. The version attribution uses two exact code signatures at RVAs `0x03F72D29` and `0x03F73F11` from the local 01.002.001 reference. The console file API denied direct access to package metadata (`fs_read_path_not_allowed`). No full executable digest or independent package-version read was obtained.

## Integration values

All offsets below are in bytes. Add the RVA to the module base once. Re-read pointers in each process. All values are little-endian, with 64-bit pointers.

| Symbol | PS5 RVA | Live VA | Contents in PID 111 |
| --- | ---: | ---: | --- |
| `kWavePoolRva` | `0x0DD33F80` | `0x0E133F80` | Inline 16-byte pool, objects `0x100ABFBF90`, capacity 1280, stride `0x2F0` |
| `kActiveMaskRva` | `0x0DD2CBB0` | `0x0E12CBB0` | Inline 160-byte bitset, least significant bit first |
| `kCursorsRva` | `0x0DD2EF58` | `0x0E12EF58` | Inline 1280 × 16 bytes at mask `+0x23A8` |
| `kBankPoolRva` | `0x0DD79E00` | `0x0E179E00` | Pointer value `0x100C8D2020`. Bank stride **`0x870`** |
| `kRadioMgrRva` | `0x0DCEC6C0` | `0x0E0EC6C0` | `g_RadioAudioEntity*`: total stations (`u32 +0x840`, 141), wheel count (`u32 +0x964`, 22), active player station pointer (`u64 +0xF68`; `0` when off, otherwise `*(u16 *)(cur + 0x08) == *(u16 *)(wave + 0x34)`) |

### DualSense Speaker (`Pad`) & Police Radio Submixes (`v1.0.1`)

Live mixer inspection of `audMixerDeviceProspero` (`M = *(u64 *)(base + 0x0E7BB860)`, `nbus = 132`, stride `0x820`, name JOAAT hash at bus `+0x810`) and `CreateSubmix` calls (`0x2dd9300..0x2ddd0e7`) identified the hardware output chain for the PS5 DualSense controller speaker:

- `bus 119..126` (`SpchDsp_0..SpchDsp_7`, hashes `0x8b645b27..0xccb35db8`, mono) — 8 dynamic speech-DSP submixes for police radio transmissions.
- `bus 81` (`ScannerFE`, `0x843c78a4`) and `bus 80` (`ScannerPos`, `0xa610d2d8`) — frontend vs. 3D positional scanner submixes.
- `bus 128` (`Pad`, `0x4a0cad48`, mono, pointer cached at `M + 0x3CD38`, PCM buffer at `bus + 0x670`) — sole mixer submix copied directly by `audMixerDeviceProspero` (`0x83882ff..0x8388415`) into the `sceAudioOut2` DualSense speaker buffer (`*(u64 *)(M + 0x3CD48)` at float offset `*(u32 *)(M + 0x3CD8C)`, 256 samples / 1024 bytes per tick; zeroed via `memset` when silent).
- `bus 129` (`PadHaptics`, `0xede2735a`, stereo) — DualSense haptic actuator output.
- `bus 5` (`Speech`, `0x09bbf7c4` → `bus 1` `Ambisonics Endpoint`) — 3D world street voices (not routed to the DualSense speaker).

The PS5 bank stride exceeds the Xbox 1.0.2.1 reference (`0x868`) by eight bytes. The end of the PS5 cursor array is `0x28` bytes before the wave pool. The field at bank-global `+8` held `0xA` in the exploratory read. Its meaning and the bank capacity are unresolved. The probe restricts bank lookups to indices 0–511. This is a sampling limit.

| Base | Offset | Type | Use |
| --- | ---: | --- | --- |
| WavePool | `+0x00`, `+0x08`, `+0x0C` | `u64, u32, u32` | Objects pointer, capacity, stride |
| Objects + slot × `0x2F0` | `+0x68`, `+0x6A` | Two 16-bit words | Bank slot and stream index. The code sign-extends the bank word. Reject negative bank slots and `0xFFFF` for either field. |
| ActiveMask | `slot >> 3` | `u8` | Require `byte & (1 << (slot & 7))` |
| Cursors + slot × `0x10` | `+0x00`, `+0x04` | `u32, u32` | Total and current interleaved sample counts |
| Same cursor | `+0x08`, `+0x0C` | `u32, u32` | Unknown changing word, packed format |
| Banks + bankSlot × `0x870` | `+0x08` | `u64` | Resource pointer |
| Resource | `+0x30` | `u64` | Directory pointer |
| Directory | `+0`, `+4`, `+8`, `+0xC` | Four `u32` | Magic `0x54414441`, flags, count, header-size field |
| Speech directory `0xFF020001` | `+0x10 + 4 × streamIndex` | `u32` | Require index below count. Mask the entry with `0x1FFFFFFF`. Query mode 1 with the original index. |
| Stem directory `0xFF250001` | `+0x24` | `u32` | Mask word 9 with `0x1FFFFFFF`. Query mode 0 with index 0. Preserve the raw index for diagnostics. |

Stem checks follow the [Xbox reference](upstream-ref/WaveAudioTracker.xbox.cpp). Require word 3 equal to 64 or 72, the high byte of word 11 equal to `0x48` and that of word 13 equal to `0x55`. Phase 1 observed size 64 and Phase 2 verified size 72. Reject zero IDs. In Phase 1, banks 444 and 451 had the same stem flag with count 5 and size `0x66`. These accounted for eight unsupported slot observations per window. Their IDs were excluded. Other observed flags `0xFF210001` and `0xFF610001` provided timing controls only.

## Evidence for the layout

1. The initial read-only survey covered data RVAs `[0x0A400000, 0x0F60E048)`. It found 606 plausible cursors with common rates in one alignment class starting at `0x0DD2EF58`. Three 1280-entry pools had strides `0x2F0`, `0x1F0` and `0xA000`. Only the first matched the subsequent wave references. An unrelated candidate at `0x0CD4E258` had stride `0x870` but failed the ADAT chain test.
2. A targeted search for x86-64 address calculations located independent references to both arrays and the bank pointer. The final probe decodes the operands below and checks both sets for agreement before scanning a 32 KiB data window. It stops on an image, opcode, stride or layout mismatch.
3. The wave lookup at RVA `0x00AF3737` loads the pool pointer, multiplies the index by the dword at pool `+0xC` and adds the product. At `0x00AF3787` the code reads the signed word at `+0x68` and compares it and the word at `+0x6A` with −1. A separate search matched 25 signed bank loads near bank address calculations. An initial search for zero-extension alone found none.
4. In the 64-window capture, all 4,300 in-range pairs selected by the mask resolved to ADAT. Using the next slot as a control yielded 1,023 in-range pairs. The mask also excluded 36,263 otherwise plausible cursor observations. Counts include repeat observations across windows.

| Operand | First instruction RVA | Second instruction RVA | Decoded result |
| --- | ---: | ---: | --- |
| RIP-relative pool load | `0x0060329B` | `0x006D825D` | `0x0DD33F80` |
| RIP-relative mask address | `0x00191613` | `0x006D828E` | `0x0DD2CBB0` |
| Indexed cursor displacement | `0x006035C0` | `0x006047A1` | `0x23A8` |
| Immediate multiply and RIP-relative add | `0x00093F15` | `0x006046F8` | `0x870` and `0x0DD79E00` |

Selected raw discovery lines follow. The operator addresses in `disp` and `index` point to the displacement or opcode within the instruction.

```text
pool rva=0xdd33f80 objects=0x100abfbf90 cap=1280 stride=0x2f0
cursors hits=606 first=0xdd2ef58 last=0xdd32ed8
mask rva=dd2cbb0 cnt=75 intersect=30 live=15
lea=0x6035b5 disp=0x6035c4 nearby=e0044c8db408a8230000
lea=0x604776 disp=0x6047a5 nearby=f8ff4a8d8402a8230000
xref=93f15 4d69c8700800004c030ddd5ece0d
xref=6046f8 4c69c7700800004c0305fa56770d
xref=60329b 488b05de0c730d
xref=191613 488d0d96b5b90d
xref=6d825d 488b051cbd650d
xref=6d828e 488d151b49650d
index=0x6046f2 load=480fbf7b68 imul=0x6046f8 scale=0x870 add=0x6046ff
bank_references=79 bank_loads=25
```

## Timing and stream validation

`rate = format & 0xFFFF` and `channels = (format >> 16) & 3`. The cursor filter requires bit 19, rate at least 8000, one or two channels, nonzero total, neither count equal to `0xFFFFFFFF` and current at most one second beyond total. Milliseconds are rounded to nearest using `samples × 1000 / (rate × channels)`. Position is clamped to duration. An unavailable count yields `-1` for the affected time.

Each sample spans two reads centered on a monotonic clock. `same=1` requires the active bit, pair, total, format, resource, directory and cached header to agree across both reads. The probe reads the pair, pointer chain, leading directory words and mask again before emitting a key. Reads occur while the game runs and cannot provide an atomic snapshot. `valid` applies to the second cursor. `on_rate=1` requires two valid cursors, stable identity, positive movement, a 240–300 ms interval and an increment within 10% of the elapsed time multiplied by rate and channel count. That tolerance is a probe diagnostic. The subtitle lookup tolerance remains ±4 ms.

| Slot | Mode | Bank / raw index | Stream ID | Duration (ms) | Observed positions (ms) | Rate-matched windows |
| ---: | --- | --- | --- | ---: | --- | ---: |
| 528 | Speech | 431 / 1965 | `0x1FC74AEF` | 2520 | 2121, 2371 | 2 |
| 961 | Speech | 432 / 1476 | `0x186FFE9D` | 1800 | 7 through 1762 | 7 |
| 991 | Speech | 393 / 0 | `0x06502777` | 1100 | 0 through 1065 | 4 |
| 882 | Speech | 419 / 968 | `0x106271E7` | 1045 | 447, 697, 948 | 3 |
| 949 | Stem, loaded | 447 / 1 | `0x15AF6D8C` | 106527 | 0, bit 19 clear | 0 |

For slot 528, `0x9FC74AEF & 0x1FFFFFFF = 0x1FC74AEF`. The 32 kHz mono clock advanced by 8,021 samples in 250,448 µs, compared with 8,014 expected. For slot 991, a 48 kHz mono clock advanced by 12,032 in 250,390 µs, compared with 12,019 expected. The default capture also includes a 48 kHz stereo control on slot 835 with 24,064 samples in 250,375 µs, compared with 24,036 expected.

| Capture | Windows | Read calls / failures | In-range / ADAT | Forward / on rate | Timed speech / stem |
| --- | ---: | ---: | ---: | ---: | ---: |
| 21:26:29 | 64 | 3270 / 0 | 4300 / 4300 | 885 / 859 | 16 / 0 |
| 21:26:54 | 8 | 456 / 0 | 549 / 549 | 116 / 98 | 0 / 0 |

Of 7,543 set-bit observations, 2,694 failed the bank/index range filter. The log combines out-of-range banks and sentinel indices in this count. Of 1,001 positive deltas, 44 fell outside the timing tolerance. Their cause remains unresolved. The sender's optional klog connection on 3232 was refused with WinError 10061. Both 9021 socket reports include their completion markers. `ok=1` indicates probe completion with no copyout failures.

## Phase 2 live database matches

The [compiler](../tools/build_ps5_subs.py) matched the 2026.12.7 SQLite release after serialization and LZ4 decoding. The [build notes](../tools/README.md) cover format limits and test commands. All times below use the same date and time zone as Phase 1.

| Phase 1 stream | Result at ±4 ms |
| --- | --- |
| `0x1FC74AEF` | Police, 2520 ms, 2 timed hits |
| `0x186FFE9D` | Police, 1800 ms, 7 timed hits, unit 2-9-5 |
| `0x106271E7` | Police, 1045 ms, 3 timed hits, code 10-4 |
| `0x06502777` | No indexed ID, 1100 ms, 4 timed samples |
| `0x15AF6D8C` | No indexed ID, 106527 ms, loaded with bit 19 clear |

At 21:32:14, the same 64-window ELF recorded 2,342 socket lines in `ps5_wave_probe-20261217-213214.txt`, SHA-256 `62f12094a5b9df80ab4448a308114dfea5d79d5b47f59394b2e7c5bcac6da7c4`. The capture checker validated 64 windows of 250,366–251,473 µs, 15,630 reads and zero copyout failures. Five observations changed during the final identity check. The optional klog connection on 3232 again returned WinError 10061.

The counters recorded 316 on-rate stem and 377 on-rate speech observations. The probe limits detailed printing to six advancing samples per mode per window. Of 651 printed samples, 645 met `valid=1 same=1 on_rate=1`. The table counts only these 645. Of the remaining six, three matched loaded database entries.

| Channel | Distinct timed keys matched | Timed rows matched | Positions with a Chinese cue |
| --- | ---: | ---: | ---: |
| Radio | 2 | 95 | 89 |
| Music | 6 | 252 | 174 |
| Police | 1 | 14 | 14 |
| Total | 9 of 32 | 361 of 645 | 277 |

Music IDs were `0x11FBB6BC`, `0x1AF317EC`, `0x1BC8CDEC`, `0x1F9D3C79`, `0x083A4EDF` and `0x1A621C8E`. Radio matched `0x06AF8AE7` (Final Act, stem) and `0x073B58B5` (Radio La Ola, speech index 39). Police matched `0x11904485` (3780 ms, wildcard index). Slot 173 resolved to MÅNESKIN's “I Wanna Be Your Slave” at 69,039 ms, inside the cue at 65,304–69,563 ms. The radio stem matched 797,803 ms against a 797,800 ms key. Four other query keys shared IDs with police records but failed duration matching. The other unmatched keys remain unidentified.

**Selection constraint.** Every window had at least two simultaneous rate-matched music keys. Cursor progress alone cannot establish which song or programme reached the player's mix. Confirm the selected station or mixer state before routing content to the HUD. A separate 21:33:59 report contained loaded keys for Vice City FM and “A Milli” with zero timed target observations. Model parity, relaunch behavior, audible selection and rendered output remain unverified.

Selected lines from the 21:32:14 report follow.

```text
window=1 dt_us=250462
sample slot=173 mode=0 bankSlot=457 streamIndex=1 queryIndex=0 streamId=0x11fbb6bc durationMs=167833 positionMs=69039 valid=1 same=1 on_rate=1
raw mask=20 bit=5 pair_va=0x100ac1bc28 cursor_va=0xe12fa28 total=16111968 current=6603656->6627720 unknown=0xcb58 format=0x1abb80 sps=96000 delta=24064 expected=24044
chain bank_va=0x100c9c3010 resource=0x100c9e6780 directory=0x113ba25530 h=54414441/ff250001/2/0x48 entry=31fbb6bc h11=48000001 h13=5502bf00
sample slot=1007 mode=0 bankSlot=453 streamIndex=1 queryIndex=0 streamId=0x6af8ae7 durationMs=797803 positionMs=157813 valid=1 same=1 on_rate=1
raw mask=fd bit=7 pair_va=0x100acb4e08 cursor_va=0xe132e48 total=76589090 current=15126012->15150076 unknown=0xcb58 format=0x1abb80 sps=96000 delta=24064 expected=24044
chain bank_va=0x100c9c0e50 resource=0x100c9e6580 directory=0x113ba31530 h=54414441/ff250001/2/0x48 entry=26af8ae7 h11=48000001 h13=550d1700
sample slot=538 mode=1 bankSlot=431 streamIndex=1053 queryIndex=1053 streamId=0x11904485 durationMs=3780 positionMs=273 valid=1 same=1 on_rate=1
raw mask=14 bit=2 pair_va=0x100ac5ec58 cursor_va=0xe1310f8 total=120960 current=725->8746 unknown=0x8f02 format=0x97d00 sps=32000 delta=8021 expected=8015
chain bank_va=0x100c9b54b0 resource=0x100c9e5a80 directory=0x1139394e50 h=54414441/ff020001/1920/0x10e10 entry=91904485
g6wave: done ok=1 reads=15630 faults=0 elapsed_us=16083323
```

## Phase 2B: Audible-slot disambiguation

**Verified result.** The read-only probe reconstructs the wave → voice → send → bus chain. A downstream reference test separated one V-Rock path from concurrent music paths during the measured captures. The same path carried speech and music during DJ overlap. This identifies a connected mixer path. The player-selected station and final hardware output still require an independent listening check.

### Baseline after the reported station switch

The existing 22:04:38 capture (`981c48ec9b8edc22b2529dc879319973f6c3ac2900a593fc6f44f8076c3e5bc2`) passed the 64-window checker. Silver Lines (615, `0x0BD534C8`), CELOS (788, `0x054BB8A1`) and Shakedown (922, `0x1240340B`) each advanced for all 64 windows. The police match `0x1ABEF41E` advanced in seven. The original report lacks the mixer fields below. It cannot establish a before/after change in those fields.

### Runtime layout and cross-references

The game process remained at PID 111, base `0x400000`. Two independent RIP-relative loads resolve the mixer pointer global at RVA `0x0E7BB860`, VA `0x0EBBB860`, value `0x1007BF33F0`. Two independent address calculations resolve the routing table at RVA `0x0DD0A530`, VA `0x0E10A530`. These are build-specific. All addresses in the instruction table are RVAs and all byte sequences are in memory order.

| Field | Layout in this process | Independent instruction evidence |
| --- | --- | --- |
| Mixer pointer | `M = *(u64 *)(base + 0x0E7BB860)` | `AF1E6E 488b05eb99cc0d` and `838434A 488b150f754306` |
| Voices | Bound at `M+0x24`, base pointer `M+0x28` = `0x1007C323B0`. Observed 255 rows of `0x600` bytes. | `83790B5 4b8d3c64`, `83790C1 48c1e70948037828` and `837AAEC 4f8d0476`, `837AAF9 49c1e0094c034228` scale by 3 × 512. |
| Wave backlink | Voice `+0x5F8` signed slot, `+0x5FA` channel. The slot indexes the active mask and wave pool. | `ADC27C 0fbf8ff8050000` and `83829B3 0fbf8ff8050000`. Mask tests at `ADC2A6 0fa3c8` and `83829DE 0fa3c8`. Pool loads at `ADC2AB 488b05ce7c250d` and `83829E7 488b0592159b05`. |
| Output ID | Voice `+0x5F4`, compared against wave `u16[+8 + 2 × channel]`. Reject `0xFFFF`. The probe retains state 1 at voice `+0x5B0`. | `AF37C4 490fbf87fa050000`, `AF37CF 0fb7444308`, `AF37D4 418987f4050000`. Other uses at `8382A0B 0fb74808` and `ADC2F2 448ba7f4050000`. State is read at `ADC248 8b9417b0050000`. State 1 is the observed matching state. |
| Wave group | `u16 +0x34` indexes a `0x468`-byte structure at `M + 0x45A8` up to index `0xCC`. Values 16, 17, 30 and 32 occurred on different radio paths. | `6033B4 440fb74334`, `6040CE 4969c868040000` and `604C79 0fb74734`, `604C8C 4869c068040000`. Group `+0x450` was 1.0 for multiple stations. |
| Voice sends | Count `+0x234`, pointer `+0x240`, stride `0x90`, handle at `+0x80`. | `AF1E99 418bb734020000`, `AF1EA8 498bbf40020000`, `AF1EC1 4f8d14d249c1e204`, `AF1EC9 460fb7941780000000`. Second path `8384333 418b8034020000`, `8384343 4d8bb840020000`, `8384351 48c1e0044531e4488d04c0`, `8384363 430fb7842780000000`. |
| Route table | `base + 0x0DCFA530 + 0x10000 + 32 × (handle & 0x7FFF)`. Bound 4096. Packed word at `+0x18` contains source in bits 0–15, destination in 16–23. Bit 31 distinguishes the observed voice sends from bus edges. | `AF1EB4 4c8d0d7586200d` and `838437A 488d05af619705`. `AF1EE1 41c1e205`, `AF1EE5 470fb6940a1a000100` and `8384373 c1e105`, `8384381 488d840100000100`, `8384397 8b7018c4e270f7fe`. |
| Buses | Bound `M+0x14`, pointer `M+0x18` = `0x1007C91DC0`. Observed 132 rows of `0x820` bytes. Bus ID `+0x7D4` equals row index. | `AF1E7A 8b4814`, `AF1E8E 4869da2008000048035818` and `83843A4 3b7a14`, `83843A9 4869cf2008000048034a18`. ID reads `18550F5 8a8408d4070000` and `18E596 8b83d4070000`. |
| Bus outputs | Count `u32 +0x7CC`, up to 16 `u16` handles from `+0x4E8`. Resolve through the same table with the source bus ID. | `ADA014 458b90cc070000`, `ADA030 430fb79c78e8040000` and `AF5BB1 8b83cc070000`, `AF5BF5 0fb78443e8040000`. |
| Bus references | `u32 +0x7E0`. A separate object stores the bus ID at `+0x234`, increments the reference on attachment and decrements it on release. | `1856B8E 664489a334020000`, `1856BA1 4969cd20080000`, `1856BAC ff8408e0070000`. Release `7B7B7B 480fbf8334020000`, `7B8381 4869c020080000`, `7B838C ff8c01e0070000`. |

The group index, entry gain and the transient tag at bus `+0x7D8` are insufficient individually. The tag was `0xFFFFFFFF` in 61 of 520 connected rows. The `0x1F0` sibling pool did not yield a consistent same-index channel mapping. The probe never needs the `0xA000` pool or a dereference of wave `+0x290`. An exploratory pointer inspection at 22:08:30 encountered sample-like data there. Its 49 experimental buffer records were removed from the scratch transcript. The final captures below use only metadata and the inline wave record.


### Selection rule and measured limits

1. Apply the Phase 2 active mask, cursor, identity, ADAT and lookup checks. Require a positive increment at the declared rate. Revalidate the wave pair, bank, directory and active bit. Keep multiple key candidates ambiguous.
2. For music or radio, require one state-1 voice per channel whose output ID matches the wave. Each must have one stable send, a finite positive peak absolute coefficient in the first 16 floats and a handle resolving back to that voice. Require all channels to reach the same bus.
3. Follow the bus outputs. The observed radio topology is two edges to a single middle bus, then one edge to a terminal bus with no outgoing edge. Require a positive `+0x7E0` reference count on both middle and terminal. The observed tuple was `(0,2,1)` at `100 → 99 → 98`. The code follows handles dynamically. It never selects by a hard-coded bus number, group, song ID or largest gain.
4. If several paths qualify, abstain. Within one path prefer an active cue, then a radio segment over music. Abstain on equal rank. Preserve the song identity during DJ overlap. This is a display policy. A downstream reference count alone does not establish final acoustic output.
5. For police, preserve all unique timed keys as dispatch candidates regardless of the media path. Suppress static, preloaded and discontinuous records. Report simultaneous occurrences of the same police track per window. No observed counter proves whether a candidate was routed to the DualSense or main mix.

All five captures used `subs.raw.bin` SHA-256 `75d112d78b1a2fb1f9666abb49a60fcd02567390b2051d39f2649fc085b86f27`. The probe emitted 4,413 full `0x2F0`-byte slot records, including untimed controls. The host exported 1,839 database-matched rows, each with 188 unsigned words, the same 188 little-endian float interpretations, IDs, position, title, tag, station candidates, cue text and routing. The music tag in v1 is the artist. The optional SQLite join compares music recording title keys with radio programme references. “Candy” has two station candidates and some tracks have none. These hints do not affect selection.

| Start, UTC+08:00 | Windows | Reads | Display music / radio / none | Police timed | Identity changes / unresolved sends |
| --- | ---: | ---: | --- | ---: | --- |
| 22:20:13 | 64 | 12,747 | 64 / 0 / 0 | 9 | 2 / 0 |
| 22:20:45 | 64 | 13,664 | 63 / 0 / 1 | 0 | 0 / 0 |
| 22:21:52 | 120 | 23,233 | 120 / 0 / 0 | 21 | 3 / 0 |
| 22:24:48 | 120 | 25,260 | 49 / 70 / 1 | 29 | 3 / 1 |
| 22:27:23 | 120 | 26,906 | 120 / 0 / 0 | 27 | 2 / 0 |
| Total | 488 | 101,810 | 416 / 70 / 2 | 86 | 10 / 1 |

The five socket reports ended with `ok=1 faults=0`. The sender's separate klog connection to port 3232 failed on each run with WinError 10061. One send was unresolved at 22:24:48 window 72 on slot 988, ID `0x1F969107`, which had no database hit. Ten changing identities were discarded. Reads span several calls and are not atomic.

**Media.** There were 520 connected observations, 1,049 with no downstream references, 31 with incomplete voice links and 153 untimed controls across all channels. One connected path survived in 486 of 488 windows. This is selection coverage. There was no independent listening label for accuracy measurement. The two abstentions were window 32 at the STYX → Foreigner handover and window 84 before the first timed news interval. In 34 windows both “Urgent” and the V-Rock DJ were on the same path. Only the DJ had a current cue in those windows.

| Example | Slot / stream | Group | Observed path | Interpretation |
| --- | --- | ---: | --- | --- |
| Too Much Time On My Hands, STYX | 987 / `0x18A82329` | 32 | 100 → 99 → 98 | Connected |
| Urgent, Foreigner | 758 / `0x11651A55` | 32 | 100 → 99 → 98 | Connected |
| V-Rock DJ to news | 530 / `0x1A51BB5A` | 32 | 100 → 99 → 98 | Connected over the song |
| Weazel News | 310 / `0x1CE823B9` | 32 | 100 → 99 → 98 | Connected following the DJ |
| Emotional Rescue, The Rolling Stones | 430 / `0x1207D567` | 32 | 100 → 99 → 98 | Connected |
| Turbo Rosso, Jimi Jules | 954 / `0x1EB9D29B` | 16 | 104 → 103 → 102 | No downstream references |
| Nuestra Canción, Elvis Crespo | 708 / `0x1FADD664` | 17 | 108 → 107 → 106 | No downstream references |
| Help Me, Real Boston Richey | 904 / `0x109E3607` | 30 | 96 → 95 → 94 | No downstream references |

**Police.** All 86 timed records across 11 distinct police IDs had `format=0x97D00`, wave dword `+0x08=0xFFFFFFFF`, `+0x24=0x100` and `+0x114=0x02160000`. None had a matching physical voice in the sampled table. None of the 488 windows contained concurrent copies of the same matched police track. These records could represent virtual playback. A media-style gate would discard every one. The probe did not establish audibility or endpoint identity for this channel.

Selected raw lines from 22:20:13 window 1 and 22:24:48 windows 31, 40 and 85 follow.

```text
slot=987 bank=444 index=1 mode=0 id=0x18a82329 total=24084428 from=20172600 to=20196664 unk=0xcb58 fmt=0x1abb80 dur=250879 pos=210382 valid=1 same=1 timed=1
voice=45 channel=0 output=1078 state=1 count=1 linked=1
send=0 edge=115 packed=0x8264002d peak_bits=0x3f443265 bus=100 mid=99 end=98 path=1 refs=0/2/1 tag=0xd119dabf pending=0
slot=954 bank=452 index=1 mode=0 id=0x1eb9d29b total=20568284 from=5352610 to=5376674 unk=0xcb58 fmt=0x1abb80 dur=214253 pos=56007 valid=1 same=1 timed=1
send=0 edge=371 packed=0x8268006c peak_bits=0x3f22fee3 bus=104 mid=103 end=102 path=1 refs=0/0/0 tag=0xffffffff pending=0
slot=906 bank=426 index=1680 mode=1 id=0x1c379a28 total=89600 from=1802 to=9824 unk=0xcb58 fmt=0x97d00 dur=2800 pos=307 valid=1 same=1 timed=1
slot=530 bank=390 index=140 mode=1 id=0x1a51bb5a total=417984 from=3100 to=15132 unk=0x9839 fmt=0x19bb80 dur=8708 pos=315 valid=1 same=1 timed=1
voice=25 channel=0 output=1131 state=1 count=1 linked=1
send=0 edge=390 packed=0x82640019 peak_bits=0x3f70935b bus=100 mid=99 end=98 path=1 refs=0/2/1 tag=0xd119dabf pending=0
slot=310 bank=453 index=1 mode=0 id=0x1ce823b9 total=7363200 from=8824 to=32888 unk=0xcb58 fmt=0x1abb80 dur=76700 pos=343 valid=1 same=1 timed=1
send=0 edge=298 packed=0x82640066 peak_bits=0x3f94a626 bus=100 mid=99 end=98 path=1 refs=0/2/1 tag=0xffffffff pending=0
```

### Confirmation and reproduction

For a controlled A/B test, have the player switch once from V-Rock to Cocoteo FM or Circoloco Records Radio midway through a 30-second capture, close the radio wheel and keep playing. Record the displayed station and audible song on each side. Check that the connected stream follows the new selection after any crossfade. The bus IDs themselves may stay fixed. For police, correlate a clearly heard dispatch with its timestamp and endpoint during a wanted event. Compare its voice assignment and routes with the unassigned records above. Both checks require player input.

Run the following from the repository root. The [audible probe](../probe/audible.inc) reuses the original PID, build, ADAT and cursor checks. The object import guard and `-Wall -Wextra -Werror` apply to both builds. The SDK links its common runtime. The probe object references `mdbg_copyout` as its only game-memory transfer. It returns after the requested number of intervals and creates no console files.

```powershell
$env:WAVE_PROBE_WINDOWS = '120'
$build = & .\probe\build_probe.ps1 -Audible
$elf = ($build | Where-Object { $_ -like 'ELF=*' }).Substring(4)
python -I -B ..\ps5-veyra-study\ps5-mvfg\native\tools\send_elf.py $elf --host <PS5_IP> --tag g6wave: --wait 18
$dir = Split-Path $elf
$log = (Get-ChildItem "$dir\runs\*.txt" | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
$data = '..\ps5-veyra-study\scratch-tmp\gtavi-subs-db'
python -B tools\check_audible.py --db "$data\subs.raw.bin" --game-sub "$data\GameSub" --csv "$dir\slots.csv" $log
```

The [host checker](../tools/check_audible.py) uses the Python standard library and the existing compiler's v1 reader. Capstone 5.0.9 was used separately for the instruction evidence. The [SSD design note](../tools/README.md#phase-2b--ssd-lookup-budget) records resident sizes, sparse indexing, and a host replay of boundary lookups.

## Phase 2C: Display buffer (R1) and direct memory (R2) probe

Executed read-only on `<PS5_IP>:9021` (PID 111, `PPSA38500` `01.002.001`, base `0x400000`, `0` faults across all three probes in `<SCRATCH_DIR>\gtavi-subs-probe\phase2c\`).

### R1 — Game display buffer table and live flip state (no `ps5-mvfg` required)

| Symbol / Role | PS5 RVA (from `eboot.bin` base) | Observed live value (PID 111) |
| --- | ---: | --- |
| Main `videoOut` handle | `0x0E3BD530` | `0x4E100200` |
| Alt `videoOut` handle | `0x0E3BECF4` | `0` |
| Display config struct | `0x0E7BBA80` | `+0x04` width=`3840`, `+0x08` height=`2160`, `+0x14` mode=`0x18` (HDR10), `+0x44` count=`2` |
| Swapchain buffer table (6 × 32 B) | `0x0E3BEE20` | `record[0][0]=0x1055C20000`, `record[1][0]=0x1057C00000` (exact `0x01FE0000` = 33,423,360 B = 3840 × 2176 × 4 spacing, matches AGC texture pointer chain at `0x0E7BBB58`) |
| Live flip buffer index (`u32`) | `0x0E7BB968` | Toggled `0 <-> 1` 58 times in 1.48 s (`index0=64`, `index1=64`, `other=0`, `table_diff=0`) |
| `sceAgcDcbSetFlip` GOT slot | `0x0A3EB6C0` | Resolved symbol `0x80058F390` (`libSceAgc.sprx` + `0x7390`); currently hooked by `ps5-mvexport` at `0x200161780` |
| `sceVideoOutRegisterBuffers2` GOT slot | `0x0A3EAA28` | `0x80053D8B0` (`libSceVideoOut.sprx` + `0x118B0`) |
| Proposed `.bss` mailbox | `0x0E7C5B00` (256 B) | `nonzero=0`, `magic=0` (verified clean) |
| `ps5-mvfg` / `ps5-mvexport` shared `.bss` | `0x0E7C6000` / `0x0E7C7000` | `reg_shared` unused (`magic=0`); `alloc_shared` active (`magic=0x6132334D46355350`, `alloc_base=0x200160000`, `alloc_size=0x2314000`) |

### R2 — Direct memory findings

- External probe `sceKernelGetDirectMemorySize()` returned `0x309600000` (~12.15 GiB), and late `sceKernelAvailableDirectMemorySize()` returned `0x8002000C` (`ENOMEM`) from the external payload process.
- On the live console, `ps5-mvexport-auto` had applied the `-1 GiB` GPU memory patch at launch (`game_size=0x145C00000` across all 10 sites), giving `mvexport_mod` `866,123,776` B (~826 MiB) largest free direct memory block in-process, while its late `SetFlip` pool attempt still logged `sf_pool_rc=-111`.
- **Implication for Phase 3:** On stock unpatched PS5 without `-1 GiB`, late direct-memory allocation inside a running game cannot be assumed to succeed for 17.2 MiB. Phase 3 must: (a) support early startup allocation via `gtavi-subs-auto.elf`, (b) minimize GPU-visible tile-layer memory, and (c) verify actual in-process `sceKernelAvailableDirectMemorySize()` on a stock unpatched launch.

## Reproduction

From the repository root in PowerShell, the following commands use the sibling MSYS2 installation, PS5 Payload SDK and sender from the brief. Override `MSYS_BASH`, `PS5_PAYLOAD_SDK` and `WAVE_PROBE_OUT` for another workspace. Each build creates a fresh directory. The default is eight intervals. `WAVE_PROBE_WINDOWS` accepts 1–120.

```powershell
$env:WAVE_PROBE_WINDOWS = '64'
$build = & .\probe\build_probe.ps1
$elf = ($build | Where-Object { $_ -like 'ELF=*' }).Substring(4)
python -I -B ..\ps5-veyra-study\ps5-mvfg\native\tools\send_elf.py $elf --host <PS5_IP> --tag g6wave: --wait 18
$report = Get-ChildItem (Join-Path (Split-Path $elf) 'runs') -Filter '*.txt' |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
python -I -B .\probe\verify_capture.py $report.FullName
```

The probe runs once, uses `mdbg_copyout` for game reads and returns after reporting. It installs no files, hooks or resident components on the console. There are no game changes to roll back. The SDK includes both read and write helpers in the linked runtime. The build checks imports on the probe object before linking. The SDK's internal debugger routine handles the probe process's own credentials. The probe calls no game-write, signal or ptrace API.

Tests used `prospero-clang` with warnings as errors, LLVM `nm`, `readelf` and `mc`, REA ELF notes, the PS5 sender and the project [Python capture checker](../probe/verify_capture.py) under Python 3.14.8. The checker recomputed addresses, mask membership, IDs, durations and deltas from both reports. It rejected five modified copies with a wrong mask, increment, entry, stride or invalid current count. The builder rejected 121 intervals. The SDK default build ID removed an LLVM `PT_DYNAMIC` size warning seen with the reference script's SHA-1 override.

The [Xbox tracker](https://github.com/Zichun18-fk/gta-native-subs/blob/main/src/WaveAudioTracker.cpp) matched the local snapshot at Git blob `b55049bb3dbb30e6965eb4ea364be4bbd27d5a04`. PS5 process and signature references come from [gtavi-ps5-qol-payloads](https://github.com/bemfavivaEC807E52/gtavi-ps5-qol-payloads/tree/dd8dbf9/gfx-unlock) with the [MIT notice](../probe/LICENSE.qol). Project and SDK attribution is in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).

## Captured output

Both probes used source SHA-256 `30bdbc836a0f76f030329a1f270e0b337422faf68cbed3cb4562fa6210a8b56a`. The following reports preserve the sender headers, full socket output and klog diagnostics. Sender file hashes refer to the original Windows files.

| Start (UTC+08:00) | ELF SHA-256 | Sender file SHA-256 |
| --- | --- | --- |
| 21:26:29 | `2207cf530df1a7a33f5ff3cce775691dc9b4749ac44e5dd4c9a7af97296e7be0` | `d955be4c519461f1033e4ff820c8845ee072317ee7fc099e781459e9aff8852a` |
| 21:26:54 | `b6f12fef00475de7399f524d3d27c8913da75a2dfb316dea0f6d3dcfa6b6d035` | `7ccdbd9dde51c54c95f510a63e15fc22dbfb723071827e4759a918c24145d5c6` |

<details>
<summary>ps5_wave_probe-20261217-212629.txt</summary>

```text
# <SCRATCH_DIR>\gtavi-subs-probe\run-mBkZDWkF\ps5_wave_probe.elf -> <PS5_IP>:9021 at 20261217-212629, 112240 bytes
# --- socket (297 lines)
g6wave: start
title=PPSA38500 pid=111 base=0x400000
build=01.002.001 signatures=03f72d29,03f73f11 match=2/2
xref[0] wave=0xdd33f80 mask=0xdd2cbb0 cursor_disp=0x23a8 bank=0xdd79e00 stride=0x870
xref[1] wave=0xdd33f80 mask=0xdd2cbb0 cursor_disp=0x23a8 bank=0xdd79e00 stride=0x870
wave_fields bankSlot=+0x68 streamIndex=+0x6a sentinel=0xffff
survey rva=0xdd2cbb0 bytes=32768 pools=1 valid_cursors=632
WavePool rva=0xdd33f80 va=0xe133f80 objects=0x100abfbf90 capacity=1280 stride=0x2f0 pair=0x68
ActiveMask rva=0xdd2cbb0 va=0xe12cbb0 bytes=160 Cursors rva=0xdd2ef58 va=0xe12ef58 stride=16
BankPool rva=0xdd79e00 va=0xe179e00 banks=0x100c8d2020 stride=0x870 resource=+8 directory=+0x30
window=1 dt_us=250448
ADAT bank=362 resource=0x100c9e3700 directory=0x1136702800 h=54414441/ff610001/62/0xa34
ADAT bank=351 resource=0x100c9e3180 directory=0x1133d3a820 h=54414441/ff210001/68/0xb4c
clock slot=61 bank=351 index=28 total=109037 current=50040->61167 unknown=0xa0b5 format=0x9bb80 sps=48000 delta=11127 expected=12022
ADAT bank=444 resource=0x100c9e6100 directory=0x113ac19530 h=54414441/ff250001/5/0x66
clock slot=492 bank=351 index=50 total=92980 current=64546->75592 unknown=0x6351 format=0x9bb80 sps=48000 delta=11046 expected=12022
ADAT bank=431 resource=0x100c9e5a80 directory=0x1139394e50 h=54414441/ff020001/1983/0x116ec
sample slot=528 mode=1 bankSlot=431 streamIndex=1965 queryIndex=1965 streamId=0x1fc74aef durationMs=2520 positionMs=2121 valid=1 same=1 on_rate=1
raw mask=01 bit=0 pair_va=0x100ac5cef8 cursor_va=0xe131058 total=80640 current=59840->67861 unknown=0x47d5 format=0x97d00 sps=32000 delta=8021 expected=8014
chain bank_va=0x100c9b54b0 resource=0x100c9e5a80 directory=0x1139394e50 h=54414441/ff020001/1983/0x116ec entry=9fc74aef
clock slot=805 bank=351 index=22 total=108405 current=9901->21069 unknown=0x6a7e format=0x9bb80 sps=48000 delta=11168 expected=12022
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
ADAT bank=70 resource=0x100c8c6280 directory=0x112a21bc60 h=54414441/ff210001/1/0x3e
ADAT bank=451 resource=0x100c9e6480 directory=0x113ba1f530 h=54414441/ff250001/5/0x66
ADAT bank=447 resource=0x100c9e6280 directory=0x113ba3d530 h=54414441/ff250001/2/0x40
sample slot=949 mode=0 bankSlot=447 streamIndex=1 queryIndex=0 streamId=0x15af6d8c durationMs=106527 positionMs=0 valid=0 same=1 on_rate=0
raw mask=20 bit=5 pair_va=0x100acaa3a8 cursor_va=0xe132aa8 total=10226568 current=0->0 unknown=0xcb58 format=0x2bb80 sps=96000 delta=0 expected=24043
chain bank_va=0x100c9bdbb0 resource=0x100c9e6280 directory=0x113ba3d530 h=54414441/ff250001/2/0x40 entry=15af6d8c h11=48000001 h13=5501c000
ADAT bank=358 resource=0x100c9e3500 directory=0x113461f3c0 h=54414441/ff210001/33/0x57e
ADAT bank=3 resource=0x100c8c4100 directory=0x1124a1c420 h=54414441/ff210001/127/0x14ea
ADAT bank=85 resource=0x100c8c6a00 directory=0x112a6267d0 h=54414441/ff210001/9/0x18e
slots mask=107 in_range=68 next_in_range=16 adat=68 valid=65 forward=15 on_rate=15 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=2 dt_us=250429
sample slot=528 mode=1 bankSlot=431 streamIndex=1965 queryIndex=1965 streamId=0x1fc74aef durationMs=2520 positionMs=2371 valid=1 same=1 on_rate=1
raw mask=01 bit=0 pair_va=0x100ac5cef8 cursor_va=0xe131058 total=80640 current=67861->75882 unknown=0x41d format=0x97d00 sps=32000 delta=8021 expected=8014
chain bank_va=0x100c9b54b0 resource=0x100c9e5a80 directory=0x1139394e50 h=54414441/ff020001/1983/0x116ec entry=9fc74aef
slots mask=106 in_range=67 next_in_range=15 adat=67 valid=64 forward=15 on_rate=15 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=3 dt_us=250395
slots mask=108 in_range=69 next_in_range=17 adat=69 valid=66 forward=11 on_rate=11 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=60 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=4 dt_us=250389
slots mask=101 in_range=65 next_in_range=17 adat=65 valid=62 forward=13 on_rate=13 inactive_valid=570 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=5 dt_us=250399
slots mask=104 in_range=68 next_in_range=17 adat=68 valid=65 forward=14 on_rate=14 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=6 dt_us=250408
slots mask=104 in_range=68 next_in_range=17 adat=68 valid=64 forward=15 on_rate=12 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=7 dt_us=250399
slots mask=103 in_range=67 next_in_range=17 adat=67 valid=64 forward=14 on_rate=12 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=8 dt_us=250453
slots mask=102 in_range=66 next_in_range=17 adat=66 valid=63 forward=15 on_rate=13 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=9 dt_us=250446
slots mask=101 in_range=65 next_in_range=16 adat=65 valid=62 forward=13 on_rate=11 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=10 dt_us=250420
slots mask=101 in_range=65 next_in_range=16 adat=65 valid=61 forward=13 on_rate=11 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=11 dt_us=250406
slots mask=100 in_range=64 next_in_range=16 adat=64 valid=61 forward=13 on_rate=11 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=55 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=12 dt_us=250347
slots mask=101 in_range=65 next_in_range=16 adat=65 valid=62 forward=13 on_rate=11 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=13 dt_us=250400
slots mask=103 in_range=67 next_in_range=17 adat=67 valid=64 forward=14 on_rate=12 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=14 dt_us=250423
slots mask=104 in_range=68 next_in_range=17 adat=68 valid=65 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=15 dt_us=250369
slots mask=103 in_range=68 next_in_range=17 adat=68 valid=65 forward=16 on_rate=16 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=16 dt_us=250384
slots mask=102 in_range=67 next_in_range=17 adat=67 valid=63 forward=14 on_rate=14 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=17 dt_us=250398
slots mask=100 in_range=65 next_in_range=15 adat=65 valid=62 forward=14 on_rate=14 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=18 dt_us=250425
slots mask=99 in_range=64 next_in_range=15 adat=64 valid=61 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=55 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=19 dt_us=250466
slots mask=98 in_range=63 next_in_range=15 adat=63 valid=60 forward=11 on_rate=11 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=54 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=20 dt_us=250436
slots mask=100 in_range=65 next_in_range=15 adat=65 valid=62 forward=12 on_rate=12 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=21 dt_us=250528
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
slots mask=102 in_range=67 next_in_range=17 adat=67 valid=64 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=22 dt_us=250514
ADAT bank=432 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=7 valid=1 same=0 on_rate=0
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=97867->224 unknown=0x440b format=0x97d00 sps=32000 delta=0 expected=8016
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
slots mask=107 in_range=68 next_in_range=17 adat=68 valid=64 forward=11 on_rate=11 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/0
window=23 dt_us=250611
ADAT bank=140 resource=0x100c9dc680 directory=0x112b97b8d0 h=54414441/ff610001/63/0x9de
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=258 valid=1 same=1 on_rate=1
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=224->8245 unknown=0xabb2 format=0x97d00 sps=32000 delta=8021 expected=8020
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
slots mask=108 in_range=69 next_in_range=17 adat=69 valid=65 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=262
flags stem=9 speech=1 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=24 dt_us=250763
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=508 valid=1 same=1 on_rate=1
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=8245->16266 unknown=0xc9a5 format=0x97d00 sps=32000 delta=8021 expected=8024
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
slots mask=107 in_range=68 next_in_range=16 adat=68 valid=65 forward=15 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=25 dt_us=250537
ADAT bank=5 resource=0x100c8c4200 directory=0x1124e4ab60 h=54414441/ff210001/43/0x722
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=759 valid=1 same=1 on_rate=1
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=16266->24288 unknown=0x6bcf format=0x97d00 sps=32000 delta=8022 expected=8017
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
slots mask=104 in_range=65 next_in_range=15 adat=65 valid=61 forward=12 on_rate=12 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=55 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=26 dt_us=250471
ADAT bank=140 resource=0x100c9dc680 directory=0x112b97b8d0 h=54414441/ff610001/63/0x9de
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=1010 valid=1 same=1 on_rate=1
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=24288->32309 unknown=0x4518 format=0x97d00 sps=32000 delta=8021 expected=8015
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
ADAT bank=393 resource=0x100c9e4780 directory=0x11383ff310 h=54414441/ff020001/1/0x4c
sample slot=991 mode=1 bankSlot=393 streamIndex=0 queryIndex=0 streamId=0x6502777 durationMs=1100 positionMs=0 valid=0 same=0 on_rate=0
raw mask=ae bit=7 pair_va=0x100acb1f08 cursor_va=0xe132d48 total=52800 current=4294967295->0 unknown=0xb51 format=0x1bb80 sps=48000 delta=0 expected=12023
chain bank_va=0x100c9a1410 resource=0x100c9e4780 directory=0x11383ff310 h=54414441/ff020001/1/0x4c entry=e6502777
slots mask=107 in_range=68 next_in_range=16 adat=68 valid=64 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=2 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=2/1/1
window=27 dt_us=250402
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=1260 valid=1 same=1 on_rate=1
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=32309->40330 unknown=0x98ae format=0x97d00 sps=32000 delta=8021 expected=8013
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
sample slot=991 mode=1 bankSlot=393 streamIndex=0 queryIndex=0 streamId=0x6502777 durationMs=1100 positionMs=62 valid=1 same=0 on_rate=0
raw mask=a6 bit=7 pair_va=0x100acb1f08 cursor_va=0xe132d48 total=52800 current=0->2976 unknown=0xb51 format=0x19bb80 sps=48000 delta=0 expected=12019
chain bank_va=0x100c9a1410 resource=0x100c9e4780 directory=0x11383ff310 h=54414441/ff020001/1/0x4c entry=e6502777
slots mask=110 in_range=70 next_in_range=15 adat=70 valid=67 forward=14 on_rate=12 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=2 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=2/2/1
window=28 dt_us=250390
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=1511 valid=1 same=1 on_rate=1
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=40330->48352 unknown=0xa561 format=0x97d00 sps=32000 delta=8022 expected=8012
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
sample slot=991 mode=1 bankSlot=393 streamIndex=0 queryIndex=0 streamId=0x6502777 durationMs=1100 positionMs=313 valid=1 same=1 on_rate=1
raw mask=a4 bit=7 pair_va=0x100acb1f08 cursor_va=0xe132d48 total=52800 current=2976->15008 unknown=0x5d23 format=0x19bb80 sps=48000 delta=12032 expected=12019
chain bank_va=0x100c9a1410 resource=0x100c9e4780 directory=0x11383ff310 h=54414441/ff020001/1/0x4c entry=e6502777
slots mask=109 in_range=69 next_in_range=14 adat=69 valid=66 forward=16 on_rate=16 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=2 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=2/2/2
window=29 dt_us=250391
sample slot=961 mode=1 bankSlot=432 streamIndex=1476 queryIndex=1476 streamId=0x186ffe9d durationMs=1800 positionMs=1762 valid=1 same=1 on_rate=1
raw mask=63 bit=1 pair_va=0x100acac6e8 cursor_va=0xe132b68 total=57600 current=48352->56373 unknown=0x6ead format=0x97d00 sps=32000 delta=8021 expected=8013
chain bank_va=0x100c9b5d20 resource=0x100c9e5b00 directory=0x11393fde30 h=54414441/ff020001/1904/0x10bd0 entry=986ffe9d
sample slot=991 mode=1 bankSlot=393 streamIndex=0 queryIndex=0 streamId=0x6502777 durationMs=1100 positionMs=563 valid=1 same=1 on_rate=1
raw mask=a6 bit=7 pair_va=0x100acb1f08 cursor_va=0xe132d48 total=52800 current=15008->27040 unknown=0xcb58 format=0x19bb80 sps=48000 delta=12032 expected=12019
chain bank_va=0x100c9a1410 resource=0x100c9e4780 directory=0x11383ff310 h=54414441/ff020001/1/0x4c entry=e6502777
slots mask=109 in_range=69 next_in_range=15 adat=69 valid=65 forward=16 on_rate=16 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=2 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=2/2/2
window=30 dt_us=250422
sample slot=991 mode=1 bankSlot=393 streamIndex=0 queryIndex=0 streamId=0x6502777 durationMs=1100 positionMs=814 valid=1 same=1 on_rate=1
raw mask=ae bit=7 pair_va=0x100acb1f08 cursor_va=0xe132d48 total=52800 current=27040->39072 unknown=0x2916 format=0x19bb80 sps=48000 delta=12032 expected=12020
chain bank_va=0x100c9a1410 resource=0x100c9e4780 directory=0x11383ff310 h=54414441/ff020001/1/0x4c entry=e6502777
slots mask=105 in_range=67 next_in_range=15 adat=67 valid=64 forward=14 on_rate=14 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=31 dt_us=250440
sample slot=991 mode=1 bankSlot=393 streamIndex=0 queryIndex=0 streamId=0x6502777 durationMs=1100 positionMs=1065 valid=1 same=1 on_rate=1
raw mask=ae bit=7 pair_va=0x100acb1f08 cursor_va=0xe132d48 total=52800 current=39072->51104 unknown=0x2c format=0x19bb80 sps=48000 delta=12032 expected=12021
chain bank_va=0x100c9a1410 resource=0x100c9e4780 directory=0x11383ff310 h=54414441/ff020001/1/0x4c entry=e6502777
slots mask=103 in_range=67 next_in_range=15 adat=67 valid=64 forward=16 on_rate=16 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=32 dt_us=250348
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
slots mask=104 in_range=68 next_in_range=15 adat=68 valid=65 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=33 dt_us=250404
slots mask=104 in_range=68 next_in_range=15 adat=68 valid=65 forward=16 on_rate=16 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=34 dt_us=250453
slots mask=103 in_range=67 next_in_range=16 adat=67 valid=64 forward=15 on_rate=15 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=35 dt_us=250476
slots mask=106 in_range=70 next_in_range=16 adat=70 valid=67 forward=14 on_rate=14 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=61 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=36 dt_us=250439
slots mask=106 in_range=70 next_in_range=16 adat=70 valid=67 forward=18 on_rate=18 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=61 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=37 dt_us=250466
slots mask=101 in_range=65 next_in_range=15 adat=65 valid=62 forward=13 on_rate=13 inactive_valid=569 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=38 dt_us=250398
slots mask=101 in_range=66 next_in_range=15 adat=66 valid=63 forward=14 on_rate=14 inactive_valid=568 inactive_in_range=261
flags stem=9 speech=0 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=39 dt_us=250364
slots mask=100 in_range=65 next_in_range=15 adat=65 valid=62 forward=13 on_rate=13 inactive_valid=568 inactive_in_range=263
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=40 dt_us=250371
slots mask=102 in_range=67 next_in_range=15 adat=67 valid=64 forward=13 on_rate=13 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=41 dt_us=250381
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
slots mask=103 in_range=68 next_in_range=15 adat=68 valid=63 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=42 dt_us=250380
ADAT bank=5 resource=0x100c8c4200 directory=0x1124e4ab60 h=54414441/ff210001/43/0x722
ADAT bank=140 resource=0x100c9dc680 directory=0x112b97b8d0 h=54414441/ff610001/63/0x9de
slots mask=104 in_range=69 next_in_range=15 adat=69 valid=66 forward=13 on_rate=13 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=60 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=43 dt_us=250373
slots mask=101 in_range=66 next_in_range=15 adat=66 valid=63 forward=12 on_rate=12 inactive_valid=568 inactive_in_range=261
flags stem=9 speech=0 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=44 dt_us=250325
slots mask=100 in_range=65 next_in_range=15 adat=65 valid=62 forward=13 on_rate=13 inactive_valid=568 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=45 dt_us=250371
ADAT bank=0 resource=0x1005f07e80 directory=0x11243d6940 h=54414441/ff210001/4/0x9c
slots mask=106 in_range=65 next_in_range=15 adat=65 valid=61 forward=12 on_rate=12 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=46 dt_us=250393
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
slots mask=109 in_range=68 next_in_range=16 adat=68 valid=64 forward=12 on_rate=12 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=47 dt_us=250373
slots mask=104 in_range=67 next_in_range=16 adat=67 valid=64 forward=14 on_rate=14 inactive_valid=566 inactive_in_range=262
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=48 dt_us=250361
slots mask=102 in_range=65 next_in_range=15 adat=65 valid=62 forward=14 on_rate=14 inactive_valid=566 inactive_in_range=262
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=49 dt_us=250389
slots mask=104 in_range=67 next_in_range=17 adat=67 valid=64 forward=12 on_rate=12 inactive_valid=566 inactive_in_range=262
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=50 dt_us=250369
ADAT bank=140 resource=0x100c9dc680 directory=0x112b97b8d0 h=54414441/ff610001/63/0x9de
ADAT bank=419 resource=0x100c9e5480 directory=0x1138ea8fd0 h=54414441/ff020001/1920/0x10e10
slots mask=110 in_range=69 next_in_range=17 adat=69 valid=65 forward=12 on_rate=12 inactive_valid=566 inactive_in_range=262
flags stem=9 speech=1 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/0/0
window=51 dt_us=250370
ADAT bank=5 resource=0x100c8c4200 directory=0x1124e4ab60 h=54414441/ff210001/43/0x722
slots mask=110 in_range=68 next_in_range=17 adat=68 valid=65 forward=11 on_rate=11 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=1 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/0
window=52 dt_us=250380
sample slot=882 mode=1 bankSlot=419 streamIndex=968 queryIndex=968 streamId=0x106271e7 durationMs=1045 positionMs=447 valid=1 same=1 on_rate=1
raw mask=05 bit=2 pair_va=0x100ac9ded8 cursor_va=0xe132678 total=33442 current=6272->14293 unknown=0x7f64 format=0x97d00 sps=32000 delta=8021 expected=8012
chain bank_va=0x100c9aef70 resource=0x100c9e5480 directory=0x1138ea8fd0 h=54414441/ff020001/1920/0x10e10 entry=906271e7
slots mask=111 in_range=69 next_in_range=17 adat=69 valid=66 forward=17 on_rate=17 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=1 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=53 dt_us=250395
sample slot=882 mode=1 bankSlot=419 streamIndex=968 queryIndex=968 streamId=0x106271e7 durationMs=1045 positionMs=697 valid=1 same=1 on_rate=1
raw mask=05 bit=2 pair_va=0x100ac9ded8 cursor_va=0xe132678 total=33442 current=14293->22314 unknown=0xa39b format=0x97d00 sps=32000 delta=8021 expected=8013
chain bank_va=0x100c9aef70 resource=0x100c9e5480 directory=0x1138ea8fd0 h=54414441/ff020001/1920/0x10e10 entry=906271e7
ADAT bank=140 resource=0x100c9dc680 directory=0x112b97b8d0 h=54414441/ff610001/63/0x9de
slots mask=113 in_range=71 next_in_range=17 adat=71 valid=67 forward=15 on_rate=15 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=61 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=54 dt_us=250419
sample slot=882 mode=1 bankSlot=419 streamIndex=968 queryIndex=968 streamId=0x106271e7 durationMs=1045 positionMs=948 valid=1 same=1 on_rate=1
raw mask=05 bit=2 pair_va=0x100ac9ded8 cursor_va=0xe132678 total=33442 current=22314->30336 unknown=0x6a2e format=0x97d00 sps=32000 delta=8022 expected=8013
chain bank_va=0x100c9aef70 resource=0x100c9e5480 directory=0x1138ea8fd0 h=54414441/ff020001/1920/0x10e10 entry=906271e7
slots mask=111 in_range=69 next_in_range=17 adat=69 valid=66 forward=16 on_rate=16 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=1 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=1/1/1
window=55 dt_us=250457
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
slots mask=110 in_range=69 next_in_range=17 adat=69 valid=66 forward=15 on_rate=15 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=60 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=56 dt_us=250453
slots mask=105 in_range=67 next_in_range=17 adat=67 valid=64 forward=16 on_rate=11 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=57 dt_us=250376
slots mask=105 in_range=67 next_in_range=16 adat=67 valid=64 forward=15 on_rate=15 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=58 dt_us=250386
ADAT bank=140 resource=0x100c9dc680 directory=0x112b97b8d0 h=54414441/ff610001/63/0x9de
ADAT bank=5 resource=0x100c8c4200 directory=0x1124e4ab60 h=54414441/ff210001/43/0x722
slots mask=109 in_range=71 next_in_range=18 adat=71 valid=68 forward=15 on_rate=15 inactive_valid=566 inactive_in_range=261
flags stem=9 speech=0 other=62 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=59 dt_us=250399
slots mask=105 in_range=67 next_in_range=16 adat=67 valid=64 forward=14 on_rate=14 inactive_valid=569 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=60 dt_us=250366
slots mask=103 in_range=65 next_in_range=16 adat=65 valid=62 forward=14 on_rate=14 inactive_valid=569 inactive_in_range=261
flags stem=9 speech=0 other=56 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=61 dt_us=250386
slots mask=105 in_range=67 next_in_range=16 adat=67 valid=64 forward=13 on_rate=13 inactive_valid=569 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=62 dt_us=250369
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
slots mask=106 in_range=69 next_in_range=17 adat=69 valid=66 forward=15 on_rate=15 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=60 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=63 dt_us=250366
slots mask=105 in_range=68 next_in_range=16 adat=68 valid=65 forward=14 on_rate=14 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=64 dt_us=250378
slots mask=104 in_range=67 next_in_range=15 adat=67 valid=64 forward=15 on_rate=15 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
g6wave: done ok=1 reads=3270 faults=0 elapsed_us=16046141
# --- klog lines with 'g6wave:' (1)
(klog 3232 not reachable: [WinError 10061] 由于目标计算机积极拒绝，无法连接。)
```

</details>

<details>
<summary>ps5_wave_probe-20261217-212654.txt</summary>

```text
# <SCRATCH_DIR>\gtavi-subs-probe\run-YcbSz6uB\ps5_wave_probe.elf -> <PS5_IP>:9021 at 20261217-212654, 112240 bytes
# --- socket (54 lines)
g6wave: start
title=PPSA38500 pid=111 base=0x400000
build=01.002.001 signatures=03f72d29,03f73f11 match=2/2
xref[0] wave=0xdd33f80 mask=0xdd2cbb0 cursor_disp=0x23a8 bank=0xdd79e00 stride=0x870
xref[1] wave=0xdd33f80 mask=0xdd2cbb0 cursor_disp=0x23a8 bank=0xdd79e00 stride=0x870
wave_fields bankSlot=+0x68 streamIndex=+0x6a sentinel=0xffff
survey rva=0xdd2cbb0 bytes=32768 pools=1 valid_cursors=631
WavePool rva=0xdd33f80 va=0xe133f80 objects=0x100abfbf90 capacity=1280 stride=0x2f0 pair=0x68
ActiveMask rva=0xdd2cbb0 va=0xe12cbb0 bytes=160 Cursors rva=0xdd2ef58 va=0xe12ef58 stride=16
BankPool rva=0xdd79e00 va=0xe179e00 banks=0x100c8d2020 stride=0x870 resource=+8 directory=+0x30
window=1 dt_us=250375
ADAT bank=362 resource=0x100c9e3700 directory=0x1136702800 h=54414441/ff610001/62/0xa34
ADAT bank=351 resource=0x100c9e3180 directory=0x1133d3a820 h=54414441/ff210001/68/0xb4c
clock slot=241 bank=351 index=52 total=116148 current=29936->40973 unknown=0x8f9b format=0x9bb80 sps=48000 delta=11037 expected=12018
ADAT bank=444 resource=0x100c9e6100 directory=0x113ac19530 h=54414441/ff250001/5/0x66
ADAT bank=85 resource=0x100c8c6a00 directory=0x112a6267d0 h=54414441/ff210001/9/0x18e
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
clock slot=805 bank=339 index=350 total=144000 current=98153->109856 unknown=0xa3b0 format=0xdbb80 sps=48000 delta=11703 expected=12018
ADAT bank=70 resource=0x100c8c6280 directory=0x112a21bc60 h=54414441/ff210001/1/0x3e
clock slot=835 bank=70 index=0 total=599786 current=254830->278894 unknown=0x5610e format=0x1ebb80 sps=96000 delta=24064 expected=24036
ADAT bank=451 resource=0x100c9e6480 directory=0x113ba1f530 h=54414441/ff250001/5/0x66
ADAT bank=447 resource=0x100c9e6280 directory=0x113ba3d530 h=54414441/ff250001/2/0x40
sample slot=949 mode=0 bankSlot=447 streamIndex=1 queryIndex=0 streamId=0x15af6d8c durationMs=106527 positionMs=0 valid=0 same=1 on_rate=0
raw mask=20 bit=5 pair_va=0x100acaa3a8 cursor_va=0xe132aa8 total=10226568 current=0->0 unknown=0xcb58 format=0x2bb80 sps=96000 delta=0 expected=24036
chain bank_va=0x100c9bdbb0 resource=0x100c9e6280 directory=0x113ba3d530 h=54414441/ff250001/2/0x40 entry=15af6d8c h11=48000001 h13=5501c000
ADAT bank=358 resource=0x100c9e3500 directory=0x113461f3c0 h=54414441/ff210001/33/0x57e
ADAT bank=3 resource=0x100c8c4100 directory=0x1124a1c420 h=54414441/ff210001/127/0x14ea
slots mask=107 in_range=69 next_in_range=17 adat=69 valid=66 forward=14 on_rate=12 inactive_valid=568 inactive_in_range=261
flags stem=9 speech=0 other=60 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=2 dt_us=250370
slots mask=105 in_range=67 next_in_range=16 adat=67 valid=64 forward=16 on_rate=14 inactive_valid=568 inactive_in_range=261
flags stem=9 speech=0 other=58 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=3 dt_us=250451
slots mask=108 in_range=70 next_in_range=17 adat=70 valid=66 forward=14 on_rate=14 inactive_valid=568 inactive_in_range=261
flags stem=9 speech=0 other=61 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=4 dt_us=250614
ADAT bank=140 resource=0x100c9dc680 directory=0x112b97b8d0 h=54414441/ff610001/63/0x9de
ADAT bank=5 resource=0x100c8c4200 directory=0x1124e4ab60 h=54414441/ff210001/43/0x722
slots mask=110 in_range=72 next_in_range=18 adat=72 valid=69 forward=15 on_rate=15 inactive_valid=567 inactive_in_range=261
flags stem=9 speech=0 other=63 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=5 dt_us=250732
slots mask=104 in_range=66 next_in_range=15 adat=66 valid=63 forward=14 on_rate=12 inactive_valid=572 inactive_in_range=261
flags stem=9 speech=0 other=57 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=6 dt_us=251574
slots mask=106 in_range=68 next_in_range=16 adat=68 valid=65 forward=14 on_rate=9 inactive_valid=571 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=7 dt_us=250461
slots mask=106 in_range=68 next_in_range=17 adat=68 valid=65 forward=16 on_rate=13 inactive_valid=570 inactive_in_range=261
flags stem=9 speech=0 other=59 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
window=8 dt_us=250480
ADAT bank=339 resource=0x100c9e2b80 directory=0x1132f1fa60 h=54414441/ff610001/708/0x6e80
slots mask=107 in_range=69 next_in_range=17 adat=69 valid=65 forward=13 on_rate=9 inactive_valid=570 inactive_in_range=261
flags stem=9 speech=0 other=60 unsupported=8 changed=0 keys/valid/on_rate stem=1/0/0 speech=0/0/0
g6wave: done ok=1 reads=456 faults=0 elapsed_us=2018452
# --- klog lines with 'g6wave:' (1)
(klog 3232 not reachable: [WinError 10061] 由于目标计算机积极拒绝，无法连接。)
```

</details>
