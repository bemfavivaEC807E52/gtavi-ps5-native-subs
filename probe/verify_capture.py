"""Check saved send_elf.py wave probe reports using Python 3.10+ (standard library)."""
from collections import Counter
from hashlib import sha256
from pathlib import Path
import re
import sys


def fields(line):
    return dict(part.split("=", 1) for part in line.split() if "=" in part)


def verify(path):
    lines = path.read_text(encoding="utf-8").splitlines()
    start = lines.index("g6wave: start")
    end = next(i for i, line in enumerate(lines) if line.startswith("g6wave: done "))
    log = lines[start:end + 1]

    def check(condition, message):
        if not condition:
            raise ValueError(f"{path.name}, socket line {index + 1}: {message}")

    index = 0
    check(f"# --- socket ({len(log)} lines)" in lines, "truncated report")
    check("title=PPSA38500 " in log[1] and "match=2/2" in log[2], "unexpected image")
    base = int(fields(log[1])["base"], 0)
    for label, rva in (("WavePool", 0xdd33f80), ("ActiveMask", 0xdd2cbb0),
                       ("Cursors", 0xdd2ef58), ("BankPool", 0xdd79e00)):
        segment = next(line.partition(label + " ")[2] for line in log if label + " " in line)
        record = fields(segment.partition(" Cursors ")[0])
        check(int(record["rva"], 0) == rva and int(record["va"], 0) == base + rva, label)
        if label == "WavePool":
            objects = int(record["objects"], 0)
            check(record["capacity"] == "1280" and record["stride"] == "0x2f0", "wave layout")
        if label == "BankPool":
            banks = int(record["banks"], 0)
            check(record["stride"] == "0x870", "bank layout")

    times = []
    totals = Counter()
    clocks = Counter()
    slots = []
    flags = 0
    for index, line in enumerate(log):
        v = fields(line)
        if line.startswith("window="):
            check(int(v["window"]) == len(times) + 1, "window sequence")
            times.append(int(v["dt_us"]))
        elif line.startswith("slots "):
            row = {k: int(n) for k, n in v.items()}
            check(row["on_rate"] <= row["forward"] <= row["valid"] <= row["adat"]
                  <= row["in_range"] <= row["mask"] <= 1280, "slot counts")
            totals.update(row)
            slots.append(row)
        elif line.startswith("flags "):
            flags += 1
            found = re.fullmatch(r"flags stem=(\d+) speech=(\d+) other=(\d+) unsupported=(\d+) "
                                 r"changed=(\d+) keys/valid/on_rate stem=(\d+)/(\d+)/(\d+) "
                                 r"speech=(\d+)/(\d+)/(\d+)", line)
            check(found, "flag counts missing")
            st, sp, other, skip, changed, sk, sv, sa, pk, pv, pa = map(int, found.groups())
            check(st + sp + other == slots[-1]["adat"] and skip + changed + sk + pk == st + sp
                  and sa <= sv <= sk <= st and pa <= pv <= pk <= sp, "flag counts")
            totals.update(stem_timed=sa, speech_timed=pa, changed=changed, unsupported=skip)
        elif line.startswith("sample "):
            raw, chain = map(fields, log[index + 1:index + 3])
            i, mode, bank, stream = (int(v[k]) for k in ("slot", "mode", "bankSlot", "streamIndex"))
            check(0 <= i < 1280 and 0 <= bank < 512 and mode in (0, 1), "slot or bank bounds")
            check(int(raw["mask"], 16) & (1 << (i % 8)) and int(raw["bit"]) == i % 8, "mask")
            check(int(raw["pair_va"], 0) == objects + i * 0x2f0 + 0x68 and
                  int(raw["cursor_va"], 0) == base + 0xdd2ef58 + i * 16 and
                  int(chain["bank_va"], 0) == banks + bank * 0x870, "address arithmetic")
            magic, kind, count, size = chain["h"].split("/")
            check(magic == "54414441" and kind == ("ff020001" if mode else "ff250001")
                  and stream < int(count), "ADAT")
            if not mode:
                check(int(size, 0) in (64, 72) and chain["h11"][:2] == "48"
                      and chain["h13"][:2] == "55", "stem header")
            check(int(v["queryIndex"]) == (stream if mode else 0) and
                  int(v["streamId"], 0) == int(chain["entry"], 16) & 0x1fffffff, "lookup key")
            fmt = int(raw["format"], 0)
            rate, channels = fmt & 65535, (fmt >> 16) & 3
            speed = rate * channels
            x, y = map(int, raw["current"].split("->"))
            total = int(raw["total"])
            known = speed and 0 < total < 0xffffffff
            duration = (total * 1000 + speed // 2) // speed if known else -1
            pos = (min(total, y) * 1000 + speed // 2) // speed if known and y < 0xffffffff else -1
            check((int(raw["sps"]), int(v["durationMs"]), int(v["positionMs"])) ==
                  (speed, duration, pos), "time conversion")
            valid = bool(known and fmt & 0x80000 and rate >= 8000 and channels in (1, 2)
                         and y < 0xffffffff and y <= total + speed)
            check(valid == bool(int(v["valid"])), "cursor filter")
            delta = y - x if valid and int(v["same"]) and y > x else 0
            expected = (speed * times[-1] + 500000) // 1000000
            timed = bool(delta and 240000 <= times[-1] <= 300000 and
                         9 * expected <= delta * 10 <= 11 * expected)
            check((int(raw["delta"]), int(raw["expected"]), int(v["on_rate"])) ==
                  (delta, expected, int(timed)), "sample clock")
            if timed:
                clocks[(i, v["streamId"])] += 1
        elif line.startswith("clock "):
            x, y = map(int, v["current"].split("->"))
            fmt = int(v["format"], 0)
            expected = ((fmt & 65535) * ((fmt >> 16) & 3) * times[-1] + 500000) // 1000000
            check(y - x == int(v["delta"]) and int(v["expected"]) == expected, "control clock")
    check(times and len(times) == len(slots) == flags, "missing window data")
    check(fields(log[-1])["ok"] == "1" and fields(log[-1])["faults"] == "0", "probe errors")
    print(f"{path.name} sha256={sha256(path.read_bytes()).hexdigest()} windows={len(times)} "
          f"dt_us={min(times)}..{max(times)} reads={fields(log[-1])['reads']}")
    print("observations", dict(totals), "printed timed samples", dict(clocks))


if __name__ == "__main__":
    if len(sys.argv) == 1:
        raise SystemExit("usage: python verify_capture.py <send_elf report> [...]")
    for arg in sys.argv[1:]:
        verify(Path(arg))
