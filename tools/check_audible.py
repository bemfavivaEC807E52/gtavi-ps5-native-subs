#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Join a PS5 audible probe report to G6SB v1. Export one full slot per CSV row."""
import argparse
import collections
import csv
import hashlib
import json
import math
from pathlib import Path
import sqlite3
import struct
from contextlib import closing
from build_ps5_subs import Image, CHANNELS, POLICE, RADIO, MUSIC, connect


def fields(line):
    out = {}
    for pair in line.split():
        key, value = pair.split("=")
        out[key] = tuple(map(int, value.split("/"))) if "/" in value else int(value, 0)
    return out


def require(test, reason):
    if not test:
        raise ValueError(reason)


def parse(path):
    lines = path.read_text(encoding="utf-8").splitlines()
    start = lines.index("g6wave: start")
    end = next(i for i, l in enumerate(lines) if l.startswith("g6wave: done "))
    require(f"# --- socket ({end-start+1} lines)" in lines, "socket line count")
    require(lines[end].startswith("g6wave: done ok=1 ") and "faults=0 " in lines[end], "probe failure")
    require("mixer_rva=0xe7bb860 edge_rva=0xdd0a530 signatures=12" in lines, "mixer signature")
    windows, changed, unstable = [], 0, 0
    rows = None
    for line in lines[start:end]:
        if line.startswith("window="):
            require(rows is None, "incomplete window")
            w, rows = fields(line), []
            require(w["window"] == len(windows) + 1, "window sequence")
        elif line.startswith("slot="):
            row = dict(fields(line), **w, voices=[])
            rows.append(row)
        elif line.startswith("wave="):
            data = bytes.fromhex(line[5:])
            require(len(data) == 0x2f0 and struct.unpack_from("<HH", data, 0x68) ==
                    (row["bank"], row["index"]), "wave pair")
            row["wave"] = data
            row["group"] = struct.unpack_from("<H", data, 0x34)[0]
        elif line.startswith("voice="):
            voice = dict(fields(line), sends=[])
            row["voices"].append(voice)
            if voice["linked"]:
                require(voice["state"] == 1 and voice["channel"] < 2 and
                        voice["output"] == struct.unpack_from("<H", row["wave"], 8+2*voice["channel"])[0],
                        "voice backlink")
        elif line.startswith("send="):
            send = fields(line)
            word = send["packed"]
            require(voice["linked"] and word & 0x80000000 and send["edge"] < 4096 and
                    word & 65535 == voice["voice"] and word >> 16 & 255 == send["bus"], "send handle")
            send["peak"] = struct.unpack("<f", struct.pack("<I", send["peak_bits"]))[0]
            voice["sends"].append(send)
        elif line.startswith("captured="):
            counters = fields(line)
            require(len(rows) == counters["captured"] and len({r["slot"] for r in rows}) == len(rows),
                    "window slot count")
            changed += counters["changed"]
            unstable += counters["unresolved_sends"]
            windows.append(rows)
            rows = None
    require(windows and rows is None, "incomplete capture")
    print(f"{path.name} sha256={hashlib.sha256(path.read_bytes()).hexdigest()} "
          f"windows={len(windows)} changed={changed} unresolved_sends={unstable}")
    return windows


def classify(r, channel):
    channels = r["fmt"] >> 16 & 3
    speed = (r["fmt"] & 65535) * channels
    dt = r["dt_us"]
    expected = (speed * dt + 500000) // 1000000
    delta = r["to"] - r["from"]
    timed = bool(r["same"] and r["valid"] and 0 < delta and 240000 <= dt <= 300000
                 and 9 * expected <= 10 * delta <= 11 * expected)
    require(timed == r["timed"], "clock flag")
    if not timed:
        return "untimed"
    if channel == POLICE:
        has_audible = any(
            v["linked"] and v["count"] == 1 and len(v["sends"]) == 1 and
            v["sends"][0]["mid"] < 0 and v["sends"][0]["end"] < 0 and
            v["sends"][0]["refs"][0] >= 1 and
            math.isfinite(v["sends"][0]["peak"]) and v["sends"][0]["peak"] >= 1.0
            for v in r["voices"]
        )
        return "dispatch_audible" if has_audible else "dispatch_virtual"
    if channel not in (RADIO, MUSIC):
        return "unmatched"
    # Keep the candidate and its attribution separate. A send is upstream of the endpoint.
    good = [v for v in r["voices"] if v["linked"]]
    if len(good) != channels or {v["channel"] for v in good} != set(range(channels)):
        return "no_complete_voice"
    if any(v["count"] != 1 or len(v["sends"]) != 1 for v in good):
        return "no_single_send"
    routes = [v["sends"][0] for v in good]
    if any(not s["path"] or not math.isfinite(s["peak"]) or s["peak"] <= 0 for s in routes):
        return "no_complete_path"
    routes = {(s["bus"], s["mid"], s["end"], s["refs"]) for s in routes}
    if len(routes) != 1:
        return "split"
    refs = next(iter(routes))[3]
    if refs[1] >= 2 and refs[1] > refs[2]:
        return "connected"
    if not any(refs):
        return "no_downstream_refs"
    return "partial"


def station_hints(folder):
    """Artist is the music tag in G6SB. Resolve station candidates from the optional source metadata."""
    by_program = collections.defaultdict(set)
    by_stream = collections.defaultdict(set)
    with closing(connect(folder / "radio/tracks.sqlite")) as radio:
        for raw, in radio.execute("SELECT info FROM tracks"):
            for ref in json.loads(raw)["refs"]:
                if ref.get("program") and ref.get("station"):
                    by_program[ref["program"].casefold()].add(ref["station"])
    with closing(connect(folder / "music/tracks.sqlite")) as music:
        for raw, in music.execute("SELECT info FROM tracks"):
            data = json.loads(raw)
            rec = data["game_recording"]
            for stream in rec["audio"]:
                sid = int(stream.get("stream_id") or stream["stream"], 16) & 0x1fffffff
                by_stream[sid].update(by_program[(rec.get("title_key") or "").casefold()])
    return {sid: " | ".join(sorted(tags)) for sid, tags in by_stream.items()}


def select_media(connected):
    """Resolve one display slot on a single connected path. Keep every input in the CSV."""
    if not connected:
        return None, "none"
    if len({p for _, _, _, p in connected}) != 1:
        return None, "multiple_paths"
    def rank(item):
        _, channel, cue, _ = item
        return bool(cue), channel == RADIO
    best = max(map(rank, connected))
    winners = [item for item in connected if rank(item) == best]
    if len(winners) != 1:
        return None, "tie"
    slot, channel, _, _ = winners[0]
    return slot, CHANNELS[channel]


def analyze(image, path, out=None, stations=None):
    windows = parse(path)
    tally, choices, police, duplicates = collections.Counter(), collections.Counter(), collections.Counter(), 0
    display = collections.Counter()
    for rows in windows:
        selected, dispatch = [], collections.Counter()
        export = []
        for r in rows:
            idx = r["index"] if r["mode"] else 0
            hits = image.match(r["mode"], r["id"], idx, r["dur"], tol=15)
            # Keep police strict at header tolerance (4 ms); media uses 15 ms floor for 10 ms-quantized radio estimates.
            strict_police = set(image.match(r["mode"], r["id"], idx, r["dur"], tol=4))
            hits = [t for t in hits if image.track(t)[0] != POLICE or t in strict_police]
            if not hits:
                continue
            for track in hits:
                t = image.track(track)
                ch = t[0]
                cue = image.cue_at(track, r["pos"])
                status = classify(r, ch)
                if len(hits) > 1:
                    status = "ambiguous"
                title = image.text(t[5])
                tag = image.text(t[6])
                station = tag if ch == RADIO else (stations or {}).get(r["id"], "") if ch == MUSIC else ""
                zh = image.text(cue[3]) if cue else ""
                sends = [s for v in r["voices"] for s in v["sends"]]
                if status == "connected":
                    selected.append((r["slot"], ch, cue, tuple(sends[0][key] for key in ("bus","mid","end"))))
                route = ",".join(sorted({f"{s['bus']}>{s['mid']}>{s['end']}:{s['refs']}" for s in sends}))
                if ch == POLICE:
                    dispatch[track] += 1
                    police[(status, bool(sends))] += 1
                tally[(r["slot"], hex(r["id"]), CHANNELS[ch], title, tag, station, r["group"], status, route)] += 1
                if out:
                    values = [r[k] for k in ("window","slot","mode","bank","index","dur","pos","timed")]
                    export.append([*values, hex(r["id"]), track, CHANNELS[ch], title, tag, station, zh, r["group"],
                                   status, route, *struct.unpack("<188I",r["wave"]), *struct.unpack("<188f",r["wave"])])
        chosen, label = select_media(selected)
        display[label] += 1
        for record in export:
            out.writerow([*record, int(record[1] == chosen)])
        choices[len(selected)] += 1
        duplicates += sum(n > 1 for n in dispatch.values())
    for key, count in tally.items():
        print(count, *key)
    print(f"connected media slots per window={dict(choices)} police(status, sends)={dict(police)} "
          f"duplicate police track/windows={duplicates}")
    print(f"display policy per window={dict(display)}")
    return tally, choices


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--db", required=True, type=Path)
    cli.add_argument("--game-sub", type=Path, help="optional extracted GameSub folder for station candidates")
    cli.add_argument("--csv", type=Path, help="wide matched-slot CSV, one capture only")
    cli.add_argument("reports", type=Path, nargs="+")
    args = cli.parse_args()
    db = Image(args.db.read_bytes())
    hints = station_hints(args.game_sub) if args.game_sub else {}
    if args.csv:
        if len(args.reports) != 1:
            cli.error("--csv accepts a single capture")
        with args.csv.open("w", encoding="utf-8-sig", newline="") as f:
            writer = csv.writer(f)
            writer.writerow("window slot mode bank index duration_ms position_ms timed stream_id track channel "
                            "title artist_or_station station_candidates zh group status paths".split() +
                            [f"{kind}_{i:03x}" for kind in ("u32", "f32") for i in range(0, 0x2f0, 4)] +
                            ["display_candidate"])
            analyze(db, args.reports[0], writer, hints)
    else:
        for report in args.reports:
            analyze(db, report, stations=hints)
