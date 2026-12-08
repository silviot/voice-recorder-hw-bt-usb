#!/usr/bin/env python3
"""Compose README galleries from real LCD captures at two output pixels per LCD pixel."""
# SPDX-License-Identifier: MIT
import argparse
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ASSETS = Path(__file__).resolve().parents[2] / 'docs' / 'assets'
BG = '#141418'


def load(path, size):
    with Image.open(path) as im:
        if im.size != size:
            raise ValueError(f'{path}: expected {size}, got {im.size}')
        return im.convert('RGB')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('host_sheet', type=Path, help='ui_all_screens_bt.ppm from make test-host')
    args = ap.parse_args()
    stock = load(ASSETS / 'stock_firmware_screen.png', (664, 648))  # 4 × 2 portrait frames, already 2×
    host = load(args.host_sheet, (664, 1184))  # test_ui_render.c: two columns at 2×, 8 px padding
    rec = load(ASSETS / 'openfw_cassini_recording.png', (160, 80)).resize((320, 160), Image.Resampling.NEAREST)
    font = ImageFont.truetype('DejaVuSans.ttf', 17)

    def frame(i):
        x, y = 8 + (i % 2) * 328, 8 + (i // 2) * 168
        return host.crop((x, y, x + 320, y + 160))

    # One image: responsive Markdown cannot shrink one firmware independently of the other.
    comparison = Image.new('RGB', (1016, 704), BG)
    draw = ImageDraw.Draw(comparison)
    draw.text((8, 8), 'Factory firmware  /  portrait', font=font, fill='white')
    draw.text((688, 8), 'OpenFW  /  landscape', font=font, fill='white')
    comparison.paste(stock, (8, 32))
    for i, img in enumerate((load(ASSETS / 'openfw_qemu_home.png', (320, 160)), rec, frame(4), frame(11))):
        comparison.paste(img, (688, 32 + i * 168))
    comparison.save(ASSETS / 'firmware_comparison.png')

    # Do not publish the simulated REC / VOR meter fixtures (host slots 1 and 2).
    screens = [('Home', frame(0)), ('Recording · Cassini mission audio', rec), ('Saved', frame(3)),
               ('Recordings', frame(4)), ('Player', frame(5)), ('Transcript', frame(6)),
               ('Delete confirmation', frame(7)), ('Settings', frame(8)), ('Clock', frame(9)),
               ('About', frame(10)), ('USB disk', frame(11)), ('Bluetooth sync', frame(12))]
    gallery = Image.new('RGB', (1016, 808), BG)
    draw = ImageDraw.Draw(gallery)
    for i, (label, img) in enumerate(screens):
        x, y = 8 + (i % 3) * 340, 8 + (i // 3) * 200
        draw.text((x, y), label, font=font, fill='white')
        gallery.paste(img, (x, y + 24))
    gallery.save(ASSETS / 'openfw_ui_showcase.png')


if __name__ == '__main__':
    main()
