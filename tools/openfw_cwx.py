"""Write CWX1 transcript sidecars compatible with open_fw/src/cwx.c.

Importers choose words, speakers and timings. This module owns the binary
layout and its 1 Hz seek index; it never sorts the supplied words.

SPDX-License-Identifier: MIT
"""

import re
import struct
from typing import Sequence, Tuple

CWX_MAGIC = b"CWX1"
CWX_VERSION = 1
CWX_MAX_SPEAKERS = 16
CWX_MAX_TITLE_BYTES = 31
CWX_MAX_LABEL_BYTES = 19
CWX_MAX_WORD_BYTES = 47
CWX_FLAG_TURN_START = 0x01
CWX_FLAG_LOW_CONF = 0x02

# Zirmeto dark speaker slots, in order. Explicit recording colours take precedence.
UNNAMED_SPEAKER_RGB = (184, 179, 171)
DEFAULT_SPEAKER_PALETTE_RGB: Tuple[Tuple[int, int, int], ...] = (
    (103, 156, 255), (233, 108, 173), (9, 180, 187),
    (235, 124, 51), (176, 130, 247), (127, 163, 194),
)

_TYPO_TRANSLATION = str.maketrans({
    "\u2018": "'",
    "\u2019": "'",
    "\u201a": "'",
    "\u201c": '"',
    "\u201d": '"',
    "\u201e": '"',
    "\u2013": "-",
    "\u2014": "-",
    "\u2212": "-",
    "\u2026": "...",
    "\u00a0": " ",
})

_HEADER = struct.Struct("<4sHHIIIIII32s")
_SPEAKER = struct.Struct("<HBB20s")
_SEEK = struct.Struct("<II")
_WORD = struct.Struct("<IIBBB")


def normalize_punctuation(text: str) -> str:
    return text.translate(_TYPO_TRANSLATION)


def sanitize_display_text(text: str, max_bytes: int) -> bytes:
    """Normalize punctuation for clean 6x8 LCD display and clamp UTF-8 byte length."""
    norm = normalize_punctuation(text)
    norm = re.sub(r"[\x00-\x1F\x7F]+", " ", norm).strip()
    raw = norm.encode("utf-8")
    if len(raw) <= max_bytes:
        return raw
    # Back off to avoid splitting a multi-byte UTF-8 character.
    cut = max(0, max_bytes)
    while cut > 0 and (raw[cut] & 0xC0) == 0x80:
        cut -= 1
    return raw[:cut]


def rgb565(r: int, g: int, b: int) -> int:
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3)


class CwxWriter:
    """Accumulate packed words and the offsets needed for seeking in file order."""

    def __init__(self) -> None:
        self._data = bytearray()
        self._offsets: list[int] = []
        self._ends: list[int] = []
        self._max_end_ms = 0

    def add_word(self, start_ms: int, end_ms: int, speaker: int, flags: int, text: bytes) -> None:
        self._offsets.append(len(self._data))
        self._ends.append(end_ms)
        self._data.extend(_WORD.pack(start_ms, end_ms, speaker, flags, len(text)))
        self._data.extend(text)
        self._max_end_ms = max(self._max_end_ms, end_ms)

    def to_bytes(self, title: bytes, speakers: Sequence[Tuple[int, bytes]], duration_ms: int) -> bytes:
        duration_ms = max(duration_ms, self._max_end_ms)
        seek_count = duration_ms // 1000 + 1
        seek_off = _HEADER.size + len(speakers) * _SPEAKER.size
        words_off = seek_off + seek_count * _SEEK.size
        word_count = len(self._offsets)
        out = bytearray(_HEADER.pack(
            CWX_MAGIC, CWX_VERSION, len(speakers), duration_ms, word_count,
            _HEADER.size, seek_off, seek_count, words_off, title,
        ))
        for color, label in speakers:
            out.extend(_SPEAKER.pack(color, 0, 0, label))

        # First word not yet finished. A word ending exactly on the second
        # remains seekable there; a seek past all words points to EOF.
        index = 0
        for second in range(seek_count):
            while index < word_count and self._ends[index] < second * 1000:
                index += 1
            offset = self._offsets[index] if index < word_count else len(self._data)
            out.extend(_SEEK.pack(offset, index))
        out.extend(self._data)
        return bytes(out)
