#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Extract the exact Unicode code-point set used by a G6SB image and optionally subset a TTF/OTF font."""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_ps5_subs as g6


def read_ui_fixed_text() -> str:
    header = Path(__file__).resolve().parents[1] / "src/ui/subs_layout.h"
    text = header.read_text(encoding="utf-8")
    m = re.search(r'#define\s+SUBS_UI_FIXED_TEXT\s+"([^"]*)"', text)
    if not m:
        raise ValueError("SUBS_UI_FIXED_TEXT not found in src/ui/subs_layout.h")
    return m.group(1)


def collect_codepoints(image_path: Path) -> set[int]:
    img = g6.Image(image_path.read_bytes())
    cps = set(range(0x20, 0x7F))
    for ch in read_ui_fixed_text():
        cps.add(ord(ch))
    pool = img.pool
    start = 0
    while start < len(pool):
        end = pool.find(0, start)
        if end < 0:
            break
        if end > start:
            for ch in pool[start:end].decode("utf-8"):
                cps.add(ord(ch))
        start = end + 1
    return cps


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--db", type=Path, required=True, help="Path to subs.raw.bin or subs.bin")
    p.add_argument("--font-in", type=Path, help="Input TTF/OTF font file to subset (requires fonttools)")
    p.add_argument("--font-out", type=Path, help="Output subsetted TTF/OTF font path")
    p.add_argument("--dump-txt", type=Path, help="Optional file path to write collected characters")
    args = p.parse_args()

    cps = collect_codepoints(args.db)
    cjk = sum(1 for cp in cps if 0x4E00 <= cp <= 0x9FFF or 0x3400 <= cp <= 0x4DBF)
    print(f"db={args.db} total_codepoints={len(cps)} cjk_ideographs={cjk}")

    if args.dump_txt:
        args.dump_txt.parent.mkdir(parents=True, exist_ok=True)
        args.dump_txt.write_text("".join(chr(c) for c in sorted(cps)), encoding="utf-8")
        print(f"wrote_chars={args.dump_txt}")

    if args.font_in:
        if not args.font_out:
            p.error("--font-out is required with --font-in")
        try:
            from fontTools import subset
            from fontTools.ttLib import TTFont
        except ImportError as exc:
            raise SystemExit("error: install fonttools (pip install fonttools) to subset fonts") from exc
        opts = subset.Options()
        opts.layout_features = ["kern"]
        opts.hinting = False
        opts.desubroutinize = False
        font = TTFont(str(args.font_in))
        subsetter = subset.Subsetter(options=opts)
        subsetter.populate(unicodes=cps)
        subsetter.subset(font)
        args.font_out.parent.mkdir(parents=True, exist_ok=True)
        font.save(str(args.font_out))
        print(f"subset_font={args.font_out} bytes={args.font_out.stat().st_size}")


if __name__ == "__main__":
    main()
