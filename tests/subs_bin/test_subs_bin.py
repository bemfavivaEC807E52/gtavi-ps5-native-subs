"""Validate a pair of real G6SB v1 images built from localizationplus-db-2026.12.7."""
import argparse
import io
from collections import Counter
from contextlib import redirect_stdout, redirect_stderr
from pathlib import Path
import re
import sys
import unittest
from unittest.mock import patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import build_ps5_subs as g


class TestSubsBin(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.image = g.Image(args.raw.read_bytes())
        cls.lz4 = g.Image(args.lz4.read_bytes())

    def test_encoding(self):
        a, b = self.image, self.lz4
        self.assertEqual((g.HEADER.size, g.WAVE.size, g.TRACK.size, g.CUE.size, g.META.size),
                         (96, 16, 24, 20, 24))
        self.assertEqual(a.flags, 0x76 if args.hant else 0x75)
        self.assertEqual(b.flags, a.flags | 8)
        self.assertEqual(a.data[96:a.meta + 24 * a.nmeta], b.data[96:b.meta + 24 * b.nmeta])
        self.assertEqual(a.pool, b.pool)
        self.assertEqual(len(a.pool), len(a.pool.decode("utf-8").encode("utf-8")))
        self.assertEqual(a.pool.count(b"\0"), len(set(a.pool[:-1].split(b"\0"))))
        for image in (a, b):
            self.assertEqual(zlib.crc32(image.data[96:]), int.from_bytes(image.data[16:20], "little"))

    def test_tables(self):
        db = self.image
        self.assertEqual((db.nkeys, db.ntracks, db.ncues, db.nmeta), (1118558, 1118544, 1178222, 52343))
        previous = ()
        waves, tracks, cues = Counter(), Counter(), Counter()
        positions = bytearray(db.ntracks)
        for mode, ch, ix, sid, length, idx in g.WAVE.iter_unpack(db.data[db.keys:db.tracks]):
            key = (mode, sid, ix, length, idx)
            if not (previous < key and 0 < sid <= g.MASK and length and idx < db.ntracks
                    and db.data[db.tracks + idx * 24] == ch and mode in (0, 1)
                    and (mode or ix == 0) and ((ix == -1) == (ch == g.POLICE))):
                self.fail(f"invalid wave {key}")
            previous = key
            positions[idx] = 1
            waves[ch] += 1
        self.assertTrue(all(positions))
        pool = db.pool

        def boundary(off):
            return off < len(pool) and (off == 0 or pool[off - 1] == 0)

        end = count_meta = instrumental = 0
        used = bytearray(db.nmeta)
        for ch, flags, count, start, duration, title, meta, police in g.TRACK.iter_unpack(db.data[db.tracks:db.cues]):
            if not (start == end and duration and boundary(title) and boundary(meta)
                    and (count or flags == g.INSTRUMENTAL)):
                self.fail(f"invalid track at cue {start}")
            if police != g.NONE:
                if ch != 3 or police >= db.nmeta:
                    self.fail("unexpected metadata index")
                used[police] = 1
                count_meta += 1
            if flags == g.INSTRUMENTAL:
                self.assertEqual((ch, count), (2, 0))
                instrumental += 1
            if ch == g.RADIO and title:
                self.assertIsNone(re.search(r"\b[0-9a-f]{8}\b", db.text(title)), f"hex id in radio title: {db.text(title)}")
            tracks[ch] += 1
            cues[ch] += count
            end += count
            last = -1
            for pos in range(start, end):
                a, b, src, zh, role, reserved = g.CUE.unpack_from(db.data, db.cues + pos * 20)
                if not (last <= a < b and (src or zh) and boundary(src) and boundary(zh)
                        and role & 0xff < 9 and not reserved):
                    self.fail(f"invalid cue at {pos}")
                last = a
        self.assertEqual((end, count_meta, instrumental), (db.ncues, 839525, 43))
        self.assertEqual(waves, {1: 5056, 2: 798, 3: 1112704})
        self.assertEqual(tracks, {1: 5056, 2: 798, 3: 1112690})
        self.assertEqual(cues, {1: 33424, 2: 32108, 3: 1112690})
        self.assertTrue(all(used))
        populated = [0] * 5
        for row in g.META.iter_unpack(db.data[db.meta:db.meta + 24 * db.nmeta]):
            self.assertTrue(all(map(boundary, row[:5])) and row[5] < 4 and row[6] < 6 and not row[7])
            for j, off in enumerate(row[:5]):
                populated[j] += bool(off)
        self.assertTrue(all(populated))
        print("metadata code/unit/vehicle/color/location", populated)

    def test_matches(self):
        for db in self.image, self.lz4:
            for mode, sid, ix, duration, pos, channel in (
                (0, 0x11fbb6bc, 0, 167833, 69039, 2),
                (0, 0x06af8ae7, 0, 797803, 157813, 1),
                (1, 0x073b58b5, 39, 8042, 368, 1),
                (1, 0x1fc74aef, 1965, 2520, 2121, 3),
                (1, 0x106271e7, 968, 1045, 447, 3),
                (1, 0x186ffe9d, 1476, 1800, 258, 3),
            ):
                idx, = db.match(mode, sid, ix, duration)
                self.assertEqual(db.track(idx)[0], channel)
                cue = db.cue_at(idx, pos)
                self.assertTrue(db.text(cue[3]))
                self.assertEqual(db.cue_at(idx, cue[0]), cue)
                self.assertNotEqual(db.cue_at(idx, cue[1]), cue)
            for delta in range(-5, 6):
                self.assertEqual(len(db.match(1, 0x986ffe9d, 32767, 1800 + delta)), int(abs(delta) <= 4))
            self.assertFalse(db.match(1, 0x073b58b5, 38, 8042))
            self.assertFalse(db.match(0, 0x15af6d8c, 0, 106527))
            self.assertFalse(db.match(1, 0x06502777, 0, 1100))
            idx, = db.match(1, 0x186ffe9d, 16, 1800)
            meta = g.META.unpack_from(db.data, db.meta + 24 * db.track(idx)[7])
            self.assertEqual(db.text(meta[1]), "2-9-5")

    def test_capture(self):
        if not args.capture:
            self.skipTest("pass the 20261217-213214 probe report for capture regression")
        with redirect_stdout(io.StringIO()):
            rows, timed, keys, hit = g.check_live(self.lz4, args.capture)
        self.assertEqual((rows["printed"], rows["matched"]), (651, 364))
        self.assertEqual(timed, {"printed": 645, "matched": 361, "MUSIC": 252, "RADIO": 95, "POLICE": 14})
        self.assertEqual([len(keys[ch + "_timed"]) for ch in g.CHANNELS[1:]], [2, 6, 1])
        self.assertEqual(hit["zh"], 277)

    def test_corrupt(self):
        buf = bytearray(self.lz4.data)
        for off in (0, 4, 12, 16, 20, 24, 44, 52, 60, 68, 72, 80, 84, 88, 96, len(buf) - 2):
            buf[off] ^= 1
            with self.assertRaises(ValueError, msg=f"offset {off}"):
                g.Image(buf)
            buf[off] ^= 1
        with self.assertRaises(ValueError):
            g.Image(buf[:95])
        with self.assertRaises(ValueError):
            self.image.text(2)

    def test_pool_policy(self):
        for policy in ("all", "auto"):
            compiler = g.Compiler("zh-Hans", policy)
            compiler.cue(g.MUSIC, 0, 1, "original", "中文", g.SINGER, 0)
            warning = io.StringIO()
            with patch.object(g, "string_limit", return_value=8), redirect_stderr(warning), redirect_stdout(io.StringIO()):
                if policy == "all":
                    with self.assertRaisesRegex(ValueError, "requires 17 bytes"):
                        compiler.add_sources()
                else:
                    compiler.add_sources()
                    self.assertIn("pool cap reached", warning.getvalue())
                    self.assertEqual(compiler.stats[g.MUSIC]["omitted_source"], 1)
                    self.assertEqual(compiler.pool, b"\0" + "中文".encode() + b"\0")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("raw", type=Path)
    cli.add_argument("lz4", type=Path)
    cli.add_argument("--hant", action="store_true")
    cli.add_argument("--capture", type=Path)
    args = cli.parse_args()
    unittest.main(argv=[sys.argv[0]], verbosity=2)

