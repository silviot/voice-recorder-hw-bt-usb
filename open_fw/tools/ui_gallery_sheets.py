#!/usr/bin/env python3
"""
Turn the 160x80 PPM screenshots written by tests/ui_gallery.c into captioned PNG contact sheets.

    python3 open_fw/tools/ui_gallery_sheets.py <shots_dir> [--cols 3] [--rows 5] [--scale 3]

Reads <shots_dir>/NNN_<LANG>_<state>.ppm and writes <shots_dir>/sheet_<LANG>_<NN>.png, one set per language.
Use `make -C open_fw ui-gallery` to render the screenshots and build the sheets in one step.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import re
from collections import defaultdict
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

NAME_RE = re.compile(r"^(\d+)_([A-Z]{2})_(.+)\.ppm$")
CAPTION_FONTS = [
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
]


def caption_font(size: int):
    for path in CAPTION_FONTS:
        if Path(path).is_file():
            return ImageFont.truetype(path, size)
    return ImageFont.load_default()


def main() -> int:
    ap = argparse.ArgumentParser(description="Contact sheets from ui_gallery screenshots")
    ap.add_argument("shots_dir")
    ap.add_argument("--cols", type=int, default=3)
    ap.add_argument("--rows", type=int, default=5)
    ap.add_argument("--scale", type=int, default=3)
    args = ap.parse_args()

    shots_dir = Path(args.shots_dir)
    by_lang: dict[str, list[tuple[int, str, Path]]] = defaultdict(list)
    for path in shots_dir.glob("*.ppm"):
        m = NAME_RE.match(path.name)
        if m:
            by_lang[m.group(2)].append((int(m.group(1)), m.group(3), path))
    if not by_lang:
        print(f"No NNN_<LANG>_<state>.ppm screenshots in {shots_dir}")
        return 1

    font = caption_font(5 * args.scale)
    cell_w, cell_h = 160 * args.scale, 80 * args.scale
    pad, cap_h = 8, 7 * args.scale
    per_sheet = args.cols * args.rows
    total = 0
    for lang, shots in sorted(by_lang.items()):
        shots.sort()
        for first in range(0, len(shots), per_sheet):
            chunk = shots[first:first + per_sheet]
            rows = (len(chunk) + args.cols - 1) // args.cols
            sheet = Image.new("RGB", (pad + args.cols * (cell_w + pad), pad + rows * (cell_h + cap_h + pad)),
                              (40, 44, 52))
            draw = ImageDraw.Draw(sheet)
            for i, (_, state, path) in enumerate(chunk):
                x = pad + (i % args.cols) * (cell_w + pad)
                y = pad + (i // args.cols) * (cell_h + cap_h + pad)
                with Image.open(path) as shot:
                    sheet.paste(shot.resize((cell_w, cell_h), Image.NEAREST), (x, y))
                draw.text((x, y + cell_h + 1), state, fill=(230, 230, 230), font=font)
            out = shots_dir / f"sheet_{lang}_{first // per_sheet:02d}.png"
            sheet.save(out)
            total += 1
    print(f"Wrote {total} contact sheets ({', '.join(sorted(by_lang))}) to {shots_dir}/")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
