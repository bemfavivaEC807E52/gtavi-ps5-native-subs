#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compile LocalizationPlus GameSub SQLite files for the PS5 G6SB v1 reader.

The wave key rules follow Zichun18-fk/gta-native-subs/tools/build_wave_map.py.
All input connections are read-only. No waveform or fingerprint tables are used.
"""
from __future__ import annotations

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
from contextlib import closing
import json
import os
from pathlib import Path
import re
import sqlite3
from struct import Struct
import sys
import tempfile
import time
import zlib

HEADER = Struct("<4sHH4I12s15I")
WAVE = Struct("<BBhIII")
TRACK = Struct("<BBH5I")
CUE = Struct("<4IHH")
META = Struct("<5IBBH")
U32 = Struct("<I")
NONE, MASK = 0xffffffff, 0x1fffffff
VERSION, TITLE, TOL = 0x01002001, b"PPSA38500", 4
RADIO, MUSIC, POLICE = 1, 2, 3
CHANNELS = ("NONE", "RADIO", "MUSIC", "POLICE")
HANS, HANT, SOURCE, LZ4, ALL_CHANNELS = 1, 2, 4, 8, 0x70
LYRICS, INSTRUMENTAL, TALK, ADVERT, FRAGMENT = 1, 2, 4, 8, 16
HOST, SINGER, ANNOUNCER, DISPATCH, OFFICER, AIR = 1, 3, 5, 6, 7, 8
NONSPEECH = 0x100
POLICE_ID = re.compile(r"audio_[0-9a-f]+_([0-9a-f]{1,8})(?:_s(\d{5}))?$", re.I)
CODE = re.compile(r"(?<![\d-])10-\d{1,3}(?![\d-])")
SLOTS = {"automobile model", "automobile class", "road vehicle class", "special vehicle",
         "motorcycle class", "bicycle class", "aircraft class", "boat class"}
PLACES = {"area", "in area", "street", "street crossing", "at location", "compound location",
          "building name", "building name on street", "specific building", "metro station", "bridge"}


def string_limit():
    header = Path(__file__).resolve().parents[1] / "src/common/subs_format.h"
    text = header.read_text(encoding="utf-8")
    m = re.search(r"#define\s+G6SB_STRINGS_MAX\s+\((\d+)u\s*\*\s*1024u\s*\*\s*1024u\)", text)
    if not m:
        raise ValueError("check the G6SB_STRINGS_MAX definition in subs_format.h")
    return int(m[1]) * 1024 * 1024


def ms(seconds):
    return round(float(seconds) * 1000)


def uri(path):
    if not path.is_file():
        raise FileNotFoundError(path)
    return path.resolve().as_uri() + "?mode=ro"


def connect(path):
    db = sqlite3.connect(uri(path), uri=True)
    db.execute("PRAGMA query_only=ON")
    db.execute("PRAGMA temp_store=MEMORY")
    return db


def lz4_block():
    try:
        import lz4.block
    except ImportError as exc:
        raise ValueError("install the Python lz4 package for LZ4 blocks") from exc
    return lz4.block


def police_fields(raw, src, speaker):
    """Project confirmed parameters and accepted HUD effects into the five text fields."""
    doc = json.loads(raw) if raw else {}
    ui = doc.get("ui_annotation", {})
    role = {"dispatcher": DISPATCH, "air_dispatch": AIR, "officer": OFFICER}.get(
        ui.get("speaker_role"), AIR if speaker == "空中警用扩音" else DISPATCH)
    code = CODE.search(src or "")
    unit = vehicle = color = place = ""
    for param in doc.get("confirmed", {}).get("parameters", ()):
        k = param["slot_name"].removeprefix("a ")
        value = param.get("value_zh") or param.get("value_en") or ""
        if k in ("unit name", "air unit name", "police unit name", "police unit"):
            unit = value
        elif k in SLOTS:
            vehicle = value
        elif k == "color":
            color = value
        elif k in PLACES or k.startswith("specific building "):
            place = value

    # Priority and category are presentation policy derived from upstream states.
    report = pursuit = search = backup = responding = standdown = critical = threat = False
    if ui.get("review_status") == "accepted":
        for effect in ui.get("effects", ()):
            target = effect.get("target")
            values = effect.get("values", {})
            state = values.get("state")
            if target == "location":
                place = values.get("place") or place
            elif target == "mobility":
                vehicle = values.get("model") or values.get("vehicleClass") or vehicle
                color = values.get("colorLabel") or color
            elif target == "deployment":
                if values.get("instanceScope") == "named_unit":
                    unit = values.get("unit") or unit
                stage = values.get("stage")
                backup |= stage == "requested"
                responding |= stage in ("ordered", "dispatched", "en_route", "deploying",
                                        "on_scene", "arriving", "expected")
                standdown |= stage in ("withdrawing", "withdrawn")
            elif target in ("visual", "wantedPhase"):
                report |= state == "reported"
                pursuit |= state in ("pursuit", "regained", "visual")
                search |= state in ("lost", "visual_lost")
            elif target == "search":
                standdown |= state == "standdown"
                search |= state != "standdown"
            elif target == "majorEvent":
                critical = True
            elif target == "threat":
                threat = True
            elif target == "clear" and values.get("scope") == "all_police_hud":
                standdown = True
    if place.startswith("在") and len(place) > 1:
        place = place[1:]
    if place.endswith("处") and len(place) > 1:
        place = place[:-1]
    category = 5 if standdown else 4 if backup else 2 if pursuit else 3 if search else int(report)
    priority = 3 if critical else 2 if pursuit or threat else int(backup or search or report or responding)
    return role, (code[0] if code else "", unit, vehicle, color, place, priority, category)


class Compiler:
    def __init__(self, lang, sources):
        self.lang = lang
        self.sources = sources
        self.pool = bytearray(b"\0")
        self.offsets = {"": 0}
        self.tracks = bytearray()
        self.cues = bytearray()
        self.meta = bytearray()
        self.meta_idx = {}
        self.keys = []
        self.originals = defaultdict(list)
        self.stats = [Counter() for _ in CHANNELS]
        self.notes = Counter()

    def intern(self, text):
        if not text:
            return 0
        off = self.offsets.get(text)
        if off is None:
            if "\0" in text:
                raise ValueError("embedded NUL in subtitle text")
            self.offsets[text] = off = len(self.pool)
            self.pool.extend(text.encode("utf-8"))
            self.pool.append(0)
        return off

    def cue(self, channel, begin, end, src, zh, role, group):
        a, b = ms(begin), ms(end)
        if a < 0 or b <= a or not (src or zh):
            raise ValueError(f"invalid cue {channel} {a}..{b}")
        if src and zh:
            self.originals[group].append((len(self.cues) + 8, src, channel))
        src_off = self.intern(src) if not zh else 0
        if src_off:
            self.stats[channel]["source"] += 1
        self.cues.extend(CUE.pack(a, b, src_off, self.intern(zh), role, 0))
        self.stats[channel]["cues"] += 1

    def track(self, ch, flags, start, duration, title="", meta="", police=NONE):
        idx = len(self.tracks) // TRACK.size
        count = len(self.cues) // CUE.size - start
        if count > 65535 or duration <= 0 or (not count and not flags & INSTRUMENTAL):
            raise ValueError(f"invalid track {ch} {idx} duration={duration} cues={count}")
        self.tracks.extend(TRACK.pack(ch, flags, count, start, duration, self.intern(title),
                                      self.intern(meta), police))
        self.stats[ch]["tracks"] += 1
        return idx

    def media(self, folder, ch):
        with closing(connect(folder / f"subtitles.{self.lang}.sqlite")) as db:
            by_id = defaultdict(list)
            for row in db.execute("SELECT audio_id,a,b,src,zh,speaker FROM subtitle_cue ORDER BY a,b,rowid"):
                by_id[row[0]].append(row[1:])
        with closing(connect(folder / "tracks.sqlite")) as db:
            for ident, title, duration, raw in db.execute("SELECT id,title,duration,info FROM tracks ORDER BY n"):
                info = json.loads(raw)
                if ch == MUSIC:
                    recording = info["game_recording"]
                    audio = recording["audio"]
                    label, tag = info.get("display_title") or info["title"], info["artist"]
                    flags = INSTRUMENTAL if info.get("instrumental") else LYRICS
                    role, group = SINGER, 0
                else:
                    if info.get("source_category") == "snapmatic" or "snapmatic" in info.get("categories", []):
                        self.notes["snapmatic_no_wave"] += 1
                        continue
                    audio = [info]
                    refs = info["refs"]
                    advert = any(ref.get("category") == "advert" for ref in refs)
                    flags, role = (ADVERT, ANNOUNCER) if advert else (TALK, HOST)
                    tag = (info.get("official_program_names", {}).get(self.lang)
                           or next((r.get("station") or r.get("program") for r in refs
                                    if r.get("station") or r.get("program")), ""))
                    label = info.get("official_titles", {}).get(self.lang) or info.get("display_title") or ""
                    if label == tag:
                        label = ""
                    group = 1 if info.get("layout") == "speech" else 2
                keys = set()
                for a in audio:
                    mode = {"stem": 0, "speech": 1}[a["layout"]]
                    sid = int(a.get("stream_id") or a.get("stream") or "0", 16) & MASK
                    if not sid and not mode and a.get("stem_id"):
                        sid = int(a["stem_id"], 16) & MASK
                        self.notes["radio_stem_id"] += 1
                    index = int(a.get("stream_index", 0)) if mode else 0
                    length = ms(a.get("duration_estimate") or a.get("duration_seconds") or duration)
                    if not sid or not 0 <= index <= 32767 or length <= 0:
                        raise ValueError(f"invalid media key {ident}")
                    keys.add((mode, sid, index, length))
                if not keys:
                    raise ValueError(f"missing media key {ident}")
                start = len(self.cues) // CUE.size
                if flags == INSTRUMENTAL:
                    self.notes["title_only_tracks"] += 1
                    self.notes["instrumental_labels"] += len(by_id[ident])
                else:
                    for begin, end, src, zh, _ in by_id[ident]:
                        fx = NONSPEECH if (src or "").strip().startswith("[") and src.strip().endswith("]") else 0
                        self.cue(ch, begin, end, src, zh, role | fx, group)
                idx = self.track(ch, flags, start, ms(duration), label, tag)
                self.keys.extend((*key, idx, ch) for key in keys)


    def police(self, folder):
        sub = folder / f"unified.subtitles.{self.lang}.sqlite"
        convert = None
        if self.lang == "zh-Hant" and not sub.exists():
            sub = folder / "unified.subtitles.zh-Hans.sqlite"
            try:
                from opencc import OpenCC
            except ImportError as exc:
                raise ValueError("Police has no native zh-Hant file. Install opencc for conversion.") from exc
            convert = OpenCC("s2t").convert
            print("Police zh-Hant from OpenCC s2t conversion of zh-Hans", flush=True)
        with closing(connect(folder / "unified.tracks.sqlite")) as db:
            db.execute("ATTACH ? AS sub", (uri(sub),))
            db.execute("ATTACH ? AS md", (uri(folder / "police-metadata.sqlite"),))
            db.execute("PRAGMA sub.cache_size=-131072")
            db.execute("PRAGMA md.cache_size=-131072")
            # The unified release has one cue per canonical ID. Variant rows share it.
            rows = db.execute("""
                SELECT r.source_asset_id, r.canonical_source_id, t.title, t.duration,
                       c.a, c.b, c.src, c.zh, c.speaker, m.metadata_json
                FROM reference_sources r JOIN tracks t ON t.n = r.n
                LEFT JOIN sub.subtitle_cue c ON c.audio_id = r.canonical_source_id
                LEFT JOIN md.audio_metadata m ON m.asset_id = r.canonical_source_id
                ORDER BY r.n
            """)
            seen = {}
            for source, canon, title, dur, a, b, src, zh, speaker, raw in rows:
                if title != source or not canon or a is None:
                    raise ValueError(f"inconsistent unified police reference {source}")
                length = ms(dur)
                idx = seen.get(canon)
                if idx is None:
                    role, fields = police_fields(raw, src, speaker)
                    if not raw:
                        self.notes["police_no_annotation"] += 1
                    if convert:
                        zh = convert(zh) if zh else ""
                        fields = (*(convert(x) if x else "" for x in fields[:5]), *fields[5:])
                    meta = NONE
                    if any(fields):
                        meta = self.meta_idx.get(fields)
                        if meta is None:
                            meta = len(self.meta_idx)
                            self.meta_idx[fields] = meta
                            self.meta.extend(META.pack(*(self.intern(x) for x in fields[:5]), *fields[5:], 0))
                        self.stats[POLICE]["with_meta"] += 1
                    start = len(self.cues) // CUE.size
                    self.cue(POLICE, a, b, src, zh, role, 3 if role == OFFICER else 4)
                    seen[canon] = idx = self.track(POLICE, FRAGMENT, start, length, police=meta)
                self.police_key(source, idx, length)
            if len(seen) != db.execute("SELECT count(*) FROM sub.subtitle_sources").fetchone()[0]:
                raise ValueError("canonical police track count differs from subtitle_sources")
            # A small set of aliases has its own timed caption but no reference track.
            # Use only aliases with a measured timeline matching the canonical duration.
            for alias, canon, a, b in db.execute("""
                SELECT s.source_asset_id,s.canonical_source_id,c.a,c.b
                FROM source_aliases s LEFT JOIN reference_sources r USING(source_asset_id)
                LEFT JOIN sub.subtitle_cue c ON c.audio_id=s.source_asset_id WHERE r.n IS NULL
            """):
                idx = seen[canon]
                if a == 0 and ms(b) == TRACK.unpack_from(self.tracks, idx * TRACK.size)[4]:
                    self.police_key(alias, idx, ms(b))
                    self.notes["police_timed_alias"] += 1
                else:
                    self.notes["police_alias_no_duration"] += 1
        self.stats[POLICE]["meta"] = len(self.meta_idx)

    def police_key(self, source, idx, duration):
        m = POLICE_ID.fullmatch(source)
        if not m or not (sid := int(m[1], 16) & MASK) or duration <= 0:
            raise ValueError(f"invalid police key {source}")
        if m[2]:
            self.notes["police_ambiguous_id"] += 1
        self.keys.append((1, sid, -1, duration, idx, POLICE))

    def add_sources(self):
        limit = string_limit()
        if len(self.pool) > limit:
            raise ValueError(f"required strings {len(self.pool)} exceed G6SB_STRINGS_MAX={limit}")
        # Measure the complete bilingual pool even when constrained by an older reader.
        missing = set()
        for group in sorted(self.originals):
            for offset, text, ch in self.originals[group]:
                if text not in self.offsets and len(self.pool) + len(text.encode()) + 1 > limit:
                    missing.add(text)
                    self.stats[ch]["omitted_source"] += 1
                    continue
                U32.pack_into(self.cues, offset, self.intern(text))
                self.stats[ch]["source"] += 1
        required = len(self.pool) + sum(len(x.encode()) + 1 for x in missing)
        self.originals.clear()
        self.offsets.clear()
        print(f"bilingual_pool={required} limit={limit} omitted_unique_sources={len(missing)}")
        if missing and self.sources == "all":
            raise ValueError(f"full bilingual pool requires {required} bytes, limit {limit}")
        if missing:
            print("WARNING: pool cap reached. See omitted_source counts. Chinese text is retained.", file=sys.stderr)

    def tables(self):
        self.add_sources()
        self.keys.sort()
        waves = bytearray()
        last = None
        for item in self.keys:
            if item == last:
                self.notes["duplicate_keys"] += 1
                continue
            mode, sid, index, duration, idx, ch = last = item
            waves.extend(WAVE.pack(mode, ch, index, sid, duration, idx))
            self.stats[ch]["waves"] += 1
        self.keys.clear()
        for ch in (RADIO, MUSIC, POLICE):
            s = self.stats[ch]
            print(CHANNELS[ch], *(f"{name}={s[name]}" for name in
                                  ("waves", "tracks", "cues", "meta", "with_meta", "source", "omitted_source")))
        print("coverage", dict(self.notes))
        return waves, self.tracks, self.cues, self.meta

    def write(self, path, tables, compress, stamp):
        flags = ALL_CHANNELS | (HANS if self.lang == "zh-Hans" else HANT)
        if any(s["source"] for s in self.stats):
            flags |= SOURCE
        if compress:
            flags |= LZ4
            stored = lz4_block().compress(self.pool, store_size=False)
        else:
            stored = self.pool
        off = HEADER.size
        fields = []
        crc = 0
        for data, fmt in zip(tables, (WAVE, TRACK, CUE, META)):
            fields.extend((len(data) // fmt.size, off))
            off += len(data)
            crc = zlib.crc32(data, crc)
        crc = zlib.crc32(stored, crc)
        size = off + len(stored)
        header = HEADER.pack(b"G6SB", 1, HEADER.size, flags, size, crc, VERSION, TITLE, stamp,
                             *fields, off, len(self.pool), len(stored), TOL, 0, 0)
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = None
        try:
            with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
                tmp = Path(f.name)
                for block in (header, *tables, stored):
                    f.write(block)
            tmp.replace(path)
        finally:
            if tmp is not None and tmp.exists():
                tmp.unlink()
        print(f"output={path} bytes={size} raw_pool={len(self.pool)} stored_pool={len(stored)} "
              f"lz4={int(compress)} crc32={crc:08x} flags={flags:#x}", flush=True)


class Image:
    """Read the packed tables directly, with the same lookup order as the C header."""

    def __init__(self, data):
        if len(data) < HEADER.size:
            raise ValueError("short header")
        self.data = memoryview(data)
        (magic, version, hs, self.flags, size, crc, game, title, self.stamp,
         self.nkeys, self.keys, self.ntracks, self.tracks, self.ncues, self.cues,
         self.nmeta, self.meta, strings, raw, stored, tol, zero1, zero2) = HEADER.unpack_from(data)
        if (magic, version, hs, size, game, title, tol, zero1, zero2) != (
                b"G6SB", 1, HEADER.size, len(data), VERSION, TITLE.ljust(12, b"\0"), TOL, 0, 0):
            raise ValueError("invalid header or game version")
        if self.flags & 3 not in (HANS, HANT) or self.flags & ALL_CHANNELS != ALL_CHANNELS:
            raise ValueError("invalid language or channel flags")
        off = hs
        for start, count, fmt in ((self.keys, self.nkeys, WAVE), (self.tracks, self.ntracks, TRACK),
                                  (self.cues, self.ncues, CUE), (self.meta, self.nmeta, META)):
            if start != off or start % 4:
                raise ValueError("invalid section boundaries")
            off += count * fmt.size
        if strings != off or strings + stored != size or not 0 < raw <= string_limit():
            raise ValueError("invalid string section")
        if zlib.crc32(self.data[hs:]) != crc:
            raise ValueError("CRC mismatch")
        block = self.data[strings:]
        if self.flags & LZ4:
            self.pool = lz4_block().decompress(block, uncompressed_size=raw)
        else:
            self.pool = bytes(block)
        if len(self.pool) != raw or self.pool[0] or self.pool[-1]:
            raise ValueError("invalid string pool")

    def text(self, off):
        if not 0 <= off < len(self.pool) or (off and self.pool[off - 1]):
            raise ValueError("invalid string offset")
        return self.pool[off:self.pool.index(0, off)].decode()

    def track(self, idx):
        if not 0 <= idx < self.ntracks:
            raise ValueError("invalid track")
        return TRACK.unpack_from(self.data, self.tracks + TRACK.size * idx)

    def wave(self, idx):
        return WAVE.unpack_from(self.data, self.keys + WAVE.size * idx)

    def match(self, mode, sid, index, duration, tol=TOL):
        sid &= MASK
        lo, hi = 0, self.nkeys
        while lo < hi:
            mid = (lo + hi) // 2
            m, _, _, stream, _, _ = self.wave(mid)
            if (m, stream) < (mode, sid):
                lo = mid + 1
            else:
                hi = mid
        hits = []
        for i in range(lo, self.nkeys):
            m, _, ix, stream, length, track = self.wave(i)
            if (m, stream) != (mode, sid):
                break
            if ix in (-1, index) and abs(length - duration) <= tol and track not in hits:
                hits.append(track)
        return hits

    def cue_at(self, idx, pos):
        _, _, count, first, *_ = self.track(idx)
        if first + count > self.ncues:
            raise ValueError("invalid cue range")
        def row(i):
            return CUE.unpack_from(self.data, self.cues + (first + i) * CUE.size)
        i = bisect_right(range(count), pos, key=lambda j: row(j)[0]) - 1
        if i >= 0 and pos < row(i)[1]:
            return row(i)
        return None


def check_live(image, path):
    lines = path.read_text(encoding="utf-8").splitlines()
    timed = Counter()
    samples = Counter()
    groups = defaultdict(list)
    hits = Counter()
    unique = defaultdict(set)
    if not any(line.startswith("g6wave: done ok=1 ") and "faults=0 " in line for line in lines):
        raise ValueError(f"{path}: missing successful probe completion")
    for line in lines:
        if not line.startswith("sample "):
            continue
        f = dict(item.split("=", 1) for item in line.split()[1:])
        query = (int(f["mode"]), int(f["streamId"], 16), int(f["queryIndex"]), int(f["durationMs"]))
        active = all(f[k] == "1" for k in ("valid", "same", "on_rate"))
        groups[query].append((active, int(f["positionMs"]), int(f["slot"])))
    print(f"capture={path.name} sample_keys={len(groups)}")
    # Count a printed wave once per channel even if several tracks satisfy its key.
    for query, observations in groups.items():
        mode, sid, index, duration = query
        live = [item for item in observations if item[0]]
        samples["printed"] += len(observations)
        timed["printed"] += len(live)
        tracks = image.match(*query)
        label = (f"id={sid:#010x} mode={mode} index={index} duration={duration} "
                 f"rows={len(observations)} timed={len(live)} candidates={len(tracks)}")
        if not tracks:
            print(label)
            continue
        samples["matched"] += len(observations)
        timed["matched"] += len(live)
        channels = set()
        for idx in tracks:
            ch, _, _, _, _, title, meta, _ = image.track(idx)
            channels.add(ch)
            seq = live or observations
            best = next((item for item in seq if image.cue_at(idx, item[1])), seq[0])
            _, pos, slot = best
            cue = image.cue_at(idx, pos)
            desc = {"channel": CHANNELS[ch], "track": idx, "slot": slot, "position": pos,
                    "title": image.text(title), "meta": image.text(meta),
                    "zh": image.text(cue[3]) if cue else ""}
            print(label, json.dumps(desc, ensure_ascii=False))
        for ch in channels:
            name = CHANNELS[ch]
            unique[name].add(query)
            if live:
                unique[name + "_timed"].add(query)
            samples[name] += len(observations)
            timed[name] += len(live)
        for active, pos, _ in live:
            if any(image.cue_at(idx, pos) for idx in tracks):
                hits["cue"] += 1
            if any((cue := image.cue_at(idx, pos)) and cue[3] for idx in tracks):
                hits["zh"] += 1
    print("printed_rows", dict(samples), "timed_rows", dict(timed),
          "unique_keys", {k: len(v) for k, v in unique.items()}, "timed_cues", dict(hits))
    return samples, timed, unique, hits


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--input-dir", type=Path, help="GameSub or its parent, omit to check an existing image")
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--lang", choices=["zh-Hans", "zh-Hant"], default="zh-Hans")
    p.add_argument("--sources", choices=["auto", "all"], default="auto",
                   help="require all bilingual lines or prioritize Chinese within the header pool cap")
    enc = p.add_mutually_exclusive_group()
    enc.add_argument("--lz4", action="store_true", help="one raw LZ4 block (automatic above 16 MiB)")
    enc.add_argument("--raw", action="store_true", help="store the string pool uncompressed")
    p.add_argument("--alternate", type=Path, help="also write the opposite encoding using the same tables")
    p.add_argument("--check-live", type=Path, action="append", default=[], help="saved probe file (repeatable)")
    args = p.parse_args()
    if args.input_dir:
        root = args.input_dir
        if (root / "GameSub").is_dir():
            root /= "GameSub"
        if args.alternate and args.output.resolve() == args.alternate.resolve():
            p.error("the alternate file must have a different path")
        c = Compiler(args.lang, args.sources)
        c.media(root / "radio", RADIO)
        c.media(root / "music", MUSIC)
        c.police(root / "police")
        tables = c.tables()
        stamp = int(os.environ.get("SOURCE_DATE_EPOCH", time.time()))
        compress = args.lz4 or (not args.raw and len(c.pool) > 16 * 1024 * 1024)
        c.write(args.output, tables, compress, stamp)
        if args.alternate:
            c.write(args.alternate, tables, not compress, stamp)
        del c, tables
    elif not args.check_live:
        p.error("--input-dir or --check-live is required")
    if args.check_live:
        image = Image(args.output.read_bytes())
        for report in args.check_live:
            check_live(image, report)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, sqlite3.Error, KeyError) as error:
        sys.exit(f"error: {error}")

