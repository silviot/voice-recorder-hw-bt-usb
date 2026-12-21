#!/usr/bin/env python3
"""
Generate 4-bit (16-level) anti-aliased LVGL v9 font tables (lv_font_t)
from system Noto Sans (or fallback) TTF fonts.

Features:
  - Printable ASCII (U+0020..U+007E)
  - UI typography & crisp symbol glyphs (sorted by Unicode codepoint):
      U+00B1 ±  plus-minus
      U+00B7 ·  middle dot
      U+00D7 ×  multiply
      U+2026 …  ellipsis
      U+2212 −  minus
      U+25A0 ■  stop / square
      U+25B2 ▲  up arrow
      U+25B6 ▶  play / right triangle
      U+25BC ▼  down arrow
      U+25C0 ◀  left triangle
      U+25CF ●  record dot / circle
      U+2713 ✓  checkmark
  - Uniform tabular advance for digits '0'..'9' so timers never jitter.
  - Uses Python + Pillow and Inkscape for the supplied symbolic Pinecone.

Usage:
    python3 open_fw/tools/gen_lvgl_fonts.py --out open_fw/src/ui/ui_fonts.c

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import io
import math
import subprocess
import unicodedata
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

DEFAULT_REGULAR = [
    "/usr/share/fonts/truetype/noto/NotoSans-Medium.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
]

DEFAULT_BOLD = [
    "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
]

DEFAULT_SYMBOL = [
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/noto/NotoSansSymbols2-Regular.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
]

# Contiguous Unicode ranges emitted as O(1) FORMAT0_TINY cmaps:
#   - Printable ASCII (U+0020..U+007E)
#   - Latin-1 Supplement (U+00A0..U+00FF): German (äöüÄÖÜß), French, Spanish, Italian, Portuguese, Nordic («»±·×)
#   - Latin Extended-A (U+0100..U+017F): Polish, Czech, Slovak, Hungarian, Turkish, Croatian, Baltic, Œœ
#   - Greek & Coptic (U+0386..U+03CE): Modern Greek uppercase/lowercase + tonos/dialytika
#   - Cyrillic (U+0400..U+045F): Russian, Ukrainian, Belarusian, Bulgarian, Serbian, Macedonian
CONTIGUOUS_RANGES = [
    (0x0020, 0x007E),
    (0x00A0, 0x00FF),
    (0x0100, 0x017F),
    (0x0386, 0x03CE),
    (0x0400, 0x045F),
]

# Sorted ascending by Unicode codepoint (required for LVGL sparse cmap binary search)
EXTRA_CODEPOINTS = [
    0x0218,  # Ș (Romanian S-comma)
    0x0219,  # ș
    0x021A,  # Ț (Romanian T-comma)
    0x021B,  # ț
    0x0490,  # Ґ (Ukrainian Ghe with upturn)
    0x0491,  # ґ
    0x2013,  # – en dash
    0x2014,  # — em dash
    0x2018,  # ‘ left single quote
    0x2019,  # ’ right single quote
    0x201C,  # “ left double quote
    0x201D,  # ” right double quote
    0x201E,  # „ German low double quote
    0x2026,  # … ellipsis
    0x20AC,  # € euro sign
    0x2212,  # − minus
    0x25A0,  # ■
    0x25B2,  # ▲
    0x25B6,  # ▶
    0x25BC,  # ▼
    0x25C0,  # ◀
    0x25CF,  # ●
    0x2713,  # ✓
    0xE000,  # PUA: Files tile icon
    0xE001,  # PUA: Books tile icon
    0xE002,  # PUA: Music tile icon
    0xE003,  # PUA: Setup tile icon
    0xE004,  # PUA: BT / Sync tile icon
    0xE005,  # PUA: Shuffle badge/icon
    0xE006,  # PUA: Headphones icon
    0xE007,  # PUA: Microphone icon (empty recordings list)
    0xE008,  # PUA: Zirmeto Pinecone (Settings and About)
    0xE009,  # PUA: USB disk
    0xE00A,  # PUA: equalizer
    0xE00B,  # PUA: voice
    0xE00C,  # PUA: sun
    0xE00D,  # PUA: moon
    0xE00E,  # PUA: clock
    0xE00F,  # PUA: skip
    0xE010,  # PUA: globe
    0xE011,  # PUA: output
    0xE012,  # PUA: sync
    0xE013,  # PUA: power
    0xE014,  # PUA: diagnostics
    0xE015,  # Settings microphone
    0xE016,  # Settings USB
    0xE017,  # Settings headphones
]


PUA_FIRST, PUA_LAST = 0xE000, 0xE017     # icons in ui_font_sm / ui_font_md only


def pick_font(override: str | None, candidates: list[str]) -> str:
    if override:
        if not Path(override).is_file():
            raise FileNotFoundError(f"Font not found: {override}")
        return override
    for path in candidates:
        if Path(path).is_file():
            return path
    raise FileNotFoundError(f"No suitable TTF font found in: {candidates}")


def _in_rect(x: float, y: float, rx: float, ry: float, rw: float, rh: float) -> bool:
    return rx <= x <= rx + rw and ry <= y <= ry + rh


def _in_circle(x: float, y: float, cx: float, cy: float, r: float) -> bool:
    dx = x - cx
    dy = y - cy
    return dx * dx + dy * dy <= r * r


def _in_rrect(x: float, y: float, rx: float, ry: float, rw: float, rh: float, r: float) -> bool:
    if not _in_rect(x, y, rx, ry, rw, rh):
        return False
    r = min(r, rw * 0.5, rh * 0.5)
    if r <= 0.0:
        return True
    cx = min(max(x, rx + r), rx + rw - r)
    cy = min(max(y, ry + r), ry + rh - r)
    dx = x - cx
    dy = y - cy
    return dx * dx + dy * dy <= r * r


def _dist_seg(px: float, py: float, x0: float, y0: float, x1: float, y1: float) -> float:
    vx = x1 - x0
    vy = y1 - y0
    l2 = vx * vx + vy * vy
    if l2 <= 1e-9:
        return math.hypot(px - x0, py - y0)
    t = ((px - x0) * vx + (py - y0) * vy) / l2
    t = min(1.0, max(0.0, t))
    return math.hypot(px - (x0 + t * vx), py - (y0 + t * vy))


def _in_tri(px: float, py: float, x0: float, y0: float, x1: float, y1: float, x2: float, y2: float) -> bool:
    d0 = (px - x1) * (y0 - y1) - (x0 - x1) * (py - y1)
    d1 = (px - x2) * (y1 - y2) - (x1 - x2) * (py - y2)
    d2 = (px - x0) * (y2 - y0) - (x2 - x0) * (py - y0)
    has_neg = (d0 < 0.0) or (d1 < 0.0) or (d2 < 0.0)
    has_pos = (d0 > 0.0) or (d1 > 0.0) or (d2 > 0.0)
    return not (has_neg and has_pos)


def _pua_hit(cp: int, x: float, y: float, s: float) -> bool:
    if cp == 0xE000:  # FILES: 3 list rows (dot + rounded bar)
        for ry in (0.18 * s, 0.50 * s, 0.82 * s):
            if _in_circle(x, y, 0.12 * s, ry, max(0.85, 0.09 * s)):
                return True
            bh = max(1.15, 0.14 * s)
            if _in_rrect(x, y, 0.30 * s, ry - bh * 0.5, 0.66 * s, bh, max(0.55, 0.07 * s)):
                return True
        return False

    if cp == 0xE001:  # BOOK: rounded cover minus spine groove and title slot
        if not _in_rrect(x, y, 0.12 * s, 0.04 * s, 0.76 * s, 0.92 * s, 0.10 * s):
            return False
        spine_w = max(1.05, 0.10 * s)
        if _in_rect(x, y, 0.30 * s, 0.10 * s, spine_w, 0.80 * s):
            return False
        if _in_rect(x, y, 0.45 * s, 0.22 * s, 0.31 * s, max(1.0, 0.10 * s)):
            return False
        return True

    if cp == 0xE002:  # MUSIC: beamed eighth notes
        t = max(1.2, 0.12 * s)
        bh = max(1.3, 0.16 * s)
        if _in_rect(x, y, 0.42 * s - t * 0.5, 0.08 * s, t, 0.66 * s):
            return True
        if _in_rect(x, y, 0.88 * s - t * 0.5, 0.0, t, 0.62 * s):
            return True
        if _in_rect(x, y, 0.42 * s - t * 0.5, 0.02 * s, 0.46 * s + t, bh):
            return True
        if _in_circle(x, y, 0.28 * s, 0.76 * s, 0.17 * s):
            return True
        if _in_circle(x, y, 0.74 * s, 0.64 * s, 0.17 * s):
            return True
        return False

    if cp == 0xE003:  # SETUP: 3 slider tracks with hollowed ring knobs
        knobs = ((0.18 * s, 0.68 * s), (0.50 * s, 0.30 * s), (0.82 * s, 0.52 * s))
        r_out = max(1.35, 0.145 * s)
        r_in = max(0.55, 0.068 * s)
        for ry, kx in knobs:
            dx = x - kx
            dy = y - ry
            d2 = dx * dx + dy * dy
            if d2 <= r_out * r_out:
                return d2 >= r_in * r_in
        th = max(1.05, 0.10 * s)
        for ry, _ in knobs:
            if _in_rect(x, y, 0.04 * s, ry - th * 0.5, 0.92 * s, th):
                return True
        return False

    if cp == 0xE004:  # BT: classic Bluetooth rune
        m = 0.48 * s
        hw = max(0.62, 0.055 * s)
        segs = (
            (m, 0.06 * s, m, 0.94 * s),
            (m, 0.06 * s, 0.76 * s, 0.30 * s),
            (0.76 * s, 0.30 * s, 0.22 * s, 0.72 * s),
            (m, 0.94 * s, 0.76 * s, 0.70 * s),
            (0.76 * s, 0.70 * s, 0.22 * s, 0.28 * s),
        )
        return any(_dist_seg(x, y, x0, y0, x1, y1) <= hw for x0, y0, x1, y1 in segs)

    if cp == 0xE005:  # SHUFFLE: crossed arrows with gap + arrowheads
        hw = max(0.62, 0.065 * s)
        segs = (
            (0.0, 0.74 * s, 0.26 * s, 0.74 * s),
            (0.26 * s, 0.74 * s, 0.62 * s, 0.26 * s),
            (0.62 * s, 0.26 * s, 0.80 * s, 0.26 * s),
            (0.0, 0.26 * s, 0.26 * s, 0.26 * s),
            (0.26 * s, 0.26 * s, 0.36 * s, 0.40 * s),
            (0.52 * s, 0.60 * s, 0.62 * s, 0.74 * s),
            (0.62 * s, 0.74 * s, 0.80 * s, 0.74 * s),
        )
        if any(_dist_seg(x, y, x0, y0, x1, y1) <= hw for x0, y0, x1, y1 in segs):
            return True
        if _in_tri(x, y, 0.75 * s, 0.06 * s, 0.75 * s, 0.46 * s, 1.0 * s, 0.26 * s):
            return True
        if _in_tri(x, y, 0.75 * s, 0.54 * s, 0.75 * s, 0.94 * s, 1.0 * s, 0.74 * s):
            return True
        return False

    if cp == 0xE006:  # HP: headphones arc + two rounded earcups
        cx = 0.50 * s
        cy = 0.55 * s
        r = 0.46 * s
        t = max(1.2, 0.13 * s)
        d = math.hypot(x - cx, y - cy)
        if y <= cy and (r - t) <= d <= r:
            return True
        if _in_rrect(x, y, 0.0, 0.48 * s, 0.30 * s, 0.48 * s, 0.10 * s):
            return True
        if _in_rrect(x, y, 0.70 * s, 0.48 * s, 0.30 * s, 0.48 * s, 0.10 * s):
            return True
        return False

    if cp == 0xE007:  # MIC: capsule in a U cradle on a stem and foot
        t = max(1.1, 0.10 * s)
        if _in_rrect(x, y, 0.35 * s, 0.0, 0.30 * s, 0.58 * s, 0.15 * s):
            return True
        d = math.hypot(x - 0.50 * s, y - 0.40 * s)
        if y >= 0.40 * s and (0.34 * s - t) <= d <= 0.34 * s:
            return True
        if _in_rect(x, y, 0.16 * s, 0.30 * s, t, 0.10 * s) or _in_rect(x, y, 0.84 * s - t, 0.30 * s, t, 0.10 * s):
            return True
        if _in_rect(x, y, 0.50 * s - t * 0.5, 0.72 * s, t, 0.20 * s):
            return True
        return _in_rect(x, y, 0.30 * s, 0.92 * s - t * 0.5, 0.40 * s, t)

    if cp == 0xE009:  # USB trident, with round, square and arrow ends
        u, v = x / s, y / s
        if _in_tri(u, v, 0.5, 0, 0.33, 0.25, 0.67, 0.25):
            return True
        if math.hypot(u - 0.5, v - 0.87) <= 0.13 or math.hypot(u - 0.2, v - 0.36) <= 0.11:
            return True
        if _in_rect(u, v, 0.7, 0.17, 0.21, 0.21):
            return True
        segs = ((0.5, 0.18, 0.5, 0.88), (0.2, 0.36, 0.2, 0.56), (0.2, 0.56, 0.5, 0.74),
                (0.8, 0.29, 0.8, 0.46), (0.8, 0.46, 0.5, 0.64))
        return any(_dist_seg(u, v, *seg) <= max(0.047, 0.5 / s) for seg in segs)

    # Settings pictograms share a 14-unit grid and rounded stroke ends.
    u, v = 14 * x / s, 14 * y / s
    stroke = max(0.78, 7 / s)
    dx, dy = u - 7, v - 7
    radius = math.hypot(dx, dy)
    if cp == 0xE00A:  # Sound: equalizer
        return any(_in_rrect(u, v, left, top, 2.4, 13 - top, 0.6)
                   for left, top in ((1.2, 6), (5.8, 1), (10.4, 4)))
    if cp == 0xE00B:  # Voice trigger: audio waveform
        return any(_dist_seg(u, v, cx, 7 - h, cx, 7 + h) <= stroke
                   for cx, h in ((1, 1), (4, 4), (7, 6), (10, 3), (13, 1)))
    if cp == 0xE00C:  # Brightness: sun
        angle = (math.atan2(dy, dx) + math.pi / 8) % (math.pi / 4) - math.pi / 8
        return radius <= 3.25 or _dist_seg(radius * math.cos(angle), radius * math.sin(angle),
                                           5.3, 0, 6.35, 0) <= stroke
    if cp == 0xE00D:  # Screen sleep: crescent
        return radius <= 6.4 and not _in_circle(u, v, 10.1, 4.1, 5.8)
    if cp == 0xE00E:  # Clock
        return (abs(radius - 6) <= stroke or _dist_seg(u, v, 7, 3.5, 7, 7) <= stroke
                or _dist_seg(u, v, 7, 7, 9.6, 8.6) <= stroke)
    if cp == 0xE00F:  # Skip to next track
        return _in_tri(u, v, 1.5, 1.5, 10, 7, 1.5, 12.5) or _in_rect(u, v, 11, 1.5, 2, 11)
    if cp == 0xE010:  # Language: globe with equator and meridians
        return (abs(radius - 6.25) <= 0.7 or (radius < 6.25 and
                (abs(dy) <= 0.7 or abs(math.hypot(2.4 * dx, dy) - 6) <= 1.45)))
    if cp == 0xE011:  # Audio output: speaker and sound waves
        return (_in_rect(u, v, 0, 4.6, 3.3, 4.8) or (3 <= u <= 7 and abs(dy) <= u - 0.6)
                or (u > 7 and abs(dy) <= u - 7 and
                    any(abs(math.hypot(u - 7, dy) - r) <= stroke for r in (3, 6))))
    if cp == 0xE012:  # Sync: two opposing arrows
        if v > 7:
            u, v = 14 - u, 14 - v
        return _in_tri(u, v, 9, 0, 14, 3.6, 9, 7) or _in_rect(u, v, 1, 2.6, 9, 2)
    if cp == 0xE013:  # Auto off: power
        return ((abs(math.hypot(dx, v - 7.5) - 5.6) <= 0.95 and (dy > 0 or abs(dx) > 2.6))
                or _dist_seg(u, v, 7, 1, 7, 6.5) <= 1)
    if cp == 0xE014:  # Debug: oscilloscope trace
        points = ((0.7, 8), (3.5, 8), (5.5, 1.3), (8.3, 12.7), (10.5, 6), (13.3, 6))
        return any(_dist_seg(u, v, *a, *b) <= stroke for a, b in zip(points, points[1:]))

    return False


def render_pua_glyph(cp: int, px_size: int, ascent: int, gamma: float):
    if cp == 0xE008:
        # Keep the four-arc drawing's viewBox and round caps. LVGL supplies the ink.
        svg = Path(__file__).resolve().parents[2] / "assets/zirmeto-symbolic.svg"
        size = 14 if px_size <= 11 else 16
        png = subprocess.check_output(["inkscape", str(svg), "--export-type=png", "--export-filename=-",
                                       f"--export-width={size}"])
        alpha = Image.open(io.BytesIO(png)).getchannel("A").tobytes()
        data = bytes((hi & 0xF0) | (lo >> 4) for hi, lo in zip(alpha[::2], alpha[1::2]))
        return (size, size, 0, -3, size, data)

    if px_size <= 11:
        s = 8.0 if cp == 0xE006 else 9.0
        adv = 9 if cp == 0xE006 else 10
        base_ofs_x = 0
        y_bottom_target = ascent - 1
    elif px_size <= 14:
        s = 14.0
        adv = 15
        base_ofs_x = 0
        y_bottom_target = ascent
    else:
        s = 20.0
        adv = 22
        base_ofs_x = 1
        y_bottom_target = ascent - 1

    dim = int(math.ceil(s))
    grid = [[0] * dim for _ in range(dim)]
    min_x, min_y = dim, dim
    max_x, max_y = -1, -1

    for py in range(dim):
        for px in range(dim):
            hits = 0
            for sy in range(4):
                fy = py + (sy + 0.5) * 0.25
                for sx in range(4):
                    fx = px + (sx + 0.5) * 0.25
                    if _pua_hit(cp, fx, fy, s):
                        hits += 1
            if hits > 0:
                if hits == 16:
                    q = 15
                else:
                    boosted = (hits / 16.0) ** gamma
                    q = min(15, max(1, int(round(boosted * 15.0))))
                grid[py][px] = q
                if px < min_x:
                    min_x = px
                if py < min_y:
                    min_y = py
                if px > max_x:
                    max_x = px
                if py > max_y:
                    max_y = py

    if max_x < min_x or max_y < min_y:
        return (0, 0, 0, 0, adv, b"")

    gw = max_x - min_x + 1
    gh = max_y - min_y + 1
    ofs_x = base_ofs_x + min_x
    ofs_y = y_bottom_target - (max_y + 1)

    pixels = [grid[y][x] for y in range(min_y, max_y + 1) for x in range(min_x, max_x + 1)]
    packed = bytearray()
    for i in range(0, len(pixels), 2):
        hi = pixels[i]
        lo = pixels[i + 1] if (i + 1) < len(pixels) else 0
        packed.append(((hi & 0x0F) << 4) | (lo & 0x0F))

    return (gw, gh, ofs_x, ofs_y, adv, bytes(packed))


def has_glyph(font: ImageFont.FreeTypeFont, ch: str) -> bool:
    """True when the font has its own glyph for ch (Pillow draws the .notdef box for a missing one)."""
    mask = font.getmask(ch)
    if mask.getbbox() is None:
        return True                          # a blank glyph (space, soft hyphen): .notdef is never blank here
    notdef = font.getmask("\U0010FFFF")     # a noncharacter: always .notdef
    return mask.size != notdef.size or bytes(mask) != bytes(notdef)


def render_glyph(font: ImageFont.FreeTypeFont, sym_font: ImageFont.FreeTypeFont,
                 cp: int, px_size: int, ascent: int, line_height: int,
                 digit_adv: int, gamma: float = 0.82):
    if PUA_FIRST <= cp <= PUA_LAST:
        return render_pua_glyph(cp, px_size, ascent, gamma)

    ch = chr(cp)
    if unicodedata.category(ch) == "Cn":
        return (0, 0, 0, 0, 0, b"")          # unassigned hole in a contiguous range (U+038B, U+03A2, ...)
    # Geometric shapes and dingbats come from the symbol font. Any other character comes from the text font, or
    # from the symbol font when the text font does not have it (Noto Sans has no U+2212 MINUS SIGN). A character
    # that neither font has stops the build: Pillow would silently bake the font's empty-box glyph instead.
    use_font = sym_font if cp >= 0x2500 else font
    fallback = False
    if not has_glyph(use_font, ch):
        other = font if use_font is sym_font else sym_font
        if not has_glyph(other, ch):
            raise SystemExit(f"gen_lvgl_fonts: U+{cp:04X} is in neither {font.path} nor {sym_font.path}")
        use_font = other
        fallback = True
    raw_adv = max(1, int(round(use_font.getlength(ch))))
    adv = digit_adv if ("0" <= ch <= "9") else raw_adv

    if ch == " ":
        return (0, 0, 0, 0, adv, b"")

    pad = 6
    w_canv = px_size * 2 + pad * 2
    h_canv = line_height + pad * 2
    img = Image.new("L", (w_canv, h_canv), 0)
    draw = ImageDraw.Draw(img)
    if fallback:
        # Sit the borrowed glyph on the text font's baseline (the two fonts' ascents differ).
        draw.text((pad, pad + ascent), ch, font=use_font, fill=255, anchor="ls")
    else:
        draw.text((pad, pad), ch, font=use_font, fill=255)
    bbox = img.getbbox()
    if bbox is None:
        return (0, 0, 0, 0, adv, b"")

    x0, y0, x1, y1 = bbox
    gw = x1 - x0
    gh = y1 - y0
    ofs_x = x0 - pad
    # LVGL ofs_y: distance from baseline to bottom of glyph box (upward positive)
    y_bottom = y1 - pad
    ofs_y = ascent - y_bottom

    # Pack 4-bit nibbles continuously (MSB nibble first, padded to byte at end of glyph)
    # Apply dark-background gamma boost (< 1.0) so light-on-dark stems stay crisp on TFT
    pixels = []
    for y in range(y0, y1):
        for x in range(x0, x1):
            v = img.getpixel((x, y))
            if v == 0:
                q = 0
            elif v == 255:
                q = 15
            else:
                boosted = (v / 255.0) ** gamma
                q = min(15, max(1, int(round(boosted * 15.0))))
            pixels.append(q)

    packed = bytearray()
    for i in range(0, len(pixels), 2):
        hi = pixels[i]
        lo = pixels[i + 1] if (i + 1) < len(pixels) else 0
        packed.append(((hi & 0x0F) << 4) | (lo & 0x0F))

    return (gw, gh, ofs_x, ofs_y, adv, bytes(packed))


def build_font(name: str, ttf_path: str, sym_path: str, px_size: int, gamma: float,
               include_pua: bool = True) -> str:
    font = ImageFont.truetype(ttf_path, px_size)
    sym_font = ImageFont.truetype(sym_path, max(8, px_size - 1))
    ascent, descent = font.getmetrics()
    line_height = ascent + descent
    digit_adv = max(int(round(font.getlength(str(d)))) for d in range(10))

    # Glyph ID 0 is reserved by LVGL
    bitmap = bytearray()
    dscs = [(0, 0, 0, 0, 0, 0)]  # (bitmap_index, adv_w_fp4, box_w, box_h, ofs_x, ofs_y)

    # Contiguous European + ASCII ranges (FORMAT0_TINY cmaps)
    contig_cmaps: list[tuple[int, int, int]] = []
    for r_start, r_end in CONTIGUOUS_RANGES:
        gid_start = len(dscs)
        for cp in range(r_start, r_end + 1):
            gw, gh, ox, oy, adv, data = render_glyph(
                font, sym_font, cp, px_size, ascent, line_height, digit_adv, gamma
            )
            bidx = len(bitmap)
            bitmap.extend(data)
            dscs.append((bidx, adv * 16, gw, gh, ox, oy))
        contig_cmaps.append((r_start, r_end - r_start + 1, gid_start))

    # Final sparse cmap for punctuation & UI symbols
    extra_gid_start = len(dscs)
    extra_cps = EXTRA_CODEPOINTS if include_pua else [
        cp for cp in EXTRA_CODEPOINTS if not (PUA_FIRST <= cp <= PUA_LAST)
    ]
    extra_min = extra_cps[0]
    extra_max = extra_cps[-1]
    unicode_list = [cp - extra_min for cp in extra_cps]

    # Reuse the status icons' pixels with bearings specific to 16px menu rows.
    settings_aliases = {0xE015: 0xE007, 0xE016: 0xE009, 0xE017: 0xE006}
    for cp in extra_cps:
        if cp in settings_aliases:
            source = extra_gid_start + extra_cps.index(settings_aliases[cp])
            bidx, _, gw, gh, ox, oy = dscs[source]
        else:
            gw, gh, ox, oy, adv, data = render_glyph(
                font, sym_font, cp, px_size, ascent, line_height, digit_adv, gamma
            )
            bidx = len(bitmap)
            bitmap.extend(data)
        if 0xE00A <= cp <= PUA_LAST:
            # Keep the text column aligned even when a long caption needs the small font.
            adv = 15
            ox = (adv - gw) // 2
            oy = 5 - (gh + 1) // 2
        dscs.append((bidx, adv * 16, gw, gh, ox, oy))

    lines: list[str] = []
    lines.append(f"/* {name}: {Path(ttf_path).name} {px_size}px, 4-bit AA, {len(dscs) - 1} glyphs, {len(bitmap)} B bitmap */")
    lines.append(f"static LV_ATTRIBUTE_LARGE_CONST const uint8_t {name}_bitmap[] = {{")
    for i in range(0, len(bitmap), 16):
        chunk = ", ".join(f"0x{b:02X}u" for b in bitmap[i:i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")

    lines.append(f"static const lv_font_fmt_txt_glyph_dsc_t {name}_glyph_dsc[] = {{")
    for bidx, adv_fp4, gw, gh, ox, oy in dscs:
        lines.append(
            f"    {{ .bitmap_index = {bidx}u, .adv_w = {adv_fp4}u, "
            f".box_w = {gw}u, .box_h = {gh}u, .ofs_x = {ox}, .ofs_y = {oy} }},"
        )
    lines.append("};")
    lines.append("")

    ulist_str = ", ".join(f"0x{u:04X}u" for u in unicode_list)
    lines.append(f"static const uint16_t {name}_unicode_list[] = {{ {ulist_str} }};")
    lines.append("")

    lines.append(f"static const lv_font_fmt_txt_cmap_t {name}_cmaps[] = {{")
    for r_start, r_len, gid_start in contig_cmaps:
        lines.append("    {")
        lines.append(f"        .range_start = 0x{r_start:04X}u,")
        lines.append(f"        .range_length = {r_len}u,")
        lines.append(f"        .glyph_id_start = {gid_start}u,")
        lines.append("        .unicode_list = NULL,")
        lines.append("        .glyph_id_ofs_list = NULL,")
        lines.append("        .list_length = 0u,")
        lines.append("        .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY,")
        lines.append("    },")
    lines.append("    {")
    lines.append(f"        .range_start = 0x{extra_min:04X}u,")
    lines.append(f"        .range_length = {extra_max - extra_min + 1}u,")
    lines.append(f"        .glyph_id_start = {extra_gid_start}u,")
    lines.append(f"        .unicode_list = {name}_unicode_list,")
    lines.append("        .glyph_id_ofs_list = NULL,")
    lines.append(f"        .list_length = {len(unicode_list)}u,")
    lines.append("        .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY,")
    lines.append("    },")
    lines.append("};")
    lines.append("")

    cmap_count = len(contig_cmaps) + 1
    lines.append(f"static const lv_font_fmt_txt_dsc_t {name}_dsc = {{")
    lines.append(f"    .glyph_bitmap = {name}_bitmap,")
    lines.append(f"    .glyph_dsc = {name}_glyph_dsc,")
    lines.append(f"    .cmaps = {name}_cmaps,")
    lines.append("    .kern_dsc = NULL,")
    lines.append("    .kern_scale = 0u,")
    lines.append(f"    .cmap_num = {cmap_count}u,")
    lines.append("    .bpp = 4u,")
    lines.append("    .kern_classes = 0u,")
    lines.append("    .bitmap_format = 0u,")
    lines.append("};")
    lines.append("")

    lines.append(f"const lv_font_t {name} = {{")
    lines.append("    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,")
    lines.append("    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,")
    lines.append(f"    .line_height = {line_height},")
    lines.append(f"    .base_line = {descent},")
    lines.append("    .subpx = LV_FONT_SUBPX_NONE,")
    lines.append("    .underline_position = -1,")
    lines.append("    .underline_thickness = 1,")
    lines.append(f"    .dsc = &{name}_dsc,")
    lines.append("};")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate LVGL v9 4-bit AA C font tables")
    ap.add_argument("--out", default="open_fw/src/ui/ui_fonts.c", help="Output C file path")
    ap.add_argument("--regular", default=None, help="Regular TTF font path")
    ap.add_argument("--bold", default=None, help="Bold TTF font path")
    ap.add_argument("--symbol", default=None, help="Symbol TTF font path")
    args = ap.parse_args()

    reg = pick_font(args.regular, DEFAULT_REGULAR)
    bold = pick_font(args.bold, DEFAULT_BOLD)
    sym = pick_font(args.symbol, DEFAULT_SYMBOL)

    parts = [
        "/*",
        " * Generated 4-bit (16-level) anti-aliased LVGL v9 Noto Sans fonts.",
        " * Do not edit manually; regenerate with: python3 open_fw/tools/gen_lvgl_fonts.py",
        " *",
        " * SPDX-License-Identifier: MIT",
        " */",
        '#include "lvgl.h"',
        "",
        build_font("ui_font_sm", reg, sym, 11, gamma=0.78),
        build_font("ui_font_md", reg, sym, 14, gamma=0.82),
        build_font("ui_font_lg", bold, sym, 22, gamma=0.88, include_pua=False),
    ]

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(parts), encoding="utf-8")
    print(f"Wrote {out_path} ({out_path.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
