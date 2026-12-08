#!/usr/bin/env python3
"""Convert audiobooks (.m4b / audio folders) and music albums for Cassini OpenFW.

Converts `.m4b` chaptered audiobooks or folders of `.mp3`, `.flac`, `.m4a`,
`.m4b`, `.opus`, `.ogg`, `.wav` files (with optional `.lrc`, `.srt`, or `.vtt`
timed-text sidecars) into SL6801 OpenFW layout-compliant Microsoft IMA-ADPCM
`.wav` (default), 16-bit PCM `.wav` (`--pcm`), or MPEG Layer III `.mp3`
(`--mp3`) files and optional `CWX1` `.cwx` sidecars under:

  - `<dest>/audiobooks/<Author>/<Book>/<NN> <Chapter>.<wav|mp3>` (default 16 kHz mono)
  - `<dest>/music/<Artist>/<Album>/<NN> <Track>.<wav|mp3>` (default 32 kHz stereo WAV / 44.1 kHz stereo MP3)

Cleanroom MIT implementation compatible with `open_fw/src/wav.c`,
`open_fw/src/mp3.c`, `open_fw/src/cwx.c`, `open_fw/src/audio_dac.c`, and
`open_fw/src/exfat.c`.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import array
import contextlib
from dataclasses import dataclass
try:
    import fcntl
except ImportError:  # pragma: no cover
    fcntl = None  # type: ignore[assignment]
try:
    import msvcrt
except ImportError:  # pragma: no cover
    msvcrt = None  # type: ignore[assignment]
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any, Dict, Iterable, Iterator, List, Optional, Sequence, Tuple

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import sd_provision  # noqa: E402


# Exact sample rates accepted by open_fw/src/audio_dac.c (dac_rate_code)
VALID_DAC_RATES: Tuple[int, ...] = (
    8000,
    11025,
    12000,
    16000,
    22050,
    24000,
    32000,
    44100,
    48000,
    88200,
    96000,
    176400,
    192000,
)

# MPEG-1 / MPEG-2 / MPEG-2.5 Layer III sample rates (all in VALID_DAC_RATES)
VALID_MP3_RATES: Tuple[int, ...] = (
    8000,
    11025,
    12000,
    16000,
    22050,
    24000,
    32000,
    44100,
    48000,
)
VALID_MP3_KBPS_MPEG1: Tuple[int, ...] = (
    32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320,
)
VALID_MP3_KBPS_MPEG2: Tuple[int, ...] = (
    8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160,
)

AUDIO_EXTS = {".mp3", ".flac", ".m4a", ".m4b", ".opus", ".ogg", ".wav"}
SUBTITLE_EXTS = (".lrc", ".srt", ".vtt")

# Firmware limits (openfw_fs.h / openfw_ui.h / openfw_cwx.h / AGENTS.md)
EXFAT_MAX_NAME_BYTES = 63
OPENFW_MAX_DIR_BYTES = 159  # max SD-relative path bytes (e.g. /audiobooks/Author/Book/File.wav)
MAX_WAV_FILE_BYTES = 0x7FFFFFFF  # < 2 GiB (REC_MAX_PCM_BYTES / AGENTS.md)

CWX_MAGIC = b"CWX1"
CWX_VERSION = 1
CWX_MAX_TITLE_BYTES = 31
CWX_MAX_LABEL_BYTES = 19
CWX_MAX_WORD_BYTES = 47
CWX_FLAG_TURN_START = 0x01

IMA_MONO_BLOCK_ALIGN = 256
IMA_STEREO_BLOCK_ALIGN = 512
IMA_SAMPLES_PER_BLOCK = 505

# Microsoft WAVE_FORMAT_EXTENSIBLE (0xFFFE) SubFormat GUIDs (used by ffmpeg at >48 kHz)
_WAVE_EXTENSIBLE_GUID_TAIL = b"\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"
_WAVE_SUBFORMAT_PCM = b"\x01\x00\x00\x00" + _WAVE_EXTENSIBLE_GUID_TAIL
_WAVE_SUBFORMAT_IMA_ADPCM = b"\x11\x00\x00\x00" + _WAVE_EXTENSIBLE_GUID_TAIL

IMA_STEP_TABLE: Tuple[int, ...] = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
)

IMA_INDEX_TABLE: Tuple[int, ...] = (
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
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


@dataclass
class TimedWord:
    start_ms: int
    end_ms: int
    text: str
    turn_start: bool


@dataclass
class TimedCue:
    start_ms: int
    end_ms: int
    text: str
    words: Optional[List[TimedWord]] = None


@dataclass
class SourceItem:
    source_path: Path
    index: int
    title: str
    person: str
    work: str
    disc: int = 0
    start_sec: Optional[float] = None
    end_sec: Optional[float] = None
    duration_ms: int = 0
    subtitle_path: Optional[Path] = None
    subtitle_slice: Optional[Tuple[int, int]] = None  # (ch_start_ms, ch_end_ms)


def natural_sort_key(text: str) -> Tuple[Any, ...]:
    parts = re.split(r"(\d+)", text)
    key: List[Any] = []
    for part in parts:
        if not part:
            continue
        if part.isdigit():
            key.append((0, int(part), len(part)))
        else:
            key.append((1, part.casefold(), 0))
    return tuple(key)


def utf8_len(text: str) -> int:
    return len(text.encode("utf-8"))


def truncate_utf8(text: str, max_bytes: int, strip_trailing_dots: bool = True) -> str:
    """Truncate text cleanly on UTF-8 codepoint boundaries to <= max_bytes."""
    if max_bytes <= 0:
        return ""
    raw = text.encode("utf-8")
    if len(raw) <= max_bytes:
        out = text
    else:
        cut = max_bytes
        while cut > 0 and (raw[cut] & 0xC0) == 0x80:
            cut -= 1
        out = raw[:cut].decode("utf-8", errors="strict")
    if strip_trailing_dots:
        out = out.rstrip(" .")
    return out


def sanitize_display_bytes(text: str, max_bytes: int) -> bytes:
    norm = text.translate(_TYPO_TRANSLATION)
    norm = re.sub(r"[\x00-\x1F\x7F]+", " ", norm).strip()
    return truncate_utf8(norm, max_bytes, strip_trailing_dots=False).encode("utf-8")


def _exfat_ci_key(text: str) -> str:
    """ASCII-only case-fold matching OpenFW exfat.c 1:1 path/filename lookup."""
    return "".join((chr(ord(c) + 32) if "A" <= c <= "Z" else c) for c in text)


def sanitize_exfat_component(text: str, fallback: str = "Untitled") -> str:
    """Sanitize a single path component for OpenFW exFAT (BMP UTF-8, no forbidden chars)."""
    s = text.translate(_TYPO_TRANSLATION)
    cleaned_chars: List[str] = []
    for ch in s:
        cp = ord(ch)
        if cp < 0x20 or cp == 0x7F or cp > 0xFFFF:
            continue
        if ch in '/\\*?"<>|':
            cleaned_chars.append("_")
        elif ch == ":":
            cleaned_chars.append("-")
        else:
            cleaned_chars.append(ch)
    cleaned = "".join(cleaned_chars)
    cleaned = re.sub(r"\s+", " ", cleaned).strip()
    cleaned = cleaned.lstrip(".").rstrip(" .")
    if cleaned in ("", ".", ".."):
        return fallback
    return cleaned


def _strip_leading_track_num(stem: str) -> str:
    """Strip leading '01 - ' / '01. ' / '01 ' only if a non-empty non-bare-digit remainder exists."""
    m = re.match(r"^\s*\d{1,4}(?:\s*[-.)]+\s*|\s+)(.+?)\s*$", stem)
    if not m:
        return stem.strip()
    rest = m.group(1).strip()
    if not rest:
        return stem.strip()
    return rest


def _truncate_component_stable(cleaned: str, max_bytes: int, fallback: str, raw: Optional[str] = None) -> str:
    """Clamp/disambiguate a directory component deterministically to <= max_bytes."""
    need_hash = utf8_len(cleaned) > max_bytes
    if not need_hash and raw is not None:
        raw_norm = raw.strip()
        if raw_norm and raw_norm != cleaned:
            need_hash = True
    if not need_hash:
        # Also hash non-ASCII cased characters or literal _<8..16 hex> suffixes so two spellings distinct
        # on ASCII-only OpenFW stay distinct under host exFAT Up-Case tables and never collide with generated hashes.
        if re.search(r"_[0-9a-fA-F]{8,16}$", cleaned) or any(
            ord(c) > 127 and (c.lower() != c or c.upper() != c) for c in cleaned
        ):
            need_hash = True
    if not need_hash:
        return truncate_utf8(cleaned or sanitize_exfat_component(fallback), max_bytes)
    hash_src = _exfat_ci_key((raw.strip() if raw is not None and raw.strip() else None) or cleaned)
    if max_bytes < 3:
        return truncate_utf8(cleaned, max_bytes) or truncate_utf8(sanitize_exfat_component(fallback), max_bytes)
    full_digest = hashlib.sha1(hash_src.encode("utf-8")).hexdigest()
    hex_len = min(16, max(1, min(max_bytes - 2, max(8, max_bytes // 2))))
    sfx = f"_{full_digest[:hex_len]}"
    budget = max(1, max_bytes - utf8_len(sfx))
    prefix = truncate_utf8(cleaned, budget)
    if not prefix and cleaned:
        first_bytes = utf8_len(cleaned[0])
        avail_hex = max_bytes - first_bytes - 1
        if avail_hex >= 1:
            hex_len = min(hex_len, avail_hex)
            sfx = f"_{full_digest[:hex_len]}"
            budget = max_bytes - utf8_len(sfx)
            prefix = truncate_utf8(cleaned, budget)
    if prefix:
        return f"{prefix}{sfx}"
    return full_digest[:max_bytes]


def build_safe_output_paths(
    lib_root: str,
    person: str,
    work: str,
    items: Sequence[Tuple[int, str]],
    flat: bool = False,
    ext: str = ".wav",
) -> Tuple[str, str, List[str]]:
    """Plan exFAT-safe, <=63 B filename and <=159 B SD-relative path outputs with collision dedup.

    Returns `(safe_person, safe_work, filenames)` where each `filename` ends with `ext` (`.wav`, `.mp3`, `.m4a`, or `.m4b`,
    `<= 63` UTF-8 B) and `/{lib_root}/[person/]{work}/{filename}` is `<= 159` UTF-8 B.
    """
    assert lib_root in ("audiobooks", "music")
    assert ext in (".wav", ".mp3", ".m4a", ".m4b")
    max_idx = max([idx for idx, _ in items] + [len(items), 1])
    pad_w = max(2, len(str(max_idx)))

    default_person = "Unknown Author" if lib_root == "audiobooks" else "Unknown Artist"
    default_work = "Unknown Book" if lib_root == "audiobooks" else "Unknown Album"
    item_word = "Chapter" if lib_root == "audiobooks" else "Track"

    p_san = sanitize_exfat_component(person, fallback=default_person)
    w_san = sanitize_exfat_component(work, fallback=default_work)

    # First clamp person & work to <= 63 UTF-8 bytes each (exfat_entry_t.name[64]).
    p_clean = _truncate_component_stable(p_san, EXFAT_MAX_NAME_BYTES, default_person, raw=person)
    w_clean = _truncate_component_stable(w_san, EXFAT_MAX_NAME_BYTES, default_work, raw=work)

    # Reserve worst-case 63 B for filename so /{lib_root}/[person/]{work}/{63B} <= 159 B.
    prefix_dir = f"/{lib_root}/"
    if flat:
        dir_budget = min(
            EXFAT_MAX_NAME_BYTES,
            OPENFW_MAX_DIR_BYTES - utf8_len(prefix_dir) - 1 - EXFAT_MAX_NAME_BYTES,
        )
        w_clean = _truncate_component_stable(w_san, max(8, dir_budget), "Book", raw=work)
    else:
        # 2 slashes: between person/work and work/file
        dir_budget = OPENFW_MAX_DIR_BYTES - utf8_len(prefix_dir) - 2 - EXFAT_MAX_NAME_BYTES
        if utf8_len(p_clean) + utf8_len(w_clean) > dir_budget:
            half = dir_budget // 2
            p_len = utf8_len(p_clean)
            w_len = utf8_len(w_clean)
            if p_len <= half:
                w_cap = dir_budget - p_len
                p_cap = p_len
            elif w_len <= half:
                p_cap = dir_budget - w_len
                w_cap = w_len
            else:
                p_cap = half
                w_cap = dir_budget - half
            p_clean = _truncate_component_stable(p_san, max(8, p_cap), "Unknown", raw=person)
            w_clean = _truncate_component_stable(w_san, max(8, w_cap), "Unknown", raw=work)

    rel_dir = f"/{lib_root}/{w_clean}" if flat else f"/{lib_root}/{p_clean}/{w_clean}"
    max_fname_bytes = min(EXFAT_MAX_NAME_BYTES, OPENFW_MAX_DIR_BYTES - utf8_len(rel_dir) - 1)
    max_stem_bytes = max_fname_bytes - 4  # ".wav" / ".cwx"
    if max_stem_bytes < 8:
        raise ValueError(f"Directory path too long to fit filenames within {OPENFW_MAX_DIR_BYTES} B: {rel_dir}")

    seen_ci: set[str] = set()
    filenames: List[str] = []
    for idx, raw_title in items:
        pad = f"{idx:0{pad_w}d}"
        t_clean = sanitize_exfat_component(raw_title, fallback=f"{item_word} {pad}")
        lead = f"{pad} "
        avail = max_stem_bytes - utf8_len(lead)
        if avail >= 1:
            t_trunc = truncate_utf8(t_clean, avail)
            stem = f"{lead}{t_trunc}" if t_trunc else pad
        else:
            stem = truncate_utf8(pad, max_stem_bytes) or str(idx)

        cand = f"{stem}{ext}"
        if cand.casefold() in seen_ci:
            suffix_idx = 2
            while True:
                sfx = f"_{suffix_idx}"
                base_avail = max_stem_bytes - utf8_len(sfx)
                base_stem = truncate_utf8(stem, base_avail) or pad[:max(1, base_avail)]
                cand = f"{base_stem}{sfx}{ext}"
                if cand.casefold() not in seen_ci:
                    break
                suffix_idx += 1

        seen_ci.add(cand.casefold())
        rel_full = f"{rel_dir}/{cand}"
        assert utf8_len(cand) <= EXFAT_MAX_NAME_BYTES
        assert utf8_len(rel_full) <= OPENFW_MAX_DIR_BYTES
        filenames.append(cand)

    return p_clean, w_clean, filenames


# ---------------------------------------------------------------------------
# Timed Text Parsers (.lrc, .srt, .vtt) & CWX1 Builder (Cleanroom MIT)
# ---------------------------------------------------------------------------

def _parse_ts_ms(ts_str: str) -> int:
    s = ts_str.strip().replace(",", ".")
    parts = s.split(":")
    if len(parts) == 2:
        hh = 0
        mm = int(parts[0])
        sec_f = float(parts[1])
    elif len(parts) == 3:
        hh = int(parts[0])
        mm = int(parts[1])
        sec_f = float(parts[2])
    else:
        raise ValueError(f"Invalid timestamp: {ts_str!r}")
    return max(0, int(round((hh * 3600 + mm * 60 + sec_f) * 1000.0)))


def _strip_subtitle_markup(text: str) -> str:
    text = re.sub(r"<[^>]+>", " ", text)
    text = re.sub(r"\{[^}]+\}", " ", text)
    return re.sub(r"\s+", " ", text).strip()


def parse_lrc(text: str, duration_ms: Optional[int] = None) -> List[TimedCue]:
    """Parse standard and enhanced (<mm:ss.xx>) LRC lyrics/transcripts."""
    text = text.lstrip("\ufeff")
    offset_ms = 0
    raw_entries: List[Tuple[int, str, int]] = []
    ts_pat = re.compile(r"\[(\d{1,3}:\d{2}(?:[.:]\d{1,3})?)\]")
    meta_pat = re.compile(r"^\[([a-zA-Z]+):(.*)\]$")

    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        matches = list(ts_pat.finditer(s))
        if not matches:
            mm = meta_pat.match(s)
            if mm and mm.group(1).lower() == "offset":
                try:
                    offset_ms = int(mm.group(2).strip())
                except ValueError:
                    pass
            continue
        lyric_body = s[matches[-1].end():].strip()
        if not lyric_body:
            continue
        for m in matches:
            ts_norm = m.group(1)
            # Handle [mm:ss:xx] variant where third component is centiseconds
            if ts_norm.count(":") == 2:
                a, b, c = ts_norm.split(":")
                ts_norm = f"{a}:{b}.{c}"
            t_ms = max(0, _parse_ts_ms(ts_norm) + offset_ms)
            raw_entries.append((t_ms, lyric_body, offset_ms))

    raw_entries.sort(key=lambda x: x[0])
    cues: List[TimedCue] = []
    enh_pat = re.compile(r"<(\d{1,3}:\d{2}(?:[.:]\d{1,3})?)>")
    prev_word_end = 0

    for i, (start_ms, body, line_offset_ms) in enumerate(raw_entries):
        if duration_ms is not None and duration_ms > 0 and start_ms >= duration_ms:
            continue
        if i + 1 < len(raw_entries):
            next_ms = raw_entries[i + 1][0]
            end_ms = max(start_ms, min(next_ms, start_ms + 10000))
        else:
            fallback_end = start_ms + 6000
            end_ms = min(duration_ms, fallback_end) if (duration_ms and duration_ms > start_ms) else fallback_end
        if duration_ms is not None and duration_ms > 0:
            end_ms = min(end_ms, duration_ms)
        end_ms = max(start_ms, end_ms)

        enh_matches = list(enh_pat.finditer(body))
        if enh_matches:
            # Parse enhanced word-level <mm:ss.xx> tags (preserving any leading text before the first tag)
            words: List[TimedWord] = []
            prev_end = max(start_ms, prev_word_end)
            lead_text = _strip_subtitle_markup(body[:enh_matches[0].start()])
            if lead_text:
                lead_start = prev_end
                if duration_ms is not None and duration_ms > 0 and lead_start >= duration_ms:
                    lead_tokens = []
                else:
                    lead_tokens = lead_text.split()
                if lead_tokens:
                    first_ts = enh_matches[0].group(1)
                    if first_ts.count(":") == 2:
                        a, b, c = first_ts.split(":")
                        first_ts = f"{a}:{b}.{c}"
                    first_w_start = max(lead_start, _parse_ts_ms(first_ts) + line_offset_ms)
                    if duration_ms is not None and duration_ms > 0:
                        first_w_start = min(first_w_start, duration_ms)
                    lead_span = max(0, first_w_start - lead_start)
                    lead_chars = sum(max(1, len(t)) for t in lead_tokens)
                    acc = 0
                    for ti, tok in enumerate(lead_tokens):
                        t_len = max(1, len(tok))
                        ws = lead_start + (lead_span * acc) // lead_chars
                        acc += t_len
                        we = lead_start + (lead_span * acc) // lead_chars if ti + 1 < len(lead_tokens) else first_w_start
                        we = max(ws, we)
                        words.append(TimedWord(ws, we, tok, turn_start=(ti == 0)))
                    if words:
                        prev_end = words[-1].end_ms
            for wi, em in enumerate(enh_matches):
                ts_norm = em.group(1)
                if ts_norm.count(":") == 2:
                    a, b, c = ts_norm.split(":")
                    ts_norm = f"{a}:{b}.{c}"
                w_start = max(start_ms, prev_end, _parse_ts_ms(ts_norm) + line_offset_ms)
                if duration_ms is not None and duration_ms > 0 and w_start >= duration_ms:
                    continue
                seg_end = enh_matches[wi + 1].start() if wi + 1 < len(enh_matches) else len(body)
                w_text = _strip_subtitle_markup(body[em.end():seg_end])
                if not w_text:
                    continue
                if wi + 1 < len(enh_matches):
                    nt = enh_matches[wi + 1].group(1)
                    if nt.count(":") == 2:
                        a, b, c = nt.split(":")
                        nt = f"{a}:{b}.{c}"
                    w_end = max(w_start, _parse_ts_ms(nt) + line_offset_ms)
                else:
                    w_end = max(w_start + 200, end_ms)
                if duration_ms is not None and duration_ms > 0:
                    w_end = max(w_start, min(duration_ms, w_end))
                seg_tokens = w_text.split()
                seg_span = max(0, w_end - w_start)
                seg_chars = sum(max(1, len(t)) for t in seg_tokens)
                seg_acc = 0
                for tok_idx, tok in enumerate(seg_tokens):
                    t_len = max(1, len(tok))
                    ws = w_start + (seg_span * seg_acc) // seg_chars
                    seg_acc += t_len
                    we = w_start + (seg_span * seg_acc) // seg_chars if tok_idx + 1 < len(seg_tokens) else w_end
                    we = max(ws, we)
                    words.append(TimedWord(ws, we, tok, turn_start=(len(words) == 0 and tok_idx == 0)))
                if words:
                    prev_end = words[-1].end_ms
            clean_line = _strip_subtitle_markup(enh_pat.sub(" ", body))
            if clean_line and words:
                cue_start_ms = max(start_ms, words[0].start_ms) if words[0].start_ms > start_ms else start_ms
                cue_end_ms = max([end_ms] + [w.end_ms for w in words])
                if duration_ms is not None and duration_ms > 0:
                    cue_end_ms = max(cue_start_ms, min(duration_ms, cue_end_ms))
                cue_text = " ".join(w.text for w in words)
                cues.append(TimedCue(cue_start_ms, cue_end_ms, cue_text, words=words))
                prev_word_end = max(prev_word_end, words[-1].end_ms)
        else:
            clean_line = _strip_subtitle_markup(body)
            if clean_line:
                c_start = max(start_ms, prev_word_end)
                if duration_ms is not None and duration_ms > 0 and c_start >= duration_ms:
                    continue
                c_end = max(c_start, end_ms)
                cues.append(TimedCue(c_start, c_end, clean_line))
                prev_word_end = max(prev_word_end, c_end)
    return cues


def parse_srt(text: str) -> List[TimedCue]:
    """Parse SubRip (.srt) subtitle blocks into TimedCue list."""
    cues: List[TimedCue] = []
    norm = text.lstrip("\ufeff").replace("\r\n", "\n").replace("\r", "\n")
    ts_re = re.compile(
        r"(\d{1,2}:\d{2}:\d{2}[,.]\d{1,3}|\d{1,2}:\d{2}[,.]\d{1,3})"
        r"\s*-->\s*"
        r"(\d{1,2}:\d{2}:\d{2}[,.]\d{1,3}|\d{1,2}:\d{2}[,.]\d{1,3})"
    )
    for block in re.split(r"\n{2,}", norm.strip()):
        lines = [ln.strip() for ln in block.split("\n") if ln.strip()]
        if not lines:
            continue
        ts_idx = -1
        m = None
        for idx, ln in enumerate(lines[:2]):
            m = ts_re.search(ln)
            if m:
                ts_idx = idx
                break
        if ts_idx < 0 or m is None:
            continue
        start_ms = _parse_ts_ms(m.group(1))
        end_ms = max(start_ms, _parse_ts_ms(m.group(2)))
        body = _strip_subtitle_markup(" ".join(lines[ts_idx + 1:]))
        if body:
            cues.append(TimedCue(start_ms, end_ms, body))
    return cues


def parse_vtt(text: str) -> List[TimedCue]:
    """Parse WebVTT (.vtt) cues into TimedCue list."""
    cues: List[TimedCue] = []
    norm = text.lstrip("\ufeff").replace("\r\n", "\n").replace("\r", "\n")
    ts_re = re.compile(
        r"((?:\d{1,2}:)?\d{2}:\d{2}\.\d{3})"
        r"\s*-->\s*"
        r"((?:\d{1,2}:)?\d{2}:\d{2}\.\d{3})"
    )
    for block in re.split(r"\n{2,}", norm.strip()):
        lines = [ln.strip() for ln in block.split("\n") if ln.strip()]
        if not lines:
            continue
        first_u = lines[0].upper()
        if first_u.startswith("WEBVTT") or first_u.startswith("NOTE") or first_u.startswith("STYLE") or first_u.startswith("REGION"):
            continue
        ts_idx = -1
        m = None
        for idx, ln in enumerate(lines[:2]):
            m = ts_re.search(ln)
            if m:
                ts_idx = idx
                break
        if ts_idx < 0 or m is None:
            continue
        start_ms = _parse_ts_ms(m.group(1))
        end_ms = max(start_ms, _parse_ts_ms(m.group(2)))
        body = _strip_subtitle_markup(" ".join(lines[ts_idx + 1:]))
        if body:
            cues.append(TimedCue(start_ms, end_ms, body))
    return cues


def load_timed_cues(path: Path, duration_ms: Optional[int] = None) -> List[TimedCue]:
    raw = path.read_text(encoding="utf-8", errors="replace")
    ext = path.suffix.lower()
    if ext == ".lrc":
        return parse_lrc(raw, duration_ms=duration_ms)
    if ext == ".srt":
        return parse_srt(raw)
    if ext == ".vtt":
        return parse_vtt(raw)
    raise ValueError(f"Unsupported subtitle/lyrics extension: {path.suffix}")


def slice_cues_for_chapter(cues: Sequence[TimedCue], ch_start_ms: int, ch_end_ms: int) -> List[TimedCue]:
    """Slice cues overlapping [ch_start_ms, ch_end_ms) and shift relative to chapter start."""
    if ch_end_ms <= ch_start_ms:
        return []
    out: List[TimedCue] = []
    ch_dur = ch_end_ms - ch_start_ms
    for cue in cues:
        if cue.words:
            cue_overlaps = cue.end_ms >= ch_start_ms and cue.start_ms < ch_end_ms
        else:
            cue_overlaps = (
                (cue.end_ms > ch_start_ms and cue.start_ms < ch_end_ms)
                or (cue.start_ms == cue.end_ms and ch_start_ms <= cue.start_ms < ch_end_ms)
            )
        if not cue_overlaps:
            continue
        ns = max(0, cue.start_ms - ch_start_ms)
        ne = min(ch_dur, max(ns, cue.end_ms - ch_start_ms)) if ch_dur > 0 else max(ns, cue.end_ms - ch_start_ms)
        words = None
        cue_text = cue.text
        if cue.words:
            words = []
            for w in cue.words:
                w_overlaps = (
                    (w.end_ms > ch_start_ms and w.start_ms < ch_end_ms)
                    or (w.start_ms == w.end_ms and ch_start_ms <= w.start_ms < ch_end_ms)
                )
                if w_overlaps:
                    ws = max(0, w.start_ms - ch_start_ms)
                    we = min(ch_dur, max(ws, w.end_ms - ch_start_ms)) if ch_dur > 0 else max(ws, w.end_ms - ch_start_ms)
                    words.append(TimedWord(start_ms=ws, end_ms=we, text=w.text, turn_start=w.turn_start))
            if not words:
                continue
            words[0].turn_start = True
            ns = max(0, min(ch_dur, words[0].start_ms)) if ch_dur > 0 else words[0].start_ms
            ne = max(ns, min(ch_dur, words[-1].end_ms)) if ch_dur > 0 else max(ns, words[-1].end_ms)
            cue_text = " ".join(w.text for w in words)
        out.append(TimedCue(ns, ne, cue_text, words=words))
    return out


def _split_word_utf8(word: str, max_bytes: int = CWX_MAX_WORD_BYTES) -> List[str]:
    norm = word.translate(_TYPO_TRANSLATION)
    norm = re.sub(r"[\x00-\x1F\x7F]+", "", norm).strip()
    if not norm:
        return []
    if len(norm.encode("utf-8")) <= max_bytes:
        return [norm]
    chunks: List[str] = []
    rem = norm
    while rem:
        part = truncate_utf8(rem, max_bytes, strip_trailing_dots=False)
        if not part:
            break
        chunks.append(part)
        rem = rem[len(part):]
    return chunks


def cues_to_cwx_bytes(
    cues: Sequence[TimedCue],
    title: str,
    speaker_label: str = "Text",
    duration_ms: int = 0,
) -> bytes:
    """Serialize TimedCue list into a firmware-compliant CWX1 binary sidecar."""
    words: List[TimedWord] = []
    for cue in cues:
        if cue.words:
            cue_words: List[TimedWord] = []
            for w in cue.words:
                pieces = _split_word_utf8(w.text)
                if len(pieces) <= 1:
                    for piece in pieces:
                        cue_words.append(TimedWord(w.start_ms, max(w.start_ms, w.end_ms), piece, turn_start=False))
                else:
                    w_end = max(w.start_ms, w.end_ms)
                    w_span = w_end - w.start_ms
                    w_chars = sum(max(1, len(p)) for p in pieces)
                    w_acc = 0
                    for pi, piece in enumerate(pieces):
                        p_len = max(1, len(piece))
                        ps = w.start_ms + (w_span * w_acc) // w_chars
                        w_acc += p_len
                        pe = w.start_ms + (w_span * w_acc) // w_chars if pi + 1 < len(pieces) else w_end
                        pe = max(ps, pe)
                        cue_words.append(TimedWord(ps, pe, piece, turn_start=False))
            if cue_words:
                cue_words[0].turn_start = True
                words.extend(cue_words)
            continue

        tokens: List[str] = []
        for raw_tok in cue.text.split():
            tokens.extend(_split_word_utf8(raw_tok))
        if not tokens:
            continue
        span = max(0, cue.end_ms - cue.start_ms)
        total_chars = sum(max(1, len(t)) for t in tokens)
        acc = 0
        for ti, tok in enumerate(tokens):
            w_len = max(1, len(tok))
            ws = cue.start_ms + (span * acc) // total_chars
            acc += w_len
            we = cue.start_ms + (span * acc) // total_chars if ti + 1 < len(tokens) else cue.end_ms
            we = max(ws, we)
            words.append(TimedWord(ws, we, tok, turn_start=(ti == 0)))

    title_bytes = sanitize_display_bytes(title, CWX_MAX_TITLE_BYTES)
    lbl_bytes = sanitize_display_bytes(speaker_label, CWX_MAX_LABEL_BYTES) or b"Text"
    # Cyan RGB565 (80, 225, 255)
    col565 = ((80 & 0xF8) << 8) | ((225 & 0xFC) << 3) | ((255 & 0xF8) >> 3)

    words_buf = bytearray()
    word_offsets: List[int] = []
    word_ends: List[int] = []
    max_end_ms = 0

    for w in words:
        tb = w.text.encode("utf-8")
        if not tb or len(tb) > CWX_MAX_WORD_BYTES:
            continue
        s_ms = max(0, int(w.start_ms))
        e_ms = max(s_ms, int(w.end_ms))
        if duration_ms > 0:
            if s_ms >= duration_ms:
                continue
            e_ms = min(e_ms, duration_ms)
            if e_ms < s_ms:
                e_ms = s_ms
        if e_ms > max_end_ms:
            max_end_ms = e_ms
        flags = CWX_FLAG_TURN_START if w.turn_start else 0
        word_offsets.append(len(words_buf))
        word_ends.append(e_ms)
        words_buf.extend(struct.pack("<IIBBB", s_ms, e_ms, 0, flags, len(tb)))
        words_buf.extend(tb)

    final_dur_ms = duration_ms if duration_ms > 0 else max_end_ms
    word_count = len(word_offsets)
    speaker_count = 1
    seek_count = max(1, (final_dur_ms // 1000) + 1)

    speakers_off = 64
    seek_off = speakers_off + speaker_count * 24
    words_off = seek_off + seek_count * 8

    seek_bytes = bytearray()
    scan_idx = 0
    total_words_size = len(words_buf)
    for sec in range(seek_count):
        target_ms = sec * 1000
        while scan_idx < word_count and word_ends[scan_idx] < target_ms:
            scan_idx += 1
        rel_off = word_offsets[scan_idx] if scan_idx < word_count else total_words_size
        seek_bytes.extend(struct.pack("<II", rel_off, scan_idx))

    speakers_bytes = struct.pack("<HBB20s", col565, 0, 0, lbl_bytes.ljust(20, b"\x00")[:20])
    hdr = struct.pack(
        "<4sHHIIIIII32s",
        CWX_MAGIC,
        CWX_VERSION,
        speaker_count,
        final_dur_ms,
        word_count,
        speakers_off,
        seek_off,
        seek_count,
        words_off,
        title_bytes.ljust(32, b"\x00")[:32],
    )
    return hdr + speakers_bytes + bytes(seek_bytes) + bytes(words_buf)


# ---------------------------------------------------------------------------
# Cleanroom Audio / IMA-ADPCM Encoding & 60-Byte RIFF Header Normalization
# ---------------------------------------------------------------------------

def _encode_ima_nibble(target: int, predictor: int, sidx: int) -> Tuple[int, int, int]:
    step = IMA_STEP_TABLE[sidx]
    diff = target - predictor
    code = 0
    if diff < 0:
        code = 8
        diff = -diff
    if diff >= step:
        code |= 4
        diff -= step
    if diff >= (step >> 1):
        code |= 2
        diff -= (step >> 1)
    if diff >= (step >> 2):
        code |= 1

    diffq = step >> 3
    if code & 4:
        diffq += step
    if code & 2:
        diffq += step >> 1
    if code & 1:
        diffq += step >> 2
    if code & 8:
        predictor -= diffq
    else:
        predictor += diffq
    if predictor > 32767:
        predictor = 32767
    elif predictor < -32768:
        predictor = -32768

    sidx += IMA_INDEX_TABLE[code]
    if sidx < 0:
        sidx = 0
    elif sidx > 88:
        sidx = 88
    return code, predictor, sidx


def _encode_ima_adpcm_mono_chunk(
    samples: Sequence[int], step_idx: int = 0, init_step: bool = True
) -> Tuple[bytes, int]:
    """Encode a chunk of mono int16 PCM samples, returning (adpcm_bytes, next_step_idx)."""
    n_samples = len(samples)
    out = bytearray()
    if init_step and n_samples >= 2:
        d0 = abs(int(samples[1]) - int(samples[0]))
        while step_idx < 88 and IMA_STEP_TABLE[step_idx] < d0:
            step_idx += 1
    pos = 0
    while pos < n_samples:
        s0 = max(-32768, min(32767, int(samples[pos])))
        pred = s0
        out.extend(struct.pack("<hBB", s0, step_idx, 0))
        pos += 1
        for _ in range(IMA_MONO_BLOCK_ALIGN - 4):
            s_lo = int(samples[pos]) if pos < n_samples else s0
            pos += 1
            c_lo, pred, step_idx = _encode_ima_nibble(s_lo, pred, step_idx)
            s_hi = int(samples[pos]) if pos < n_samples else s_lo
            pos += 1
            c_hi, pred, step_idx = _encode_ima_nibble(s_hi, pred, step_idx)
            out.append((c_lo & 0x0F) | ((c_hi & 0x0F) << 4))
    return bytes(out), step_idx


def encode_ima_adpcm_mono(samples: Sequence[int]) -> Tuple[bytes, int]:
    """Encode mono int16 PCM samples into 256-byte IMA-ADPCM blocks (spb=505)."""
    n_samples = len(samples)
    if n_samples == 0:
        samples = [0]
        n_samples = 1
    blk, _ = _encode_ima_adpcm_mono_chunk(samples, 0, init_step=True)
    return blk, n_samples


def _encode_ima_adpcm_stereo_chunk(
    interleaved_samples: Sequence[int],
    idx_l: int = 0,
    idx_r: int = 0,
    init_step: bool = True,
) -> Tuple[bytes, int, int]:
    """Encode a chunk of interleaved stereo int16 PCM, returning (adpcm_bytes, next_idx_l, next_idx_r)."""
    n_frames = len(interleaved_samples) // 2
    out = bytearray()
    if init_step and n_frames >= 2:
        dl = abs(int(interleaved_samples[2]) - int(interleaved_samples[0]))
        dr = abs(int(interleaved_samples[3]) - int(interleaved_samples[1]))
        while idx_l < 88 and IMA_STEP_TABLE[idx_l] < dl:
            idx_l += 1
        while idx_r < 88 and IMA_STEP_TABLE[idx_r] < dr:
            idx_r += 1

    fpos = 0
    while fpos < n_frames:
        l0 = max(-32768, min(32767, int(interleaved_samples[fpos * 2])))
        r0 = max(-32768, min(32767, int(interleaved_samples[fpos * 2 + 1])))
        pred_l = l0
        pred_r = r0
        out.extend(struct.pack("<hBBhBB", l0, idx_l, 0, r0, idx_r, 0))
        fpos += 1

        # 63 groups of (4B L + 4B R) = 504 body bytes = 504 stereo frames
        for _ in range((IMA_STEREO_BLOCK_ALIGN - 8) // 8):
            l_bytes = bytearray(4)
            r_bytes = bytearray(4)
            for b in range(4):
                sl0 = int(interleaved_samples[fpos * 2]) if fpos < n_frames else pred_l
                sr0 = int(interleaved_samples[fpos * 2 + 1]) if fpos < n_frames else pred_r
                fpos += 1
                cl0, pred_l, idx_l = _encode_ima_nibble(sl0, pred_l, idx_l)
                cr0, pred_r, idx_r = _encode_ima_nibble(sr0, pred_r, idx_r)

                sl1 = int(interleaved_samples[fpos * 2]) if fpos < n_frames else pred_l
                sr1 = int(interleaved_samples[fpos * 2 + 1]) if fpos < n_frames else pred_r
                fpos += 1
                cl1, pred_l, idx_l = _encode_ima_nibble(sl1, pred_l, idx_l)
                cr1, pred_r, idx_r = _encode_ima_nibble(sr1, pred_r, idx_r)

                l_bytes[b] = (cl0 & 0x0F) | ((cl1 & 0x0F) << 4)
                r_bytes[b] = (cr0 & 0x0F) | ((cr1 & 0x0F) << 4)
            out.extend(l_bytes)
            out.extend(r_bytes)

    return bytes(out), idx_l, idx_r


def encode_ima_adpcm_stereo(interleaved_samples: Sequence[int]) -> Tuple[bytes, int]:
    """Encode interleaved L/R int16 PCM into 512-byte stereo IMA-ADPCM blocks (spb=505).

    Matches `open_fw/src/wav.c:342-371`: 8-byte header (L `<hBB`, R `<hBB`)
    followed by 63 groups of 8 bytes (4 bytes L nibbles + 4 bytes R nibbles).
    """
    n_frames = len(interleaved_samples) // 2
    if n_frames == 0:
        interleaved_samples = [0, 0]
        n_frames = 1
    blk, _, _ = _encode_ima_adpcm_stereo_chunk(interleaved_samples, 0, 0, init_step=True)
    return blk, n_frames


def build_ima_adpcm_header_60(
    sample_rate: int,
    channels: int,
    block_align: int,
    samples_per_block: int,
    true_frames: int,
    data_bytes_len: int,
) -> bytes:
    """Build canonical 60-byte Microsoft IMA-ADPCM RIFF header (`data_offset == 60`)."""
    total_size = 60 + data_bytes_len
    if total_size > MAX_WAV_FILE_BYTES:
        raise ValueError(
            f"Output WAV size ({total_size} B) exceeds 2 GiB safety limit ({MAX_WAV_FILE_BYTES} B); split input first"
        )
    byte_rate = (sample_rate * block_align) // samples_per_block
    fmt_chunk = struct.pack(
        "<4sIHHIIHHHH",
        b"fmt ",
        20,
        0x0011,
        channels,
        sample_rate,
        byte_rate,
        block_align,
        4,
        2,
        samples_per_block,
    )
    fact_chunk = struct.pack("<4sII", b"fact", 4, true_frames & 0xFFFFFFFF)
    data_hdr = struct.pack("<4sI", b"data", data_bytes_len)
    riff_size = 4 + len(fmt_chunk) + len(fact_chunk) + len(data_hdr) + data_bytes_len
    riff_hdr = struct.pack("<4sI4s", b"RIFF", riff_size, b"WAVE")
    hdr = riff_hdr + fmt_chunk + fact_chunk + data_hdr
    assert len(hdr) == 60
    return hdr


def build_pcm_header_44(sample_rate: int, channels: int, data_bytes_len: int) -> bytes:
    total_size = 44 + data_bytes_len
    if total_size > MAX_WAV_FILE_BYTES:
        raise ValueError(
            f"Output WAV size ({total_size} B) exceeds 2 GiB safety limit ({MAX_WAV_FILE_BYTES} B)"
        )
    block_align = channels * 2
    byte_rate = sample_rate * block_align
    riff_size = 4 + 24 + 8 + data_bytes_len
    return struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        riff_size,
        b"WAVE",
        b"fmt ",
        16,
        1,
        channels,
        sample_rate,
        byte_rate,
        block_align,
        16,
        b"data",
        data_bytes_len,
    )


def _atomic_write_bytes(dst: Path, payload: bytes) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.parent / f".{dst.name}.tmp.{os.getpid()}"
    try:
        with open(tmp, "wb") as f:
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        tmp.replace(dst)
    except Exception:
        tmp.unlink(missing_ok=True)
        raise


_PUBLISH_LOCKS_MUTEX = threading.Lock()
_PUBLISH_LOCAL_LOCKS: Dict[str, threading.Lock] = {}
_PUBLISH_LOCK_TIMEOUT_S = 30.0


@contextlib.contextmanager
def _dst_publish_lock(lock_path: Path) -> Iterator[None]:
    """Serialize publication per destination path across threads and processes."""
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    key = str(lock_path.resolve())
    with _PUBLISH_LOCKS_MUTEX:
        tlock = _PUBLISH_LOCAL_LOCKS.get(key)
        if tlock is None:
            tlock = threading.Lock()
            _PUBLISH_LOCAL_LOCKS[key] = tlock
    with tlock:
        if fcntl is None:
            if msvcrt is not None and os.name == "nt":  # pragma: no cover
                digest = hashlib.sha1(key.encode("utf-8")).hexdigest()
                win_lock = Path(tempfile.gettempdir()) / f"openfw_pub_{digest}.lock"
                fd = os.open(str(win_lock), os.O_CREAT | os.O_RDWR, 0o600)
                try:
                    os.lseek(fd, 0, os.SEEK_SET)
                    msvcrt.locking(fd, msvcrt.LK_LOCK, 1)
                    try:
                        yield
                    finally:
                        os.lseek(fd, 0, os.SEEK_SET)
                        msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
                finally:
                    os.close(fd)
                return

            # Bounded exclusive-create lockfile fallback when OS file locks are unavailable.
            deadline = time.monotonic() + _PUBLISH_LOCK_TIMEOUT_S
            while True:
                try:
                    fd = os.open(str(lock_path), os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600)
                except FileExistsError:
                    if time.monotonic() >= deadline:
                        raise TimeoutError(
                            f"Timed out waiting for publish lock {lock_path} after {_PUBLISH_LOCK_TIMEOUT_S:.1f}s; "
                            f"if no other media_to_device process is active, delete {lock_path} and retry"
                        )
                    time.sleep(0.01)
                else:
                    try:
                        os.write(fd, f"pid={os.getpid()}\n".encode("ascii", errors="ignore"))
                    except BaseException:
                        os.close(fd)
                        lock_path.unlink(missing_ok=True)
                        raise
                    os.close(fd)
                    break
            try:
                yield
            finally:
                lock_path.unlink(missing_ok=True)
            return

        while True:
            fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o600)
            fcntl.flock(fd, fcntl.LOCK_EX)
            try:
                st_f = os.fstat(fd)
                try:
                    st_p = os.stat(lock_path)
                except FileNotFoundError:
                    st_p = None
                if st_p is not None and (st_f.st_dev, st_f.st_ino) == (st_p.st_dev, st_p.st_ino):
                    break
            except BaseException:
                os.close(fd)
                raise
            os.close(fd)
        try:
            yield
        finally:
            try:
                lock_path.unlink(missing_ok=True)
            finally:
                os.close(fd)


# ---------------------------------------------------------------------------
# .autoplay.state ("APM1") exact-identity bookmark/DONE migration
# Mirrors open_fw/include/openfw_apmem.h and open_fw/src/apmem.c (16 KiB A/B
# sector ping-pong + 156-byte 2-stage WAL journal at logical sector 0 bytes 88..243).
# ---------------------------------------------------------------------------

_APMEM_STATE_NAME = ".autoplay.state"
_APMEM_MAGIC = 0x314D5041  # "APM1" LE
_APMEM_VERSION = 1
_APMEM_LSECS = 16
_APMEM_SLOT_LSECS = 15
_APMEM_SLOTS_PER_SEC = 31
_APMEM_FILE_BYTES = _APMEM_LSECS * 2 * 512
_APMEM_FOCUS_CAP = 64
_APMEM_HDR_BYTES = 16
_APMEM_SLOT_BYTES = 16
_APMEM_OFF_MIG_JOURNAL = _APMEM_HDR_BYTES + _APMEM_FOCUS_CAP + 8  # 88..243 (156 B)
_APMEM_MIG_JOURNAL_BYTES = 156
_APMEM_MIG_FMT = "<HH6I64s64s"
_APMEM_MIG_IDLE = 0
_APMEM_MIG_COPY = 1
_APMEM_MIG_CLEAN = 2
_APMEM_MIG_FLAG_FOCUS = 1 << 0
_APMEM_MIG_FLAG_CHECK_FS = 1 << 1
_APMEM_MIG_FLAG_HAD_NEW = 1 << 2
_APMEM_MIG_FLAG_HAD_CWX = 1 << 3
_APMEM_MIG_FLAG_HOST_TXN = 1 << 4


def _apmem_name_hash(name: str) -> int:
    h = 2166136261
    for b in name.encode("utf-8"):
        if 0x41 <= b <= 0x5A:
            b += 0x20
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h if h != 0 else 1


def _apmem_slot_lsec(h: int) -> int:
    return 1 + ((h & 0xFFFFFFFF) % _APMEM_SLOT_LSECS)


def _apmem_sec_crc(sec: bytes) -> int:
    crc = 0xFFFF
    for i, b in enumerate(sec):
        if i in (10, 11):
            continue
        crc ^= b << 8
        for _ in range(8):
            crc = (((crc << 1) ^ 0x1021) if (crc & 0x8000) else (crc << 1)) & 0xFFFF
    return crc


def _apmem_sec_valid(sec: bytes, lsec: int) -> Optional[int]:
    if len(sec) != 512:
        return None
    magic, seq, slsec, ver, crc = struct.unpack_from("<IIBBH", sec, 0)
    if magic != _APMEM_MAGIC or slsec != lsec or ver != _APMEM_VERSION:
        return None
    if crc != _apmem_sec_crc(sec):
        return None
    return seq


def _apmem_pick_copy(pair: bytes, lsec: int) -> Tuple[int, int]:
    sa = _apmem_sec_valid(pair[0:512], lsec)
    sb = _apmem_sec_valid(pair[512:1024], lsec)
    if sa is not None and sb is not None:
        diff = (sb - sa) & 0xFFFFFFFF
        if diff & 0x80000000:
            diff -= 0x100000000
        return (1, sb) if diff > 0 else (0, sa)
    if sa is not None:
        return (0, sa)
    if sb is not None:
        return (1, sb)
    return (-1, 0)


def _apmem_sec_seal(sec: bytearray, lsec: int, seq: int) -> None:
    struct.pack_into("<IIBBH", sec, 0, _APMEM_MAGIC, seq & 0xFFFFFFFF, lsec & 0xFF, _APMEM_VERSION, 0)
    struct.pack_into("<H", sec, 10, _apmem_sec_crc(sec))


def _apmem_read_at(fd: int, off: int, n: int) -> bytes:
    os.lseek(fd, off, os.SEEK_SET)
    chunks: List[bytes] = []
    rem = n
    while rem > 0:
        b = os.read(fd, rem)
        if not b:
            break
        chunks.append(b)
        rem -= len(b)
    out = b"".join(chunks)
    if len(out) != n:
        raise OSError(f"Short read on {_APMEM_STATE_NAME} at offset {off} ({len(out)}/{n})")
    return out


def _apmem_write_at(fd: int, off: int, data: bytes) -> None:
    os.lseek(fd, off, os.SEEK_SET)
    mv = memoryview(data)
    written = 0
    while written < len(data):
        n = os.write(fd, mv[written:])
        if n <= 0:
            raise OSError(f"Short write on {_APMEM_STATE_NAME} at offset {off + written}")
        written += n
    os.fsync(fd)


def _apmem_slot_get(sec: bytes, h: int, tag: int) -> Optional[int]:
    for i in range(_APMEM_SLOTS_PER_SEC):
        sh, st, spos, _ = struct.unpack_from("<IIII", sec, _APMEM_HDR_BYTES + i * _APMEM_SLOT_BYTES)
        if sh == h and st == tag:
            return spos
    return None


def _apmem_slot_has_hash(sec: bytes, h: int) -> bool:
    for i in range(_APMEM_SLOTS_PER_SEC):
        (sh,) = struct.unpack_from("<I", sec, _APMEM_HDR_BYTES + i * _APMEM_SLOT_BYTES)
        if sh == h:
            return True
    return False


def _fsync_file(path: Path) -> None:
    flags = os.O_RDWR if os.name == "nt" else os.O_RDONLY
    fd = os.open(str(path), flags)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _fsync_dir(path: Path) -> None:
    if os.name == "nt":  # pragma: no cover
        import ctypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        GENERIC_WRITE = 0x40000000
        FILE_SHARE_ALL = 0x00000001 | 0x00000002 | 0x00000004
        OPEN_EXISTING = 3
        FILE_FLAG_BACKUP_SEMANTICS = 0x02000000
        INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
        kernel32.CreateFileW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
        ]
        kernel32.CreateFileW.restype = ctypes.c_void_p
        kernel32.FlushFileBuffers.argtypes = [ctypes.c_void_p]
        kernel32.FlushFileBuffers.restype = ctypes.c_int
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        kernel32.CloseHandle.restype = ctypes.c_int
        handle = kernel32.CreateFileW(
            str(path),
            GENERIC_WRITE,
            FILE_SHARE_ALL,
            None,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            None,
        )
        if handle is None or handle == INVALID_HANDLE_VALUE:
            err = ctypes.get_last_error()
            raise OSError(err, f"CreateFileW directory sync open failed for {path}")
        try:
            if not kernel32.FlushFileBuffers(handle):
                err = ctypes.get_last_error()
                raise OSError(err, f"FlushFileBuffers directory sync failed for {path}")
        finally:
            kernel32.CloseHandle(handle)
        return
    dir_fd = os.open(str(path), os.O_RDONLY)
    try:
        os.fsync(dir_fd)
    finally:
        os.close(dir_fd)


def _apmem_bak_name(name: str) -> str:
    return f".{name}.openfw_bak"


def _apmem_txn_name(stem: str) -> str:
    return f".{stem}.openfw_txn"


_HOST_TXN_MAGIC = "OPENFW_TXN_V1"


def _is_valid_txn_stem(stem: str) -> bool:
    return bool(stem) and "/" not in stem and "\\" not in stem and "\x00" not in stem and stem not in (".", "..")


def _is_valid_txn_member(dir_path: Path, name: str, expected_stem: str, allowed_exts: Tuple[str, ...]) -> bool:
    if not name or "/" in name or "\\" in name or "\x00" in name or name in (".", ".."):
        return False
    p = Path(name)
    if p.name != name:
        return False
    ext = p.suffix.lower()
    if ext not in allowed_exts:
        return False
    stem_part = name[: -len(p.suffix)]
    if not stem_part or not _apmem_ascii_eq_ci(stem_part, expected_stem):
        return False
    cand = dir_path / name
    return cand.parent == dir_path


def _write_host_txn_marker(
    dir_path: Path,
    txn_path: Path,
    *,
    phase: str,
    apmem_journaled: bool,
    has_alt: bool,
    alt_name: str,
    alt_sz: int,
    had_new: bool,
    dst_name: str,
    dst_sz: int,
    had_cwx: bool,
    cwx_name: str,
    sync_dir_fn: Optional[Callable[[Path], None]] = None,
) -> None:
    if phase not in ("PREPARE", "COMMIT"):
        raise ValueError(f"Invalid host transaction phase: {phase!r}")
    payload = (
        f"{_HOST_TXN_MAGIC}\t{phase}\t{int(apmem_journaled)}\t"
        f"{int(has_alt)}\t{alt_name}\t{alt_sz & 0xFFFFFFFF}\t"
        f"{int(had_new)}\t{dst_name}\t{dst_sz & 0xFFFFFFFF}\t"
        f"{int(had_cwx)}\t{cwx_name}\n"
    ).encode("utf-8")
    uniq = f"{os.getpid()}.{threading.get_ident()}"
    tmp_txn = dir_path / f"{txn_path.name}.tmp.{uniq}"
    try:
        fd = os.open(str(tmp_txn), os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o600)
        try:
            mv = memoryview(payload)
            written = 0
            while written < len(mv):
                n = os.write(fd, mv[written:])
                if n <= 0:
                    raise OSError(f"Short write ({n} bytes) while writing {tmp_txn}")
                written += n
            os.fsync(fd)
        finally:
            os.close(fd)
        tmp_txn.replace(txn_path)
    except Exception:
        tmp_txn.unlink(missing_ok=True)
        raise
    sync_fn = sync_dir_fn if sync_dir_fn is not None else _fsync_dir
    sync_fn(dir_path)


def _parse_and_validate_host_txn(
    dir_path: Path, txn_path: Path, expected_stem: str
) -> Tuple[str, bool, bool, str, int, bool, str, int, bool, str]:
    if not _is_valid_txn_stem(expected_stem):
        raise ValueError(f"Unsafe transaction stem {expected_stem!r} for {txn_path}")
    if os.path.islink(txn_path):
        raise ValueError(f"Refusing symlink transaction marker {txn_path}")
    raw_txt = txn_path.read_text(encoding="utf-8", errors="surrogateescape").rstrip("\r\n")
    parts = raw_txt.split("\t")
    if len(parts) != 11 or parts[0] != _HOST_TXN_MAGIC:
        raise ValueError(f"Malformed transaction marker {txn_path}")
    phase = parts[1]
    if phase not in ("PREPARE", "COMMIT"):
        raise ValueError(f"Invalid phase in transaction marker {txn_path}: {phase!r}")
    if parts[2] not in ("0", "1") or parts[3] not in ("0", "1") or parts[6] not in ("0", "1") or parts[9] not in ("0", "1"):
        raise ValueError(f"Invalid boolean flag in transaction marker {txn_path}")
    apmem_j = parts[2] == "1"
    t_has_alt = parts[3] == "1"
    t_alt_name = parts[4]
    t_had_new = parts[6] == "1"
    t_dst_name = parts[7]
    t_had_cwx = parts[9] == "1"
    t_cwx_name = parts[10]
    try:
        t_alt_sz = int(parts[5], 10)
        t_dst_sz = int(parts[8], 10)
    except ValueError as exc:
        raise ValueError(f"Invalid size tag in transaction marker {txn_path}") from exc
    if not (0 <= t_alt_sz <= 0xFFFFFFFF and 0 <= t_dst_sz <= 0xFFFFFFFF):
        raise ValueError(f"Out-of-range size tag in transaction marker {txn_path}")
    if t_has_alt and not t_alt_name:
        raise ValueError(f"Missing alt_name with has_alt=1 in {txn_path}")
    if not t_has_alt and (t_alt_name != "" or t_alt_sz != 0):
        raise ValueError(f"Unexpected alt fields with has_alt=0 in {txn_path}")
    if t_had_new and not t_dst_name:
        raise ValueError(f"Missing dst_name with had_new=1 in {txn_path}")
    if not t_dst_name and t_dst_sz != 0:
        raise ValueError(f"Unexpected dst_sz with empty dst_name in {txn_path}")
    if t_had_cwx and not t_cwx_name:
        raise ValueError(f"Missing cwx_name with had_cwx=1 in {txn_path}")
    if t_alt_name and not _is_valid_txn_member(dir_path, t_alt_name, expected_stem, (".wav", ".mp3", ".m4a", ".m4b")):
        raise ValueError(f"Unsafe alt_name {t_alt_name!r} in {txn_path}")
    if t_dst_name and not _is_valid_txn_member(dir_path, t_dst_name, expected_stem, (".wav", ".mp3", ".m4a", ".m4b")):
        raise ValueError(f"Unsafe dst_name {t_dst_name!r} in {txn_path}")
    if t_alt_name and t_dst_name and Path(t_alt_name).suffix.lower() == Path(t_dst_name).suffix.lower():
        raise ValueError(f"Colliding audio extensions in {txn_path}")
    if t_cwx_name and not _is_valid_txn_member(dir_path, t_cwx_name, expected_stem, (".cwx",)):
        raise ValueError(f"Unsafe cwx_name {t_cwx_name!r} in {txn_path}")
    for mname in (t_alt_name, t_dst_name, t_cwx_name):
        if mname:
            for cand_p in (dir_path / mname, dir_path / _apmem_bak_name(mname)):
                if os.path.islink(cand_p):
                    raise ValueError(f"Refusing symlink transaction target {cand_p}")
    return (
        phase,
        apmem_j,
        t_has_alt,
        t_alt_name,
        t_alt_sz,
        t_had_new,
        t_dst_name,
        t_dst_sz,
        t_had_cwx,
        t_cwx_name,
    )


def _apmem_is_firmware_finalized_to_dst(
    dir_path: Path, apmem_j: bool, alt_name: str, alt_sz: int, dst_name: str, dst_sz: int
) -> bool:
    """Return True iff dir_path/.autoplay.state is valid, its journal is IDLE, and firmware finalized onto dst_name."""
    if not dst_name:
        return False
    state_path = dir_path / _APMEM_STATE_NAME
    try:
        st = os.lstat(state_path)
    except FileNotFoundError:
        return False
    if (st.st_mode & 0o170000) != 0o100000 or st.st_size != _APMEM_FILE_BYTES:
        return False
    fd = os.open(str(state_path), os.O_RDONLY)
    try:
        pair0 = _apmem_read_at(fd, 0, 1024)
        cur0, _ = _apmem_pick_copy(pair0, 0)
        if cur0 < 0:
            return False
        sec0 = pair0[512:1024] if cur0 == 1 else pair0[0:512]
        (j_phase,) = struct.unpack_from("<H", sec0, _APMEM_OFF_MIG_JOURNAL)
        if j_phase != _APMEM_MIG_IDLE:
            return False
        if alt_name:
            ah = _apmem_name_hash(alt_name)
            alsec = _apmem_slot_lsec(ah)
            apair = _apmem_read_at(fd, alsec * 1024, 1024)
            acur, _ = _apmem_pick_copy(apair, alsec)
            if acur >= 0:
                asec = apair[512:1024] if acur == 1 else apair[0:512]
                if _apmem_slot_get(asec, ah, alt_sz & 0xFFFFFFFF) is not None:
                    return False
        if apmem_j:
            # Host wrote an active cross-format migration journal, firmware resolved it to IDLE, and source slot is gone!
            return True
        if _apmem_ascii_eq_ci(_apmem_hdr_get_focus(sec0), dst_name):
            return True
        nh = _apmem_name_hash(dst_name)
        lsec = _apmem_slot_lsec(nh)
        pair = _apmem_read_at(fd, lsec * 1024, 1024)
        cur, _ = _apmem_pick_copy(pair, lsec)
        if cur < 0:
            return False
        pos = _apmem_slot_get(pair[512:1024] if cur == 1 else pair[0:512], nh, dst_sz & 0xFFFFFFFF)
        return pos is not None and pos != 0
    finally:
        os.close(fd)


def _recover_single_host_txn(
    dir_path: Path,
    txn_path: Path,
    expected_stem: str,
    *,
    dir_synced: bool = False,
    from_live_rollback: bool = False,
    sync_dir_fn: Optional[Callable[[Path], None]] = None,
) -> None:
    sync_fn = sync_dir_fn if sync_dir_fn is not None else _fsync_dir
    if not from_live_rollback and not dir_synced:
        sync_fn(dir_path)
    (
        phase,
        apmem_j,
        t_has_alt,
        t_alt_name,
        t_alt_sz,
        t_had_new,
        t_dst_name,
        t_dst_sz,
        t_had_cwx,
        t_cwx_name,
    ) = _parse_and_validate_host_txn(dir_path, txn_path, expected_stem)

    roll_forward = phase == "COMMIT"
    if not roll_forward and t_has_alt and t_alt_name and t_dst_name:
        # Cross-format PREPARE transaction: check if firmware already finalized migration forward onto t_dst_name.
        # (Same-format overwrites have t_has_alt == False and NEVER match this!)
        if (
            not _apmem_file_exists_exact(dir_path, t_alt_name, t_alt_sz)
            and _apmem_file_exists_exact(dir_path, t_dst_name, t_dst_sz)
            and _apmem_is_firmware_finalized_to_dst(dir_path, apmem_j, t_alt_name, t_alt_sz, t_dst_name, t_dst_sz)
        ):
            roll_forward = True

    if roll_forward:
        if from_live_rollback and not dir_synced:
            # Ensure COMMIT marker rename is durable on storage BEFORE unlinking any backup!
            sync_fn(dir_path)
        mutated = False
        for mname in (t_alt_name, t_dst_name, t_cwx_name):
            if mname:
                bp = dir_path / _apmem_bak_name(mname)
                if bp.exists() and not bp.is_dir():
                    bp.unlink()
                    mutated = True
        if mutated:
            sync_fn(dir_path)
        if apmem_j:
            finalize_apmem_file_migration(
                dir_path, _locked=True, _dir_synced=True, _skip_txn_scan=True, sync_dir_fn=sync_fn
            )
        txn_path.unlink(missing_ok=True)
        sync_fn(dir_path)
        return

    # PREPARE Rollback: verify every required pre-transaction source/backup exists BEFORE deleting any replacement!
    if t_has_alt and t_alt_name:
        p_alt = dir_path / t_alt_name
        p_alt_bak = dir_path / _apmem_bak_name(t_alt_name)
        if not p_alt.exists() and not p_alt_bak.exists():
            raise OSError(f"Cannot roll back {txn_path}: source {t_alt_name} and backup are both absent")
    if t_had_new and t_dst_name:
        p_dst = dir_path / t_dst_name
        p_dst_bak = dir_path / _apmem_bak_name(t_dst_name)
        if not p_dst.exists() and not p_dst_bak.exists():
            raise OSError(f"Cannot roll back {txn_path}: prior destination {t_dst_name} and backup are both absent")
    if t_had_cwx and t_cwx_name:
        p_cwx = dir_path / t_cwx_name
        p_cwx_bak = dir_path / _apmem_bak_name(t_cwx_name)
        if not p_cwx.exists() and not p_cwx_bak.exists():
            raise OSError(f"Cannot roll back {txn_path}: prior CWX {t_cwx_name} and backup are both absent")

    mutated_rb = False
    if t_has_alt and t_alt_name:
        p_alt = dir_path / t_alt_name
        p_alt_bak = dir_path / _apmem_bak_name(t_alt_name)
        if not p_alt.exists():
            p_alt_bak.replace(p_alt)
            mutated_rb = True
        elif p_alt_bak.exists() and not p_alt_bak.is_dir():
            p_alt_bak.unlink()
            mutated_rb = True

    if t_dst_name:
        p_dst = dir_path / t_dst_name
        p_dst_bak = dir_path / _apmem_bak_name(t_dst_name)
        if t_had_new:
            if p_dst_bak.exists() and not p_dst_bak.is_dir():
                p_dst_bak.replace(p_dst)
                mutated_rb = True
        else:
            if p_dst_bak.exists() and not p_dst_bak.is_dir():
                p_dst_bak.replace(p_dst)
                mutated_rb = True
            elif p_dst.exists() and not p_dst.is_dir():
                p_dst.unlink()
                mutated_rb = True

    if t_cwx_name:
        p_cwx = dir_path / t_cwx_name
        p_cwx_bak = dir_path / _apmem_bak_name(t_cwx_name)
        if t_had_cwx:
            if p_cwx_bak.exists() and not p_cwx_bak.is_dir():
                p_cwx_bak.replace(p_cwx)
                mutated_rb = True
        else:
            if p_cwx_bak.exists() and not p_cwx_bak.is_dir():
                p_cwx_bak.replace(p_cwx)
                mutated_rb = True
            elif p_cwx.exists() and not p_cwx.is_dir():
                p_cwx.unlink()
                mutated_rb = True

    if mutated_rb or from_live_rollback or not dir_synced:
        sync_fn(dir_path)
    if apmem_j:
        finalize_apmem_file_migration(
            dir_path, _locked=True, _dir_synced=True, _skip_txn_scan=True, sync_dir_fn=sync_fn
        )
    txn_path.unlink(missing_ok=True)
    sync_fn(dir_path)


def _recover_dir_host_txns(
    dir_path: Path,
    *,
    dir_synced: bool = False,
    sync_dir_fn: Optional[Callable[[Path], None]] = None,
) -> bool:
    if not dir_path.is_dir():
        return False
    txn_files: List[Path] = []
    tmp_files: List[Path] = []
    with os.scandir(dir_path) as it:
        for ent in it:
            if ent.name.startswith(".") and not ent.is_dir(follow_symlinks=False):
                if ent.name.endswith(".openfw_txn"):
                    txn_files.append(dir_path / ent.name)
                elif ".openfw_txn.tmp." in ent.name:
                    tmp_files.append(dir_path / ent.name)
    if not txn_files and not tmp_files:
        return False
    sync_fn = sync_dir_fn if sync_dir_fn is not None else _fsync_dir
    synced = dir_synced
    if not synced:
        sync_fn(dir_path)
        synced = True
    if tmp_files:
        for tp in tmp_files:
            tp.unlink(missing_ok=True)
        sync_fn(dir_path)
    for tp in sorted(txn_files, key=lambda p: p.name):
        stem = tp.name[1 : -len(".openfw_txn")]
        _recover_single_host_txn(dir_path, tp, stem, dir_synced=True, sync_dir_fn=sync_fn)
    return True


def _apmem_slot_set(
    sec: bytearray,
    h: int,
    tag: int,
    pos: int,
    stamp: int,
    prot_h: int = 0,
    prot_tag: int = 0,
) -> bool:
    empty = -1
    oldest = -1
    oldest_stamp = 0
    prot_h &= 0xFFFFFFFF
    prot_tag &= 0xFFFFFFFF
    for i in range(_APMEM_SLOTS_PER_SEC):
        off = _APMEM_HDR_BYTES + i * _APMEM_SLOT_BYTES
        sh, st, spos, sstamp = struct.unpack_from("<IIII", sec, off)
        if sh == h and st == tag:
            if pos == 0:
                sec[off : off + _APMEM_SLOT_BYTES] = b"\x00" * _APMEM_SLOT_BYTES
                return True
            if spos == pos:
                return False
            struct.pack_into("<II", sec, off + 8, pos & 0xFFFFFFFF, stamp & 0xFFFFFFFF)
            return True
        if sh == 0:
            if empty < 0:
                empty = i
        elif not (prot_h != 0 and sh == prot_h and st == prot_tag):
            if oldest < 0:
                oldest = i
                oldest_stamp = sstamp
            else:
                diff = (sstamp - oldest_stamp) & 0xFFFFFFFF
                if diff & 0x80000000:
                    oldest = i
                    oldest_stamp = sstamp
    if pos == 0 or (empty < 0 and oldest < 0):
        return False
    idx = empty if empty >= 0 else oldest
    struct.pack_into(
        "<IIII",
        sec,
        _APMEM_HDR_BYTES + idx * _APMEM_SLOT_BYTES,
        h & 0xFFFFFFFF,
        tag & 0xFFFFFFFF,
        pos & 0xFFFFFFFF,
        stamp & 0xFFFFFFFF,
    )
    return True


def _apmem_hdr_get_focus(sec: bytes) -> str:
    raw = sec[_APMEM_HDR_BYTES : _APMEM_HDR_BYTES + _APMEM_FOCUS_CAP - 1]
    nul = raw.find(0)
    if nul >= 0:
        raw = raw[:nul]
    return raw.decode("utf-8", errors="surrogateescape")


def _apmem_hdr_set_focus(sec: bytearray, name: str) -> bool:
    enc = name.encode("utf-8")[: _APMEM_FOCUS_CAP - 1]
    buf = enc + b"\x00" * (_APMEM_FOCUS_CAP - len(enc))
    cur = bytes(sec[_APMEM_HDR_BYTES : _APMEM_HDR_BYTES + _APMEM_FOCUS_CAP])
    if cur == buf:
        return False
    sec[_APMEM_HDR_BYTES : _APMEM_HDR_BYTES + _APMEM_FOCUS_CAP] = buf
    return True


def _apmem_ascii_eq_ci(a: str, b: str) -> bool:
    ba = bytes(c + 32 if 0x41 <= c <= 0x5A else c for c in a.encode("utf-8", errors="surrogateescape"))
    bb = bytes(c + 32 if 0x41 <= c <= 0x5A else c for c in b.encode("utf-8", errors="surrogateescape"))
    return ba == bb


def _apmem_edit_lsec(fd: int, lsec: int, edit_fn: Any) -> None:
    pair = _apmem_read_at(fd, lsec * 1024, 1024)
    cur, seq = _apmem_pick_copy(pair, lsec)
    if cur == 1:
        work = bytearray(pair[512:1024])
    elif cur == 0:
        work = bytearray(pair[0:512])
    else:
        work = bytearray(512)
        work[8] = lsec & 0xFF
    new_seq = (seq + 1) & 0xFFFFFFFF
    if not edit_fn(work, new_seq):
        return
    _apmem_sec_seal(work, lsec, new_seq)
    target = 1 if cur == 0 else 0
    _apmem_write_at(fd, (lsec * 2 + target) * 512, bytes(work))


def _apmem_pack_fixed_name(name: Optional[str]) -> bytes:
    if not name:
        return b"\x00" * _APMEM_FOCUS_CAP
    raw = name.encode("utf-8")[: _APMEM_FOCUS_CAP - 1]
    return raw + b"\x00" * (_APMEM_FOCUS_CAP - len(raw))


def _apmem_unpack_fixed_name(raw: bytes) -> str:
    nul = raw.find(0)
    if nul >= 0:
        raw = raw[:nul]
    return raw.decode("utf-8", errors="surrogateescape")


def _apmem_file_exists_exact(dir_path: Path, name: str, size_tag: int) -> bool:
    if not name:
        return False
    size_tag &= 0xFFFFFFFF
    cand = dir_path / name
    try:
        st = os.lstat(cand)
        if (st.st_mode & 0o170000) == 0o100000:
            return (st.st_size & 0xFFFFFFFF) == size_tag
    except FileNotFoundError:
        pass
    except NotADirectoryError:
        return False
    try:
        with os.scandir(dir_path) as it:
            for ent in it:
                if _apmem_ascii_eq_ci(ent.name, name):
                    try:
                        st2 = ent.stat(follow_symlinks=False)
                    except FileNotFoundError:
                        return False
                    return (st2.st_mode & 0o170000) == 0o100000 and (st2.st_size & 0xFFFFFFFF) == size_tag
    except FileNotFoundError:
        return False
    return False


def _validate_apmem_journal_names(
    dir_path: Path, j_old_name: str, j_new_name: str, *, check_symlinks: bool
) -> str:
    """Validate binary .autoplay.state journal filenames, stem parity, extensions, and symlink safety."""
    if not j_old_name or not j_new_name:
        raise ValueError("Empty filename in .autoplay.state migration journal")
    p_old = Path(j_old_name)
    p_new = Path(j_new_name)
    if p_old.name != j_old_name or p_new.name != j_new_name:
        raise ValueError(f"Non-basename path in .autoplay.state migration journal: {j_old_name!r} -> {j_new_name!r}")
    ext_old = p_old.suffix.lower()
    ext_new = p_new.suffix.lower()
    if ext_old not in (".wav", ".mp3", ".m4a", ".m4b") or ext_new not in (".wav", ".mp3", ".m4a", ".m4b") or ext_old == ext_new:
        raise ValueError(f"Invalid audio extensions in .autoplay.state migration journal: {j_old_name!r} -> {j_new_name!r}")
    stem_old = j_old_name[: -len(p_old.suffix)]
    stem_new = j_new_name[: -len(p_new.suffix)]
    if not _is_valid_txn_stem(stem_old) or not _apmem_ascii_eq_ci(stem_old, stem_new):
        raise ValueError(f"Mismatched or unsafe stem in .autoplay.state migration journal: {j_old_name!r} -> {j_new_name!r}")
    if not _is_valid_txn_member(dir_path, j_old_name, stem_old, (".wav", ".mp3", ".m4a", ".m4b")):
        raise ValueError(f"Unsafe old_name {j_old_name!r} in .autoplay.state migration journal")
    if not _is_valid_txn_member(dir_path, j_new_name, stem_old, (".wav", ".mp3", ".m4a", ".m4b")):
        raise ValueError(f"Unsafe new_name {j_new_name!r} in .autoplay.state migration journal")
    cwx_name = f"{stem_new}.cwx"
    if not _is_valid_txn_member(dir_path, cwx_name, stem_old, (".cwx",)):
        raise ValueError(f"Unsafe derived CWX name {cwx_name!r} in .autoplay.state migration journal")
    if check_symlinks:
        for mname in (j_old_name, j_new_name, cwx_name):
            for cand_p in (dir_path / mname, dir_path / _apmem_bak_name(mname)):
                if os.path.islink(cand_p):
                    raise ValueError(f"Refusing symlink target in .autoplay.state recovery: {cand_p}")
    return cwx_name


def _apmem_edit_mig_hdr(
    fd: int,
    phase: int,
    flags: int = 0,
    old_h: int = 0,
    old_t: int = 0,
    new_h: int = 0,
    new_t: int = 0,
    orig_pos: int = 0,
    orig_new_pos: int = 0,
    old_name: Optional[str] = None,
    new_name: Optional[str] = None,
    apply_focus: bool = False,
) -> None:
    if phase == _APMEM_MIG_IDLE:
        want = b"\x00" * _APMEM_MIG_JOURNAL_BYTES
    else:
        want = struct.pack(
            _APMEM_MIG_FMT,
            phase & 0xFFFF,
            flags & 0xFFFF,
            old_h & 0xFFFFFFFF,
            old_t & 0xFFFFFFFF,
            new_h & 0xFFFFFFFF,
            new_t & 0xFFFFFFFF,
            orig_pos & 0xFFFFFFFF,
            orig_new_pos & 0xFFFFFFFF,
            _apmem_pack_fixed_name(old_name),
            _apmem_pack_fixed_name(new_name),
        )

    def _fn(sec: bytearray, _stamp: int) -> bool:
        cur_bytes = bytes(sec[_APMEM_OFF_MIG_JOURNAL : _APMEM_OFF_MIG_JOURNAL + _APMEM_MIG_JOURNAL_BYTES])
        changed = False
        if cur_bytes != want:
            sec[_APMEM_OFF_MIG_JOURNAL : _APMEM_OFF_MIG_JOURNAL + _APMEM_MIG_JOURNAL_BYTES] = want
            changed = True
        if apply_focus and old_name and new_name:
            if _apmem_ascii_eq_ci(_apmem_hdr_get_focus(sec), old_name):
                if _apmem_hdr_set_focus(sec, new_name):
                    changed = True
        return changed

    _apmem_edit_lsec(fd, 0, _fn)


def _apmem_recover_journal(
    fd: int,
    dir_path: Path,
    *,
    dir_synced: bool = False,
    sync_dir_fn: Optional[Callable[[Path], None]] = None,
) -> None:
    pair0 = _apmem_read_at(fd, 0, 1024)
    cur0, _ = _apmem_pick_copy(pair0, 0)
    if cur0 < 0:
        return
    sec0 = pair0[512:1024] if cur0 == 1 else pair0[0:512]
    (
        phase,
        flags,
        j_old_h,
        j_old_t,
        j_new_h,
        j_new_t,
        j_pos,
        j_orig_new_pos,
        raw_old_name,
        raw_new_name,
    ) = struct.unpack_from(_APMEM_MIG_FMT, sec0, _APMEM_OFF_MIG_JOURNAL)
    if phase not in (_APMEM_MIG_COPY, _APMEM_MIG_CLEAN):
        return
    if 0 not in raw_old_name or 0 not in raw_new_name:
        raise ValueError("Unterminated filename in .autoplay.state migration journal")
    j_old_name = _apmem_unpack_fixed_name(raw_old_name)
    j_new_name = _apmem_unpack_fixed_name(raw_new_name)
    check_fs = (flags & _APMEM_MIG_FLAG_CHECK_FS) != 0
    cwx_name = _validate_apmem_journal_names(dir_path, j_old_name, j_new_name, check_symlinks=check_fs)
    sync_fn = sync_dir_fn if sync_dir_fn is not None else _fsync_dir

    do_rollback = False
    new_present = True
    if check_fs:
        # Require a successful directory durability barrier BEFORE inspecting namespace state or resolving the journal.
        if not dir_synced:
            sync_fn(dir_path)
        old_bak_name = _apmem_bak_name(j_old_name)
        have_public_old = _apmem_file_exists_exact(dir_path, j_old_name, j_old_t)
        have_backup_old = _apmem_file_exists_exact(dir_path, old_bak_name, j_old_t)
        if have_public_old or have_backup_old:
            # Resumable rollback across EVERY individual mutation (including retries after source WAV was already
            # restored to j_old_name before a subsequent MP3/CWX restore or _fsync_dir failed).
            mutated_fs = False
            if not have_public_old:
                (dir_path / old_bak_name).replace(dir_path / j_old_name)
                mutated_fs = True
            else:
                old_bak_p = dir_path / old_bak_name
                if old_bak_p.exists() and not old_bak_p.is_dir():
                    old_bak_p.unlink()
                    mutated_fs = True
            if (flags & _APMEM_MIG_FLAG_HOST_TXN) != 0:
                new_bak = dir_path / _apmem_bak_name(j_new_name)
                new_pub = dir_path / j_new_name
                if (flags & _APMEM_MIG_FLAG_HAD_NEW) != 0:
                    if new_bak.exists() and not new_bak.is_dir():
                        new_bak.replace(new_pub)
                        mutated_fs = True
                else:
                    if new_bak.exists() and not new_bak.is_dir():
                        new_bak.replace(new_pub)
                        mutated_fs = True
                    elif new_pub.exists() and not new_pub.is_dir():
                        new_pub.unlink()
                        mutated_fs = True
                cwx_bak = dir_path / _apmem_bak_name(cwx_name)
                cwx_pub = dir_path / cwx_name
                if (flags & _APMEM_MIG_FLAG_HAD_CWX) != 0:
                    if cwx_bak.exists() and not cwx_bak.is_dir():
                        cwx_bak.replace(cwx_pub)
                        mutated_fs = True
                else:
                    if cwx_bak.exists() and not cwx_bak.is_dir():
                        cwx_bak.replace(cwx_pub)
                        mutated_fs = True
                    elif cwx_pub.exists() and not cwx_pub.is_dir():
                        cwx_pub.unlink()
                        mutated_fs = True
            if mutated_fs:
                sync_fn(dir_path)
            do_rollback = True
        else:
            if (flags & _APMEM_MIG_FLAG_HOST_TXN) != 0:
                cleaned_fwd = False
                for b_cand in (
                    dir_path / _apmem_bak_name(j_new_name),
                    dir_path / _apmem_bak_name(cwx_name),
                ):
                    if b_cand.exists() and not b_cand.is_dir():
                        b_cand.unlink()
                        cleaned_fwd = True
                if cleaned_fwd:
                    sync_fn(dir_path)
            new_present = _apmem_file_exists_exact(dir_path, j_new_name, j_new_t)

    if do_rollback:
        if j_new_h != 0:
            nlsec = _apmem_slot_lsec(j_new_h)
            _apmem_edit_lsec(
                fd, nlsec, lambda s, st: _apmem_slot_set(s, j_new_h, j_new_t, j_orig_new_pos, st, j_old_h, j_old_t)
            )
        if j_old_h != 0 and j_pos != 0:
            olsec = _apmem_slot_lsec(j_old_h)
            opair = _apmem_read_at(fd, olsec * 1024, 1024)
            ocur, _ = _apmem_pick_copy(opair, olsec)
            have_old_slot = (
                ocur >= 0
                and _apmem_slot_get(opair[512:1024] if ocur == 1 else opair[0:512], j_old_h, j_old_t) is not None
            )
            if not have_old_slot:
                _apmem_edit_lsec(fd, olsec, lambda s, st: _apmem_slot_set(s, j_old_h, j_old_t, j_pos, st))
        _apmem_edit_mig_hdr(fd, _APMEM_MIG_IDLE)
        return

    if not new_present:
        if j_old_h != 0:
            olsec = _apmem_slot_lsec(j_old_h)
            _apmem_edit_lsec(fd, olsec, lambda s, st: _apmem_slot_set(s, j_old_h, j_old_t, 0, st))
        if j_new_h != 0:
            nlsec = _apmem_slot_lsec(j_new_h)
            _apmem_edit_lsec(fd, nlsec, lambda s, st: _apmem_slot_set(s, j_new_h, j_new_t, j_orig_new_pos, st))
        _apmem_edit_mig_hdr(fd, _APMEM_MIG_IDLE)
        return

    if phase == _APMEM_MIG_COPY:
        target_pos = j_orig_new_pos if j_orig_new_pos != 0 else j_pos
        if j_new_h != 0 and target_pos != 0:
            nlsec = _apmem_slot_lsec(j_new_h)
            npair = _apmem_read_at(fd, nlsec * 1024, 1024)
            ncur, _ = _apmem_pick_copy(npair, nlsec)
            have_new = (
                ncur >= 0
                and _apmem_slot_get(npair[512:1024] if ncur == 1 else npair[0:512], j_new_h, j_new_t) is not None
            )
            if not have_new:
                _apmem_edit_lsec(
                    fd, nlsec, lambda s, st: _apmem_slot_set(s, j_new_h, j_new_t, target_pos, st, j_old_h, j_old_t)
                )
        _apmem_edit_mig_hdr(
            fd,
            _APMEM_MIG_CLEAN,
            flags,
            j_old_h,
            j_old_t,
            j_new_h,
            j_new_t,
            j_pos,
            j_orig_new_pos,
            j_old_name,
            j_new_name,
            apply_focus=False,
        )
    if j_old_h != 0:
        olsec = _apmem_slot_lsec(j_old_h)
        _apmem_edit_lsec(fd, olsec, lambda s, st: _apmem_slot_set(s, j_old_h, j_old_t, 0, st))
    want_focus = (flags & _APMEM_MIG_FLAG_FOCUS) != 0
    _apmem_edit_mig_hdr(
        fd,
        _APMEM_MIG_IDLE,
        old_name=j_old_name if want_focus else None,
        new_name=j_new_name if want_focus else None,
        apply_focus=want_focus,
    )


def _apmem_begin_migration(
    dir_path: Path,
    old_name: str,
    old_size_tag: int,
    new_name: str,
    new_size_tag: int,
    *,
    two_stage_check_fs: bool,
    _locked: bool = False,
    sync_dir_fn: Optional[Callable[[Path], None]] = None,
    host_txn: bool = False,
    had_new: bool = False,
    had_cwx: bool = False,
) -> bool:
    state_path = dir_path / _APMEM_STATE_NAME
    try:
        st_pre = os.lstat(state_path)
    except FileNotFoundError:
        return False
    if (st_pre.st_mode & 0o170000) != 0o100000 or st_pre.st_size != _APMEM_FILE_BYTES:
        return False
    old_size_tag &= 0xFFFFFFFF
    new_size_tag &= 0xFFFFFFFF
    lock_cm = contextlib.nullcontext() if _locked else _dst_publish_lock(dir_path / ".autoplay.state.lock")
    with lock_cm:
        try:
            st = os.lstat(state_path)
        except FileNotFoundError:
            return False
        if (st.st_mode & 0o170000) != 0o100000 or st.st_size != _APMEM_FILE_BYTES:
            return False
        fd = os.open(str(state_path), os.O_RDWR)
        try:
            _apmem_recover_journal(fd, dir_path, sync_dir_fn=sync_dir_fn)
            if _apmem_ascii_eq_ci(old_name, new_name) and old_size_tag == new_size_tag:
                return False
            _validate_apmem_journal_names(dir_path, old_name, new_name, check_symlinks=two_stage_check_fs)
            old_h = _apmem_name_hash(old_name)
            old_lsec = _apmem_slot_lsec(old_h)
            new_h = _apmem_name_hash(new_name)
            new_lsec = _apmem_slot_lsec(new_h)

            pair0 = _apmem_read_at(fd, 0, 1024)
            cur0, _ = _apmem_pick_copy(pair0, 0)
            focus_matches = False
            if cur0 >= 0:
                sec0 = pair0[512:1024] if cur0 == 1 else pair0[0:512]
                focus_matches = _apmem_ascii_eq_ci(_apmem_hdr_get_focus(sec0), old_name)

            opair = _apmem_read_at(fd, old_lsec * 1024, 1024)
            ocur, _ = _apmem_pick_copy(opair, old_lsec)
            old_pos: Optional[int] = None
            have_other_old_tag = False
            if ocur >= 0:
                osec = opair[512:1024] if ocur == 1 else opair[0:512]
                old_pos = _apmem_slot_get(osec, old_h, old_size_tag)
                if old_pos is None:
                    have_other_old_tag = _apmem_slot_has_hash(osec, old_h)

            npair = opair if new_lsec == old_lsec else _apmem_read_at(fd, new_lsec * 1024, 1024)
            ncur, _ = _apmem_pick_copy(npair, new_lsec)
            new_pos_val: Optional[int] = None
            if ncur >= 0:
                nsec = npair[512:1024] if ncur == 1 else npair[0:512]
                new_pos_val = _apmem_slot_get(nsec, new_h, new_size_tag)
            have_new = new_pos_val is not None and new_pos_val != 0
            orig_new_pos = new_pos_val if new_pos_val is not None else 0

            have_old = old_pos is not None and old_pos != 0
            migrate_focus = focus_matches and (have_old or not have_other_old_tag)
            if not have_old and not migrate_focus and not (two_stage_check_fs and host_txn):
                return False
            if not two_stage_check_fs and not have_old:
                if migrate_focus:
                    _apmem_edit_lsec(fd, 0, lambda s, _st: _apmem_hdr_set_focus(s, new_name))
                return True

            old_pos_u32 = old_pos if (old_pos is not None and have_old) else 0
            flags = (
                (_APMEM_MIG_FLAG_CHECK_FS if two_stage_check_fs else 0)
                | (_APMEM_MIG_FLAG_FOCUS if migrate_focus else 0)
                | (_APMEM_MIG_FLAG_HOST_TXN if (two_stage_check_fs and host_txn) else 0)
                | (_APMEM_MIG_FLAG_HAD_NEW if (two_stage_check_fs and host_txn and had_new) else 0)
                | (_APMEM_MIG_FLAG_HAD_CWX if (two_stage_check_fs and host_txn and had_cwx) else 0)
            )
            init_phase = _APMEM_MIG_COPY if (have_old and not have_new and old_pos_u32 != 0) else _APMEM_MIG_CLEAN
            _apmem_edit_mig_hdr(
                fd,
                init_phase,
                flags,
                old_h,
                old_size_tag,
                new_h,
                new_size_tag,
                old_pos_u32,
                orig_new_pos,
                old_name,
                new_name,
                apply_focus=(not two_stage_check_fs and migrate_focus),
            )
            if two_stage_check_fs:
                if init_phase == _APMEM_MIG_COPY:
                    _apmem_edit_lsec(
                        fd,
                        new_lsec,
                        lambda s, st: _apmem_slot_set(
                            s, new_h, new_size_tag, old_pos_u32, st, old_h, old_size_tag
                        ),
                    )
                    _apmem_edit_mig_hdr(
                        fd,
                        _APMEM_MIG_CLEAN,
                        flags,
                        old_h,
                        old_size_tag,
                        new_h,
                        new_size_tag,
                        old_pos_u32,
                        orig_new_pos,
                        old_name,
                        new_name,
                        apply_focus=False,
                    )
                return True
            _apmem_recover_journal(fd, dir_path, dir_synced=True, sync_dir_fn=sync_dir_fn)
            return True
        finally:
            os.close(fd)


def prepare_apmem_file_migration(
    dir_path: Path,
    old_name: str,
    old_size_tag: int,
    new_name: str,
    new_size_tag: int,
    *,
    _locked: bool = False,
    sync_dir_fn: Optional[Callable[[Path], None]] = None,
    host_txn: bool = False,
    had_new: bool = False,
    had_cwx: bool = False,
) -> bool:
    """Stage 1 (pre-unlink): copy {old_name, old_size_tag} -> {new_name, new_size_tag} and record WAL while retaining source."""
    return _apmem_begin_migration(
        dir_path,
        old_name,
        old_size_tag,
        new_name,
        new_size_tag,
        two_stage_check_fs=True,
        _locked=_locked,
        sync_dir_fn=sync_dir_fn,
        host_txn=host_txn,
        had_new=had_new,
        had_cwx=had_cwx,
    )


def finalize_apmem_file_migration(
    dir_path: Path,
    *,
    _locked: bool = False,
    _dir_synced: bool = False,
    _skip_txn_scan: bool = False,
    sync_dir_fn: Optional[Callable[[Path], None]] = None,
) -> None:
    """Stage 2 (post-unlink / rollback): recover any pending .openfw_txn markers and .autoplay.state journal."""
    if not dir_path.is_dir():
        return
    lock_cm = contextlib.nullcontext() if _locked else _dst_publish_lock(dir_path / ".autoplay.state.lock")
    with lock_cm:
        did_txn_sync = False
        if not _skip_txn_scan:
            did_txn_sync = _recover_dir_host_txns(
                dir_path, dir_synced=_dir_synced, sync_dir_fn=sync_dir_fn
            )
        state_path = dir_path / _APMEM_STATE_NAME
        try:
            st = os.lstat(state_path)
        except FileNotFoundError:
            return
        if (st.st_mode & 0o170000) != 0o100000 or st.st_size != _APMEM_FILE_BYTES:
            return
        fd = os.open(str(state_path), os.O_RDWR)
        try:
            _apmem_recover_journal(
                fd, dir_path, dir_synced=(_dir_synced or did_txn_sync), sync_dir_fn=sync_dir_fn
            )
        finally:
            os.close(fd)


def migrate_apmem_file_state(
    dir_path: Path,
    old_name: str,
    old_size_tag: int,
    new_name: str,
    new_size_tag: int,
) -> None:
    """Direct one-step exact-identity {old_name, old_size_tag} -> {new_name, new_size_tag} migration in dir/.autoplay.state."""
    _apmem_begin_migration(dir_path, old_name, old_size_tag, new_name, new_size_tag, two_stage_check_fs=False)


def _unwrap_fmt_chunk(body: bytes, csize: int, src_label: str = "WAV") -> Tuple[int, int, int, int, int, int]:
    """Parse a RIFF fmt chunk, unwrapping WAVE_FORMAT_EXTENSIBLE (0xFFFE) for PCM & IMA-ADPCM."""
    if len(body) < 16:
        raise ValueError(f"Malformed fmt chunk in {src_label}")
    ftag, ch, sr, _, ba, bits = struct.unpack_from("<HHIIHH", body, 0)
    spb = 1

    if ftag == 0xFFFE:
        if csize < 40 or len(body) < 40:
            raise ValueError(f"Truncated WAVE_FORMAT_EXTENSIBLE fmt chunk (csize={csize}) in {src_label}")
        cb_size, union_samples = struct.unpack_from("<HH", body, 16)
        if cb_size < 22:
            raise ValueError(f"Invalid WAVE_FORMAT_EXTENSIBLE cbSize={cb_size} in {src_label}")
        subformat = body[24:40]
        if subformat == _WAVE_SUBFORMAT_PCM:
            ftag = 0x0001
            spb = 1
        elif subformat == _WAVE_SUBFORMAT_IMA_ADPCM:
            ftag = 0x0011
            if ch not in (1, 2) or ba < ch * 4 or (ch == 2 and ((ba - 8) & 7) != 0):
                raise ValueError(f"Invalid IMA-ADPCM channel/block_align: ch={ch} ba={ba} in {src_label}")
            hdr_bytes = ch * 4
            calc_spb = ((ba - hdr_bytes) * 2) // ch + 1
            spb = calc_spb
            if len(body) >= 42 and cb_size >= 24:
                extra_spb = struct.unpack_from("<H", body, 40)[0]
                if extra_spb > 0:
                    if extra_spb != calc_spb:
                        raise ValueError(
                            f"Mismatched IMA-ADPCM samples_per_block={extra_spb} vs calc={calc_spb} in {src_label}"
                        )
                    spb = extra_spb
            elif union_samples > 0 and union_samples == calc_spb:
                spb = union_samples
        else:
            raise ValueError(f"Unsupported WAVE_FORMAT_EXTENSIBLE SubFormat {subformat.hex()} in {src_label}")
    elif ftag == 0x0011:
        if ch not in (1, 2) or ba < ch * 4 or (ch == 2 and ((ba - 8) & 7) != 0):
            raise ValueError(f"Invalid IMA-ADPCM channel/block_align: ch={ch} ba={ba} in {src_label}")
        hdr_bytes = ch * 4
        calc_spb = ((ba - hdr_bytes) * 2) // ch + 1
        spb = calc_spb
        if len(body) >= 20:
            cb_size, hdr_spb = struct.unpack_from("<HH", body, 16)
            if cb_size >= 2 and hdr_spb > 0:
                if hdr_spb != calc_spb:
                    raise ValueError(
                        f"Mismatched IMA-ADPCM samples_per_block={hdr_spb} vs calc={calc_spb} in {src_label}"
                    )
                spb = hdr_spb

    return ftag, ch, sr, ba, bits, spb


def normalize_ffmpeg_wav_to_dst(src_wav: Path, dst_wav: Path, pcm: bool = False) -> None:
    """Rewrite an ffmpeg WAV stream into a canonical 60-byte IMA-ADPCM (or 44-byte PCM) WAV atomically."""
    file_size = src_wav.stat().st_size
    if file_size < 44:
        raise ValueError(f"Truncated WAV produced by ffmpeg: {src_wav}")

    with open(src_wav, "rb") as f:
        riff = f.read(12)
        if len(riff) != 12 or riff[:4] != b"RIFF" or riff[8:12] != b"WAVE":
            raise ValueError(f"Invalid RIFF/WAVE header in {src_wav}")

        fmt_info: Optional[Tuple[int, int, int, int, int, int, int]] = None
        fact_samples: Optional[int] = None
        data_offset: Optional[int] = None
        data_size = 0

        pos = 12
        while pos < file_size:
            f.seek(pos)
            ch_hdr = f.read(8)
            if len(ch_hdr) < 8:
                raise ValueError(f"Truncated RIFF chunk header at offset {pos} in {src_wav}")
            cid = ch_hdr[:4]
            csize = struct.unpack_from("<I", ch_hdr, 4)[0]
            payload_off = pos + 8
            if payload_off + csize > file_size:
                raise ValueError(
                    f"Truncated {cid!r} chunk in {src_wav}: need {payload_off + csize} B, file size is {file_size} B"
                )
            if cid == b"fmt ":
                want_fmt = min(csize, 64)
                body = f.read(want_fmt)
                if len(body) != want_fmt:
                    raise ValueError(f"Truncated fmt chunk payload in {src_wav}")
                ftag, ch, sr, ba, bits, spb = _unwrap_fmt_chunk(body, csize, src_label=str(src_wav))
                fmt_info = (ftag, ch, sr, ba, bits, spb, csize)
            elif cid == b"fact":
                if csize < 4:
                    raise ValueError(f"Truncated fact chunk (size={csize}) in {src_wav}")
                fact_raw = f.read(4)
                if len(fact_raw) != 4:
                    raise ValueError(f"Short read on fact chunk in {src_wav}")
                fact_samples = struct.unpack_from("<I", fact_raw, 0)[0]
            elif cid == b"data":
                data_offset = payload_off
                data_size = csize
                break
            step = csize + (csize & 1)
            pos = payload_off + step

        if fmt_info is None or data_offset is None:
            raise ValueError(f"Missing fmt or data chunk in {src_wav}")

        ftag, ch, sr, ba, bits, spb, _ = fmt_info
        if pcm:
            if ftag != 1 or bits != 16 or ch not in (1, 2) or ba != ch * 2:
                raise ValueError(f"Expected PCM WAV, got fmt=0x{ftag:04x} ch={ch} ba={ba} bits={bits}")
            if data_size % ba != 0:
                raise ValueError(
                    f"Incomplete PCM sample frame in {src_wav}: data_size={data_size}, block_align={ba}"
                )
            if data_size < ba:
                raise ValueError(f"Converted output has zero audio frames for {src_wav}")
            hdr = build_pcm_header_44(sr, ch, data_size)
        else:
            if ftag != 0x0011 or bits != 4 or ch not in (1, 2) or ba <= 0 or ba > 4096:
                raise ValueError(f"Unexpected IMA-ADPCM params: fmt=0x{ftag:04x} ch={ch} ba={ba} bits={bits}")
            if spb > 4096 // ch:
                raise ValueError(f"samples_per_block={spb} exceeds firmware 4096-sample decode buffer for ch={ch}")
            if data_size % ba != 0:
                raise ValueError(
                    f"Incomplete IMA-ADPCM block in {src_wav}: data_size={data_size}, block_align={ba}"
                )
            full_blocks = data_size // ba
            if full_blocks == 0:
                raise ValueError(f"Converted output has zero audio frames for {src_wav}")
            if fact_samples is not None:
                max_frames = full_blocks * spb
                if fact_samples == 0 or fact_samples > max_frames:
                    raise ValueError(
                        f"Inconsistent fact sample count {fact_samples} for {full_blocks} blocks (max {max_frames}) in {src_wav}"
                    )
                true_frames = fact_samples
            else:
                true_frames = full_blocks * spb
            hdr = build_ima_adpcm_header_60(sr, ch, ba, spb, true_frames, data_size)

        if len(hdr) + data_size > MAX_WAV_FILE_BYTES:
            raise ValueError(f"Normalized WAV size {len(hdr) + data_size} exceeds 2 GiB limit ({MAX_WAV_FILE_BYTES})")

        dst_wav.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst_wav.parent / f".{dst_wav.name}.tmp.{os.getpid()}"
        try:
            with open(tmp, "wb") as out_f:
                out_f.write(hdr)
                f.seek(data_offset)
                rem = data_size
                written = 0
                while rem > 0:
                    chunk = f.read(min(1024 * 1024, rem))
                    if not chunk:
                        raise ValueError(
                            f"Short read while copying audio data from {src_wav} ({written}/{data_size} B)"
                        )
                    out_f.write(chunk)
                    rem -= len(chunk)
                    written += len(chunk)
                if written != data_size:
                    raise ValueError(f"Short copy from {src_wav}: {written}/{data_size} B")
                out_f.flush()
                os.fsync(out_f.fileno())
            tmp.replace(dst_wav)
        except Exception:
            tmp.unlink(missing_ok=True)
            raise


def write_ima_adpcm_wav_from_pcm_samples(
    dst_wav: Path,
    samples: Sequence[int],
    sample_rate: int,
    channels: int,
    pcm: bool = False,
) -> None:
    """Cleanroom Python WAV writer (mono or interleaved stereo) without needing ffmpeg."""
    if channels not in (1, 2):
        raise ValueError(f"channels must be 1 or 2, got {channels}")
    if len(samples) < channels:
        raise ValueError("Input PCM samples contain zero audio frames")
    if sample_rate not in VALID_DAC_RATES:
        raise ValueError(f"Unsupported DAC sample rate: {sample_rate}")
    if pcm:
        arr = array.array("h", (max(-32768, min(32767, int(s))) for s in samples))
        if sys.byteorder != "little":
            arr.byteswap()
        data = arr.tobytes()
        hdr = build_pcm_header_44(sample_rate, channels, len(data))
        _atomic_write_bytes(dst_wav, hdr + data)
        return

    if channels == 1:
        adpcm, frames = encode_ima_adpcm_mono(samples)
        ba = IMA_MONO_BLOCK_ALIGN
    else:
        adpcm, frames = encode_ima_adpcm_stereo(samples)
        ba = IMA_STEREO_BLOCK_ALIGN
    hdr = build_ima_adpcm_header_60(sample_rate, channels, ba, IMA_SAMPLES_PER_BLOCK, frames, len(adpcm))
    _atomic_write_bytes(dst_wav, hdr + adpcm)


def _wav_duration_ms_header(wav_path: Path) -> int:
    """Compute WAV duration in ms using bounded RIFF chunk header reads (zero payload allocation)."""
    try:
        fsize = wav_path.stat().st_size
        with wav_path.open("rb") as f:
            riff = f.read(12)
            if len(riff) < 12 or riff[:4] != b"RIFF" or riff[8:12] != b"WAVE":
                return 0
            pos = 12
            fmt_info = None
            fact_samples = 0
            data_size = None
            while pos + 8 <= fsize:
                f.seek(pos)
                ch_hdr = f.read(8)
                if len(ch_hdr) < 8:
                    break
                cid = ch_hdr[:4]
                csz = struct.unpack_from("<I", ch_hdr, 4)[0]
                payload = pos + 8
                if cid == b"fmt " and csz >= 16:
                    body = f.read(min(csz, 64))
                    try:
                        fmt_info = _unwrap_fmt_chunk(body, csz, src_label=str(wav_path))
                    except ValueError:
                        return 0
                elif cid == b"fact" and csz >= 4:
                    fb = f.read(4)
                    if len(fb) == 4:
                        fact_samples = struct.unpack_from("<I", fb, 0)[0]
                elif cid == b"data":
                    data_size = min(csz, max(0, fsize - payload))
                    break
                pos = payload + csz + (csz & 1)
    except OSError:
        return 0
    if fmt_info is None or data_size is None:
        return 0
    ftag, ch, sr, ba, bits, spb = fmt_info
    if sr <= 0 or ba <= 0 or ch <= 0:
        return 0
    if ftag == 0x0011 and fact_samples > 0:
        return int(round((fact_samples * 1000.0) / sr))
    if ftag == 1 and bits in (8, 16, 24, 32):
        frames = data_size // ba
        return int(round((frames * 1000.0) / sr))
    if ftag == 0x0011 and spb > 0:
        frames = (data_size // ba) * spb
        return int(round((frames * 1000.0) / sr))
    return 0


def _read_uncompressed_pcm_wav(wav_path: Path) -> Optional[Tuple[int, int, List[int]]]:
    """Read an uncompressed 16-bit PCM WAV if simple (for ffmpeg-less fallback)."""
    raw = wav_path.read_bytes()
    if len(raw) < 44 or raw[:4] != b"RIFF" or raw[8:12] != b"WAVE":
        return None
    off = 12
    fmt_info = None
    data_bytes = b""
    while off + 8 <= len(raw):
        cid = raw[off : off + 4]
        csz = struct.unpack_from("<I", raw, off + 4)[0]
        body = raw[off + 8 : off + 8 + csz]
        if cid == b"fmt " and len(body) >= 16:
            try:
                fmt_info = _unwrap_fmt_chunk(body, csz, src_label=str(wav_path))
            except ValueError:
                return None
        elif cid == b"data":
            data_bytes = body
            break
        off += 8 + csz + (csz & 1)
    if fmt_info is None:
        return None
    ftag, ch, sr, _, bits, _ = fmt_info
    if ftag != 1 or bits != 16 or ch not in (1, 2):
        return None
    arr = array.array("h")
    arr.frombytes(data_bytes[: len(data_bytes) & ~1])
    if sys.byteorder != "little":
        arr.byteswap()
    return sr, ch, list(arr)


def _resample_or_remix_pcm(samples: List[int], src_sr: int, src_ch: int, dst_sr: int, dst_ch: int) -> List[int]:
    """Minimal linear-interpolation fallback for pure-Python PCM WAV input when ffmpeg is absent."""
    # Convert to stereo/mono frames first
    frames_in = len(samples) // src_ch
    if frames_in == 0:
        return []
    if src_ch == dst_ch:
        ch_samples = samples
    elif src_ch == 1 and dst_ch == 2:
        ch_samples = []
        for s in samples:
            ch_samples.append(s)
            ch_samples.append(s)
    else:  # src_ch == 2 and dst_ch == 1
        ch_samples = [(samples[i * 2] + samples[i * 2 + 1]) // 2 for i in range(frames_in)]

    if src_sr == dst_sr:
        return ch_samples

    frames_out = max(1, int(round(frames_in * dst_sr / src_sr)))
    out: List[int] = []
    for fo in range(frames_out):
        pos = fo * (src_sr / dst_sr)
        i0 = min(frames_in - 1, int(pos))
        i1 = min(frames_in - 1, i0 + 1)
        frac = pos - i0
        for c in range(dst_ch):
            v0 = ch_samples[i0 * dst_ch + c]
            v1 = ch_samples[i1 * dst_ch + c]
            out.append(int(round(v0 + (v1 - v0) * frac)))
    return out


def _convert_pcm_wav_streaming(
    src_wav: Path,
    dst_wav: Path,
    dst_sr: int,
    dst_ch: int,
    pcm: bool = False,
) -> None:
    """Bounded-memory streaming PCM WAV converter for the ffmpeg-absent fallback path."""
    if dst_ch not in (1, 2):
        raise ValueError(f"channels must be 1 or 2, got {dst_ch}")
    if dst_sr not in VALID_DAC_RATES:
        raise ValueError(f"Unsupported DAC sample rate: {dst_sr}")

    fsize = src_wav.stat().st_size
    fmt_info = None
    data_off: Optional[int] = None
    data_size = 0
    with src_wav.open("rb") as sf:
        riff = sf.read(12)
        if len(riff) < 12 or riff[:4] != b"RIFF" or riff[8:12] != b"WAVE":
            raise RuntimeError(f"ffmpeg not found and {src_wav} is not 16-bit PCM WAV")
        pos = 12
        while pos < fsize:
            sf.seek(pos)
            ch_hdr = sf.read(8)
            if len(ch_hdr) < 8:
                raise ValueError(f"Truncated RIFF chunk header at offset {pos} in {src_wav}")
            cid = ch_hdr[:4]
            csz = struct.unpack_from("<I", ch_hdr, 4)[0]
            payload = pos + 8
            if payload + csz > fsize:
                raise ValueError(
                    f"Truncated {cid!r} chunk in {src_wav}: need {payload + csz} B, file size is {fsize} B"
                )
            if cid == b"fmt " and csz >= 16:
                body = sf.read(min(csz, 64))
                try:
                    fmt_info = _unwrap_fmt_chunk(body, csz, src_label=str(src_wav))
                except ValueError:
                    fmt_info = None
                    break
            elif cid == b"data":
                data_off = payload
                data_size = csz
                break
            pos = payload + csz + (csz & 1)

        if fmt_info is None or data_off is None:
            raise RuntimeError(f"ffmpeg not found and {src_wav} is not 16-bit PCM WAV")
        ftag, src_ch, src_sr, _, bits, _ = fmt_info
        if ftag != 1 or bits != 16 or src_ch not in (1, 2) or src_sr <= 0:
            raise RuntimeError(f"ffmpeg not found and {src_wav} is not 16-bit PCM WAV")

        src_frame_bytes = src_ch * 2
        if data_size % src_frame_bytes != 0:
            raise ValueError(
                f"Incomplete PCM sample frame in {src_wav}: data_size={data_size}, block_align={src_frame_bytes}"
            )
        frames_in = data_size // src_frame_bytes
        if frames_in == 0:
            raise ValueError(f"Input WAV has zero audio frames: {src_wav}")

        frames_out = frames_in if src_sr == dst_sr else max(1, int(round(frames_in * dst_sr / src_sr)))
        if pcm:
            out_data_sz = frames_out * dst_ch * 2
            if 44 + out_data_sz > MAX_WAV_FILE_BYTES:
                raise ValueError(f"Output WAV size {44 + out_data_sz} exceeds 2 GiB limit ({MAX_WAV_FILE_BYTES})")
            hdr_init = build_pcm_header_44(dst_sr, dst_ch, out_data_sz)
            ba = dst_ch * 2
        else:
            ba = IMA_MONO_BLOCK_ALIGN if dst_ch == 1 else IMA_STEREO_BLOCK_ALIGN
            total_blocks = (frames_out + IMA_SAMPLES_PER_BLOCK - 1) // IMA_SAMPLES_PER_BLOCK
            if 60 + total_blocks * ba > MAX_WAV_FILE_BYTES:
                raise ValueError(f"Output WAV size {60 + total_blocks * ba} exceeds 2 GiB limit ({MAX_WAV_FILE_BYTES})")
            hdr_init = build_ima_adpcm_header_60(
                dst_sr, dst_ch, ba, IMA_SAMPLES_PER_BLOCK, frames_out, total_blocks * ba
            )

        dst_wav.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst_wav.parent / f".{dst_wav.name}.tmp.{os.getpid()}"
        chunk_frames = 32 * IMA_SAMPLES_PER_BLOCK  # 16,160 frames (~32 blocks, < 256 KiB RAM)
        max_in_window = 16384  # cap single sf.read() regardless of src_sr header value
        step_idx = 0
        idx_l = 0
        idx_r = 0
        adpcm_written = 0
        adpcm_pending = array.array("h")
        is_first_adpcm_chunk = True
        ratio = src_sr / dst_sr

        def _flush_adpcm_buf(df: Any, flush_all: bool) -> None:
            nonlocal step_idx, idx_l, idx_r, adpcm_written, is_first_adpcm_chunk
            blk_samples = IMA_SAMPLES_PER_BLOCK * dst_ch
            if flush_all:
                take = len(adpcm_pending)
            else:
                take = (len(adpcm_pending) // blk_samples) * blk_samples
            if take <= 0:
                return
            chunk = adpcm_pending[:take]
            del adpcm_pending[:take]
            if dst_ch == 1:
                blk, step_idx = _encode_ima_adpcm_mono_chunk(
                    chunk, step_idx, init_step=is_first_adpcm_chunk
                )
            else:
                blk, idx_l, idx_r = _encode_ima_adpcm_stereo_chunk(
                    chunk, idx_l, idx_r, init_step=is_first_adpcm_chunk
                )
            is_first_adpcm_chunk = False
            df.write(blk)
            adpcm_written += len(blk)

        try:
            with open(tmp, "wb") as df:
                df.write(hdr_init)
                if src_sr == dst_sr or ratio <= 256.0:
                    sub_chunk_out = (
                        chunk_frames
                        if src_sr == dst_sr
                        else max(1, min(chunk_frames, int(max_in_window / ratio)))
                    )
                    for fo_start in range(0, frames_out, sub_chunk_out):
                        fo_end = min(frames_out, fo_start + sub_chunk_out)
                        if src_sr == dst_sr:
                            i0_min = fo_start
                            i1_max = fo_end - 1
                        else:
                            i0_min = max(0, min(frames_in - 1, int(fo_start * ratio) - 1))
                            i1_max = min(frames_in - 1, int((fo_end - 1) * ratio) + 1)
                        sf.seek(data_off + i0_min * src_frame_bytes)
                        raw_chunk = sf.read((i1_max - i0_min + 1) * src_frame_bytes)
                        src_arr = array.array("h")
                        src_arr.frombytes(raw_chunk[: len(raw_chunk) & ~1])
                        if sys.byteorder != "little":
                            src_arr.byteswap()
                        avail_in = len(src_arr) // src_ch
                        if avail_in <= 0:
                            raise ValueError(f"Input WAV truncated during read: {src_wav}")

                        if src_ch == dst_ch:
                            ch_arr = src_arr
                        elif src_ch == 1 and dst_ch == 2:
                            ch_arr = array.array("h")
                            for s in src_arr:
                                ch_arr.append(s)
                                ch_arr.append(s)
                        else:  # src_ch == 2 and dst_ch == 1
                            ch_arr = array.array(
                                "h", ((src_arr[i * 2] + src_arr[i * 2 + 1]) // 2 for i in range(avail_in))
                            )

                        if src_sr == dst_sr:
                            out_arr = ch_arr
                        else:
                            out_arr = array.array("h")
                            for fo in range(fo_start, fo_end):
                                pos_f = fo * ratio
                                g0 = min(frames_in - 1, int(pos_f))
                                g1 = min(frames_in - 1, g0 + 1)
                                frac = pos_f - g0
                                li0 = max(0, min(avail_in - 1, g0 - i0_min))
                                li1 = max(0, min(avail_in - 1, g1 - i0_min))
                                for c in range(dst_ch):
                                    v0 = ch_arr[li0 * dst_ch + c]
                                    v1 = ch_arr[li1 * dst_ch + c]
                                    s_val = int(round(v0 + (v1 - v0) * frac))
                                    out_arr.append(max(-32768, min(32767, s_val)))

                        if pcm:
                            if sys.byteorder != "little":
                                out_arr.byteswap()
                            df.write(out_arr.tobytes())
                        else:
                            adpcm_pending.extend(out_arr)
                            _flush_adpcm_buf(df, flush_all=False)
                else:
                    # Extreme downsample ratio (e.g. malformed high-rate header): read <=2 frames per output frame
                    for fo in range(frames_out):
                        pos_f = fo * ratio
                        g0 = min(frames_in - 1, int(pos_f))
                        g1 = min(frames_in - 1, g0 + 1)
                        frac = pos_f - g0
                        want_in = 2 if g1 > g0 else 1
                        sf.seek(data_off + g0 * src_frame_bytes)
                        raw_pair = sf.read(want_in * src_frame_bytes)
                        src_arr = array.array("h")
                        src_arr.frombytes(raw_pair[: len(raw_pair) & ~1])
                        if sys.byteorder != "little":
                            src_arr.byteswap()
                        avail_in = len(src_arr) // src_ch
                        if avail_in <= 0:
                            raise ValueError(f"Input WAV truncated during read: {src_wav}")
                        out_arr = array.array("h")
                        idx0 = 0
                        idx1 = 1 if avail_in > 1 else 0
                        if src_ch == dst_ch:
                            for c in range(dst_ch):
                                v0 = src_arr[idx0 * src_ch + c]
                                v1 = src_arr[idx1 * src_ch + c]
                                out_arr.append(max(-32768, min(32767, int(round(v0 + (v1 - v0) * frac)))))
                        elif src_ch == 1 and dst_ch == 2:
                            v0 = src_arr[idx0]
                            v1 = src_arr[idx1]
                            sv = max(-32768, min(32767, int(round(v0 + (v1 - v0) * frac))))
                            out_arr.append(sv)
                            out_arr.append(sv)
                        else:  # src_ch == 2 and dst_ch == 1
                            v0 = (src_arr[idx0 * 2] + src_arr[idx0 * 2 + 1]) // 2
                            v1 = (src_arr[idx1 * 2] + src_arr[idx1 * 2 + 1]) // 2
                            out_arr.append(max(-32768, min(32767, int(round(v0 + (v1 - v0) * frac)))))
                        if pcm:
                            if sys.byteorder != "little":
                                out_arr.byteswap()
                            df.write(out_arr.tobytes())
                        else:
                            adpcm_pending.extend(out_arr)
                            if len(adpcm_pending) >= IMA_SAMPLES_PER_BLOCK * dst_ch:
                                _flush_adpcm_buf(df, flush_all=False)

                if not pcm:
                    _flush_adpcm_buf(df, flush_all=True)
                    if adpcm_written != total_blocks * ba:
                        df.seek(0)
                        df.write(
                            build_ima_adpcm_header_60(
                                dst_sr, dst_ch, ba, IMA_SAMPLES_PER_BLOCK, frames_out, adpcm_written
                            )
                        )
                df.flush()
                os.fsync(df.fileno())
            tmp.replace(dst_wav)
        except Exception:
            tmp.unlink(missing_ok=True)
            raise


# ---------------------------------------------------------------------------
# Metadata Probing & Source Planning
# ---------------------------------------------------------------------------

def _probe_with_ffprobe(path: Path) -> Optional[Dict[str, Any]]:
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        return None
    cmd = [
        ffprobe,
        "-v", "error",
        "-print_format", "json",
        "-show_format",
        "-show_streams",
        "-show_chapters",
        str(path),
    ]
    res = subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return json.loads(res.stdout)


def _extract_tags_ci(probe: Optional[Dict[str, Any]]) -> Dict[str, str]:
    tags: Dict[str, str] = {}
    if not probe:
        return tags
    for s in probe.get("streams") or []:
        if s.get("codec_type") == "audio":
            for k, v in (s.get("tags") or {}).items():
                if v is not None:
                    tags.setdefault(str(k).casefold(), str(v).strip())
    fmt = probe.get("format") or {}
    for k, v in (fmt.get("tags") or {}).items():
        if v is not None:
            tags.setdefault(str(k).casefold(), str(v).strip())
    return tags


def _parse_int_pair(val: Optional[str]) -> Optional[int]:
    if not val:
        return None
    m = re.match(r"^\s*(\d+)", val)
    return int(m.group(1)) if m else None


def _find_sibling_subtitle(audio_path: Path) -> Optional[Path]:
    stem_exact = audio_path.stem
    stem_cf = stem_exact.casefold()
    exact_by_ext: Dict[str, Path] = {}
    ci_by_ext: Dict[str, Path] = {}
    ci_stems: set[str] = set()
    audio_ci_stems: set[str] = set()
    for p in sorted(audio_path.parent.iterdir()):
        if not p.is_file():
            continue
        ext_cf = p.suffix.lower()
        if ext_cf in AUDIO_EXTS and p.stem.casefold() == stem_cf:
            audio_ci_stems.add(p.stem)
        if ext_cf not in SUBTITLE_EXTS:
            continue
        if p.stem == stem_exact:
            exact_by_ext[ext_cf] = p
        elif p.stem.casefold() == stem_cf:
            ci_by_ext[ext_cf] = p
            ci_stems.add(p.stem)
    for ext in SUBTITLE_EXTS:
        if ext in exact_by_ext:
            return exact_by_ext[ext]
    if len(ci_stems) == 1 and len(audio_ci_stems) == 1:
        for ext in SUBTITLE_EXTS:
            if ext in ci_by_ext:
                return ci_by_ext[ext]
    return None


def _collect_audio_files_in_dir(folder: Path) -> List[Path]:
    direct = sorted(
        (p for p in folder.iterdir() if p.is_file() and not p.name.startswith(".") and p.suffix.lower() in AUDIO_EXTS),
        key=lambda p: natural_sort_key(p.name),
    )
    nested: List[Path] = []
    for sub in sorted(
        (d for d in folder.iterdir() if d.is_dir() and not d.name.startswith(".")),
        key=lambda d: natural_sort_key(d.name),
    ):
        for p in sorted(sub.iterdir(), key=lambda x: natural_sort_key(x.name)):
            if p.is_file() and not p.name.startswith(".") and p.suffix.lower() in AUDIO_EXTS:
                nested.append(p)
    return direct + nested


def _valid_chapters(chapters: Sequence[Dict[str, Any]]) -> List[Tuple[float, float, Dict[str, Any]]]:
    """Return chapters with strictly positive duration (`end_time > start_time`)."""
    out: List[Tuple[float, float, Dict[str, Any]]] = []
    for ch in chapters:
        st = float(ch.get("start_time", 0.0))
        en = float(ch.get("end_time", st))
        if en > st:
            out.append((st, en, ch))
    return out


def _plan_collection_entries(
    group_files: Sequence[Path],
    probes: Dict[Path, Optional[Dict[str, Any]]],
    default_person: str,
    default_work_name: Optional[str],
    person_override: Optional[str],
    work_override: Optional[str],
    subtitles_override: Optional[Path],
    allow_single_sub_override: bool,
    preserve_dir_order: bool = False,
    split_chapters: bool = True,
) -> List[SourceItem]:
    use_dir_disc = preserve_dir_order and len({af.parent.resolve() for af in group_files}) > 1
    sub_rank: Dict[Path, int] = {}
    if use_dir_disc:
        abs_parents = [af.parent.resolve() for af in group_files]
        try:
            common_parent: Optional[Path] = Path(os.path.commonpath([str(p) for p in abs_parents]))
        except ValueError:
            common_parent = None
        for p in abs_parents:
            if p != common_parent and p not in sub_rank:
                sub_rank[p] = len(sub_rank) + 1

    raw_entries: List[Tuple[int, int, str, Path, Dict[str, str], int]] = []
    for pos_idx, af in enumerate(group_files, start=1):
        probe = probes.get(af)
        tags = _extract_tags_ci(probe)
        disc_tag = _parse_int_pair(tags.get("disc") or tags.get("discnumber")) or 0
        disc_no = disc_tag if disc_tag > 0 else (sub_rank.get(af.parent.resolve(), 0) if use_dir_disc else 0)
        trk_no = _parse_int_pair(tags.get("track") or tags.get("tracknumber"))
        dur_s = float(((probe or {}).get("format") or {}).get("duration") or 0.0)
        if dur_s <= 0.0 and af.suffix.lower() == ".wav":
            dur_ms_hdr = _wav_duration_ms_header(af)
            if dur_ms_hdr > 0:
                dur_s = dur_ms_hdr / 1000.0
        raw_entries.append((disc_no, trk_no if trk_no is not None else 10**9 + pos_idx, af.name, af, tags, int(round(dur_s * 1000.0))))

    raw_entries.sort(key=lambda e: (e[0], e[1], natural_sort_key(e[2])))

    coll_person = person_override
    coll_work = work_override
    if not coll_person:
        for _, _, _, _, tags, _ in raw_entries:
            cand = tags.get("album_artist") or tags.get("albumartist") or tags.get("artist") or tags.get("composer")
            if cand:
                coll_person = cand
                break
        if not coll_person:
            coll_person = default_person
    if not coll_work:
        for _, _, _, af, tags, _ in raw_entries:
            cand = tags.get("album") or (tags.get("title") if len(raw_entries) == 1 else None)
            if cand:
                coll_work = cand
                break
        if not coll_work:
            coll_work = default_work_name or raw_entries[0][3].stem

    items: List[SourceItem] = []
    next_seq = 1
    for disc_no, raw_trk, _, af, tags, dur_ms in raw_entries:
        probe = probes.get(af)
        valid_ch = _valid_chapters((probe or {}).get("chapters") or []) if split_chapters else []
        if valid_ch and (len(valid_ch) > 1 or af.suffix.lower() == ".m4b"):
            sub_path = (subtitles_override if (allow_single_sub_override and len(raw_entries) == 1) else None) or _find_sibling_subtitle(af)
            for idx_in_file, (st, en, ch) in enumerate(valid_ch, start=1):
                ctags = {str(k).casefold(): str(v).strip() for k, v in (ch.get("tags") or {}).items() if v is not None}
                ctitle = ctags.get("title") or f"Chapter {next_seq}"
                ch_dur_ms = max(1, int(round((en - st) * 1000.0)))
                items.append(
                    SourceItem(
                        source_path=af,
                        index=next_seq,
                        title=ctitle,
                        person=coll_person,
                        work=coll_work,
                        disc=disc_no,
                        start_sec=st,
                        end_sec=en,
                        duration_ms=ch_dur_ms,
                        subtitle_path=sub_path,
                        subtitle_slice=(int(round(st * 1000.0)), int(round(en * 1000.0))),
                    )
                )
                next_seq += 1
            continue

        item_idx = next_seq
        if len(raw_entries) == len([e for e in raw_entries if not _valid_chapters((probes.get(e[3]) or {}).get("chapters") or [])]):
            if (
                len({e[0] for e in raw_entries}) == 1
                and disc_no == 0
                and all(e[1] < 10**9 for e in raw_entries)
                and len({e[1] for e in raw_entries}) == len(raw_entries)
            ):
                item_idx = raw_trk
        raw_title = tags.get("title") or _strip_leading_track_num(af.stem) or af.stem
        sub_path = (subtitles_override if (allow_single_sub_override and len(raw_entries) == 1) else None) or _find_sibling_subtitle(af)
        items.append(
            SourceItem(
                source_path=af,
                index=item_idx,
                title=raw_title,
                person=coll_person,
                work=coll_work,
                disc=disc_no,
                duration_ms=dur_ms,
                subtitle_path=sub_path,
            )
        )
        next_seq += 1

    items.sort(key=lambda it: (it.disc, it.index, natural_sort_key(it.source_path.name)))
    return items


def plan_sources(
    inputs: Sequence[Path],
    mode: str = "auto",
    person_override: Optional[str] = None,
    work_override: Optional[str] = None,
    subtitles_override: Optional[Path] = None,
    probe_fn: Any = None,
    split_chapters: bool = True,
) -> Tuple[str, List[SourceItem]]:
    """Discover audio items, metadata fallbacks, chapters, and subtitle sidecars."""
    if not inputs:
        raise ValueError("No input files or folders provided")
    if probe_fn is None:
        probe_fn = _probe_with_ffprobe

    # Expand folders or loose file inputs into logical groups
    dir_groups: List[Tuple[str, List[Path]]] = []
    loose_files: List[Path] = []
    audio_files: List[Path] = []
    for inp in inputs:
        if inp.is_dir():
            collected = _collect_audio_files_in_dir(inp)
            if not collected:
                raise ValueError(f"No supported audio files found in {inp}")
            dir_groups.append((inp.name, collected))
            audio_files.extend(collected)
        elif inp.is_file():
            if inp.suffix.lower() not in AUDIO_EXTS:
                raise ValueError(f"Unsupported audio file extension: {inp}")
            loose_files.append(inp)
            audio_files.append(inp)
        else:
            raise FileNotFoundError(f"Input path does not exist: {inp}")

    if not audio_files:
        raise ValueError(f"No supported audio files found in {inputs}")

    probes: Dict[Path, Optional[Dict[str, Any]]] = {af: probe_fn(af) for af in audio_files}

    # Resolve auto mode across all discovered inputs
    resolved_mode = mode
    single_container = len(audio_files) == 1
    first_probe = probes[audio_files[0]]
    first_tags = _extract_tags_ci(first_probe)
    any_multi_chapters = any(len(_valid_chapters((p or {}).get("chapters") or [])) > 1 for p in probes.values())

    if resolved_mode == "auto":
        genre = first_tags.get("genre", "").casefold()
        is_m4b = any(p.suffix.lower() == ".m4b" for p in audio_files)
        dur_s = float(((first_probe or {}).get("format") or {}).get("duration") or 0.0)
        if dur_s <= 0.0 and audio_files[0].suffix.lower() == ".wav":
            dur_ms_hdr = _wav_duration_ms_header(audio_files[0])
            if dur_ms_hdr > 0:
                dur_s = dur_ms_hdr / 1000.0
        if is_m4b or any_multi_chapters or "audiobook" in genre or "spoken" in genre:
            resolved_mode = "books"
        elif single_container and dur_s >= 1800.0:
            resolved_mode = "books"
        else:
            resolved_mode = "music"

    default_person = "Unknown Author" if resolved_mode == "books" else "Unknown Artist"
    items: List[SourceItem] = []

    # If multiple directories are provided with a --book/--album override, merge them into one collection;
    # if only --author/--artist is overridden, preserve each directory as its own work.
    if dir_groups:
        if work_override:
            merged_files = [af for _, gfiles in dir_groups for af in gfiles]
            items.extend(
                _plan_collection_entries(
                    merged_files,
                    probes,
                    default_person=default_person,
                    default_work_name=dir_groups[0][0],
                    person_override=person_override,
                    work_override=work_override,
                    subtitles_override=subtitles_override,
                    allow_single_sub_override=(not loose_files and len(merged_files) == 1),
                    preserve_dir_order=True,
                    split_chapters=split_chapters,
                )
            )
        else:
            for dname, gfiles in dir_groups:
                items.extend(
                    _plan_collection_entries(
                        gfiles,
                        probes,
                        default_person=default_person,
                        default_work_name=dname,
                        person_override=person_override,
                        work_override=None,
                        subtitles_override=subtitles_override,
                        allow_single_sub_override=(not loose_files and len(dir_groups) == 1 and len(gfiles) == 1),
                        preserve_dir_order=True,
                        split_chapters=split_chapters,
                    )
                )

    if loose_files:
        non_chapter_loose: List[Path] = []
        chapter_offsets: Dict[Tuple[str, str], int] = {}
        for af in loose_files:
            probe = probes[af]
            valid_ch = _valid_chapters((probe or {}).get("chapters") or []) if split_chapters else []
            if valid_ch and (len(loose_files) == 1 or af.suffix.lower() == ".m4b" or len(valid_ch) > 1):
                tags = _extract_tags_ci(probe)
                person = (
                    person_override
                    or tags.get("album_artist")
                    or tags.get("albumartist")
                    or tags.get("artist")
                    or tags.get("composer")
                    or default_person
                )
                work = (
                    work_override
                    or tags.get("album")
                    or tags.get("title")
                    or af.stem
                )
                key = (_exfat_ci_key((person or "").strip()), _exfat_ci_key((work or "").strip()))
                base_idx = chapter_offsets.get(key, 0)
                sub_path = (subtitles_override if len(audio_files) == 1 else None) or _find_sibling_subtitle(af)
                for offset_i, (st, en, ch) in enumerate(valid_ch, start=1):
                    idx = base_idx + offset_i
                    ctags = {str(k).casefold(): str(v).strip() for k, v in (ch.get("tags") or {}).items() if v is not None}
                    ctitle = ctags.get("title") or f"Chapter {idx}"
                    dur_ms = max(1, int(round((en - st) * 1000.0)))
                    items.append(
                        SourceItem(
                            source_path=af,
                            index=idx,
                            title=ctitle,
                            person=person,
                            work=work,
                            start_sec=st,
                            end_sec=en,
                            duration_ms=dur_ms,
                            subtitle_path=sub_path,
                            subtitle_slice=(int(round(st * 1000.0)), int(round(en * 1000.0))),
                        )
                    )
                chapter_offsets[key] = base_idx + len(valid_ch)
            else:
                non_chapter_loose.append(af)

        if non_chapter_loose:
            if work_override:
                loose_groups = [non_chapter_loose]
            else:
                grouped_loose: Dict[Tuple[str, str], List[Path]] = {}
                for af in non_chapter_loose:
                    tags = _extract_tags_ci(probes.get(af))
                    p_cand = (
                        person_override
                        or tags.get("album_artist")
                        or tags.get("albumartist")
                        or tags.get("artist")
                        or tags.get("composer")
                        or default_person
                    )
                    w_cand = tags.get("album") or tags.get("title") or af.stem
                    grouped_loose.setdefault(
                        (_exfat_ci_key((p_cand or "").strip()), _exfat_ci_key((w_cand or "").strip())),
                        [],
                    ).append(af)
                loose_groups = list(grouped_loose.values())
            for lg in loose_groups:
                items.extend(
                    _plan_collection_entries(
                        lg,
                        probes,
                        default_person=default_person,
                        default_work_name=None,
                        person_override=person_override,
                        work_override=work_override,
                        subtitles_override=subtitles_override,
                        allow_single_sub_override=(len(audio_files) == 1),
                        split_chapters=split_chapters,
                    )
                )

    return resolved_mode, items


def _normalize_mp3_bitrate(
    bitrate: Optional[str],
    *,
    resolved_mode: str = "books",
    sample_rate: int = 16000,
    channels: int = 1,
) -> str:
    """Validate and normalize an MP3 Layer III bitrate (e.g. '48k', '128k') for sample_rate."""
    allowed = VALID_MP3_KBPS_MPEG1 if sample_rate >= 32000 else VALID_MP3_KBPS_MPEG2
    if bitrate is None:
        if resolved_mode == "books":
            kbps = 48 if (channels == 1 and sample_rate <= 24000) else 64
        else:
            kbps = 128 if sample_rate >= 32000 else 96
        return f"{kbps}k"

    s = str(bitrate).strip().lower()
    if s.endswith("kbps"):
        s = s[:-4].strip()
    elif s.endswith("k"):
        s = s[:-1].strip()
    elif s.isdigit() and int(s) >= 1000 and int(s) % 1000 == 0:
        s = str(int(s) // 1000)
    if not s.isdigit():
        raise ValueError(f"Invalid MP3 bitrate {bitrate!r} (expected e.g. '48k', '64k', '128k')")
    kbps = int(s)
    if kbps not in allowed:
        raise ValueError(
            f"Unsupported MP3 Layer III bitrate {kbps}k at {sample_rate} Hz; valid kbps: {list(allowed)}"
        )
    return f"{kbps}k"


MP3_MAX_FILE_BYTES = 0xFFFFFFFE
MP3_MAX_TOTAL_SAMPLES = 0xFFFF0000

_M2D_MP3_HALFRATE_KBPS = (
    (  # MPEG-2 / 2.5
        (0, 4, 8, 12, 16, 20, 24, 28, 32, 40, 48, 56, 64, 72, 80),
        (0, 4, 8, 12, 16, 20, 24, 28, 32, 40, 48, 56, 64, 72, 80),
        (0, 16, 24, 28, 32, 40, 48, 56, 64, 72, 80, 88, 96, 112, 128),
    ),
    (  # MPEG-1
        (0, 16, 20, 24, 28, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160),
        (0, 16, 24, 28, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192),
        (0, 16, 32, 48, 64, 80, 96, 112, 128, 144, 160, 176, 192, 208, 224),
    ),
)
_M2D_MP3_BASE_HZ = (44100, 48000, 32000)

_M2D_SCF_PART = (
    (6, 5, 5, 5, 6, 5, 5, 5, 6, 5, 7, 3, 11, 10, 0, 0, 7, 7, 7, 0, 6, 6, 6, 3, 8, 8, 5, 0),
    (8, 9, 6, 12, 6, 9, 9, 9, 6, 9, 12, 6, 15, 18, 0, 0, 6, 15, 12, 0, 6, 12, 9, 6, 6, 18, 9, 0),
    (9, 9, 6, 12, 9, 9, 9, 9, 9, 9, 12, 6, 18, 18, 0, 0, 12, 12, 12, 0, 12, 9, 9, 6, 15, 12, 9, 0),
)
_M2D_SCFC_DEC = (0, 1, 2, 3, 12, 5, 6, 7, 9, 10, 11, 13, 14, 15, 18, 19)
_M2D_SCF_MOD = (5, 5, 4, 4, 5, 5, 4, 1, 4, 3, 1, 1, 5, 6, 6, 1, 4, 4, 4, 1, 4, 3, 1, 1)
_M2D_L12_BA_TAB = (
    0, 17, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
    0, 17, 18, 3, 19, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 16,
    0, 17, 18, 3, 19, 4, 5, 16,
    0, 17, 18, 16,
    0, 17, 18, 19, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    0, 17, 18, 3, 19, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
)
_M2D_L3_SFB_LONG = (
    (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32, 38, 46, 52, 60, 68, 58, 54, 0),
    (12, 12, 12, 12, 12, 12, 16, 20, 24, 28, 32, 40, 48, 56, 64, 76, 90, 2, 2, 2, 2, 2, 0),
    (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32, 38, 46, 52, 60, 68, 58, 54, 0),
    (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 18, 22, 26, 32, 38, 46, 54, 62, 70, 76, 36, 0),
    (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32, 38, 46, 52, 60, 68, 58, 54, 0),
    (4, 4, 4, 4, 4, 4, 6, 6, 8, 8, 10, 12, 16, 20, 24, 28, 34, 42, 50, 54, 76, 158, 0),
    (4, 4, 4, 4, 4, 4, 6, 6, 6, 8, 10, 12, 16, 18, 22, 28, 34, 40, 46, 54, 54, 192, 0),
    (4, 4, 4, 4, 4, 4, 6, 6, 8, 10, 12, 16, 20, 24, 30, 38, 46, 56, 68, 84, 102, 26, 0),
)
_M2D_L3_SFB_SHORT = (
    (4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
    (8,8,8,8,8,8,8,8,8,12,12,12,16,16,16,20,20,20,24,24,24,28,28,28,36,36,36,2,2,2,2,2,2,2,2,2,26,26,26,0),
    (4,4,4,4,4,4,4,4,4,6,6,6,6,6,6,8,8,8,10,10,10,14,14,14,18,18,18,26,26,26,32,32,32,42,42,42,18,18,18,0),
    (4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,32,32,32,44,44,44,12,12,12,0),
    (4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
    (4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,22,22,22,30,30,30,56,56,56,0),
    (4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,6,6,6,10,10,10,12,12,12,14,14,14,16,16,16,20,20,20,26,26,26,66,66,66,0),
    (4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,12,12,12,16,16,16,20,20,20,26,26,26,34,34,34,42,42,42,12,12,12,0),
)
_M2D_L3_SFB_MIXED = (
    (6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
    (12,12,12,12,12,12,12,12,12,16,16,16,20,20,20,24,24,24,28,28,28,36,36,36,2,2,2,2,2,2,2,2,2,26,26,26,0),
    (6,6,6,6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,14,14,14,18,18,18,26,26,26,32,32,32,42,42,42,18,18,18,0),
    (6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,32,32,32,44,44,44,12,12,12,0),
    (6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
    (4,4,4,4,4,4,6,6,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,22,22,22,30,30,30,56,56,56,0),
    (4,4,4,4,4,4,6,6,4,4,4,6,6,6,6,6,6,10,10,10,12,12,12,14,14,14,16,16,16,20,20,20,26,26,26,66,66,66,0),
    (4,4,4,4,4,4,6,6,4,4,4,6,6,6,8,8,8,12,12,12,16,16,16,20,20,20,26,26,26,34,34,34,42,42,42,12,12,12,0),
)
_M2D_L3_HUFF_TABS = (
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    785,785,785,785,784,784,784,784,513,513,513,513,513,513,513,513,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,
    -255,1313,1298,1282,785,785,785,785,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,290,288,
    -255,1313,1298,1282,769,769,769,769,529,529,529,529,529,529,529,529,528,528,528,528,528,528,528,528,512,512,512,512,512,512,512,512,290,288,
    -253,-318,-351,-367,785,785,785,785,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,819,818,547,547,275,275,275,275,561,560,515,546,289,274,288,258,
    -254,-287,1329,1299,1314,1312,1057,1057,1042,1042,1026,1026,784,784,784,784,529,529,529,529,529,529,529,529,769,769,769,769,768,768,768,768,563,560,306,306,291,259,
    -252,-413,-477,-542,1298,-575,1041,1041,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-383,-399,1107,1092,1106,1061,849,849,789,789,1104,1091,773,773,1076,1075,341,340,325,309,834,804,577,577,532,532,516,516,832,818,803,816,561,561,531,531,515,546,289,289,288,258,
    -252,-429,-493,-559,1057,1057,1042,1042,529,529,529,529,529,529,529,529,784,784,784,784,769,769,769,769,512,512,512,512,512,512,512,512,-382,1077,-415,1106,1061,1104,849,849,789,789,1091,1076,1029,1075,834,834,597,581,340,340,339,324,804,833,532,532,832,772,818,803,817,787,816,771,290,290,290,290,288,258,
    -253,-349,-414,-447,-463,1329,1299,-479,1314,1312,1057,1057,1042,1042,1026,1026,785,785,785,785,784,784,784,784,769,769,769,769,768,768,768,768,-319,851,821,-335,836,850,805,849,341,340,325,336,533,533,579,579,564,564,773,832,578,548,563,516,321,276,306,291,304,259,
    -251,-572,-733,-830,-863,-879,1041,1041,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-511,-527,-543,1396,1351,1381,1366,1395,1335,1380,-559,1334,1138,1138,1063,1063,1350,1392,1031,1031,1062,1062,1364,1363,1120,1120,1333,1348,881,881,881,881,375,374,359,373,343,358,341,325,791,791,1123,1122,-703,1105,1045,-719,865,865,790,790,774,774,1104,1029,338,293,323,308,-799,-815,833,788,772,818,803,816,322,292,307,320,561,531,515,546,289,274,288,258,
    -251,-525,-605,-685,-765,-831,-846,1298,1057,1057,1312,1282,785,785,785,785,784,784,784,784,769,769,769,769,512,512,512,512,512,512,512,512,1399,1398,1383,1367,1382,1396,1351,-511,1381,1366,1139,1139,1079,1079,1124,1124,1364,1349,1363,1333,882,882,882,882,807,807,807,807,1094,1094,1136,1136,373,341,535,535,881,775,867,822,774,-591,324,338,-671,849,550,550,866,864,609,609,293,336,534,534,789,835,773,-751,834,804,308,307,833,788,832,772,562,562,547,547,305,275,560,515,290,290,
    -252,-397,-477,-557,-622,-653,-719,-735,-750,1329,1299,1314,1057,1057,1042,1042,1312,1282,1024,1024,785,785,785,785,784,784,784,784,769,769,769,769,-383,1127,1141,1111,1126,1140,1095,1110,869,869,883,883,1079,1109,882,882,375,374,807,868,838,881,791,-463,867,822,368,263,852,837,836,-543,610,610,550,550,352,336,534,534,865,774,851,821,850,805,593,533,579,564,773,832,578,578,548,548,577,577,307,276,306,291,516,560,259,259,
    -250,-2107,-2507,-2764,-2909,-2974,-3007,-3023,1041,1041,1040,1040,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-767,-1052,-1213,-1277,-1358,-1405,-1469,-1535,-1550,-1582,-1614,-1647,-1662,-1694,-1726,-1759,-1774,-1807,-1822,-1854,-1886,1565,-1919,-1935,-1951,-1967,1731,1730,1580,1717,-1983,1729,1564,-1999,1548,-2015,-2031,1715,1595,-2047,1714,-2063,1610,-2079,1609,-2095,1323,1323,1457,1457,1307,1307,1712,1547,1641,1700,1699,1594,1685,1625,1442,1442,1322,1322,-780,-973,-910,1279,1278,1277,1262,1276,1261,1275,1215,1260,1229,-959,974,974,989,989,-943,735,478,478,495,463,506,414,-1039,1003,958,1017,927,942,987,957,431,476,1272,1167,1228,-1183,1256,-1199,895,895,941,941,1242,1227,1212,1135,1014,1014,490,489,503,487,910,1013,985,925,863,894,970,955,1012,847,-1343,831,755,755,984,909,428,366,754,559,-1391,752,486,457,924,997,698,698,983,893,740,740,908,877,739,739,667,667,953,938,497,287,271,271,683,606,590,712,726,574,302,302,738,736,481,286,526,725,605,711,636,724,696,651,589,681,666,710,364,467,573,695,466,466,301,465,379,379,709,604,665,679,316,316,634,633,436,436,464,269,424,394,452,332,438,363,347,408,393,448,331,422,362,407,392,421,346,406,391,376,375,359,1441,1306,-2367,1290,-2383,1337,-2399,-2415,1426,1321,-2431,1411,1336,-2447,-2463,-2479,1169,1169,1049,1049,1424,1289,1412,1352,1319,-2495,1154,1154,1064,1064,1153,1153,416,390,360,404,403,389,344,374,373,343,358,372,327,357,342,311,356,326,1395,1394,1137,1137,1047,1047,1365,1392,1287,1379,1334,1364,1349,1378,1318,1363,792,792,792,792,1152,1152,1032,1032,1121,1121,1046,1046,1120,1120,1030,1030,-2895,1106,1061,1104,849,849,789,789,1091,1076,1029,1090,1060,1075,833,833,309,324,532,532,832,772,818,803,561,561,531,560,515,546,289,274,288,258,
    -250,-1179,-1579,-1836,-1996,-2124,-2253,-2333,-2413,-2477,-2542,-2574,-2607,-2622,-2655,1314,1313,1298,1312,1282,785,785,785,785,1040,1040,1025,1025,768,768,768,768,-766,-798,-830,-862,-895,-911,-927,-943,-959,-975,-991,-1007,-1023,-1039,-1055,-1070,1724,1647,-1103,-1119,1631,1767,1662,1738,1708,1723,-1135,1780,1615,1779,1599,1677,1646,1778,1583,-1151,1777,1567,1737,1692,1765,1722,1707,1630,1751,1661,1764,1614,1736,1676,1763,1750,1645,1598,1721,1691,1762,1706,1582,1761,1566,-1167,1749,1629,767,766,751,765,494,494,735,764,719,749,734,763,447,447,748,718,477,506,431,491,446,476,461,505,415,430,475,445,504,399,460,489,414,503,383,474,429,459,502,502,746,752,488,398,501,473,413,472,486,271,480,270,-1439,-1455,1357,-1471,-1487,-1503,1341,1325,-1519,1489,1463,1403,1309,-1535,1372,1448,1418,1476,1356,1462,1387,-1551,1475,1340,1447,1402,1386,-1567,1068,1068,1474,1461,455,380,468,440,395,425,410,454,364,467,466,464,453,269,409,448,268,432,1371,1473,1432,1417,1308,1460,1355,1446,1459,1431,1083,1083,1401,1416,1458,1445,1067,1067,1370,1457,1051,1051,1291,1430,1385,1444,1354,1415,1400,1443,1082,1082,1173,1113,1186,1066,1185,1050,-1967,1158,1128,1172,1097,1171,1081,-1983,1157,1112,416,266,375,400,1170,1142,1127,1065,793,793,1169,1033,1156,1096,1141,1111,1155,1080,1126,1140,898,898,808,808,897,897,792,792,1095,1152,1032,1125,1110,1139,1079,1124,882,807,838,881,853,791,-2319,867,368,263,822,852,837,866,806,865,-2399,851,352,262,534,534,821,836,594,594,549,549,593,593,533,533,848,773,579,579,564,578,548,563,276,276,577,576,306,291,516,560,305,305,275,259,
    -251,-892,-2058,-2620,-2828,-2957,-3023,-3039,1041,1041,1040,1040,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-511,-527,-543,-559,1530,-575,-591,1528,1527,1407,1526,1391,1023,1023,1023,1023,1525,1375,1268,1268,1103,1103,1087,1087,1039,1039,1523,-604,815,815,815,815,510,495,509,479,508,463,507,447,431,505,415,399,-734,-782,1262,-815,1259,1244,-831,1258,1228,-847,-863,1196,-879,1253,987,987,748,-767,493,493,462,477,414,414,686,669,478,446,461,445,474,429,487,458,412,471,1266,1264,1009,1009,799,799,-1019,-1276,-1452,-1581,-1677,-1757,-1821,-1886,-1933,-1997,1257,1257,1483,1468,1512,1422,1497,1406,1467,1496,1421,1510,1134,1134,1225,1225,1466,1451,1374,1405,1252,1252,1358,1480,1164,1164,1251,1251,1238,1238,1389,1465,-1407,1054,1101,-1423,1207,-1439,830,830,1248,1038,1237,1117,1223,1148,1236,1208,411,426,395,410,379,269,1193,1222,1132,1235,1221,1116,976,976,1192,1162,1177,1220,1131,1191,963,963,-1647,961,780,-1663,558,558,994,993,437,408,393,407,829,978,813,797,947,-1743,721,721,377,392,844,950,828,890,706,706,812,859,796,960,948,843,934,874,571,571,-1919,690,555,689,421,346,539,539,944,779,918,873,932,842,903,888,570,570,931,917,674,674,-2575,1562,-2591,1609,-2607,1654,1322,1322,1441,1441,1696,1546,1683,1593,1669,1624,1426,1426,1321,1321,1639,1680,1425,1425,1305,1305,1545,1668,1608,1623,1667,1592,1638,1666,1320,1320,1652,1607,1409,1409,1304,1304,1288,1288,1664,1637,1395,1395,1335,1335,1622,1636,1394,1394,1319,1319,1606,1621,1392,1392,1137,1137,1137,1137,345,390,360,375,404,373,1047,-2751,-2767,-2783,1062,1121,1046,-2799,1077,-2815,1106,1061,789,789,1105,1104,263,355,310,340,325,354,352,262,339,324,1091,1076,1029,1090,1060,1075,833,833,788,788,1088,1028,818,818,803,803,561,561,531,531,816,771,546,546,289,274,288,258,
    -253,-317,-381,-446,-478,-509,1279,1279,-811,-1179,-1451,-1756,-1900,-2028,-2189,-2253,-2333,-2414,-2445,-2511,-2526,1313,1298,-2559,1041,1041,1040,1040,1025,1025,1024,1024,1022,1007,1021,991,1020,975,1019,959,687,687,1018,1017,671,671,655,655,1016,1015,639,639,758,758,623,623,757,607,756,591,755,575,754,559,543,543,1009,783,-575,-621,-685,-749,496,-590,750,749,734,748,974,989,1003,958,988,973,1002,942,987,957,972,1001,926,986,941,971,956,1000,910,985,925,999,894,970,-1071,-1087,-1102,1390,-1135,1436,1509,1451,1374,-1151,1405,1358,1480,1420,-1167,1507,1494,1389,1342,1465,1435,1450,1326,1505,1310,1493,1373,1479,1404,1492,1464,1419,428,443,472,397,736,526,464,464,486,457,442,471,484,482,1357,1449,1434,1478,1388,1491,1341,1490,1325,1489,1463,1403,1309,1477,1372,1448,1418,1433,1476,1356,1462,1387,-1439,1475,1340,1447,1402,1474,1324,1461,1371,1473,269,448,1432,1417,1308,1460,-1711,1459,-1727,1441,1099,1099,1446,1386,1431,1401,-1743,1289,1083,1083,1160,1160,1458,1445,1067,1067,1370,1457,1307,1430,1129,1129,1098,1098,268,432,267,416,266,400,-1887,1144,1187,1082,1173,1113,1186,1066,1050,1158,1128,1143,1172,1097,1171,1081,420,391,1157,1112,1170,1142,1127,1065,1169,1049,1156,1096,1141,1111,1155,1080,1126,1154,1064,1153,1140,1095,1048,-2159,1125,1110,1137,-2175,823,823,1139,1138,807,807,384,264,368,263,868,838,853,791,867,822,852,837,866,806,865,790,-2319,851,821,836,352,262,850,805,849,-2399,533,533,835,820,336,261,578,548,563,577,532,532,832,772,562,562,547,547,305,275,560,515,290,290,288,258,
)
_M2D_L3_TAB32 = (130, 162, 193, 209, 44, 28, 76, 140, 9, 9, 9, 9, 9, 9, 9, 9, 190, 254, 222, 238, 126, 94, 157, 157, 109, 61, 173, 205)
_M2D_L3_TAB33 = (252, 236, 220, 204, 188, 172, 156, 140, 124, 108, 92, 76, 60, 44, 28, 12)
_M2D_L3_TABINDEX = (
    0, 32, 64, 98, 0, 132, 180, 218, 292, 364, 426, 538, 648, 746, 0, 1126,
    1460, 1460, 1460, 1460, 1460, 1460, 1460, 1460, 1842, 1842, 1842, 1842, 1842, 1842, 1842, 1842,
)
_M2D_L3_LINBITS = (0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 6, 8, 10, 13, 4, 5, 6, 7, 8, 9, 11, 13)


def _m2d_l3_side_info(
    buf: bytes, off: int, frame_len: int, ch: int, abs_off: int, mp3_path: Path
) -> Tuple[int, int, int, int, List[Any]]:
    h1, h2, h3 = buf[off + 1], buf[off + 2], buf[off + 3]
    is_m1 = bool(h1 & 0x08)
    crc_b = 2 if (h1 & 0x01) == 0 else 0
    side_b = (17 if ch == 1 else 32) if is_m1 else (9 if ch == 1 else 17)
    ovh = 4 + crc_b + side_b
    if frame_len < ovh or (frame_len - ovh) > 1600 or off + ovh > len(buf):
        raise ValueError(f"Invalid Layer-III frame overhead/payload at offset {abs_off} in {mp3_path}")
    sb = buf[off + 4 + crc_b : off + ovh]
    bit_pos = 0
    is_i_stereo = ((h3 >> 6) & 3) == 1 and bool(h3 & 0x10)
    my_sr = ((h2 >> 2) & 3) + (((h1 >> 3) & 1) + ((h1 >> 4) & 1)) * 3
    sr_idx = (my_sr - 1) if my_sr > 0 else 0

    def gb(nb: int) -> int:
        nonlocal bit_pos
        val = 0
        for _ in range(nb):
            val = (val << 1) | ((sb[bit_pos >> 3] >> (7 - (bit_pos & 7))) & 1)
            bit_pos += 1
        return val

    mdb = gb(9 if is_m1 else 8)
    gb((5 if ch == 1 else 3) if is_m1 else (1 if ch == 1 else 2))
    scfsi_ch = [gb(4) for _ in range(ch)] if is_m1 else [0] * ch
    ngr = 2 if is_m1 else 1
    p23_sum = 0
    gr_list: List[Any] = []
    for igr in range(ngr):
        for c_idx in range(ch):
            p23 = gb(12)
            big_v = gb(9)
            if big_v > 288:
                raise ValueError(f"Invalid Layer-III big_values ({big_v}) at offset {abs_off} in {mp3_path}")
            gb(8)
            scfc = gb(4 if is_m1 else 9)
            n_long_sfb = 22
            n_short_sfb = 0
            sfb_row = _M2D_L3_SFB_LONG[sr_idx]
            scfsi_cur = scfsi_ch[c_idx] if (is_m1 and igr == 1) else 0
            if gb(1):
                btype = gb(2)
                if btype == 0:
                    raise ValueError(f"Reserved Layer-III block_type=0 at offset {abs_off} in {mp3_path}")
                mixed = gb(1)
                rc0, rc1, rc2 = 7, 255, 255
                if btype == 2:
                    scfsi_cur = 0
                    scfsi_ch[c_idx] = 0
                    if not mixed:
                        rc0 = 8
                        sfb_row = _M2D_L3_SFB_SHORT[sr_idx]
                        n_long_sfb, n_short_sfb = 0, 39
                    else:
                        sfb_row = _M2D_L3_SFB_MIXED[sr_idx]
                        n_long_sfb, n_short_sfb = (8 if is_m1 else 6), 30
                t0, t1, t2 = gb(5), gb(5), 0
                gb(9)
            else:
                t0, t1, t2 = gb(5), gb(5), gb(5)
                rc0, rc1, rc2 = gb(4), gb(3), 255
            if t0 in (4, 14) or t1 in (4, 14) or t2 in (4, 14):
                raise ValueError(f"Reserved Layer-III Huffman table at offset {abs_off} in {mp3_path}")
            if is_m1:
                gb(1)
            gb(1)
            c1_tab = gb(1)

            part_row = _M2D_SCF_PART[(1 if n_short_sfb else 0) + (1 if not n_long_sfb else 0)]
            if is_m1:
                pdec = _M2D_SCFC_DEC[scfc & 15]
                scf_sz = [pdec >> 2, pdec >> 2, pdec & 3, pdec & 3]
                scf_cnt = part_row[0:4]
            else:
                ist = 1 if (is_i_stereo and c_idx == 1) else 0
                sfc = scfc >> ist
                k = ist * 12
                scf_sz = [0, 0, 0, 0]
                while sfc >= 0:
                    modprod = 1
                    for mi in range(3, -1, -1):
                        scf_sz[mi] = (sfc // modprod) % _M2D_SCF_MOD[k + mi]
                        modprod *= _M2D_SCF_MOD[k + mi]
                    sfc -= modprod
                    k += 4
                scf_cnt = part_row[k : k + 4]
                scfsi_cur = 0

            part2_bits = 0
            sc_walk = scfsi_cur
            for si in range(4):
                if not scf_cnt[si]:
                    break
                if not (sc_walk & 8):
                    part2_bits += scf_cnt[si] * scf_sz[si]
                sc_walk *= 2
            if part2_bits > p23:
                raise ValueError(f"Layer-III scalefactor bits exceed part_23_length at offset {abs_off} in {mp3_path}")
            p23_sum += p23
            gr_list.append((p23, part2_bits, big_v, sfb_row, (t0, t1, t2), (rc0, rc1, rc2), c1_tab))
    fmain = frame_len - ovh
    if p23_sum > (fmain + mdb) * 8:
        raise ValueError(f"Layer-III side-info part_23_sum exceeds frame+reservoir capacity at offset {abs_off} in {mp3_path}")
    return mdb, p23_sum, fmain, ovh, gr_list


def _m2d_l3_validate_granule_huff(
    mbuf: bytes,
    gr_bit_start: int,
    p23: int,
    part2_bits: int,
    big_v: int,
    sfb_row: Tuple[int, ...],
    tabsel: Tuple[int, int, int],
    regcnt: Tuple[int, int, int],
    c1_tab: int,
    abs_off: int,
    mp3_path: Path,
) -> None:
    gr_limit = gr_bit_start + p23
    bpos = gr_bit_start + part2_bits
    guard_bytes = (gr_limit + 7) >> 3

    def peek(at_bit: int, nb: int) -> int:
        if nb <= 0:
            return 0
        byte_i = at_bit >> 3
        b0 = mbuf[byte_i] if byte_i < guard_bytes else 0
        b1 = mbuf[byte_i + 1] if byte_i + 1 < guard_bytes else 0
        b2 = mbuf[byte_i + 2] if byte_i + 2 < guard_bytes else 0
        b3 = mbuf[byte_i + 3] if byte_i + 3 < guard_bytes else 0
        w32 = (((b0 << 24) | (b1 << 16) | (b2 << 8) | b3) << (at_bit & 7)) & 0xFFFFFFFF
        return w32 >> (32 - nb)

    bv_left = big_v
    sfb_idx = 0
    ireg = 0
    while bv_left > 0 and ireg < 3:
        tnum = tabsel[ireg] & 31
        scnt = regcnt[ireg]
        ireg += 1
        cb_base = _M2D_L3_TABINDEX[tnum]
        linb = _M2D_L3_LINBITS[tnum]
        while True:
            np = sfb_row[sfb_idx] // 2
            sfb_idx += 1
            if np == 0:
                bv_left = 0
                break
            pairs = min(bv_left, np)
            if tnum != 0:
                for _ in range(pairs):
                    if bpos >= gr_limit:
                        raise ValueError(f"Truncated Layer-III Huffman pair at offset {abs_off} in {mp3_path}")
                    w = 5
                    leaf = _M2D_L3_HUFF_TABS[cb_base + peek(bpos, w)]
                    while leaf < 0:
                        if bpos + w >= gr_limit:
                            raise ValueError(f"Truncated Layer-III Huffman tree walk at offset {abs_off} in {mp3_path}")
                        bpos += w
                        w = leaf & 7
                        leaf = _M2D_L3_HUFF_TABS[cb_base + peek(bpos, w) - (leaf >> 3)]
                    hlen = leaf >> 8
                    if hlen <= 0 or bpos + hlen > gr_limit:
                        raise ValueError(f"Truncated Layer-III Huffman codeword at offset {abs_off} in {mp3_path}")
                    bpos += hlen
                    l0 = leaf & 0x0F
                    l1 = (leaf >> 4) & 0x0F
                    need = (linb + 1 if l0 == 15 else (1 if l0 else 0)) + (
                        linb + 1 if l1 == 15 else (1 if l1 else 0)
                    )
                    if bpos + need > gr_limit:
                        raise ValueError(f"Truncated Layer-III Huffman linbits/sign at offset {abs_off} in {mp3_path}")
                    bpos += need
            bv_left -= np
            if bv_left <= 0:
                break
            scnt -= 1
            if scnt < 0:
                break
    if bv_left > 0:
        raise ValueError(f"Incomplete Layer-III big_values at offset {abs_off} in {mp3_path}")

    cb_c1 = _M2D_L3_TAB33 if c1_tab else _M2D_L3_TAB32
    line = big_v * 2
    while line < 576 and bpos < gr_limit:
        leaf = cb_c1[peek(bpos, 4)]
        if not (leaf & 8):
            cw = leaf & 3
            idx = peek(bpos + 4, cw) if cw else 0
            leaf = cb_c1[(leaf >> 3) + idx]
        hlen = leaf & 7
        s01 = ((leaf >> 7) & 1) + ((leaf >> 6) & 1)
        s23 = (((leaf >> 5) & 1) + ((leaf >> 4) & 1)) if (line + 2 < 576) else 0
        if bpos + hlen > gr_limit:
            rem_b = gr_limit - bpos
            if peek(bpos, rem_b) != ((1 << rem_b) - 1):
                raise ValueError(f"Truncated Layer-III count1 codeword at offset {abs_off} in {mp3_path}")
            break
        if bpos + hlen + s01 + s23 > gr_limit:
            raise ValueError(f"Truncated Layer-III count1 sign bits at offset {abs_off} in {mp3_path}")
        bpos += hlen + s01 + s23
        line += 4


def _m2d_l12_validate_frame(
    buf: bytes, off: int, frame_len: int, layer: int, abs_off: int, mp3_path: Path
) -> None:
    h1, h2, h3 = buf[off + 1], buf[off + 2], buf[off + 3]
    crc_b = 2 if (h1 & 0x01) == 0 else 0
    if frame_len < 4 + crc_b + 4 or off + frame_len > len(buf):
        raise ValueError(f"Undersized Layer-{layer} frame at offset {abs_off} in {mp3_path}")
    mode = (h3 >> 6) & 3
    stereo_bands = 0 if mode == 3 else ((((h3 >> 4) & 3) << 2) + 4 if mode == 1 else 32)
    is_m1 = bool(h1 & 0x08)
    if layer == 1:
        alloc: Tuple[Tuple[int, int, int], ...] = ((76, 4, 32),)
        nbands = 32
    elif not is_m1:
        alloc = ((60, 4, 4), (44, 3, 7), (44, 2, 19))
        nbands = 30
    else:
        sr_idx = (h2 >> 2) & 3
        br_idx = (h2 >> 4) & 0x0F
        kbps = (2 * _M2D_MP3_HALFRATE_KBPS[1][((h1 >> 1) & 3) - 1][br_idx]) >> (1 if mode != 3 else 0)
        if kbps < 56:
            alloc = ((44, 4, 2), (44, 3, 10))
            nbands = 12 if sr_idx == 2 else 8
        else:
            alloc = ((0, 4, 3), (16, 4, 8), (32, 3, 12), (40, 2, 7))
            nbands = 30 if (kbps >= 96 and sr_idx != 1) else 27
    stereo_bands = min(stereo_bands, nbands)
    fb = buf[off + 4 + crc_b : off + frame_len]
    limit_bits = len(fb) * 8
    bpos = 0

    def gb(nb: int) -> int:
        nonlocal bpos
        if bpos + nb > limit_bits:
            raise ValueError(f"Layer-{layer} scale info overruns frame at offset {abs_off} in {mp3_path}")
        val = 0
        for _ in range(nb):
            val = (val << 1) | ((fb[bpos >> 3] >> (7 - (bpos & 7))) & 1)
            bpos += 1
        return val

    bitalloc = [0] * (2 * nbands)
    ai, k, ba_bits, tab_off = 0, 0, 0, 0
    for band in range(nbands):
        if band == k:
            tab_off, ba_bits, cnt = alloc[ai]
            k += cnt
            ai += 1
        ba = _M2D_L12_BA_TAB[tab_off + gb(ba_bits)]
        if layer == 1 and ba == 16:
            raise ValueError(f"Layer-I frame uses forbidden 0xF bitalloc at offset {abs_off} in {mp3_path}")
        bitalloc[2 * band] = ba
        if band < stereo_bands:
            ba = _M2D_L12_BA_TAB[tab_off + gb(ba_bits)]
            if layer == 1 and ba == 16:
                raise ValueError(f"Layer-I frame uses forbidden 0xF bitalloc at offset {abs_off} in {mp3_path}")
        bitalloc[2 * band + 1] = ba if stereo_bands else 0
    scfcod = [0] * (2 * nbands)
    for idx in range(2 * nbands):
        scfcod[idx] = (2 if layer == 1 else gb(2)) if bitalloc[idx] else 6
    for idx in range(2 * nbands):
        ba = bitalloc[idx]
        mask = (4 + ((19 >> scfcod[idx]) & 3)) if ba else 0
        for m in (4, 2, 1):
            if mask & m:
                gb(6)
    for band in range(stereo_bands, nbands):
        bitalloc[2 * band + 1] = 0
    group_size = layer | 1
    group_bits = 0
    for idx in range(2 * nbands):
        ba = bitalloc[idx]
        if ba:
            if ba < 17:
                group_bits += ba * group_size
            else:
                mod = (2 << (ba - 17)) + 1
                group_bits += mod + 2 - (mod >> 3)
    if bpos + group_bits * 12 > limit_bits:
        raise ValueError(f"Layer-{layer} subband samples overrun frame at offset {abs_off} in {mp3_path}")


def _m2d_mp3_hdr_info(b: bytes, off: int = 0) -> Optional[Tuple[int, int, int, int, int, int, int, int]]:
    """Parse 4-byte MPEG header -> (ver_key, is_mpeg1, layer, hz, ch, kbps, padded, frame_bytes) or None."""
    if off + 4 > len(b):
        return None
    h0, h1, h2, h3 = b[off], b[off + 1], b[off + 2], b[off + 3]
    if h0 != 0xFF or not ((h1 & 0xF0) == 0xF0 or (h1 & 0xFE) == 0xE2):
        return None
    layer_bits = (h1 >> 1) & 3
    br_idx = (h2 >> 4) & 0x0F
    sr_idx = (h2 >> 2) & 3
    if layer_bits == 0 or br_idx in (0, 15) or sr_idx == 3:
        return None
    is_mpeg1 = 1 if (h1 & 0x08) else 0
    is_not_25 = 1 if (h1 & 0x10) else 0
    hz = (_M2D_MP3_BASE_HZ[sr_idx] >> (1 - is_mpeg1)) >> (1 - is_not_25)
    layer = 4 - layer_bits
    kbps = 2 * _M2D_MP3_HALFRATE_KBPS[is_mpeg1][layer_bits - 1][br_idx]
    spf = 384 if layer == 1 else (576 if (not is_mpeg1 and layer == 3) else 1152)
    base_fb = (spf * kbps * 125) // hz
    if layer == 1:
        base_fb &= ~3
    padded = 1 if (h2 & 0x02) else 0
    total = base_fb + ((4 if layer == 1 else 1) if padded else 0)
    ch = 1 if (h3 & 0xC0) == 0xC0 else 2
    crc = 2 if (h1 & 0x01) == 0 else 0
    side = (17 if ch == 1 else 32) if is_mpeg1 else (9 if ch == 1 else 17)
    min_hdr = 4 + crc + (side if layer == 3 else 4)
    if total < max(24, min_hdr) or total > 2040:
        return None
    ver_key = ((h1 & 0xFE) << 8) | (h2 & 0x0C) | ch
    return ver_key, is_mpeg1, layer, hz, ch, kbps, padded, total


def _m2d_file_range_all_zero(f: Any, start_off: int, end_off: int) -> bool:
    cur = start_off
    while cur < end_off:
        f.seek(cur)
        chunk = f.read(min(65536, end_off - cur))
        if not chunk:
            return False
        if any(b != 0 for b in chunk):
            return False
        cur += len(chunk)
    return True


def _m2d_validate_ape_tag(f: Any, low_bound: int, cur_end: int, ape_ftr: bytes) -> Optional[int]:
    if len(ape_ftr) != 32 or ape_ftr[:8] != b"APETAGEX" or ape_ftr[24:32] != b"\x00" * 8:
        return None
    ape_ver, ape_sz, item_cnt, ape_flags = struct.unpack_from("<IIII", ape_ftr, 8)
    if ape_ver not in (1000, 2000) or ape_sz < 32 or ape_sz > 16 * 1024 * 1024:
        return None
    if (ape_flags & 0x20000000) != 0 or (ape_flags & 0x1FFFFFF8) != 0:
        return None
    body_bytes = ape_sz - 32
    if item_cnt > 4096 or item_cnt > body_bytes // 10 or (item_cnt == 0 and body_bytes != 0):
        return None
    has_hdr = ape_ver == 2000 and bool(ape_flags & 0x80000000)
    ape_tot = ape_sz + (32 if has_hdr else 0)
    if cur_end - low_bound < ape_tot + 24:
        return None
    if has_hdr:
        f.seek(cur_end - ape_tot)
        ah = f.read(32)
        if len(ah) != 32 or ah[:8] != b"APETAGEX" or ah[24:32] != b"\x00" * 8:
            return None
        h_ver, h_sz, h_cnt, h_flags = struct.unpack_from("<IIII", ah, 8)
        if h_ver != ape_ver or h_sz != ape_sz or h_cnt != item_cnt:
            return None
        if (h_flags & 0xA0000000) != 0xA0000000 or (h_flags & 0x1FFFFFF8) != 0:
            return None
    items_end = cur_end - 32
    ipos = cur_end - ape_sz
    for _ in range(item_cnt):
        if items_end - ipos < 10:
            return None
        f.seek(ipos)
        ibuf = f.read(min(264, items_end - ipos))
        if len(ibuf) < 10:
            return None
        val_len, iflags = struct.unpack_from("<II", ibuf, 0)
        if (iflags & 0xFFFFFFF8) != 0:
            return None
        nul = ibuf.find(b"\x00", 8)
        if nul < 0 or nul == 8:
            return None
        if any(c < 0x20 or c > 0x7E for c in ibuf[8:nul]):
            return None
        after_key = ipos + nul + 1
        if after_key + val_len > items_end:
            return None
        ipos = after_key + val_len
    return ape_tot if ipos == items_end else None


def _probe_and_validate_staged_m4a(
    m4a_path: Path,
    *,
    expected_sr: Optional[int] = None,
    expected_ch: Optional[int] = None,
) -> Tuple[int, int, int]:
    """Validate an ISO-BMFF (.m4a/.m4b) AAC-LC stream against OpenFW m4a.c limits -> (dur_ms, sr, ch)."""
    fsize = m4a_path.stat().st_size
    if fsize < 32 or fsize >= 0xFFFFFFFF:
        raise ValueError(f"M4A/M4B file size ({fsize}) outside firmware < 4 GiB limit: {m4a_path}")
    sr_table = (96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350)

    def _iter_boxes(f: Any, start: int, end: int) -> List[Tuple[bytes, int, int]]:
        out_b: List[Tuple[bytes, int, int]] = []
        p = start
        while p + 8 <= end:
            f.seek(p)
            h = f.read(16)
            if len(h) < 8:
                break
            bsz, bt = struct.unpack_from(">I4s", h, 0)
            hl = 8
            if bsz == 1:
                if len(h) < 16:
                    raise ValueError(f"Truncated 64-bit box header at {p} in {m4a_path}")
                bsz = struct.unpack_from(">Q", h, 8)[0]
                hl = 16
            elif bsz == 0:
                bsz = end - p
            if bsz < hl or p + bsz > end:
                raise ValueError(f"Invalid MP4 box {bt!r} size {bsz} at {p} in {m4a_path}")
            out_b.append((bt, p + hl, p + bsz))
            p += bsz
        return out_b

    def _parse_esds_asc(data: bytes) -> Tuple[int, int]:
        p = 4
        while p < len(data):
            tag = data[p]
            p += 1
            dlen = 0
            for _ in range(4):
                if p >= len(data):
                    break
                b = data[p]
                p += 1
                dlen = (dlen << 7) | (b & 0x7F)
                if not (b & 0x80):
                    break
            dend = min(len(data), p + dlen)
            if tag == 0x03 and p + 3 <= dend:
                fl = data[p + 2]
                q = p + 3
                if fl & 0x80:
                    q += 2
                if (fl & 0x40) and q < dend:
                    q += 1 + data[q]
                if fl & 0x20:
                    q += 2
                p = q
                continue
            if tag == 0x04 and p + 13 <= dend:
                if data[p] not in (0x40, 0x67):
                    raise ValueError(f"Unsupported esds objectTypeIndication 0x{data[p]:02x} in {m4a_path}")
                p += 13
                continue
            if tag == 0x05:
                asc = data[p:dend]
                if len(asc) < 2:
                    raise ValueError(f"Truncated AudioSpecificConfig in {m4a_path}")
                bits = int.from_bytes(asc, "big")
                nbits = len(asc) * 8
                bp = [0]

                def gb(n: int) -> int:
                    if bp[0] + n > nbits:
                        raise ValueError(f"ASC bit overrun in {m4a_path}")
                    sh = nbits - bp[0] - n
                    bp[0] += n
                    return (bits >> sh) & ((1 << n) - 1)

                aot = gb(5)
                if aot == 31:
                    aot = 32 + gb(6)
                sri = gb(4)
                hz = gb(24) if sri == 15 else (sr_table[sri] if sri < len(sr_table) else 0)
                ch_cfg = gb(4)
                if aot in (5, 29):
                    ext_sri = gb(4)
                    if ext_sri == 15:
                        gb(24)
                    aot = gb(5)
                    if aot == 31:
                        aot = 32 + gb(6)
                if aot != 2:
                    raise ValueError(f"Unsupported AAC AudioObjectType {aot} (only AAC-LC=2 supported): {m4a_path}")
                if hz not in VALID_MP3_RATES:
                    raise ValueError(f"Unsupported AAC sample rate {hz} Hz in {m4a_path}")
                if ch_cfg not in (1, 2):
                    raise ValueError(f"Unsupported AAC channelConfiguration {ch_cfg} in {m4a_path}")
                if gb(1) != 0:
                    raise ValueError(f"Unsupported 960-sample AAC frameLengthFlag in {m4a_path}")
                return hz, ch_cfg
            p = dend
        raise ValueError(f"Missing AudioSpecificConfig (0x05) in esds of {m4a_path}")

    with m4a_path.open("rb") as f:
        top = _iter_boxes(f, 0, fsize)
        if not top or top[0][0] not in (b"ftyp", b"styp", b"moov", b"mdat", b"free", b"skip", b"wide"):
            raise ValueError(f"Not a valid ISO-BMFF M4A/M4B container: {m4a_path}")
        moovs = [b for b in top if b[0] == b"moov"]
        mdats = [b for b in top if b[0] == b"mdat"]
        if not moovs or not mdats:
            raise ValueError(f"Missing moov or mdat box in {m4a_path}")
        for bt, bpay, bend in _iter_boxes(f, moovs[0][1], moovs[0][2]):
            if bt != b"trak":
                continue
            hdlr = b""
            mdhd_ts = 0
            stbl_box: Optional[Tuple[int, int]] = None
            for kt, kpay, kend in _iter_boxes(f, bpay, bend):
                if kt == b"mdia":
                    for dt, dpay, dend in _iter_boxes(f, kpay, kend):
                        if dt == b"hdlr" and dend - dpay >= 12:
                            f.seek(dpay + 8)
                            hdlr = f.read(4)
                        elif dt == b"mdhd" and dend - dpay >= 20:
                            f.seek(dpay)
                            md = f.read(min(28, dend - dpay))
                            mdhd_ts = struct.unpack_from(">I", md, 20 if md[0] == 1 else 12)[0]
                        elif dt == b"minf":
                            for ft, fpay, fend in _iter_boxes(f, dpay, dend):
                                if ft == b"stbl":
                                    stbl_box = (fpay, fend)
            if hdlr != b"soun" or stbl_box is None:
                continue
            sr_hz = 0
            ch_cnt = 0
            stts_ticks = 0
            samp_cnt = 0
            chunk_cnt = 0
            stsc_cnt = 0
            for st, spay, send in _iter_boxes(f, stbl_box[0], stbl_box[1]):
                if st == b"stsd" and send - spay >= 44:
                    f.seek(spay)
                    sd = f.read(min(4096, send - spay))
                    ec = struct.unpack_from(">I", sd, 4)[0]
                    if ec >= 1:
                        esz, et = struct.unpack_from(">I4s", sd, 8)
                        if et == b"mp4a" and esz <= len(sd) - 8:
                            qv = struct.unpack_from(">H", sd, 24)[0]
                            soff = 36 if qv == 0 else (52 if qv == 1 else 72)
                            q = 8 + soff
                            while q + 8 <= 8 + esz:
                                ssz, stp = struct.unpack_from(">I4s", sd, q)
                                if ssz < 8 or q + ssz > 8 + esz:
                                    break
                                if stp == b"esds":
                                    sr_hz, ch_cnt = _parse_esds_asc(sd[q + 8 : q + ssz])
                                    break
                                if stp == b"wave":
                                    wq = q + 8
                                    while wq + 8 <= q + ssz:
                                        wsz, wtp = struct.unpack_from(">I4s", sd, wq)
                                        if wsz < 8 or wq + wsz > q + ssz:
                                            break
                                        if wtp == b"esds":
                                            sr_hz, ch_cnt = _parse_esds_asc(sd[wq + 8 : wq + wsz])
                                            break
                                        wq += wsz
                                q += ssz
                elif st == b"stts" and send - spay >= 8:
                    f.seek(spay + 4)
                    cnt = struct.unpack(">I", f.read(4))[0]
                    for _ in range(cnt):
                        sc, sdl = struct.unpack(">II", f.read(8))
                        stts_ticks += sc * sdl
                elif st == b"stsc" and send - spay >= 8:
                    f.seek(spay + 4)
                    stsc_cnt = struct.unpack(">I", f.read(4))[0]
                elif st in (b"stco", b"co64") and send - spay >= 8:
                    f.seek(spay + 4)
                    chunk_cnt = struct.unpack(">I", f.read(4))[0]
                elif st == b"stsz" and send - spay >= 12:
                    f.seek(spay + 4)
                    fsz_fixed, samp_cnt = struct.unpack(">II", f.read(8))
                    if fsz_fixed > 2048:
                        raise ValueError(f"M4A fixed frame size {fsz_fixed} > 2048 B in {m4a_path}")
                    if fsz_fixed == 0 and samp_cnt > 0:
                        rem = samp_cnt
                        while rem > 0:
                            n = min(rem, 16384)
                            arr = struct.unpack(f">{n}I", f.read(n * 4))
                            mx = max(arr)
                            if mx == 0 or mx > 2048:
                                raise ValueError(f"M4A frame size {mx} outside 1..2048 B in {m4a_path}")
                            rem -= n
            if sr_hz > 0 and ch_cnt in (1, 2) and samp_cnt > 0 and chunk_cnt > 0 and stsc_cnt > 0 and stts_ticks > 0:
                if expected_sr is not None and sr_hz != expected_sr:
                    raise ValueError(f"M4A sample rate {sr_hz} != expected {expected_sr}: {m4a_path}")
                if expected_ch is not None and ch_cnt != expected_ch:
                    raise ValueError(f"M4A channels {ch_cnt} != expected {expected_ch}: {m4a_path}")
                ts = mdhd_ts if mdhd_ts > 0 else sr_hz
                total_samples = min((stts_ticks * sr_hz) // ts, samp_cnt * 1024)
                if total_samples <= 0 or total_samples > 0xFFFF0000:
                    raise ValueError(f"M4A total_samples {total_samples} out of bounds in {m4a_path}")
                dur_ms = max(1, (total_samples * 1000) // sr_hz)
                return int(dur_ms), sr_hz, ch_cnt
    raise ValueError(f"No playable AAC-LC mp4a audio track found in {m4a_path}")


def _probe_and_validate_staged_mp3(
    mp3_path: Path,
    *,
    expected_sr: Optional[int] = None,
    expected_ch: Optional[int] = None,
) -> int:
    """Validate staged MP3 metadata, physical frame chain, file size (< 4 GiB), and sample count (<= 0xFFFF0000)."""
    fsize = mp3_path.stat().st_size
    if fsize < 24 or fsize > MP3_MAX_FILE_BYTES:
        raise ValueError(
            f"Staged MP3 byte length ({fsize}) outside firmware supported range (24..{MP3_MAX_FILE_BYTES}): {mp3_path}"
        )
    with mp3_path.open("rb") as f:
        head4 = f.read(4)
        if head4 in (b"RIFF", b"CWX1", b"OggS", b"fLaC"):
            raise ValueError(f"Staged file {mp3_path} is not an MP3 stream (header {head4!r})")
        pos = 0
        for _ in range(32):
            f.seek(pos)
            id3 = f.read(10)
            if len(id3) < 10 or id3[:3] != b"ID3":
                break
            ver, rev, flags = id3[3], id3[4], id3[5]
            s0, s1, s2, s3 = id3[6], id3[7], id3[8], id3[9]
            if ver < 2 or ver > 4 or rev == 0xFF or ((s0 | s1 | s2 | s3) & 0x80):
                raise ValueError(f"Malformed ID3v2 header in staged MP3 {mp3_path}")
            if (ver == 2 and (flags & 0x3F)) or (ver == 3 and (flags & 0x1F)) or (ver == 4 and (flags & 0x0F)):
                raise ValueError(f"Invalid ID3v2 flags in staged MP3 {mp3_path}")
            tsz = (s0 << 21) | (s1 << 14) | (s2 << 7) | s3
            has_footer = ver == 4 and bool(flags & 0x10)
            tag_total = 10 + tsz + (10 if has_footer else 0)
            if pos + tag_total + 24 > fsize:
                raise ValueError(f"Truncated ID3v2 tag in staged MP3 {mp3_path}")
            if has_footer:
                f.seek(pos + 10 + tsz)
                ftr = f.read(10)
                if len(ftr) != 10 or ftr[:3] != b"3DI" or ftr[3:10] != id3[3:10]:
                    raise ValueError(f"Invalid ID3v2.4 3DI footer in staged MP3 {mp3_path}")
            pos += tag_total
        f.seek(pos)
        if f.read(3) == b"ID3":
            raise ValueError(f"Staged MP3 exceeds 32 chained ID3v2 tags: {mp3_path}")

        end = fsize
        prev_id3v1 = False
        for _ in range(8):
            if prev_id3v1 and end - pos >= 251:
                f.seek(end - 227)
                if f.read(4) == b"TAG+":
                    end -= 227
                    prev_id3v1 = False
                    continue
            prev_id3v1 = False
            if end - pos >= 152:
                f.seek(end - 128)
                if f.read(3) == b"TAG":
                    end -= 128
                    prev_id3v1 = True
                    continue
            if end - pos >= 56:
                f.seek(end - 32)
                ape_ftr = f.read(32)
                ape_tot = _m2d_validate_ape_tag(f, pos, end, ape_ftr)
                if ape_tot is not None:
                    end -= ape_tot
                    continue
            if end - pos >= 39:
                f.seek(end - 15)
                lyr_tail = f.read(15)
                if len(lyr_tail) == 15 and lyr_tail[6:] == b"LYRICS200" and lyr_tail[:6].isdigit():
                    lsz = int(lyr_tail[:6].decode("ascii"))
                    if lsz >= 11 and end - pos >= lsz + 15 + 24:
                        f.seek(end - 15 - lsz)
                        if f.read(11) == b"LYRICSBEGIN":
                            end -= lsz + 15
                            continue
            break

        scan_len = min(end - pos, 16384)
        f.seek(pos)
        scan_buf = f.read(scan_len)
        found_rel: Optional[Tuple[int, int, int, int, int, int, int, int, int]] = None
        for rel in range(0, max(0, len(scan_buf) - 3)):
            hi = _m2d_mp3_hdr_info(scan_buf, rel)
            if hi is None:
                continue
            vkey, is_m1, layer, hz, ch, kbps, padded, flen = hi
            abs_off = pos + rel
            if abs_off + flen > end:
                continue
            nxt_abs = abs_off + flen
            if nxt_abs + 4 > end:
                f.seek(nxt_abs)
                tail_b = f.read(end - nxt_abs)
                if abs_off == pos and len(tail_b) < 4 and all(x == 0 for x in tail_b):
                    end = nxt_abs
                    found_rel = (abs_off, vkey, is_m1, layer, hz, ch, kbps, padded, flen)
                    break
            else:
                if rel + flen + 4 <= len(scan_buf):
                    hi2 = _m2d_mp3_hdr_info(scan_buf, rel + flen)
                else:
                    f.seek(nxt_abs)
                    hi2 = _m2d_mp3_hdr_info(f.read(4), 0)
                if hi2 is not None and hi2[0] == vkey:
                    found_rel = (abs_off, vkey, is_m1, layer, hz, ch, kbps, padded, flen)
                    break
                if abs_off == pos and (end - nxt_abs) <= 512:
                    f.seek(nxt_abs)
                    tail_b = f.read(end - nxt_abs)
                    if all(x == 0 for x in tail_b):
                        end = nxt_abs
                        found_rel = (abs_off, vkey, is_m1, layer, hz, ch, kbps, padded, flen)
                        break

        if found_rel is None:
            raise ValueError(f"No playable MPEG frame sync found in staged MP3 {mp3_path}")
        found_off, vkey, is_m1, layer, hz, ch, br_kbps, _f0_padded, f0_len = found_rel
        if found_off > pos and (found_off - pos > 4096 or not _m2d_file_range_all_zero(f, pos, found_off)):
            raise ValueError(f"Unverified leading bytes before first MPEG frame in staged MP3 {mp3_path}")
        if expected_sr is not None and hz != expected_sr:
            raise ValueError(f"Staged MP3 sample rate mismatch ({hz} != {expected_sr}) in {mp3_path}")
        if expected_ch is not None and ch != expected_ch:
            raise ValueError(f"Staged MP3 channel count mismatch ({ch} != {expected_ch}) in {mp3_path}")

        spf = 384 if layer == 1 else (576 if (not is_m1 and layer == 3) else 1152)
        base_fb = (spf * br_kbps * 125) // hz
        if layer == 1:
            base_fb &= ~3

        audio_start = found_off
        hdr_skip = 0
        has_raw_decl_frames = False
        raw_decl_frames = 0
        has_raw_decl_bytes = False
        raw_decl_bytes = 0
        total_frames = 0
        vbr_bytes_raw = 0
        have_lame_gap = False
        enc_delay = 0
        enc_pad = 0
        if layer == 3:
            f.seek(found_off)
            f0_buf = f.read(f0_len)
            if len(f0_buf) != f0_len:
                raise ValueError(f"Truncated Frame 0 in staged MP3 {mp3_path}")
            # Mirror mp3_frame_min_valid on Frame 0 (even when Frame 0 is a Xing/Info/VBRI header frame!)
            _m2d_l3_side_info(f0_buf, 0, f0_len, ch, found_off, mp3_path)
            crc = 2 if (f0_buf[1] & 0x01) == 0 else 0
            side = (17 if ch == 1 else 32) if is_m1 else (9 if ch == 1 else 17)
            xoff = 4 + crc + side
            voff = 4 + crc + 32
            is_meta_f0 = False
            if xoff + 8 <= f0_len and f0_buf[xoff : xoff + 4] in (b"Xing", b"Info"):
                is_meta_f0 = True
                xflags = struct.unpack_from(">I", f0_buf, xoff + 4)[0]
                xp = xoff + 8
                if xflags & 0x01:
                    if xp + 4 > f0_len:
                        raise ValueError(f"Truncated Xing frame count in staged MP3 {mp3_path}")
                    has_raw_decl_frames = True
                    raw_decl_frames = struct.unpack_from(">I", f0_buf, xp)[0]
                    total_frames = raw_decl_frames
                    xp += 4
                if xflags & 0x02:
                    if xp + 4 > f0_len:
                        raise ValueError(f"Truncated Xing byte count in staged MP3 {mp3_path}")
                    has_raw_decl_bytes = True
                    raw_decl_bytes = struct.unpack_from(">I", f0_buf, xp)[0]
                    vbr_bytes_raw = raw_decl_bytes
                    xp += 4
                if xflags & 0x04 and xp + 100 <= f0_len:
                    xp += 100
                if xflags & 0x08 and xp + 4 <= f0_len:
                    xp += 4
                if xp + 24 <= f0_len and f0_buf[xp : xp + 4] in (b"LAME", b"Lavc", b"Lavf", b"GOGO"):
                    d0, d1, d2 = f0_buf[xp + 21], f0_buf[xp + 22], f0_buf[xp + 23]
                    d_enc = (d0 << 4) | (d1 >> 4)
                    p_enc = ((d1 & 0x0F) << 8) | d2
                    if d_enc <= 2880 and p_enc <= 5760:
                        enc_delay = d_enc
                        enc_pad = p_enc
                        have_lame_gap = True
            elif voff + 26 <= f0_len and f0_buf[voff : voff + 4] == b"VBRI" and struct.unpack_from(">H", f0_buf, voff + 4)[0] == 1:
                is_meta_f0 = True
                vbri_delay = struct.unpack_from(">H", f0_buf, voff + 6)[0]
                has_raw_decl_bytes = True
                raw_decl_bytes = struct.unpack_from(">I", f0_buf, voff + 10)[0]
                vbr_bytes_raw = raw_decl_bytes
                has_raw_decl_frames = True
                raw_decl_frames = struct.unpack_from(">I", f0_buf, voff + 14)[0]
                total_frames = raw_decl_frames
                if 0 < vbri_delay <= 2880:
                    enc_delay = vbri_delay
                    enc_pad = 0
                    have_lame_gap = True
            if is_meta_f0:
                if found_off + f0_len + 4 > end:
                    raise ValueError(f"Metadata-only Xing/Info/VBRI stream with no audio frames in {mp3_path}")
                f.seek(found_off + f0_len)
                hi_a0 = _m2d_mp3_hdr_info(f.read(4), 0)
                if hi_a0 is None or hi_a0[0] != vkey:
                    raise ValueError(f"Invalid first audio frame after Xing/VBRI header in {mp3_path}")
                audio_start = found_off + f0_len
                hdr_skip = f0_len
                br_kbps = hi_a0[5]
                base_fb = (spf * br_kbps * 125) // hz

        phys_with_hdr = end - found_off
        phys_avail = end - audio_start
        if phys_avail <= 0:
            raise ValueError(f"Zero playable audio bytes in staged MP3 {mp3_path}")

        # Mirror open_fw/src/mp3.c:2285-2326 (AND mp3_validate_stream:2781-2790) byte-count & frame-count validation:
        # 1) Reject inconsistent advertised Xing/Info/VBRI byte count outright, and also mirror firmware's discard rule.
        vbr_meta_trusted = True
        if has_raw_decl_bytes:
            if (
                vbr_bytes_raw <= hdr_skip
                or vbr_bytes_raw > phys_with_hdr
                or (phys_with_hdr - vbr_bytes_raw) > 4096
                or (
                    vbr_bytes_raw < phys_with_hdr
                    and not _m2d_file_range_all_zero(f, found_off + vbr_bytes_raw, end)
                )
            ):
                vbr_meta_trusted = False
        if not vbr_meta_trusted:
            total_frames = 0
            have_lame_gap = False
            raise ValueError(
                f"Staged MP3 Xing/Info/VBRI byte count ({raw_decl_bytes}) inconsistent with physical extent ({phys_with_hdr}) in {mp3_path}"
            )
        if total_frames > 0:
            if total_frames * 16 > phys_avail + 16 or total_frames * 2884 < phys_avail:
                total_frames = 0
                have_lame_gap = False
                raise ValueError(
                    f"Staged MP3 Xing/Info/VBRI frame count ({raw_decl_frames}) implausible for audio extent ({phys_avail} B) in {mp3_path}"
                )

        # 2) Mirror open_fw/src/mp3.c:mp3_probe_stream 64-frame prefix probe & probe_samples64 bound first:
        audio_bytes = phys_avail
        cur = audio_start
        n_walked = 0
        sum_bytes = 0
        same_br = True
        padded_any = False
        hit_eof = False
        while n_walked < 64:
            if cur >= end:
                hit_eof = True
                break
            rem = end - cur
            if rem < 4:
                audio_bytes = cur - audio_start
                hit_eof = True
                break
            f.seek(cur)
            fh4 = f.read(4)
            if len(fh4) < 4:
                raise ValueError(f"Short read while probing staged MP3 {mp3_path}")
            if fh4 == b"\x00\x00\x00\x00":
                audio_bytes = cur - audio_start
                hit_eof = True
                break
            hi_w = _m2d_mp3_hdr_info(fh4, 0)
            if hi_w is None or hi_w[0] != vkey or hi_w[7] > rem:
                raise ValueError(f"Corrupt or truncated MPEG frame at offset {cur} in staged MP3 {mp3_path}")
            if hi_w[5] != br_kbps:
                same_br = False
            if hi_w[6] != 0:
                padded_any = True
            sum_bytes += hi_w[7]
            cur += hi_w[7]
            n_walked += 1
        if cur >= end:
            hit_eof = True
        if n_walked == 0 or audio_bytes <= 0:
            raise ValueError(f"Zero playable MPEG frames in staged MP3 {mp3_path}")
        if hit_eof and total_frames > 0 and n_walked != total_frames:
            raise ValueError(
                f"Staged MP3 physical frame count ({n_walked}) mismatches Xing/VBRI header ({total_frames}) in {mp3_path}"
            )

        if total_frames > 0:
            probe_samples64 = total_frames * spf
            if have_lame_gap and layer == 3:
                lead = enc_delay + 529
                tail = (enc_pad - 529) if enc_pad > 529 else 0
                if lead <= 0xFFFF and tail <= 0xFFFF and probe_samples64 > lead + tail:
                    probe_samples64 -= lead + tail
        elif hit_eof:
            probe_samples64 = n_walked * spf
        elif not same_br:
            est_frames = (audio_bytes * n_walked + (sum_bytes // 2)) // sum_bytes
            if est_frames == 0:
                est_frames = n_walked
            probe_samples64 = est_frames * spf
        else:
            if not padded_any and base_fb > 0:
                cbr_frames = audio_bytes // base_fb
                probe_samples64 = cbr_frames * spf
            else:
                slot_num = spf * br_kbps * 125
                cbr_frames = (audio_bytes * hz + (slot_num // 2)) // slot_num
                probe_samples64 = cbr_frames * spf

        if probe_samples64 <= 0 or probe_samples64 > MP3_MAX_TOTAL_SAMPLES:
            raise ValueError(
                f"Staged MP3 total samples ({probe_samples64}) outside firmware supported range "
                f"(1..{MP3_MAX_TOTAL_SAMPLES}) in {mp3_path}"
            )

        # 3) Walk 100% of physical MPEG frames across [audio_start .. end) using a 256 KiB sliding window
        # (matching mp3_validate_stream's full-stream Layer-I/II/III side-info, bit-reservoir, Huffman payload,
        # frame-count, format-uniformity, and zero-tail invariants).
        p_cur = audio_start
        phys_walked = 0
        win_base = 0
        win_buf = b""
        reserv_bytes = b""
        max_reserv = 511 if is_m1 else 255
        max_frames_guard = (MP3_MAX_TOTAL_SAMPLES // spf) + 64
        while p_cur < end:
            rem_s = end - p_cur
            if rem_s < 4:
                if not _m2d_file_range_all_zero(f, p_cur, end):
                    raise ValueError(f"Staged MP3 has non-zero trailing garbage at offset {p_cur} in {mp3_path}")
                break
            need_win = min(rem_s, 2048)
            if not win_buf or p_cur < win_base or p_cur + need_win > win_base + len(win_buf):
                f.seek(p_cur)
                win_buf = f.read(min(262144, rem_s))
                if len(win_buf) < min(4, rem_s):
                    raise ValueError(f"Short read at offset {p_cur} in staged MP3 {mp3_path}")
                win_base = p_cur
            boff = p_cur - win_base
            if win_buf[boff : boff + 4] == b"\x00\x00\x00\x00":
                if rem_s > 4096 or not _m2d_file_range_all_zero(f, p_cur, end):
                    raise ValueError(f"Staged MP3 has zeroed/corrupt mid-stream bytes at offset {p_cur} in {mp3_path}")
                break
            hi_p = _m2d_mp3_hdr_info(win_buf, boff)
            if hi_p is None or hi_p[0] != vkey or hi_p[7] > rem_s:
                raise ValueError(f"Staged MP3 has corrupt or truncated MPEG frame at offset {p_cur} in {mp3_path}")
            flen_p = hi_p[7]
            if boff + flen_p > len(win_buf):
                f.seek(p_cur)
                win_buf = f.read(min(262144, rem_s))
                if len(win_buf) < flen_p:
                    raise ValueError(f"Short read for MPEG frame at offset {p_cur} in staged MP3 {mp3_path}")
                win_base = p_cur
                boff = 0
            if layer == 3:
                mdb, p23_sum, fmain, ovh, gr_list = _m2d_l3_side_info(
                    win_buf, boff, flen_p, ch, p_cur, mp3_path
                )
                avail_reserv = len(reserv_bytes)
                if mdb > avail_reserv:
                    raise ValueError(
                        f"Staged MP3 has bit-reservoir underflow (need {mdb} B, have {avail_reserv} B) at offset {p_cur} in {mp3_path}"
                    )
                tot_main = mdb + fmain
                if p23_sum > tot_main * 8:
                    raise ValueError(
                        f"Staged MP3 granule part_23_length ({p23_sum} bits) exceeds payload ({tot_main * 8} bits) at offset {p_cur} in {mp3_path}"
                    )
                mbuf = (reserv_bytes[avail_reserv - mdb :] if mdb else b"") + win_buf[boff + ovh : boff + flen_p]
                gr_bit = 0
                for p23, part2_b, big_v, sfb_row, tabsel, regcnt, c1_tab in gr_list:
                    _m2d_l3_validate_granule_huff(
                        mbuf, gr_bit, p23, part2_b, big_v, sfb_row, tabsel, regcnt, c1_tab, p_cur, mp3_path
                    )
                    gr_bit += p23
                used_b = (p23_sum + 7) // 8
                keep_b = min(max_reserv, tot_main - used_b)
                reserv_bytes = mbuf[tot_main - keep_b : tot_main] if keep_b > 0 else b""
            else:
                _m2d_l12_validate_frame(win_buf, boff, flen_p, layer, p_cur, mp3_path)
            p_cur += flen_p
            phys_walked += 1
            if phys_walked > max_frames_guard:
                raise ValueError(
                    f"Staged MP3 physical total samples exceed firmware MP3_MAX_TOTAL_SAMPLES ({MP3_MAX_TOTAL_SAMPLES}) in {mp3_path}"
                )

        if phys_walked == 0:
            raise ValueError(f"Staged MP3 contains zero physical MPEG frames in {mp3_path}")
        if (has_raw_decl_frames and (raw_decl_frames == 0 or phys_walked != raw_decl_frames)) or (
            total_frames > 0 and phys_walked != total_frames
        ):
            raise ValueError(
                f"Staged MP3 physical frame count ({phys_walked}) mismatches Xing/Info/VBRI header ({raw_decl_frames}) in {mp3_path}"
            )
        phys_samples64 = phys_walked * spf
        if have_lame_gap and layer == 3 and has_raw_decl_frames:
            lead = enc_delay + 529
            tail = (enc_pad - 529) if enc_pad > 529 else 0
            if lead <= 0xFFFF and tail <= 0xFFFF and phys_samples64 > lead + tail:
                phys_samples64 -= lead + tail
        if phys_samples64 <= 0 or phys_samples64 > MP3_MAX_TOTAL_SAMPLES:
            raise ValueError(
                f"Staged MP3 physical total samples ({phys_samples64}) outside firmware supported range "
                f"(1..{MP3_MAX_TOTAL_SAMPLES}) in {mp3_path}"
            )

    dur_ms = (phys_samples64 * 1000) // hz
    return min(0xFFFFFFFF, dur_ms)


def _mp3_duration_ms(mp3_path: Path, sample_rate: int, fallback_ms: int = 0) -> int:
    """Read exact gapless duration_ms from Frame 0 Xing/Info + LAME tags (matching open_fw/src/mp3.c)."""
    with mp3_path.open("rb") as f:
        buf = f.read(4096)
    pos = 0
    while pos + 10 <= len(buf) and buf[pos : pos + 3] == b"ID3":
        flags = buf[pos + 5]
        sz_b = buf[pos + 6 : pos + 10]
        if any(b & 0x80 for b in sz_b):
            break
        tag_sz = ((sz_b[0] << 21) | (sz_b[1] << 14) | (sz_b[2] << 7) | sz_b[3]) + 10
        if flags & 0x10:
            tag_sz += 10
        pos += tag_sz
        if pos >= len(buf):
            with mp3_path.open("rb") as f:
                f.seek(pos)
                buf = f.read(2048)
            pos = 0
    if pos + 4 <= len(buf) and buf[pos] == 0xFF and (buf[pos + 1] & 0xE0) == 0xE0:
        ver_bits = (buf[pos + 1] >> 3) & 0x3
        layer_bits = (buf[pos + 1] >> 1) & 0x3
        mode_bits = (buf[pos + 3] >> 6) & 0x3
        is_mpeg1 = ver_bits == 0x3
        spf = 1152 if is_mpeg1 else 576
        mono = mode_bits == 0x3
        side_len = (17 if mono else 32) if is_mpeg1 else (9 if mono else 17)
        x_off = pos + 4 + side_len
        if x_off + 8 <= len(buf) and buf[x_off : x_off + 4] in (b"Xing", b"Info"):
            x_flags = struct.unpack_from(">I", buf, x_off + 4)[0]
            cur = x_off + 8
            total_frames = 0
            if (x_flags & 0x1) and cur + 4 <= len(buf):
                total_frames = struct.unpack_from(">I", buf, cur)[0]
                cur += 4
            if x_flags & 0x2:
                cur += 4
            if x_flags & 0x4:
                cur += 100
            if x_flags & 0x8:
                cur += 4
            if total_frames > 0:
                samples = total_frames * spf
                if layer_bits == 0x1 and cur + 24 <= len(buf) and buf[cur : cur + 4] in (b"LAME", b"Lavc", b"Lavf", b"GOGO"):
                    d0, d1, d2 = buf[cur + 21], buf[cur + 22], buf[cur + 23]
                    enc_delay = (d0 << 4) | (d1 >> 4)
                    enc_pad = ((d1 & 0x0F) << 8) | d2
                    if enc_delay <= 2880 and enc_pad <= 5760:
                        lead = enc_delay + 529
                        tail = (enc_pad - 529) if enc_pad > 529 else 0
                        if samples > lead + tail:
                            samples -= lead + tail
                return int(round((samples * 1000.0) / sample_rate))
    ffprobe = shutil.which("ffprobe")
    if ffprobe:
        probe = _probe_with_ffprobe(mp3_path)
        dur_s = float(((probe or {}).get("format") or {}).get("duration") or 0.0)
        if dur_s > 0.0:
            return int(round(dur_s * 1000.0))
    return fallback_ms


def convert_item_audio(
    item: SourceItem,
    dst_wav: Path,
    sample_rate: int,
    channels: int,
    pcm: bool = False,
    mp3: bool = False,
    m4a: bool = False,
    passthrough_m4a: bool = False,
    bitrate: Optional[str] = None,
    resolved_mode: str = "books",
) -> int:
    """Convert one SourceItem to OpenFW WAV, MP3, or M4A/M4B at dst_wav. Returns output duration_ms."""
    if sum(1 for x in (pcm, mp3, m4a) if x) > 1:
        raise ValueError("Cannot combine --pcm, --mp3, and --m4a/--m4b")
    if item.start_sec is not None and item.end_sec is not None and item.end_sec <= item.start_sec:
        raise ValueError(
            f"Refusing zero-or-negative duration slice ({item.start_sec}..{item.end_sec}) for {item.title!r}"
        )
    if item.start_sec is None and item.end_sec is not None and item.end_sec <= 0.0:
        raise ValueError(
            f"Refusing zero-or-negative duration slice (0..{item.end_sec}) for {item.title!r}"
        )

    ffmpeg = shutil.which("ffmpeg")
    if m4a:
        dst_wav.parent.mkdir(parents=True, exist_ok=True)
        if (
            passthrough_m4a
            and item.start_sec is None
            and item.end_sec is None
            and item.source_path.suffix.lower() in (".m4a", ".m4b")
        ):
            try:
                dur_ms_m4a, _, _ = _probe_and_validate_staged_m4a(item.source_path)
                tmp_m4a = dst_wav.parent / f".{dst_wav.name}.tmp.{os.getpid()}.{threading.get_ident()}{dst_wav.suffix}"
                try:
                    shutil.copyfile(item.source_path, tmp_m4a)
                    with open(tmp_m4a, "rb") as mf:
                        os.fsync(mf.fileno())
                    tmp_m4a.replace(dst_wav)
                except Exception:
                    tmp_m4a.unlink(missing_ok=True)
                    raise
                return dur_ms_m4a
            except ValueError:
                pass  # Fall back to ffmpeg AAC-LC transcode when non-compliant

        if sample_rate not in VALID_MP3_RATES:
            raise ValueError(f"Unsupported M4A/M4B sample rate {sample_rate}; valid rates: {VALID_MP3_RATES}")
        if not ffmpeg:
            raise RuntimeError("ffmpeg is required for --m4a/--m4b encoding")
        br_arg = bitrate or ("64k" if resolved_mode == "books" and channels == 1 else "128k")
        tmp_m4a = dst_wav.parent / f".{dst_wav.name}.tmp.{os.getpid()}.{threading.get_ident()}{dst_wav.suffix}"
        try:
            cmd = [ffmpeg, "-v", "error", "-y"]
            if item.start_sec is not None:
                cmd.extend(["-ss", f"{item.start_sec:.6f}"])
            if item.end_sec is not None:
                cmd.extend(["-to", f"{item.end_sec:.6f}"])
            cmd.extend([
                "-i", str(item.source_path),
                "-vn",
                "-ac", str(channels),
                "-ar", str(sample_rate),
                "-c:a", "aac",
                "-profile:a", "aac_low",
                "-b:a", br_arg,
                "-movflags", "+faststart",
                "-f", "ipod",
                str(tmp_m4a),
            ])
            subprocess.run(cmd, check=True)
            dur_ms_m4a, _, _ = _probe_and_validate_staged_m4a(
                tmp_m4a, expected_sr=sample_rate, expected_ch=channels
            )
            with open(tmp_m4a, "rb") as mf:
                os.fsync(mf.fileno())
            tmp_m4a.replace(dst_wav)
        except Exception:
            tmp_m4a.unlink(missing_ok=True)
            raise
        return dur_ms_m4a

    if mp3:
        if sample_rate not in VALID_MP3_RATES:
            raise ValueError(f"Unsupported MP3 sample rate {sample_rate}; valid MPEG rates: {VALID_MP3_RATES}")
        br_arg = _normalize_mp3_bitrate(
            bitrate, resolved_mode=resolved_mode, sample_rate=sample_rate, channels=channels
        )
        if not ffmpeg:
            raise RuntimeError("ffmpeg (with libmp3lame) is required for --mp3 encoding")
        dst_wav.parent.mkdir(parents=True, exist_ok=True)
        tmp_mp3 = dst_wav.parent / f".{dst_wav.name}.tmp.{os.getpid()}.{threading.get_ident()}.mp3"
        try:
            cmd = [ffmpeg, "-v", "error", "-y"]
            if item.start_sec is not None:
                cmd.extend(["-ss", f"{item.start_sec:.6f}"])
            if item.end_sec is not None:
                cmd.extend(["-to", f"{item.end_sec:.6f}"])
            cmd.extend([
                "-i", str(item.source_path),
                "-vn",
                "-map_metadata", "-1",
                "-ac", str(channels),
                "-ar", str(sample_rate),
                "-c:a", "libmp3lame",
                "-b:a", br_arg,
                "-write_xing", "1",
                "-id3v2_version", "0",
                "-f", "mp3",
                str(tmp_mp3),
            ])
            subprocess.run(cmd, check=True)
            if not tmp_mp3.is_file() or tmp_mp3.stat().st_size < 24:
                raise RuntimeError(f"ffmpeg produced an empty or truncated MP3 for {item.source_path}")
            dur_ms_mp3 = _probe_and_validate_staged_mp3(
                tmp_mp3, expected_sr=sample_rate, expected_ch=channels
            )
            with open(tmp_mp3, "rb") as mf:
                os.fsync(mf.fileno())
            tmp_mp3.replace(dst_wav)
        except Exception:
            tmp_mp3.unlink(missing_ok=True)
            raise
        return dur_ms_mp3

    if ffmpeg:
        with tempfile.TemporaryDirectory(prefix="media_conv_") as td:
            tmp_wav = Path(td) / "ffmpeg_out.wav"
            cmd = [ffmpeg, "-v", "error", "-y"]
            if item.start_sec is not None:
                cmd.extend(["-ss", f"{item.start_sec:.6f}"])
            if item.end_sec is not None:
                cmd.extend(["-to", f"{item.end_sec:.6f}"])
            codec = "pcm_s16le" if pcm else "adpcm_ima_wav"
            cmd.extend([
                "-i", str(item.source_path),
                "-vn",
                "-map_metadata", "-1",
                "-ac", str(channels),
                "-ar", str(sample_rate),
                "-c:a", codec,
                "-f", "wav",
                str(tmp_wav),
            ])
            subprocess.run(cmd, check=True)
            normalize_ffmpeg_wav_to_dst(tmp_wav, dst_wav, pcm=pcm)
    else:
        if item.source_path.suffix.lower() != ".wav" or item.start_sec is not None or item.end_sec is not None:
            raise RuntimeError("ffmpeg is required for non-WAV inputs and chapter slicing")
        _convert_pcm_wav_streaming(item.source_path, dst_wav, sample_rate, channels, pcm=pcm)

    # Read back true duration from written WAV header (bounded read, chunk-aware)
    with dst_wav.open("rb") as wf:
        hdr = wf.read(60)
    pos = 12
    data_bytes_hdr: Optional[int] = None
    while pos + 8 <= len(hdr):
        cid = hdr[pos : pos + 4]
        csz = struct.unpack_from("<I", hdr, pos + 4)[0]
        if cid == b"fact" and pos + 12 <= len(hdr):
            total_frames = struct.unpack_from("<I", hdr, pos + 8)[0]
            return int(round((total_frames * 1000.0) / sample_rate))
        if cid == b"data":
            data_bytes_hdr = csz
            break
        pos += 8 + csz + (csz & 1)
    if data_bytes_hdr is not None and pcm:
        total_frames = data_bytes_hdr // (channels * 2)
        return int(round((total_frames * 1000.0) / sample_rate))
    if item.duration_ms > 0:
        return item.duration_ms
    return 0


def convert_media(
    inputs: Sequence[Path],
    dest_root: Path,
    mode: str = "auto",
    person: Optional[str] = None,
    work: Optional[str] = None,
    sample_rate: Optional[int] = None,
    channels: Optional[int] = None,
    subtitles: Optional[Path] = None,
    pcm: bool = False,
    mp3: bool = False,
    m4a: bool = False,
    bitrate: Optional[str] = None,
    overwrite: bool = False,
    dry_run: bool = False,
    provision_sd: bool = False,
    flat: bool = False,
    provision_create_root: bool = True,
) -> List[Tuple[Path, Optional[Path]]]:
    """Convert media inputs into OpenFW /audiobooks or /music layout."""
    if sum(1 for x in (pcm, mp3, m4a) if x) > 1:
        raise ValueError("Cannot combine --pcm, --mp3, and --m4a/--m4b")
    resolved_mode, items = plan_sources(
        inputs,
        mode=mode,
        person_override=person,
        work_override=work,
        subtitles_override=subtitles,
        split_chapters=(not m4a),
    )
    lib_root = "audiobooks" if resolved_mode == "books" else "music"
    default_music_sr = 44100 if (mp3 or m4a) else 32000
    default_books_sr = 44100 if m4a else 16000
    sr = sample_rate if sample_rate is not None else (default_books_sr if resolved_mode == "books" else default_music_sr)
    ch = channels if channels is not None else ((2 if m4a else 1) if resolved_mode == "books" else 2)
    passthrough_m4a = bool(m4a and sample_rate is None and channels is None and bitrate is None)
    if m4a:
        if sr not in VALID_MP3_RATES:
            raise ValueError(f"Unsupported M4A/M4B sample rate {sr}; valid rates: {VALID_MP3_RATES}")
    elif mp3:
        if sr not in VALID_MP3_RATES:
            raise ValueError(f"Unsupported MP3 sample rate {sr}; valid MPEG rates: {VALID_MP3_RATES}")
        _normalize_mp3_bitrate(bitrate, resolved_mode=resolved_mode, sample_rate=sr, channels=ch)
    elif sr not in VALID_DAC_RATES:
        raise ValueError(f"Unsupported sample rate {sr}; valid DAC PLL rates: {VALID_DAC_RATES}")
    if ch not in (1, 2):
        raise ValueError(f"Unsupported channel count {ch}; must be 1 or 2")
    out_ext = ((".m4b" if resolved_mode == "books" else ".m4a") if m4a else (".mp3" if mp3 else ".wav"))
    alt_ext = ".wav" if (mp3 or m4a) else ".mp3"

    # Group items by target directory key so multi-.m4b / multi-album / --flat invocations dedup collisions cleanly
    default_person = "Unknown Author" if lib_root == "audiobooks" else "Unknown Artist"
    default_work = "Unknown Book" if lib_root == "audiobooks" else "Unknown Album"
    grouped_keys: List[Tuple[str, str]] = []
    grouped_items: Dict[Tuple[str, str], List[SourceItem]] = {}
    for it in items:
        p_k = "" if flat else _exfat_ci_key((it.person or default_person).strip())
        w_k = _exfat_ci_key((it.work or default_work).strip())
        gk = (p_k, w_k)
        if gk not in grouped_items:
            grouped_keys.append(gk)
            grouped_items[gk] = []
        grouped_items[gk].append(it)

    if not dry_run and provision_sd:
        sd_provision.provision_sd_dir(dest_root, create_root=provision_create_root)

    cues_cache: Dict[Tuple[Path, Optional[int]], List[TimedCue]] = {}
    seen_out_dirs: set[str] = set()
    seen_dst_wavs: set[str] = set()
    results: List[Tuple[Path, Optional[Path]]] = []

    for gk in grouped_keys:
        g_list = grouped_items[gk]
        p_clean, w_clean, fnames = build_safe_output_paths(
            lib_root,
            g_list[0].person,
            g_list[0].work,
            [(it.index, it.title) for it in g_list],
            flat=flat,
            ext=out_ext,
        )
        rel_dir = f"/{lib_root}/{w_clean}" if flat else f"/{lib_root}/{p_clean}/{w_clean}"
        if _exfat_ci_key(rel_dir) in seen_out_dirs:
            prefix_dir = f"/{lib_root}/"
            if flat:
                w_budget = max(
                    8,
                    min(
                        EXFAT_MAX_NAME_BYTES,
                        OPENFW_MAX_DIR_BYTES - utf8_len(prefix_dir) - 1 - EXFAT_MAX_NAME_BYTES,
                    ),
                )
            else:
                w_budget = max(
                    8,
                    min(
                        EXFAT_MAX_NAME_BYTES,
                        OPENFW_MAX_DIR_BYTES - utf8_len(prefix_dir) - 2 - EXFAT_MAX_NAME_BYTES - utf8_len(p_clean),
                    ),
                )
            base_w = w_clean
            dir_sfx = 2
            while True:
                sfx = f"_{dir_sfx}"
                w_cand = (truncate_utf8(base_w, max(1, w_budget - utf8_len(sfx))) or base_w[:1]) + sfx
                p_clean, w_clean, fnames = build_safe_output_paths(
                    lib_root,
                    g_list[0].person,
                    w_cand,
                    [(it.index, it.title) for it in g_list],
                    flat=flat,
                    ext=out_ext,
                )
                rel_dir = f"/{lib_root}/{w_clean}" if flat else f"/{lib_root}/{p_clean}/{w_clean}"
                if _exfat_ci_key(rel_dir) not in seen_out_dirs:
                    break
                dir_sfx += 1
        seen_out_dirs.add(_exfat_ci_key(rel_dir))
        out_dir = (dest_root / lib_root / w_clean) if flat else (dest_root / lib_root / p_clean / w_clean)
        max_stem_bytes = max(8, min(EXFAT_MAX_NAME_BYTES, OPENFW_MAX_DIR_BYTES - utf8_len(rel_dir) - 1) - 4)
        if not dry_run:
            out_dir.mkdir(parents=True, exist_ok=True)

        for it, fname in zip(g_list, fnames):
            dst_wav = out_dir / fname
            if str(dst_wav).casefold() in seen_dst_wavs:
                stem = dst_wav.stem
                suffix_idx = 2
                while True:
                    sfx = f"_{suffix_idx}"
                    base_avail = max(1, max_stem_bytes - utf8_len(sfx))
                    base_stem = truncate_utf8(stem, base_avail) or stem[:base_avail]
                    cand = f"{base_stem}{sfx}{out_ext}"
                    dst_wav = out_dir / cand
                    if str(dst_wav).casefold() not in seen_dst_wavs:
                        break
                    suffix_idx += 1
            seen_dst_wavs.add(str(dst_wav).casefold())
            dst_cwx: Optional[Path] = None

            cues: List[TimedCue] = []
            if it.subtitle_path is not None:
                cache_dur = None if it.subtitle_slice is not None else (it.duration_ms or None)
                cache_key = (it.subtitle_path, cache_dur)
                if cache_key not in cues_cache:
                    cues_cache[cache_key] = load_timed_cues(it.subtitle_path, duration_ms=cache_dur)
                raw_cues = cues_cache[cache_key]
                if it.subtitle_slice is not None:
                    cues = slice_cues_for_chapter(raw_cues, it.subtitle_slice[0], it.subtitle_slice[1])
                else:
                    cues = raw_cues
                if cues:
                    dst_cwx = dst_wav.with_suffix(".cwx")

            if dry_run:
                print(f"[DRY-RUN] {it.source_path.name} -> {dst_wav}" + (f" + {dst_cwx.name}" if dst_cwx else ""))
                results.append((dst_wav, dst_cwx))
                continue

            stale_cwx = dst_wav.with_suffix(".cwx")
            alt_audio = dst_wav.with_suffix(alt_ext)
            bak_wav = dst_wav.parent / _apmem_bak_name(dst_wav.name)
            bak_alt = dst_wav.parent / _apmem_bak_name(alt_audio.name)
            bak_cwx = dst_wav.parent / _apmem_bak_name(stale_cwx.name)
            txn_path = dst_wav.parent / _apmem_txn_name(dst_wav.stem)
            lock_path = dst_wav.parent / f".{dst_wav.stem}.wav.lock"
            skip_precheck = False
            skipped_cwx_res: Optional[Path] = None
            with _dst_publish_lock(lock_path), _dst_publish_lock(out_dir / ".autoplay.state.lock"):
                if dst_wav.is_dir():
                    raise IsADirectoryError(f"Destination audio path is a directory: {dst_wav}")
                if alt_audio.is_dir():
                    raise IsADirectoryError(f"Destination sibling audio path is a directory: {alt_audio}")
                if stale_cwx.is_dir():
                    raise IsADirectoryError(f"Destination CWX path is a directory: {stale_cwx}")
                finalize_apmem_file_migration(out_dir, _locked=True)
                if not overwrite and (dst_wav.exists() or alt_audio.exists() or stale_cwx.exists()):
                    skip_precheck = True
                    skipped_cwx_res = stale_cwx if stale_cwx.exists() else None
                    if dst_wav.exists():
                        print(f"[SKIP] {dst_wav} (already exists; pass --overwrite to replace)")
                    elif alt_audio.exists():
                        print(f"[SKIP] {dst_wav} (sibling {alt_audio.name} already exists; pass --overwrite to replace)")
                    else:
                        print(f"[SKIP] {dst_wav} (orphan {stale_cwx.name} already exists; pass --overwrite to replace)")
            if skip_precheck:
                results.append((dst_wav, skipped_cwx_res))
                continue

            uniq = f"{os.getpid()}.{threading.get_ident()}"
            stage_wav = dst_wav.parent / f".{dst_wav.name}.stage.{uniq}{out_ext}"
            stage_cwx: Optional[Path] = None
            moved_wav = False
            moved_alt = False
            moved_cwx = False
            pub_wav = False
            pub_cwx = False
            cwx_bytes: Optional[bytes] = None
            skipped_under_lock = False
            staged_wav_bytes = 0
            try:
                dur_ms = convert_item_audio(
                    it,
                    stage_wav,
                    sr,
                    ch,
                    pcm=pcm,
                    mp3=mp3,
                    m4a=m4a,
                    passthrough_m4a=passthrough_m4a,
                    bitrate=bitrate,
                    resolved_mode=resolved_mode,
                )
                _fsync_file(stage_wav)
                staged_wav_bytes = stage_wav.stat().st_size
                if dst_cwx is not None and cues:
                    lbl = "Text" if resolved_mode == "books" else "Lyrics"
                    cwx_bytes = cues_to_cwx_bytes(cues, title=it.title, speaker_label=lbl, duration_ms=dur_ms)
                    stage_cwx = dst_wav.parent / f".{dst_wav.name}.stage.{uniq}.cwx"
                    with open(stage_cwx, "wb") as cf:
                        cf.write(cwx_bytes)
                        cf.flush()
                        os.fsync(cf.fileno())
            except Exception:
                stage_wav.unlink(missing_ok=True)
                if stage_cwx is not None:
                    stage_cwx.unlink(missing_ok=True)
                raise

            need_mig_cleanup = False
            txn_created = False
            committed_media = False
            with _dst_publish_lock(lock_path), _dst_publish_lock(out_dir / ".autoplay.state.lock"):
                try:
                    if dst_wav.is_dir():
                        raise IsADirectoryError(f"Destination audio path is a directory: {dst_wav}")
                    if alt_audio.is_dir():
                        raise IsADirectoryError(f"Destination sibling audio path is a directory: {alt_audio}")
                    if stale_cwx.is_dir():
                        raise IsADirectoryError(f"Destination CWX path is a directory: {stale_cwx}")
                    finalize_apmem_file_migration(out_dir, _locked=True)
                    if not overwrite and (dst_wav.exists() or alt_audio.exists() or stale_cwx.exists()):
                        skipped_under_lock = True
                        skipped_cwx_res = stale_cwx if stale_cwx.exists() else None
                        if dst_wav.exists():
                            print(f"[SKIP] {dst_wav} (already exists; pass --overwrite to replace)")
                        elif alt_audio.exists():
                            print(f"[SKIP] {dst_wav} (sibling {alt_audio.name} already exists; pass --overwrite to replace)")
                        else:
                            print(f"[SKIP] {dst_wav} (orphan {stale_cwx.name} already exists; pass --overwrite to replace)")
                    else:
                        has_alt = alt_audio.exists()
                        had_new = dst_wav.exists()
                        had_cwx = stale_cwx.exists()
                        alt_old_size_tag = (alt_audio.stat().st_size & 0xFFFFFFFF) if has_alt else 0
                        journaled = False
                        if has_alt:
                            need_mig_cleanup = True
                            journaled = bool(
                                prepare_apmem_file_migration(
                                    out_dir,
                                    alt_audio.name,
                                    alt_old_size_tag,
                                    dst_wav.name,
                                    staged_wav_bytes & 0xFFFFFFFF,
                                    _locked=True,
                                    host_txn=True,
                                    had_new=had_new,
                                    had_cwx=had_cwx,
                                )
                            )
                        if has_alt or had_new or had_cwx:
                            _write_host_txn_marker(
                                out_dir,
                                txn_path,
                                phase="PREPARE",
                                apmem_journaled=journaled,
                                has_alt=has_alt,
                                alt_name=alt_audio.name if has_alt else "",
                                alt_sz=alt_old_size_tag,
                                had_new=had_new,
                                dst_name=dst_wav.name,
                                dst_sz=staged_wav_bytes & 0xFFFFFFFF,
                                had_cwx=had_cwx,
                                cwx_name=stale_cwx.name,
                            )
                            txn_created = True
                        if had_new:
                            dst_wav.replace(bak_wav)
                            moved_wav = True
                        if had_cwx:
                            stale_cwx.replace(bak_cwx)
                            moved_cwx = True
                        stage_wav.replace(dst_wav)
                        pub_wav = True
                        if stage_cwx is not None and dst_cwx is not None and cwx_bytes is not None:
                            stage_cwx.replace(dst_cwx)
                            pub_cwx = True
                        if has_alt:
                            alt_audio.replace(bak_alt)
                            moved_alt = True
                        # Barrier 1: make published files and backups durable while backups remain recoverable.
                        _fsync_dir(out_dir)
                        if txn_created:
                            # Commit Barrier: durably advance transaction phase to COMMIT before deleting ANY backup!
                            _write_host_txn_marker(
                                out_dir,
                                txn_path,
                                phase="COMMIT",
                                apmem_journaled=journaled,
                                has_alt=has_alt,
                                alt_name=alt_audio.name if has_alt else "",
                                alt_sz=alt_old_size_tag,
                                had_new=had_new,
                                dst_name=dst_wav.name,
                                dst_sz=staged_wav_bytes & 0xFFFFFFFF,
                                had_cwx=had_cwx,
                                cwx_name=stale_cwx.name,
                            )
                        committed_media = True
                except Exception:
                    if not committed_media:
                        if not pub_wav:
                            stage_wav.unlink(missing_ok=True)
                        if stage_cwx is not None and not pub_cwx:
                            stage_cwx.unlink(missing_ok=True)
                        if txn_created and txn_path.exists():
                            try:
                                _recover_single_host_txn(
                                    out_dir, txn_path, dst_wav.stem, from_live_rollback=True
                                )
                            except OSError:
                                pass
                        else:
                            if pub_cwx and dst_cwx is not None:
                                try:
                                    dst_cwx.unlink(missing_ok=True)
                                except OSError:
                                    pass
                            if pub_wav:
                                try:
                                    dst_wav.unlink(missing_ok=True)
                                except OSError:
                                    pass
                            try:
                                _fsync_dir(out_dir)
                            except OSError:
                                pass
                            if need_mig_cleanup:
                                try:
                                    finalize_apmem_file_migration(
                                        out_dir, _locked=True, _dir_synced=True, _skip_txn_scan=True
                                    )
                                except OSError:
                                    pass
                    raise

                if not skipped_under_lock:
                    unlinked_bak = False
                    if moved_alt:
                        bak_alt.unlink(missing_ok=True)
                        unlinked_bak = True
                    if moved_wav:
                        bak_wav.unlink(missing_ok=True)
                        unlinked_bak = True
                    if moved_cwx:
                        bak_cwx.unlink(missing_ok=True)
                        unlinked_bak = True
                    if unlinked_bak:
                        _fsync_dir(out_dir)
                    if need_mig_cleanup:
                        finalize_apmem_file_migration(
                            out_dir, _locked=True, _dir_synced=True, _skip_txn_scan=True
                        )
                    if txn_created:
                        txn_path.unlink(missing_ok=True)
                        _fsync_dir(out_dir)

            if skipped_under_lock:
                stage_wav.unlink(missing_ok=True)
                if stage_cwx is not None:
                    stage_cwx.unlink(missing_ok=True)
                results.append((dst_wav, skipped_cwx_res))
                continue
            print(f"Wrote {dst_wav} ({staged_wav_bytes:,} B, {sr} Hz, {ch} ch)")
            if pub_cwx and dst_cwx is not None and cwx_bytes is not None:
                print(f"Wrote {dst_cwx} ({len(cwx_bytes):,} B)")
            elif overwrite and moved_cwx:
                print(f"Removed stale {stale_cwx}")

            results.append((dst_wav, dst_cwx))

    return results


# ---------------------------------------------------------------------------
# Comprehensive Self-Test Harness (Cleanroom Python + C Interop + FFmpeg E2E)
# ---------------------------------------------------------------------------

def run_self_test() -> int:
    # 1. Path sanitization, BMP preservation, non-BMP strip, <=63 B name, <=159 B path, padding, collisions
    p_clean, w_clean, fnames = build_safe_output_paths(
        "audiobooks",
        "Karel Čapek 🎧 /:\\*?\"<>|",
        "Válka s mloky — " + "Очень длинное название книги про саламандр " * 3,
        [
            (1, "...Chapter: 1 / Привет 👋"),
            (2, "A" * 80 + " first"),
            (2, "A" * 80 + " second"),
            (105, "Švejk\x00\x1f end."),
        ],
    )
    assert "🎧" not in p_clean and "👋" not in fnames[0]
    assert "Čapek" in p_clean
    assert fnames[0].startswith("001 ") and fnames[3].startswith("105 ")
    assert fnames[1] != fnames[2] and "_2.wav" in fnames[2]
    for fn in fnames:
        assert utf8_len(fn) <= EXFAT_MAX_NAME_BYTES, f"Filename > 63 B: {fn}"
        rel = f"/audiobooks/{p_clean}/{w_clean}/{fn}"
        assert utf8_len(rel) <= OPENFW_MAX_DIR_BYTES, f"Rel path > 159 B: {rel}"
        assert utf8_len(rel.replace(".wav", ".cwx")) <= OPENFW_MAX_DIR_BYTES

    # Verify exact 9 vs 105 padding
    _, _, pad_9 = build_safe_output_paths("music", "Björk", "Homogenic", [(i, f"Track {i}") for i in range(1, 10)])
    assert pad_9[0].startswith("01 ") and pad_9[-1].startswith("09 ")
    _, _, pad_100 = build_safe_output_paths("music", "Artist", "Box Set", [(i, f"Track {i}") for i in range(1, 101)])
    assert pad_100[0].startswith("001 ") and pad_100[-1].startswith("100 ")

    # 2. LRC / SRT / VTT parsing + CWX1 word <= 47 B + CWX_FLAG_TURN_START only on line start
    lrc_cues = parse_lrc("[00:01.20]Hello world\n[00:03.50]<00:03.50>Second <00:04.10>line\n", duration_ms=6000)
    assert len(lrc_cues) == 2 and lrc_cues[0].start_ms == 1200 and lrc_cues[1].words is not None
    srt_cues = parse_srt("1\n00:00:01,000 --> 00:00:03,000\n<i>First</i> cue\n\n2\n00:00:04,500 --> 00:00:06,500\n" + "Supercalifragilisticexpialidocious" * 3 + "\n")
    assert len(srt_cues) == 2 and srt_cues[0].text == "First cue"
    vtt_cues = parse_vtt("WEBVTT\n\nNOTE ignore me\n\n00:01.000 --> 00:02.500 align:start\n<v Bob>Hello VTT\n")
    assert len(vtt_cues) == 1 and vtt_cues[0].text == "Hello VTT"

    cwx_bin = cues_to_cwx_bytes(srt_cues, title="Test Book", speaker_label="Text", duration_ms=7000)

    with tempfile.TemporaryDirectory(prefix="media_selftest_") as td:
        tmp = Path(td)

        # 2b. Synthetic WAVE_FORMAT_EXTENSIBLE (0xFFFE) unwrap tests (PCM & IMA-ADPCM, ch=1 & ch=2)
        for ch_ext, ba_ext, spb_ext, sr_ext in ((1, 1024, 2041, 96000), (2, 1024, 1017, 192000)):
            fake_blk = b"\x00" * ba_ext
            fmt_ext = struct.pack(
                "<4sIHHIIHHHHI16sH",
                b"fmt ", 42, 0xFFFE, ch_ext, sr_ext, (sr_ext * ba_ext) // spb_ext,
                ba_ext, 4, 24, 4, (4 if ch_ext == 1 else 3), _WAVE_SUBFORMAT_IMA_ADPCM, spb_ext,
            )
            fact_ext = struct.pack("<4sII", b"fact", 4, spb_ext)
            data_ext = struct.pack("<4sI", b"data", len(fake_blk)) + fake_blk
            riff_ext = struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_ext) + len(fact_ext) + len(data_ext), b"WAVE")
            src_ext = tmp / f"ext_adpcm_{ch_ext}.wav"
            dst_ext = tmp / f"out_adpcm_{ch_ext}.wav"
            src_ext.write_bytes(riff_ext + fmt_ext + fact_ext + data_ext)
            normalize_ffmpeg_wav_to_dst(src_ext, dst_ext, pcm=False)
            out_h = dst_ext.read_bytes()[:60]
            assert out_h[52:56] == b"data"
            assert struct.unpack_from("<HHIIHHHH", out_h, 20) == (
                0x0011, ch_ext, sr_ext, (sr_ext * ba_ext) // spb_ext, ba_ext, 4, 2, spb_ext
            )

        pcm_payload = b"\x01\x00\xff\xff" * 4
        fmt_pcm_ext = struct.pack(
            "<4sIHHIIHHHHI16s",
            b"fmt ", 40, 0xFFFE, 2, 176400, 176400 * 4, 4, 16, 22, 16, 3, _WAVE_SUBFORMAT_PCM,
        )
        data_pcm_ext = struct.pack("<4sI", b"data", len(pcm_payload)) + pcm_payload
        src_pcm_ext = tmp / "ext_pcm.wav"
        dst_pcm_ext = tmp / "out_pcm.wav"
        src_pcm_ext.write_bytes(
            struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_pcm_ext) + len(data_pcm_ext), b"WAVE")
            + fmt_pcm_ext + data_pcm_ext
        )
        normalize_ffmpeg_wav_to_dst(src_pcm_ext, dst_pcm_ext, pcm=True)
        assert struct.unpack_from("<HHIIHH", dst_pcm_ext.read_bytes(), 20) == (1, 2, 176400, 176400 * 4, 4, 16)

        # Reject unknown 0xFFFE SubFormat GUID
        bad_fmt = struct.pack(
            "<4sIHHIIHHHHI16s",
            b"fmt ", 40, 0xFFFE, 2, 96000, 96000 * 4, 4, 16, 22, 16, 3, b"\x03\x00\x00\x00" + _WAVE_EXTENSIBLE_GUID_TAIL,
        )
        bad_ext = tmp / "bad_ext.wav"
        bad_ext.write_bytes(
            struct.pack("<4sI4s", b"RIFF", 4 + len(bad_fmt) + len(data_pcm_ext), b"WAVE")
            + bad_fmt + data_pcm_ext
        )
        bad_rejected = False
        try:
            normalize_ffmpeg_wav_to_dst(bad_ext, tmp / "bad_out.wav", pcm=True)
        except ValueError:
            bad_rejected = True
        assert bad_rejected

        # 2c. Pure-Python zero-duration chapter guards
        zero_item = SourceItem(
            source_path=tmp / "dummy.m4b", index=1, title="Zero", person="A", work="B",
            start_sec=0.0, end_sec=0.0, duration_ms=0,
        )
        zero_rejected = False
        try:
            convert_item_audio(zero_item, tmp / "zero.wav", 16000, 1)
        except ValueError:
            zero_rejected = True
        assert zero_rejected

        dummy_m4b = tmp / "empty_chapters.m4b"
        dummy_m4b.write_bytes(b"")
        z_mode, z_items = plan_sources(
            [dummy_m4b],
            probe_fn=lambda _p: {
                "format": {"duration": "3.0", "tags": {"artist": "A", "album": "B"}},
                "streams": [],
                "chapters": [
                    {"start_time": "0.0", "end_time": "0.0", "tags": {"title": "Empty"}},
                    {"start_time": "1.0", "end_time": "1.0", "tags": {"title": "Also Empty"}},
                ],
            },
        )
        assert z_mode == "books" and len(z_items) == 1
        assert z_items[0].start_sec is None and z_items[0].end_sec is None and z_items[0].duration_ms == 3000

        # 3. Cleanroom mono 16 kHz & stereo 32 kHz IMA-ADPCM WAVs + ffmpeg-absent fallback path
        sr_m, dur_s = 16000, 2
        mono_pcm = [int(14000.0 * math.sin(2.0 * math.pi * 440.0 * i / sr_m)) for i in range(sr_m * dur_s)]
        mono_wav = tmp / "mono_16k.wav"
        write_ima_adpcm_wav_from_pcm_samples(mono_wav, mono_pcm, sr_m, 1)
        assert mono_wav.read_bytes()[52:56] == b"data"  # data_offset == 60

        sr_s = 32000
        stereo_pcm: List[int] = []
        for i in range(sr_s * dur_s):
            stereo_pcm.append(int(12000.0 * math.sin(2.0 * math.pi * 440.0 * i / sr_s)))
            stereo_pcm.append(int(12000.0 * math.sin(2.0 * math.pi * 660.0 * i / sr_s)))
        stereo_wav = tmp / "stereo_32k.wav"
        write_ima_adpcm_wav_from_pcm_samples(stereo_wav, stereo_pcm, sr_s, 2)
        assert stereo_wav.read_bytes()[52:56] == b"data"

        # Exercise ffmpeg-absent fallback (stereo 22050 -> mono 16000, mono 16000 -> stereo 32000)
        src_st_pcm_wav = tmp / "src_st_22050.wav"
        st_in = []
        for i in range(22050):
            s = int(9000.0 * math.sin(2.0 * math.pi * 440.0 * i / 22050))
            st_in.extend((s, s))
        write_ima_adpcm_wav_from_pcm_samples(src_st_pcm_wav, st_in, 22050, 2, pcm=True)
        src_mo_pcm_wav = tmp / "src_mo_16000.wav"
        write_ima_adpcm_wav_from_pcm_samples(src_mo_pcm_wav, mono_pcm[:16000], 16000, 1, pcm=True)

        fb_mono_wav = tmp / "fb_mono_16k.wav"
        fb_stereo_wav = tmp / "fb_stereo_32k.wav"
        real_which = shutil.which
        shutil.which = lambda _cmd: None  # type: ignore[assignment]
        try:
            dur_fb_m = convert_item_audio(
                SourceItem(src_st_pcm_wav, 1, "FB Mono", "A", "B", duration_ms=1000),
                fb_mono_wav, 16000, 1, pcm=False,
            )
            dur_fb_s = convert_item_audio(
                SourceItem(src_mo_pcm_wav, 1, "FB Stereo", "A", "B", duration_ms=1000),
                fb_stereo_wav, 32000, 2, pcm=False,
            )
            assert 900 <= dur_fb_m <= 1100 and 900 <= dur_fb_s <= 1100
        finally:
            shutil.which = real_which

        cwx_file = tmp / "test.cwx"
        cwx_file.write_bytes(cwx_bin)

        repo_root = TOOLS_DIR.parent
        c_src = tmp / "interop_test.c"
        c_bin = tmp / "interop_test"
        c_src.write_text(
            r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw_wav.h"
#include "openfw_cwx.h"

typedef struct { FILE *fp; } fs_t;
static int fs_read(void *u, uint32_t off, void *dst, uint32_t len, uint32_t *out) {
    fs_t *fs = (fs_t *)u;
    if (fseek(fs->fp, (long)off, SEEK_SET) != 0) return -1;
    size_t got = fread(dst, 1, len, fs->fp);
    if (out) *out = (uint32_t)got;
    return 0;
}

static void check_wav_snr(const char *path, uint16_t exp_ch, uint32_t exp_sr, uint16_t exp_ba) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    uint8_t hdr[512];
    size_t hl = fread(hdr, 1, sizeof(hdr), f);
    assert(hl >= 60);
    wav_stream_info_t wi;
    assert(wav_parse_stream(hdr, (uint32_t)hl, &wi) == 0);
    assert(wi.format_tag == WAV_FMT_IMA_ADPCM);
    assert(wi.channels == exp_ch);
    assert(wi.sample_rate == exp_sr);
    assert(wi.block_align == exp_ba);
    assert(wi.samples_per_block == 505);
    assert(wi.data_offset == 60);

    uint8_t blk[512];
    int16_t pcm[1010];
    double sig_e = 0.0, err_e = 0.0;
    size_t frame = 0;
    for (int b = 0; b < 8; b++) {
        assert(fseek(f, (long)(wi.data_offset + (uint32_t)(b * exp_ba)), SEEK_SET) == 0);
        assert(fread(blk, 1, exp_ba, f) == exp_ba);
        int nf = wav_decode_ima_adpcm_block(blk, exp_ba, exp_ch, pcm, 505);
        assert(nf == 505);
        for (int i = 0; i < nf; i++, frame++) {
            double ref_l = (exp_ch == 1 ? 14000.0 : 12000.0) * sin(2.0 * 3.14159265358979323846 * 440.0 * (double)frame / (double)exp_sr);
            double dl = (double)pcm[i * exp_ch] - ref_l;
            sig_e += ref_l * ref_l;
            err_e += dl * dl;
            if (exp_ch == 2) {
                double ref_r = 12000.0 * sin(2.0 * 3.14159265358979323846 * 660.0 * (double)frame / (double)exp_sr);
                double dr = (double)pcm[i * 2 + 1] - ref_r;
                sig_e += ref_r * ref_r;
                err_e += dr * dr;
            }
        }
    }
    double snr = 10.0 * log10(sig_e / (err_e + 1e-9));
    assert(snr > 30.0);
    fclose(f);
}

static void check_wav_generic(const char *path, int is_pcm, uint16_t exp_ch, uint32_t exp_sr) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    uint8_t hdr[512];
    size_t hl = fread(hdr, 1, sizeof(hdr), f);
    assert(hl >= 44);
    wav_stream_info_t wi;
    assert(wav_parse_stream(hdr, (uint32_t)hl, &wi) == 0);
    assert(wi.channels == exp_ch);
    assert(wi.sample_rate == exp_sr);
    if (is_pcm) {
        assert(wi.format_tag == WAV_FMT_PCM);
        assert(wi.bits_per_sample == 16);
        assert(wi.block_align == exp_ch * 2);
        assert(wi.data_offset == 44);
    } else {
        assert(wi.format_tag == WAV_FMT_IMA_ADPCM);
        assert(wi.bits_per_sample == 4);
        assert(wi.data_offset == 60);
        assert(wi.block_align <= 4096);
        assert(wi.samples_per_block <= 4096 / exp_ch);
        uint8_t blk[4096];
        int16_t pcm[4096];
        uint32_t nblk = wi.data_bytes / wi.block_align;
        assert(nblk >= 1);
        assert(fseek(f, (long)wi.data_offset, SEEK_SET) == 0);
        for (uint32_t b = 0; b < nblk; b++) {
            assert(fread(blk, 1, wi.block_align, f) == wi.block_align);
            int nf = wav_decode_ima_adpcm_block(blk, wi.block_align, wi.channels, pcm, wi.samples_per_block);
            assert(nf == (int)wi.samples_per_block);
        }
    }
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--check-wav") == 0) {
        assert(argc == 6);
        check_wav_generic(argv[2], atoi(argv[3]), (uint16_t)atoi(argv[4]), (uint32_t)atoi(argv[5]));
        printf("WAV_GENERIC_OK\n");
        return 0;
    }

    assert(argc == 4);
    check_wav_snr(argv[1], 1, 16000, 256);
    check_wav_snr(argv[2], 2, 32000, 512);

    FILE *fc = fopen(argv[3], "rb");
    assert(fc != NULL);
    fseek(fc, 0, SEEK_END);
    long sz = ftell(fc);
    fs_t fs = { fc };
    cwx_stream_t cs;
    assert(cwx_open(&cs, fs_read, &fs, (uint32_t)sz) == 0);
    assert(cs.word_count >= 4);

    cwx_word_t w;
    int idx = 0;
    while (cwx_next_word(&cs, &w) == 1) {
        assert(w.text_len <= 47);
        if (idx == 0) assert((w.flags & CWX_FLAG_TURN_START) != 0);
        if (idx == 1) assert((w.flags & CWX_FLAG_TURN_START) == 0); /* "cue" in same cue */
        if (idx == 2) assert((w.flags & CWX_FLAG_TURN_START) != 0); /* first split chunk of cue 2 */
        idx++;
    }
    assert(idx == (int)cs.word_count);

    cwx_tr_pager_t pager;
    cwx_tr_view_t view;
    cwx_tr_pager_init(&pager, &cs, CWX_TR_MAX_LINE_W);
    assert(cwx_tr_pager_update(&pager, 1500, 0, &view) == 1);
    assert(view.active_slot >= 1 && view.active_slot <= 4);
    fclose(fc);
    printf("MEDIA_C_INTEROP_OK\n");
    return 0;
}
""",
            encoding="utf-8",
        )
        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        assert cc is not None
        subprocess.run(
            [
                cc, "-O2", "-Wall", "-Wextra", "-Werror",
                f"-I{repo_root / 'open_fw' / 'include'}",
                str(c_src),
                str(repo_root / "open_fw" / "src" / "wav.c"),
                str(repo_root / "open_fw" / "src" / "cwx.c"),
                "-lm", "-o", str(c_bin),
            ],
            check=True,
        )
        res = subprocess.run(
            [str(c_bin), str(mono_wav), str(stereo_wav), str(cwx_file)],
            check=True, stdout=subprocess.PIPE, text=True,
        )
        assert "MEDIA_C_INTEROP_OK" in res.stdout
        for fb_path, fb_ch, fb_sr in ((fb_mono_wav, 1, 16000), (fb_stereo_wav, 2, 32000)):
            r_fb = subprocess.run(
                [str(c_bin), "--check-wav", str(fb_path), "0", str(fb_ch), str(fb_sr)],
                check=True, stdout=subprocess.PIPE, text=True,
            )
            assert "WAV_GENERIC_OK" in r_fb.stdout

        # 4. End-to-end .m4b chaptered audiobook + folder music + hi-res 0xFFFE + zero-dur chapter tests
        ffmpeg = shutil.which("ffmpeg")
        ffprobe = shutil.which("ffprobe")
        if ffmpeg and ffprobe:
            # Build a 2-chapter .m4b + .srt
            tone_wav = tmp / "tone_src.wav"
            tone_samps = [int(10000.0 * math.sin(2.0 * math.pi * 330.0 * i / 16000)) for i in range(16000 * 4)]
            arr = array.array("h", tone_samps)
            if sys.byteorder != "little":
                arr.byteswap()
            tone_wav.write_bytes(build_pcm_header_44(16000, 1, len(arr.tobytes())) + arr.tobytes())

            ffmeta = tmp / "chapters.ffmeta"
            ffmeta.write_text(
                ";FFMETADATA1\n"
                "album_artist=R. L. Stevenson\n"
                "album=Jekyll & Hyde\n"
                "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=2000\ntitle=Story of the Door\n"
                "[CHAPTER]\nTIMEBASE=1/1000\nSTART=2000\nEND=4000\ntitle=Search for Mr Hyde\n",
                encoding="utf-8",
            )
            m4b_path = tmp / "jekyll.m4b"
            subprocess.run(
                [ffmpeg, "-v", "error", "-y", "-i", str(tone_wav), "-i", str(ffmeta), "-map_metadata", "1", "-c:a", "aac", "-f", "ipod", str(m4b_path)],
                check=True,
            )
            srt_path = tmp / "jekyll.srt"
            srt_path.write_text(
                "1\n00:00:00,200 --> 00:00:01,500\nChapter one line\n\n"
                "2\n00:00:02,200 --> 00:00:03,500\nChapter two line\n",
                encoding="utf-8",
            )

            sd_out = tmp / "sd_mount"
            ab_res = convert_media([m4b_path], sd_out, mode="auto", provision_sd=True)
            assert len(ab_res) == 2
            for w_p, c_p in ab_res:
                assert w_p.is_file() and w_p.read_bytes()[52:56] == b"data"
                assert c_p is not None and c_p.is_file() and c_p.read_bytes()[:4] == b"CWX1"
            assert (sd_out / "audiobooks" / "README.html").is_file()
            assert (sd_out / "record-ns").is_dir()

            # Zero-duration bookmark chapter (START=0, END=0) followed by real chapter (START=0, END=2000)
            zero_ffmeta = tmp / "zero_ch.ffmeta"
            zero_ffmeta.write_text(
                ";FFMETADATA1\n"
                "album_artist=Author Zero\n"
                "album=Zero Marker Test\n"
                "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=0\ntitle=Intro Zero\n"
                "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=2000\ntitle=Real Chapter\n",
                encoding="utf-8",
            )
            zero_m4b = tmp / "zero_marker.m4b"
            subprocess.run(
                [ffmpeg, "-v", "error", "-y", "-i", str(tone_wav), "-i", str(zero_ffmeta), "-map_metadata", "1", "-c:a", "aac", "-f", "ipod", str(zero_m4b)],
                check=True,
            )
            zero_res = convert_media([zero_m4b], sd_out, mode="books")
            assert len(zero_res) == 1
            assert zero_res[0][0].name == "01 Real Chapter.wav"
            assert not (zero_res[0][0].parent / "01 Intro Zero.wav").exists()

            # Hi-res sample rates (88200, 96000, 176400, 192000) x ch=(1, 2) x (IMA-ADPCM, --pcm)
            short_wav = tmp / "short_src.wav"
            short_samps = arr.tobytes()[: 16000 * 2 // 5]  # 0.2 s
            short_wav.write_bytes(build_pcm_header_44(16000, 1, len(short_samps)) + short_samps)
            hires_dir = tmp / "hires_src"
            hires_dir.mkdir()
            (hires_dir / "01 HiRes.wav").write_bytes(short_wav.read_bytes())
            for hr_sr in (88200, 96000, 176400, 192000):
                for hr_ch in (1, 2):
                    for hr_pcm in (False, True):
                        hr_dest = tmp / f"hr_{hr_sr}_{hr_ch}_{int(hr_pcm)}"
                        hr_res = convert_media(
                            [hires_dir], hr_dest, mode="music",
                            person="HiRes", work="Test", sample_rate=hr_sr, channels=hr_ch, pcm=hr_pcm,
                        )
                        assert len(hr_res) == 1
                        r_hr = subprocess.run(
                            [str(c_bin), "--check-wav", str(hr_res[0][0]), str(int(hr_pcm)), str(hr_ch), str(hr_sr)],
                            check=True, stdout=subprocess.PIPE, text=True,
                        )
                        assert "WAV_GENERIC_OK" in r_hr.stdout

            # Folder conversion -> music 32 kHz stereo + .lrc
            album_dir = tmp / "Sample Album"
            album_dir.mkdir()
            (album_dir / "01 Intro.wav").write_bytes(tone_wav.read_bytes())
            (album_dir / "01 Intro.lrc").write_text("[00:00.50]Track one lyrics\n", encoding="utf-8")
            (album_dir / "02 Finale.wav").write_bytes(tone_wav.read_bytes())
            mus_res = convert_media([album_dir], sd_out, mode="music", person="Nina Simone", work="Pastel Blues")
            assert len(mus_res) == 2
            assert mus_res[0][0].parent == sd_out / "music" / "Nina Simone" / "Pastel Blues"
            assert mus_res[0][0].name == "01 Intro.wav"
            assert mus_res[0][1] is not None and mus_res[0][1].name == "01 Intro.cwx"
            assert mus_res[1][1] is None

            # MP3 conversion (--mp3) for books (16 kHz mono 48k) and music (44.1 kHz stereo 128k) + C mp3.c interop
            mp3_check = subprocess.run(
                [ffmpeg, "-hide_banner", "-encoders"],
                check=False, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
            )
            if "libmp3lame" in (mp3_check.stdout or ""):
                mp3_sd = tmp / "sd_mp3"
                ab_mp3 = convert_media([m4b_path], mp3_sd, mode="books", mp3=True, bitrate="48k")
                assert len(ab_mp3) == 2 and ab_mp3[0][0].suffix == ".mp3"
                mus_mp3 = convert_media([album_dir], mp3_sd, mode="music", person="Nina Simone", work="Pastel Blues", mp3=True)
                assert len(mus_mp3) == 2 and mus_mp3[0][0].name == "01 Intro.mp3"
                assert mus_mp3[0][1] is not None and mus_mp3[0][1].name == "01 Intro.cwx"

                mp3_c_src = tmp / "mp3_interop.c"
                mp3_c_bin = tmp / "mp3_interop"
                mp3_c_src.write_text(
                    r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "openfw_mp3.h"

static int f_read(void *u, uint64_t off, uint8_t *dst, uint32_t len, uint32_t *got) {
    FILE *fp = (FILE *)u;
    if (fseek(fp, (long)off, SEEK_SET) != 0) return -1;
    size_t r = fread(dst, 1, len, fp);
    if (got) *got = (uint32_t)r;
    return 0;
}

int main(int argc, char **argv) {
    assert(argc == 4);
    FILE *fp = fopen(argv[1], "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    uint64_t sz = (uint64_t)ftell(fp);
    uint8_t work[4096];
    mp3_stream_info_t si;
    assert(mp3_probe_stream(f_read, fp, sz, work, sizeof(work), &si) == 0);
    assert(si.channels == (uint8_t)atoi(argv[2]));
    assert(si.sample_rate == (uint32_t)atoi(argv[3]));
    assert(si.declared_frames > 0);
    assert(mp3_validate_stream(f_read, fp, sz, work, sizeof(work), &si) == 0);
    assert(si.duration_exact == 1);
    assert(si.total_samples > si.sample_rate);
    fclose(fp);
    printf("MP3_INTEROP_OK\n");
    return 0;
}
""",
                    encoding="utf-8",
                )
                subprocess.run(
                    [
                        cc, "-O2", "-Wall", "-Wextra", "-Werror",
                        f"-I{repo_root / 'open_fw' / 'include'}",
                        str(mp3_c_src),
                        str(repo_root / "open_fw" / "src" / "mp3.c"),
                        "-o", str(mp3_c_bin),
                    ],
                    check=True,
                )
                r_m1 = subprocess.run([str(mp3_c_bin), str(ab_mp3[0][0]), "1", "16000"], check=True, stdout=subprocess.PIPE, text=True)
                assert "MP3_INTEROP_OK" in r_m1.stdout
                r_m2 = subprocess.run([str(mp3_c_bin), str(mus_mp3[0][0]), "2", "44100"], check=True, stdout=subprocess.PIPE, text=True)
                assert "MP3_INTEROP_OK" in r_m2.stdout

                # WAV -> MP3 audiobook conversion (--mp3 --overwrite) migrates exact {name_hash, size_tag}
                # records & focus in .autoplay.state (verified against C open_fw/src/apmem.c) while ignoring
                # obsolete wrong-size WAV records.
                mig_sd = tmp / "sd_apmem_mig"
                ab_wav_pre = convert_media([m4b_path], mig_sd, mode="books", mp3=False)
                assert len(ab_wav_pre) == 2 and ab_wav_pre[0][0].suffix == ".wav"
                book_dir = ab_wav_pre[0][0].parent
                w0_name, w0_sz = ab_wav_pre[0][0].name, ab_wav_pre[0][0].stat().st_size & 0xFFFFFFFF
                w1_name, w1_sz = ab_wav_pre[1][0].name, ab_wav_pre[1][0].stat().st_size & 0xFFFFFFFF

                apm_c_src = tmp / "apmem_interop.c"
                apm_c_bin = tmp / "apmem_interop"
                apm_c_src.write_text(
                    r"""
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "openfw_apmem.h"

static char g_host_dir[1024];
static char g_state_path[1200];

static int stat_host_entry(const char *dir_p, const char *fname, exfat_entry_t *e) {
    DIR *dp = opendir(dir_p);
    if (!dp) return -1;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcasecmp(de->d_name, fname) == 0) {
            char full[1400];
            snprintf(full, sizeof(full), "%s/%s", dir_p, de->d_name);
            struct stat st;
            if (stat(full, &st) == 0) {
                memset(e, 0, sizeof(*e));
                snprintf(e->name, sizeof(e->name), "%.*s", (int)(sizeof(e->name) - 1), de->d_name);
                e->size = (uint64_t)st.st_size;
                e->valid_data_len = e->size;
                e->is_dir = S_ISDIR(st.st_mode) ? 1u : 0u;
                e->first_cluster = 2u;
                closedir(dp);
                return 0;
            }
        }
    }
    closedir(dp);
    return 1; /* confirmed not found */
}

int exfat_find_path(const exfat_vol_t *v, const char *p, exfat_entry_t *e) {
    (void)v;
    if (g_host_dir[0] == '\0') return -1;
    if (strcmp(p, "/hostdir") == 0) {
        memset(e, 0, sizeof(*e));
        e->is_dir = 1u;
        e->first_cluster = 2u;
        return 0;
    }
    if (strncmp(p, "/hostdir/", 9) == 0) {
        return (stat_host_entry(g_host_dir, p + 9, e) == 0) ? 0 : -1;
    }
    return -1;
}
int exfat_find_in_dir_resume(const exfat_vol_t *v, const exfat_entry_t *d, const char *n,
                             exfat_dir_pos_t *p, int (*m)(void *), void *r, exfat_entry_t *e) {
    (void)v; (void)d; (void)p; (void)m; (void)r;
    if (g_host_dir[0] == '\0') return -1;
    return stat_host_entry(g_host_dir, n, e);
}
int exfat_delete_file(exfat_vol_t *v, const char *d, const char *n) { (void)v; (void)d; (void)n; return -1; }
int exfat_create_file(exfat_vol_t *v, const char *d, const char *n, exfat_writer_t *w) {
    (void)v; (void)d; (void)n; (void)w; return -1;
}
int exfat_write(exfat_writer_t *w, const void *b, uint32_t l) { (void)w; (void)b; (void)l; return -1; }
int exfat_close_file(exfat_writer_t *w) { (void)w; return -1; }
int exfat_abort_writer(exfat_writer_t *w) { (void)w; return -1; }
int exfat_read_file(const exfat_vol_t *v, const exfat_entry_t *e, uint64_t o, void *d, uint32_t l, uint32_t *g) {
    (void)v; (void)e;
    if (g_state_path[0] == '\0') return -1;
    FILE *fp = fopen(g_state_path, "rb");
    if (!fp) return -1;
    if (fseek(fp, (long)o, SEEK_SET) != 0) { fclose(fp); return -1; }
    size_t r = fread(d, 1, l, fp);
    fclose(fp);
    if (g) *g = (uint32_t)r;
    return (r == l) ? 0 : -1;
}
int exfat_overwrite_sector(exfat_vol_t *v, const exfat_entry_t *e, uint64_t o, const void *d) {
    (void)v; (void)e;
    if (g_state_path[0] == '\0') return -1;
    FILE *fp = fopen(g_state_path, "r+b");
    if (!fp) return -1;
    if (fseek(fp, (long)o, SEEK_SET) != 0) { fclose(fp); return -1; }
    size_t w = fwrite(d, 1, 512u, fp);
    fflush(fp);
    fclose(fp);
    return (w == 512u) ? 0 : -1;
}

static void put_slot(uint8_t img[16384], const char *name, uint32_t tag, uint32_t pos, uint32_t stamp) {
    uint32_t h = apmem_name_hash(name);
    uint32_t lsec = apmem_slot_lsec(h);
    uint8_t *pair = img + lsec * 1024u;
    uint32_t seq = 0u;
    int cur = apmem_pick_copy(pair, lsec, &seq);
    uint8_t *work = (cur == 1) ? (pair + 512) : pair;
    if (cur < 0) apmem_sec_empty(work, lsec);
    assert(apmem_slot_set(work, h, tag, pos, stamp) == 1);
    apmem_sec_seal(work, lsec, seq + 1u);
}

int main(int argc, char **argv) {
    assert(argc >= 2);
    uint8_t img[16384];
    if (strcmp(argv[1], "init") == 0) {
        assert(argc == 7);
        memset(img, 0, sizeof(img));
        apmem_sec_empty(img, 0u);
        apmem_hdr_set_focus(img, argv[5]);
        apmem_sec_seal(img, 0u, 1u);
        put_slot(img, argv[3], (uint32_t)strtoul(argv[4], NULL, 10), APMEM_POS_DONE, 10u);
        put_slot(img, argv[5], (uint32_t)strtoul(argv[6], NULL, 10), 42u, 11u);
        /* Also plant an obsolete wrong-size WAV slot that MUST NOT migrate if its current WAV has a different size */
        put_slot(img, "Obsolete_Only.wav", 999999u, APMEM_POS_DONE, 12u);
        FILE *fp = fopen(argv[2], "wb");
        assert(fp && fwrite(img, 1, sizeof(img), fp) == sizeof(img));
        fclose(fp);
        return 0;
    }
    if (strcmp(argv[1], "fw_finalize") == 0) {
        assert(argc == 3);
        snprintf(g_host_dir, sizeof(g_host_dir), "%s", argv[2]);
        snprintf(g_state_path, sizeof(g_state_path), "%s/.autoplay.state", argv[2]);
        exfat_vol_t vol;
        memset(&vol, 0, sizeof(vol));
        vol.root_dir_cluster = 2u;
        apmem_invalidate_cache();
        assert(apmem_migrate_finalize(&vol, "/") == 0);
        return 0;
    }
    assert(strcmp(argv[1], "verify") == 0 && argc == 9);
    FILE *fp = fopen(argv[2], "rb");
    assert(fp && fread(img, 1, sizeof(img), fp) == sizeof(img));
    fclose(fp);

    int c0 = apmem_pick_copy(img, 0u, NULL);
    assert(c0 >= 0);
    char focus[64];
    apmem_hdr_get_focus(img + (c0 ? 512 : 0), focus, sizeof(focus));
    assert(strcmp(focus, argv[5]) == 0);

    const char *m0 = argv[3]; uint32_t t0 = (uint32_t)strtoul(argv[4], NULL, 10);
    const char *m1 = argv[5]; uint32_t t1 = (uint32_t)strtoul(argv[6], NULL, 10);
    const char *w0 = argv[7]; uint32_t wt0 = (uint32_t)strtoul(argv[8], NULL, 10);

    uint32_t h0 = apmem_name_hash(m0), l0 = apmem_slot_lsec(h0), p0 = 0u;
    int k0 = apmem_pick_copy(img + l0 * 1024u, l0, NULL);
    assert(k0 >= 0 && apmem_slot_get(img + l0 * 1024u + (k0 ? 512 : 0), h0, t0, &p0) == 1 && p0 == APMEM_POS_DONE);

    uint32_t h1 = apmem_name_hash(m1), l1 = apmem_slot_lsec(h1), p1 = 0u;
    int k1 = apmem_pick_copy(img + l1 * 1024u, l1, NULL);
    assert(k1 >= 0 && apmem_slot_get(img + l1 * 1024u + (k1 ? 512 : 0), h1, t1, &p1) == 1 && p1 == 42u);

    uint32_t hw0 = apmem_name_hash(w0), lw0 = apmem_slot_lsec(hw0), pw0 = 0u;
    int kw0 = apmem_pick_copy(img + lw0 * 1024u, lw0, NULL);
    assert(kw0 >= 0 && apmem_slot_get(img + lw0 * 1024u + (kw0 ? 512 : 0), hw0, wt0, &pw0) == 0);

    uint32_t hob = apmem_name_hash("Obsolete_Only.mp3"), lob = apmem_slot_lsec(hob), pob = 0u;
    int kob = apmem_pick_copy(img + lob * 1024u, lob, NULL);
    if (kob >= 0) {
        assert(apmem_slot_get(img + lob * 1024u + (kob ? 512 : 0), hob, 12345u, &pob) == 0);
    }
    printf("APMEM_MIG_INTEROP_OK\n");
    return 0;
}
""",
                    encoding="utf-8",
                )
                subprocess.run(
                    [
                        cc, "-O2", "-Wall", "-Wextra", "-Werror",
                        f"-I{repo_root / 'open_fw' / 'include'}",
                        str(apm_c_src),
                        str(repo_root / "open_fw" / "src" / "apmem.c"),
                        "-o", str(apm_c_bin),
                    ],
                    check=True,
                )
                state_file = book_dir / ".autoplay.state"
                subprocess.run(
                    [str(apm_c_bin), "init", str(state_file), w0_name, str(w0_sz), w1_name, str(w1_sz)],
                    check=True,
                )
                # Also verify direct obsolete-size rejection via migrate_apmem_file_state
                migrate_apmem_file_state(book_dir, "Obsolete_Only.wav", 555555, "Obsolete_Only.mp3", 12345)

                def _read_slot_py(sf: Path, fname: str, sz_tag: int) -> Optional[int]:
                    raw_img = sf.read_bytes()
                    nh = _apmem_name_hash(fname)
                    ls = _apmem_slot_lsec(nh)
                    pair = raw_img[ls * 1024 : (ls + 1) * 1024]
                    cur, _ = _apmem_pick_copy(pair, ls)
                    if cur < 0:
                        return None
                    return _apmem_slot_get(pair[512:1024] if cur == 1 else pair[0:512], nh, sz_tag & 0xFFFFFFFF)

                def _read_journal_phase_py(sf: Path) -> int:
                    raw_img = sf.read_bytes()
                    cur0, _ = _apmem_pick_copy(raw_img[0:1024], 0)
                    assert cur0 >= 0
                    sec0 = raw_img[512:1024] if cur0 == 1 else raw_img[0:512]
                    return struct.unpack_from("<H", sec0, _APMEM_OFF_MIG_JOURNAL)[0]

                # Fault 1 (pre-commit rollback): fail alt_audio.replace(bak_alt) AFTER prepare_apmem_file_migration
                # and stage_wav.replace(dst_wav) ran -> WAV + CWX + .autoplay.state roll back cleanly to WAV identity
                orig_path_replace = Path.replace

                def _fail_alt_replace(self_p: Path, target_p: Path) -> Path:
                    if self_p == book_dir / w0_name:
                        raise OSError("injected pre-commit alt_audio rename failure")
                    return orig_path_replace(self_p, target_p)

                Path.replace = _fail_alt_replace  # type: ignore[method-assign]
                try:
                    failed_pre = False
                    try:
                        convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except OSError as exc:
                        assert "injected pre-commit" in str(exc)
                        failed_pre = True
                    assert failed_pre
                finally:
                    Path.replace = orig_path_replace  # type: ignore[method-assign]

                m0_expected_name = Path(w0_name).stem + ".mp3"
                assert (book_dir / w0_name).exists() and not (book_dir / m0_expected_name).exists()
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE

                # Fault 1b (pre-commit _fsync_dir barrier failure): fail _fsync_dir(book_dir) AFTER alt_audio.replace
                # ran -> backups are still retained and restore WAV + roll back .autoplay.state cleanly
                orig_fsync_dir = globals()["_fsync_dir"]
                fail_fsync_once = [True]

                def _fail_first_dir_fsync(p_dir: Path) -> None:
                    if p_dir == book_dir and fail_fsync_once[0] and (book_dir / _apmem_bak_name(w0_name)).exists():
                        fail_fsync_once[0] = False
                        raise OSError("injected pre-commit directory fsync failure")
                    orig_fsync_dir(p_dir)

                globals()["_fsync_dir"] = _fail_first_dir_fsync
                try:
                    failed_fsync = False
                    try:
                        convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except OSError as exc:
                        assert "directory fsync failure" in str(exc)
                        failed_fsync = True
                    assert failed_fsync
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir

                assert (book_dir / w0_name).exists() and not (book_dir / m0_expected_name).exists()
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE

                # Fault 1c (process termination immediately BEFORE publication barrier):
                # Publisher A prepares journal, publishes .mp3, moves .wav -> .openfw_bak, and terminates abruptly
                # before _fsync_dir(book_dir) or rollback runs. Recovery MUST require _fsync_dir(book_dir) first
                # (failing closed if _fsync_dir fails) and then restore .openfw_bak -> .wav + roll back journal.
                class _SimulatedKillBeforeBarrier(BaseException):
                    pass

                def _kill_at_barrier(p_dir: Path) -> None:
                    if p_dir == book_dir and (book_dir / _apmem_bak_name(w0_name)).exists():
                        raise _SimulatedKillBeforeBarrier()
                    orig_fsync_dir(p_dir)

                # BaseException bypasses `except Exception:` in convert_media, simulating SIGKILL right at _fsync_dir
                globals()["_fsync_dir"] = _kill_at_barrier
                try:
                    killed_ok = False
                    try:
                        convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except _SimulatedKillBeforeBarrier:
                        killed_ok = True
                    assert killed_ok
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir
                assert not (book_dir / w0_name).exists()
                assert (book_dir / _apmem_bak_name(w0_name)).exists()
                assert (book_dir / m0_expected_name).exists()
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_CLEAN

                # While _fsync_dir fails during recovery, journal resolution MUST fail closed without clearing state
                globals()["_fsync_dir"] = lambda _p: (_ for _ in ()).throw(OSError("recovery barrier unavailable"))
                try:
                    rec_blocked = False
                    try:
                        finalize_apmem_file_migration(book_dir)
                    except OSError as exc:
                        assert "recovery barrier unavailable" in str(exc)
                        rec_blocked = True
                    assert rec_blocked
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_CLEAN
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF

                # Once _fsync_dir succeeds, recovery syncs book_dir, restores w0_name, removes uncommitted .mp3, and
                # rolls journal back to IDLE with w0_name's DONE bookmark intact
                finalize_apmem_file_migration(book_dir)
                assert (book_dir / w0_name).exists() and not (book_dir / _apmem_bak_name(w0_name)).exists()
                assert not (book_dir / m0_expected_name).exists()
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE

                # Fault 1d (repeated barrier failures across BOTH publication and rollback):
                # Rollback MUST NOT finalize/roll back .autoplay.state when rollback's own _fsync_dir fails!
                fsync_fails_left = [2]
                fsync_armed_1d = [False]

                def _fail_two_dir_fsyncs(p_dir: Path) -> None:
                    if p_dir == book_dir and (book_dir / _apmem_bak_name(w0_name)).exists():
                        fsync_armed_1d[0] = True
                    if p_dir == book_dir and fsync_armed_1d[0] and fsync_fails_left[0] > 0:
                        fsync_fails_left[0] -= 1
                        raise OSError("injected repeated directory fsync failure")
                    orig_fsync_dir(p_dir)

                globals()["_fsync_dir"] = _fail_two_dir_fsyncs
                try:
                    failed_rep = False
                    try:
                        convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except OSError as exc:
                        assert "repeated directory fsync" in str(exc)
                        failed_rep = True
                    assert failed_rep
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir
                assert fsync_fails_left[0] == 0
                assert (book_dir / w0_name).exists() and not (book_dir / m0_expected_name).exists()
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_CLEAN
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                # Once _fsync_dir recovers, finalize syncs book_dir and completes journal rollback cleanly
                finalize_apmem_file_migration(book_dir)
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF

                # Fault 1e (publication barrier failure followed by source-restoration failure):
                # MUST preserve published .mp3, .openfw_bak, and MIG_CLEAN journal + slots, and ordinary recovery MUST
                # refuse to treat incomplete rollback as intentional deletion until source restoration succeeds.
                w0_bak_p = book_dir / _apmem_bak_name(w0_name)
                block_restore = [True]
                fail_pub_barrier = [True]

                def _fail_barrier_1e(p_dir: Path) -> None:
                    if p_dir == book_dir and fail_pub_barrier[0] and w0_bak_p.exists():
                        fail_pub_barrier[0] = False
                        raise OSError("injected barrier failure 1e")
                    orig_fsync_dir(p_dir)

                def _fail_bak_restore(self_p: Path, target_p: Path) -> Path:
                    if block_restore[0] and self_p == w0_bak_p and target_p == (book_dir / w0_name):
                        raise OSError("injected bak_alt restore failure 1e")
                    return orig_path_replace(self_p, target_p)

                globals()["_fsync_dir"] = _fail_barrier_1e
                Path.replace = _fail_bak_restore  # type: ignore[method-assign]
                try:
                    failed_1e = False
                    try:
                        convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except OSError as exc:
                        assert "barrier failure 1e" in str(exc)
                        failed_1e = True
                    assert failed_1e
                    # Published .mp3, .openfw_bak, and both slots + journal MUST remain preserved!
                    assert w0_bak_p.exists() and not (book_dir / w0_name).exists()
                    assert (book_dir / m0_expected_name).exists()
                    m0_1e_sz = (book_dir / m0_expected_name).stat().st_size & 0xFFFFFFFF
                    assert _read_journal_phase_py(state_file) == _APMEM_MIG_CLEAN
                    assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                    assert _read_slot_py(state_file, m0_expected_name, m0_1e_sz) == 0xFFFFFFFF
                    # Ordinary recovery while restoration still fails MUST raise OSError and NEVER erase WAV slot!
                    rec_1e_blocked = False
                    try:
                        finalize_apmem_file_migration(book_dir)
                    except OSError as exc:
                        assert "bak_alt restore failure 1e" in str(exc)
                        rec_1e_blocked = True
                    assert rec_1e_blocked
                    assert _read_journal_phase_py(state_file) == _APMEM_MIG_CLEAN
                    assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                finally:
                    Path.replace = orig_path_replace  # type: ignore[method-assign]
                    globals()["_fsync_dir"] = orig_fsync_dir

                # Once restoration succeeds, recovery restores w0_name, removes uncommitted .mp3, and rolls back cleanly
                finalize_apmem_file_migration(book_dir)
                assert (book_dir / w0_name).exists() and not w0_bak_p.exists()
                assert not (book_dir / m0_expected_name).exists()
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                assert _read_slot_py(state_file, m0_expected_name, m0_1e_sz) is None

                # Fault 1f (resumable rollback after source WAV rename already succeeded, when CWX restore fails or
                # process terminates between recovery mutations — tested BOTH with .autoplay.state AND journal-free):
                cwx0_name = f"{Path(w0_name).stem}.cwx"
                cwx0_p = book_dir / cwx0_name
                cwx0_bak_p = book_dir / _apmem_bak_name(cwx0_name)
                orig_cwx0_bytes = cwx0_p.read_bytes() + b"\x00ORIG_SENTINEL"
                cwx0_p.write_bytes(orig_cwx0_bytes)
                globals()["_fsync_dir"] = _kill_at_barrier
                try:
                    killed_1f = False
                    try:
                        convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except _SimulatedKillBeforeBarrier:
                        killed_1f = True
                    assert killed_1f
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir
                assert w0_bak_p.exists() and cwx0_bak_p.exists() and cwx0_p.read_bytes() != orig_cwx0_bytes

                # Attempt 1: source WAV rename succeeds and uncommitted MP3 is removed, THEN CWX restore fails!
                def _fail_cwx_restore(self_p: Path, target_p: Path) -> Path:
                    if self_p == cwx0_bak_p and target_p == cwx0_p:
                        raise OSError("injected mid-recovery cwx restore failure 1f")
                    return orig_path_replace(self_p, target_p)

                Path.replace = _fail_cwx_restore  # type: ignore[method-assign]
                try:
                    cwx_failed_1f = False
                    try:
                        finalize_apmem_file_migration(book_dir)
                    except OSError as exc:
                        assert "cwx restore failure 1f" in str(exc)
                        cwx_failed_1f = True
                    assert cwx_failed_1f
                finally:
                    Path.replace = orig_path_replace  # type: ignore[method-assign]

                # Source WAV is ALREADY public, yet journal MUST remain MIG_CLEAN and cwx0_bak_p MUST still exist!
                assert (book_dir / w0_name).exists() and not w0_bak_p.exists()
                assert not (book_dir / m0_expected_name).exists()
                assert cwx0_bak_p.exists() and cwx0_p.read_bytes() != orig_cwx0_bytes
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_CLEAN

                # Pass-12 Finding 3: run real C firmware apmem_migrate_finalize right NOW while WAV is public and CWX is
                # still only in cwx0_bak_p! Firmware clears .autoplay.state journal to IDLE, yet host .openfw_txn MUST
                # still retain HAD_CWX and finish restoring original CWX bytes on host retry!
                subprocess.run([str(apm_c_bin), "fw_finalize", str(book_dir)], check=True)
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF
                assert cwx0_bak_p.exists() and cwx0_p.read_bytes() != orig_cwx0_bytes

                # Attempt 2: simulated termination AFTER CWX restore succeeds, right at recovery's final _fsync_dir
                fail_post_cwx_sync = [True]

                def _kill_post_cwx_sync(p_dir: Path) -> None:
                    if p_dir == book_dir and fail_post_cwx_sync[0] and not cwx0_bak_p.exists():
                        fail_post_cwx_sync[0] = False
                        raise _SimulatedKillBeforeBarrier()
                    orig_fsync_dir(p_dir)

                globals()["_fsync_dir"] = _kill_post_cwx_sync
                try:
                    killed_sync_1f = False
                    try:
                        finalize_apmem_file_migration(book_dir)
                    except _SimulatedKillBeforeBarrier:
                        killed_sync_1f = True
                    assert killed_sync_1f
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir
                assert cwx0_p.read_bytes() == orig_cwx0_bytes and not cwx0_bak_p.exists()
                assert (book_dir / _apmem_txn_name(Path(w0_name).stem)).exists()

                # Attempt 3: completes barrier and clears .openfw_txn with original CWX + bookmark intact!
                finalize_apmem_file_migration(book_dir)
                assert cwx0_p.read_bytes() == orig_cwx0_bytes
                assert not (book_dir / _apmem_txn_name(Path(w0_name).stem)).exists()
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE
                assert _read_slot_py(state_file, w0_name, w0_sz) == 0xFFFFFFFF

                # Also verify journal-free resumable rollback (no .autoplay.state) via .openfw_txn marker
                jf_sd = tmp / "sd_jf_mig"
                jf_pre = convert_media([m4b_path], jf_sd, mode="books", mp3=False)
                jf_dir = jf_pre[0][0].parent
                jf_w0 = jf_pre[0][0].name
                jf_cwx0 = jf_dir / f"{Path(jf_w0).stem}.cwx"
                jf_cwx0_bak = jf_dir / _apmem_bak_name(jf_cwx0.name)
                jf_orig_cwx = jf_cwx0.read_bytes() + b"\x00JF_ORIG_CWX"
                jf_cwx0.write_bytes(jf_orig_cwx)

                def _kill_jf_barrier(p_dir: Path) -> None:
                    if p_dir == jf_dir and (jf_dir / _apmem_bak_name(jf_w0)).exists():
                        raise _SimulatedKillBeforeBarrier()
                    orig_fsync_dir(p_dir)

                globals()["_fsync_dir"] = _kill_jf_barrier
                try:
                    jf_killed = False
                    try:
                        convert_media([m4b_path], jf_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except _SimulatedKillBeforeBarrier:
                        jf_killed = True
                    assert jf_killed
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir

                def _fail_jf_cwx(self_p: Path, target_p: Path) -> Path:
                    if self_p == jf_cwx0_bak and target_p == jf_cwx0:
                        raise OSError("jf cwx restore failed")
                    return orig_path_replace(self_p, target_p)

                Path.replace = _fail_jf_cwx  # type: ignore[method-assign]
                try:
                    jf_failed = False
                    try:
                        convert_media([m4b_path], jf_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                    except OSError:
                        jf_failed = True
                    assert jf_failed
                finally:
                    Path.replace = orig_path_replace  # type: ignore[method-assign]
                assert (jf_dir / jf_w0).exists() and jf_cwx0_bak.exists()
                assert (jf_dir / _apmem_txn_name(Path(jf_w0).stem)).exists()
                convert_media([m4b_path], jf_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                assert (jf_dir / jf_w0).exists() and not (jf_dir / m0_expected_name).exists()
                assert jf_cwx0.read_bytes() == jf_orig_cwx and not jf_cwx0_bak.exists()
                assert not (jf_dir / _apmem_txn_name(Path(jf_w0).stem)).exists()

                # Fault 1g (interrupted host publication -> real C firmware apmem_migrate_finalize -> host retry):
                # Firmware commits the MP3 migration & clears WAV slot/journal; subsequent host run (even without
                # --overwrite) MUST NOT restore .openfw_bak WAV or delete the finalized MP3!
                fw_sd = tmp / "sd_fw_host_agree"
                fw_pre = convert_media([m4b_path], fw_sd, mode="books", mp3=False)
                fw_dir = fw_pre[0][0].parent
                fw_w0, fw_w0_sz = fw_pre[0][0].name, fw_pre[0][0].stat().st_size & 0xFFFFFFFF
                fw_w1, fw_w1_sz = fw_pre[1][0].name, fw_pre[1][0].stat().st_size & 0xFFFFFFFF
                fw_m0_name = f"{Path(fw_w0).stem}.mp3"
                fw_state = fw_dir / ".autoplay.state"
                subprocess.run(
                    [str(apm_c_bin), "init", str(fw_state), fw_w0, str(fw_w0_sz), fw_w1, str(fw_w1_sz)],
                    check=True,
                )

                def _kill_fw_barrier(p_dir: Path) -> None:
                    if p_dir == fw_dir and (fw_dir / _apmem_bak_name(fw_w0)).exists():
                        raise _SimulatedKillBeforeBarrier()
                    orig_fsync_dir(p_dir)

                globals()["_fsync_dir"] = _kill_fw_barrier
                try:
                    fw_killed = False
                    try:
                        convert_media([m4b_path], fw_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except _SimulatedKillBeforeBarrier:
                        fw_killed = True
                    assert fw_killed
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir
                assert (fw_dir / _apmem_bak_name(fw_w0)).exists() and (fw_dir / fw_m0_name).exists()
                assert _read_journal_phase_py(fw_state) == _APMEM_MIG_CLEAN

                # Run real C open_fw/src/apmem.c recovery (apmem_migrate_finalize) on fw_dir!
                subprocess.run([str(apm_c_bin), "fw_finalize", str(fw_dir)], check=True)
                fw_m0_sz = (fw_dir / fw_m0_name).stat().st_size & 0xFFFFFFFF
                assert _read_journal_phase_py(fw_state) == _APMEM_MIG_IDLE
                assert _read_slot_py(fw_state, fw_m0_name, fw_m0_sz) == 0xFFFFFFFF
                assert _read_slot_py(fw_state, fw_w0, fw_w0_sz) is None

                # Subsequent host conversion WITHOUT --overwrite MUST preserve finalized MP3 + bookmark and purge .openfw_bak!
                convert_media([m4b_path], fw_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                assert (fw_dir / fw_m0_name).exists() and not (fw_dir / fw_w0).exists()
                assert not (fw_dir / _apmem_bak_name(fw_w0)).exists()
                assert not (fw_dir / _apmem_txn_name(Path(fw_w0).stem)).exists()
                assert _read_slot_py(fw_state, fw_m0_name, fw_m0_sz) == 0xFFFFFFFF
                assert _read_journal_phase_py(fw_state) == _APMEM_MIG_IDLE

                # Fault 1h (Pass-12 Finding 1: journal-free WAV->MP3 interrupted between EVERY backup/marker deletion
                # step during commit cleanup -> retry without --overwrite MUST roll forward and NEVER delete the MP3!):
                jf_commit_txn = jf_dir / _apmem_txn_name(Path(jf_w0).stem)
                jf_m0 = f"{Path(jf_w0).stem}.mp3"
                jf_cwx_name = f"{Path(jf_w0).stem}.cwx"
                orig_path_unlink = Path.unlink
                for stop_stage in (
                    "before_bak_alt",
                    "after_bak_alt",
                    "after_bak_wav",
                    "after_bak_cwx",
                    "after_txn_unlink",
                    "had_new_0_after_bak_alt",
                ):
                    # Seed journal-free directory (with or without prior MP3) to exercise every commit-cleanup boundary
                    (jf_dir / jf_w0).write_bytes(build_pcm_header_44(16000, 1, 32000) + struct.pack("<h", 321) * 16000)
                    if stop_stage == "had_new_0_after_bak_alt":
                        (jf_dir / jf_m0).unlink(missing_ok=True)
                    else:
                        (jf_dir / jf_m0).write_bytes(b"PRIOR_STALE_MP3_BYTES")
                    (jf_dir / jf_cwx_name).write_bytes(jf_orig_cwx)

                    def _hook_commit_unlink(self_p: Path, missing_ok: bool = False) -> None:
                        in_commit = (
                            self_p.parent == jf_dir
                            and jf_commit_txn.exists()
                            and "\tCOMMIT\t" in jf_commit_txn.read_text(encoding="utf-8")
                        )
                        if in_commit and stop_stage == "before_bak_alt" and self_p == (jf_dir / _apmem_bak_name(jf_w0)):
                            raise _SimulatedKillBeforeBarrier()
                        was_txn_unlink = in_commit and self_p == jf_commit_txn
                        orig_path_unlink(self_p, missing_ok=missing_ok)
                        if was_txn_unlink and stop_stage == "after_txn_unlink":
                            raise _SimulatedKillBeforeBarrier()
                        if in_commit:
                            if stop_stage in ("after_bak_alt", "had_new_0_after_bak_alt") and self_p == (jf_dir / _apmem_bak_name(jf_w0)):
                                raise _SimulatedKillBeforeBarrier()
                            if stop_stage == "after_bak_wav" and self_p == (jf_dir / _apmem_bak_name(jf_m0)):
                                raise _SimulatedKillBeforeBarrier()
                            if stop_stage == "after_bak_cwx" and self_p == (jf_dir / _apmem_bak_name(jf_cwx_name)):
                                raise _SimulatedKillBeforeBarrier()

                    Path.unlink = _hook_commit_unlink  # type: ignore[method-assign]
                    try:
                        killed_1h = False
                        try:
                            convert_media([m4b_path], jf_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                        except _SimulatedKillBeforeBarrier:
                            killed_1h = True
                        assert killed_1h
                    finally:
                        Path.unlink = orig_path_unlink  # type: ignore[method-assign]
                    assert (jf_dir / jf_m0).exists() and (jf_dir / jf_m0).read_bytes() != b"PRIOR_STALE_MP3_BYTES"
                    assert not (jf_dir / jf_w0).exists()
                    if stop_stage == "after_txn_unlink":
                        assert not jf_commit_txn.exists()
                    else:
                        assert jf_commit_txn.exists()
                    if stop_stage == "before_bak_alt":
                        assert (jf_dir / _apmem_bak_name(jf_w0)).exists()
                        assert (jf_dir / _apmem_bak_name(jf_m0)).exists()
                        assert (jf_dir / _apmem_bak_name(jf_cwx_name)).exists()
                    elif stop_stage == "after_bak_alt":
                        assert not (jf_dir / _apmem_bak_name(jf_w0)).exists()
                        assert (jf_dir / _apmem_bak_name(jf_m0)).exists()
                        assert (jf_dir / _apmem_bak_name(jf_cwx_name)).exists()
                    elif stop_stage == "had_new_0_after_bak_alt":
                        assert not (jf_dir / _apmem_bak_name(jf_w0)).exists()
                        assert not (jf_dir / _apmem_bak_name(jf_m0)).exists()
                        assert (jf_dir / _apmem_bak_name(jf_cwx_name)).exists()
                    elif stop_stage == "after_bak_wav":
                        assert not (jf_dir / _apmem_bak_name(jf_w0)).exists()
                        assert not (jf_dir / _apmem_bak_name(jf_m0)).exists()
                        assert (jf_dir / _apmem_bak_name(jf_cwx_name)).exists()
                    else:
                        assert not (jf_dir / _apmem_bak_name(jf_w0)).exists()
                        assert not (jf_dir / _apmem_bak_name(jf_m0)).exists()
                        assert not (jf_dir / _apmem_bak_name(jf_cwx_name)).exists()
                    committed_m0_bytes = (jf_dir / jf_m0).read_bytes()
                    committed_cwx_bytes = (jf_dir / jf_cwx_name).read_bytes()
                    # Retry WITHOUT --overwrite MUST roll COMMIT forward, purging remaining backups and preserving jf_m0 + cwx!
                    convert_media([m4b_path], jf_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                    assert (jf_dir / jf_m0).read_bytes() == committed_m0_bytes
                    assert (jf_dir / jf_cwx_name).read_bytes() == committed_cwx_bytes
                    assert not (jf_dir / jf_w0).exists() and not jf_commit_txn.exists()
                    for b_left in (_apmem_bak_name(jf_w0), _apmem_bak_name(jf_m0), _apmem_bak_name(jf_cwx_name)):
                        assert not (jf_dir / b_left).exists()

                # Fault 1i (Pass-12 Finding 2: crafted/malformed .openfw_txn with '../' or wrong stem MUST fail closed
                # without touching outside files or deleting backups):
                outside_victim = tmp / "outside_victim.mp3"
                outside_victim.write_bytes(b"DO_NOT_DELETE")
                for bad_payload in (
                    f"{_HOST_TXN_MAGIC}\tPREPARE\t0\t0\t\t0\t0\t../outside_victim.mp3\t13\t0\t\n",
                    f"{_HOST_TXN_MAGIC}\tPREPARE\t0\t0\t\t0\t0\t{outside_victim}\t13\t0\t\n",
                    f"{_HOST_TXN_MAGIC}\tPREPARE\t0\t0\t\t0\t0\tOtherStem.mp3\t13\t0\t\n",
                    "malformed\tmarker\n",
                ):
                    jf_commit_txn.write_text(bad_payload, encoding="utf-8")
                    rejected_1i = False
                    try:
                        convert_media([m4b_path], jf_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                    except ValueError:
                        rejected_1i = True
                    assert rejected_1i and outside_victim.exists() and (jf_dir / jf_m0).exists()
                jf_commit_txn.unlink()

                # Fault 1i-apmem (Pass-13 Finding 1: crafted CRC-valid .autoplay.state binary journal with '../',
                # absolute path, wrong stem, colliding extension, or symlink target MUST fail closed without unlinking
                # outside files or touching local audio/backups):
                craft_sd = tmp / "sd_craft_apmem"
                craft_pre = convert_media([m4b_path], craft_sd, mode="books", mp3=False)
                craft_dir = craft_pre[0][0].parent
                craft_w0 = craft_pre[0][0].name
                craft_w0_sz = craft_pre[0][0].stat().st_size & 0xFFFFFFFF
                craft_m0 = f"{Path(craft_w0).stem}.mp3"
                craft_state = craft_dir / _APMEM_STATE_NAME
                for bad_new_name, make_symlink in (
                    ("../outside_victim.mp3", False),
                    ("../../../../outside_victim.mp3", False),
                    ("/tmp/outside_victim.mp3", False),
                    ("OtherStem.mp3", False),
                    (craft_w0, False),
                    (craft_m0, True),
                ):
                    st_craft = bytearray(_APMEM_FILE_BYTES)
                    fd_cr = os.open(str(craft_state), os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o600)
                    try:
                        os.write(fd_cr, st_craft)
                        _apmem_edit_mig_hdr(
                            fd_cr,
                            _APMEM_MIG_CLEAN,
                            _APMEM_MIG_FLAG_CHECK_FS | _APMEM_MIG_FLAG_HOST_TXN,
                            _apmem_name_hash(craft_w0),
                            craft_w0_sz,
                            _apmem_name_hash(bad_new_name),
                            13,
                            42,
                            0,
                            craft_w0,
                            bad_new_name,
                            apply_focus=False,
                        )
                    finally:
                        os.close(fd_cr)
                    sym_p = craft_dir / craft_m0
                    if make_symlink:
                        sym_p.symlink_to(outside_victim)
                    try:
                        rejected_apmem_1i = False
                        try:
                            convert_media([m4b_path], craft_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                        except ValueError:
                            rejected_apmem_1i = True
                        assert rejected_apmem_1i
                        assert outside_victim.exists() and outside_victim.read_bytes() == b"DO_NOT_DELETE"
                        assert (craft_dir / craft_w0).exists()
                    finally:
                        if sym_p.is_symlink():
                            sym_p.unlink()
                craft_state.unlink()

                # Fault 1k (Pass-13 Finding 2: _write_host_txn_marker MUST loop across partial os.write calls, and on
                # mid-write failure MUST clean .openfw_txn.tmp.*, never publish a truncated marker, roll .autoplay.state
                # back to IDLE, and preserve all original audio/CWX untouched):
                orig_os_write = os.write
                partial_txn_calls = [0]

                def _chunked_os_write(fd_w: int, buf_w: Any) -> int:
                    b_view = memoryview(buf_w)
                    if len(b_view) > 3 and bytes(b_view[:6]).startswith(b"OPENFW") or partial_txn_calls[0] > 0:
                        partial_txn_calls[0] += 1
                        return orig_os_write(fd_w, b_view[: min(3, len(b_view))])
                    return orig_os_write(fd_w, b_view)

                os.write = _chunked_os_write  # type: ignore[assignment]
                try:
                    convert_media([m4b_path], craft_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                finally:
                    os.write = orig_os_write  # type: ignore[assignment]
                assert partial_txn_calls[0] >= 6
                assert (craft_dir / craft_m0).exists() and not (craft_dir / craft_w0).exists()

                # Now seed WAV + .autoplay.state again and fail os.write after 5 bytes of PREPARE .openfw_txn!
                convert_media([m4b_path], craft_sd, mode="books", mp3=False, overwrite=True)
                craft_w0_sz2 = (craft_dir / craft_w0).stat().st_size & 0xFFFFFFFF
                craft_w1 = craft_pre[1][0].name
                craft_w1_sz2 = (craft_dir / craft_w1).stat().st_size & 0xFFFFFFFF
                subprocess.run(
                    [
                        str(apm_c_bin), "init", str(craft_state),
                        craft_w0, str(craft_w0_sz2), craft_w1, str(craft_w1_sz2),
                    ],
                    check=True,
                )
                craft_cwx_p = craft_dir / f"{Path(craft_w0).stem}.cwx"
                orig_craft_cwx = craft_cwx_p.read_bytes()
                fail_txn_step = [0]

                def _failing_partial_os_write(fd_w: int, buf_w: Any) -> int:
                    b_view = memoryview(buf_w)
                    if fail_txn_step[0] == 0 and len(b_view) >= 13 and bytes(b_view[:13]) == _HOST_TXN_MAGIC.encode("ascii"):
                        fail_txn_step[0] = 1
                        return orig_os_write(fd_w, b_view[:5])
                    if fail_txn_step[0] == 1:
                        fail_txn_step[0] = 2
                        return 0  # Simulated short/zero write progress failure after partial 5-byte write!
                    return orig_os_write(fd_w, b_view)

                os.write = _failing_partial_os_write  # type: ignore[assignment]
                try:
                    failed_1k = False
                    try:
                        convert_media([m4b_path], craft_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except OSError as exc:
                        assert "Short write" in str(exc)
                        failed_1k = True
                    assert failed_1k
                finally:
                    os.write = orig_os_write  # type: ignore[assignment]
                assert (craft_dir / craft_w0).exists() and not (craft_dir / craft_m0).exists()
                assert craft_cwx_p.read_bytes() == orig_craft_cwx
                assert not (craft_dir / _apmem_txn_name(Path(craft_w0).stem)).exists()
                assert not any(".openfw_txn.tmp." in p.name for p in craft_dir.iterdir())
                assert _read_journal_phase_py(craft_state) == _APMEM_MIG_IDLE
                assert _read_slot_py(craft_state, craft_w0, craft_w0_sz2) == 0xFFFFFFFF

                # Fault 1l (Pass-14 Finding 1: COMMIT marker directory fsync fails -> live exception recovery MUST
                # synchronize the directory BEFORE unlinking any backup! Test both persistent fsync failure during live
                # recovery [zero backups deleted] AND fsync succeeding on live-recovery retry followed by mid-cleanup
                # termination):
                cm_sd = tmp / "sd_commit_sync_guard"
                cm_pre = convert_media([m4b_path], cm_sd, mode="books", mp3=False)
                cm_dir = cm_pre[0][0].parent
                cm_w0 = cm_pre[0][0].name
                cm_m0 = f"{Path(cm_w0).stem}.mp3"
                cm_cwx = f"{Path(cm_w0).stem}.cwx"
                cm_txn = cm_dir / _apmem_txn_name(Path(cm_w0).stem)
                orig_cm_wav = (cm_dir / cm_w0).read_bytes()
                orig_cm_cwx = (cm_dir / cm_cwx).read_bytes()

                # Subcase 1l-A: COMMIT directory fsync fails AND live-recovery retry fsync ALSO fails -> NO backup
                # may be deleted before COMMIT directory fsync succeeds!
                cm_fsync_fails = [0]

                def _fail_commit_and_live_fsync(p_dir: Path) -> None:
                    if (
                        p_dir == cm_dir
                        and cm_txn.exists()
                        and "\tCOMMIT\t" in cm_txn.read_text(encoding="utf-8")
                    ):
                        cm_fsync_fails[0] += 1
                        raise OSError("injected COMMIT dir fsync failure 1l-A")
                    orig_fsync_dir(p_dir)

                globals()["_fsync_dir"] = _fail_commit_and_live_fsync
                try:
                    failed_1la = False
                    try:
                        convert_media([m4b_path], cm_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except OSError as exc:
                        assert "COMMIT dir fsync failure 1l-A" in str(exc)
                        failed_1la = True
                    assert failed_1la
                finally:
                    globals()["_fsync_dir"] = orig_fsync_dir
                # Both COMMIT fsync and live-recovery initial fsync were attempted, and ZERO backups were deleted!
                assert cm_fsync_fails[0] == 2
                assert (cm_dir / _apmem_bak_name(cm_w0)).read_bytes() == orig_cm_wav
                assert (cm_dir / _apmem_bak_name(cm_cwx)).read_bytes() == orig_cm_cwx
                assert (cm_dir / cm_m0).exists() and cm_txn.exists()
                # Recovery once fsync works finishes COMMIT forward cleanly:
                convert_media([m4b_path], cm_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                assert (cm_dir / cm_m0).exists() and not cm_txn.exists()
                assert not (cm_dir / _apmem_bak_name(cm_w0)).exists()

                # Subcase 1l-B: re-seed journal-free WAV, fail COMMIT directory fsync ONCE, allow live-recovery's
                # initial directory fsync to succeed (recording durability BEFORE first unlink), then kill right after
                # bak_alt.unlink() -> COMMIT was durable prior to backup deletion, and retry rolls forward cleanly!
                convert_media([m4b_path], cm_sd, mode="books", mp3=False, overwrite=True)
                assert (cm_dir / cm_w0).exists() and not (cm_dir / cm_m0).exists()
                commit_fsync_state = {"failed_once": False, "synced_commit": False}

                def _fail_commit_fsync_once(p_dir: Path) -> None:
                    if (
                        p_dir == cm_dir
                        and cm_txn.exists()
                        and "\tCOMMIT\t" in cm_txn.read_text(encoding="utf-8")
                    ):
                        if not commit_fsync_state["failed_once"]:
                            commit_fsync_state["failed_once"] = True
                            raise OSError("injected one-shot COMMIT dir fsync failure 1l-B")
                        commit_fsync_state["synced_commit"] = True
                    orig_fsync_dir(p_dir)

                def _unlink_check_commit_durable(self_p: Path, missing_ok: bool = False) -> None:
                    if self_p == (cm_dir / _apmem_bak_name(cm_w0)):
                        assert commit_fsync_state["synced_commit"], "Backup deleted before COMMIT dir fsync succeeded!"
                        orig_path_unlink(self_p, missing_ok=missing_ok)
                        raise _SimulatedKillBeforeBarrier()
                    orig_path_unlink(self_p, missing_ok=missing_ok)

                globals()["_fsync_dir"] = _fail_commit_fsync_once
                Path.unlink = _unlink_check_commit_durable  # type: ignore[method-assign]
                try:
                    killed_1lb = False
                    try:
                        convert_media([m4b_path], cm_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except _SimulatedKillBeforeBarrier:
                        killed_1lb = True
                    assert killed_1lb and commit_fsync_state["synced_commit"]
                finally:
                    Path.unlink = orig_path_unlink  # type: ignore[method-assign]
                    globals()["_fsync_dir"] = orig_fsync_dir
                assert (cm_dir / cm_m0).exists() and not (cm_dir / _apmem_bak_name(cm_w0)).exists() and cm_txn.exists()
                convert_media([m4b_path], cm_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                assert (cm_dir / cm_m0).exists() and not cm_txn.exists()
                assert not (cm_dir / _apmem_bak_name(cm_cwx)).exists()

                # Fault 1m (Pass-14 Finding 2: MP3 exceeding firmware MP3_MAX_TOTAL_SAMPLES [e.g. 30-hour 48 kHz 64k =
                # 5.184B samples > 0xFFFF0000 while < 4 GiB] or MP3_MAX_FILE_BYTES [>= 4 GiB] MUST be rejected BEFORE
                # publication or moving originals, leaving existing playable 16 kHz WAV + CWX + .autoplay.state intact):
                lim_sd = tmp / "sd_mp3_limits"
                lim_pre = convert_media([m4b_path], lim_sd, mode="books", mp3=False)
                lim_dir = lim_pre[0][0].parent
                lim_w0 = lim_pre[0][0].name
                lim_w1 = lim_pre[1][0].name
                lim_m0 = f"{Path(lim_w0).stem}.mp3"
                lim_cwx0 = lim_dir / f"{Path(lim_w0).stem}.cwx"
                lim_state = lim_dir / _APMEM_STATE_NAME
                orig_lim_w0_bytes = (lim_dir / lim_w0).read_bytes()
                orig_lim_cwx0_bytes = lim_cwx0.read_bytes()
                subprocess.run(
                    [
                        str(apm_c_bin),
                        "init",
                        str(lim_state),
                        lim_w0,
                        str(len(orig_lim_w0_bytes) & 0xFFFFFFFF),
                        lim_w1,
                        str((lim_dir / lim_w1).stat().st_size & 0xFFFFFFFF),
                    ],
                    check=True,
                )
                orig_lim_state_bytes = lim_state.read_bytes()

                # Direct untagged CBR >64-frame sparse file check (30 hours @ 48 kHz 64 kbps = 864,000,000 B, 5.184B samples)
                # and >= 4 GiB file check:
                sparse_cbr = tmp / "oversized_30h_48k_cbr.mp3"
                # 48 kHz MPEG-1 Layer III mono 64 kbps unpadded header: 0xFF 0xFB 0x54 0xC0 (frame_bytes = 192)
                cbr_hdr_48k = bytes((0xFF, 0xFB, 0x54, 0xC0)) + b"\x00" * (192 - 4)
                with sparse_cbr.open("wb") as sf_cbr:
                    sf_cbr.write(cbr_hdr_48k * 70)
                    os.ftruncate(sf_cbr.fileno(), 4_500_000 * 192)  # 864,000,000 B -> 5,184,000,000 samples > 0xFFFF0000
                rejected_cbr_lim = False
                try:
                    _probe_and_validate_staged_mp3(sparse_cbr, expected_sr=48000, expected_ch=1)
                except ValueError as exc:
                    assert "total samples" in str(exc)
                    rejected_cbr_lim = True
                assert rejected_cbr_lim
                with sparse_cbr.open("r+b") as sf_4g:
                    os.ftruncate(sf_4g.fileno(), 0xFFFFFFFF)  # >= 4 GiB
                rejected_4g_lim = False
                try:
                    _probe_and_validate_staged_mp3(sparse_cbr)
                except ValueError as exc:
                    assert "byte length" in str(exc)
                    rejected_4g_lim = True
                assert rejected_4g_lim
                sparse_cbr.unlink()

                # End-to-end convert_media(--mp3 --rate 48000 --bitrate 64k --overwrite) where staged Xing/Info MP3 has:
                #   (a) oversized advertised total_frames = 4,500,000 (30h @ 48 kHz = 5.184B samples > 0xFFFF0000) with
                #       matching decl_bytes,
                #   (b) Pass-15 counterexample: understated total_frames = 1,000,000 (1.152B samples < 0xFFFF0000) +
                #       invalid decl_bytes = 1 on an oversized 30-hour (4,500,000 * 192 B) extent (firmware discards
                #       invalid metadata and rejects 5.184B CBR samples!), and
                #   (c) understated total_frames = 10 with xflags = 0x01 ONLY (no byte-count field) on a >64-frame stream
                #       (caught by physical frame-count walk!).
                # EVERY case MUST fail closed before moving originals, preserving WAV, CWX, and .autoplay.state byte-for-byte!
                orig_subproc_run = subprocess.run
                for patch_mode in ("oversized_4m5", "understated_1m_bad_bytes1", "understated_frames_only"):

                    def _patch_staged_xing(cmd_arg: Any, *p_args: Any, **p_kw: Any) -> Any:
                        res = orig_subproc_run(cmd_arg, *p_args, **p_kw)
                        if isinstance(cmd_arg, list) and "libmp3lame" in cmd_arg:
                            out_tmp = Path(cmd_arg[-1])
                            raw_mp3 = bytearray(out_tmp.read_bytes())
                            for tag_k in (b"Xing", b"Info"):
                                idx_t = raw_mp3.find(tag_k)
                                if idx_t >= 0 and idx_t + 16 <= len(raw_mp3):
                                    xf = struct.unpack_from(">I", raw_mp3, idx_t + 4)[0]
                                    if patch_mode == "oversized_4m5" and (xf & 0x03) == 0x03:
                                        raw_mp3.extend(cbr_hdr_48k * 70)
                                        tot_sz = (4_500_000 + 1) * 192
                                        struct.pack_into(">II", raw_mp3, idx_t + 8, 4_500_000, tot_sz)
                                        out_tmp.write_bytes(bytes(raw_mp3))
                                        with out_tmp.open("r+b") as fh_sp:
                                            os.ftruncate(fh_sp.fileno(), tot_sz)
                                    elif patch_mode == "understated_1m_bad_bytes1" and (xf & 0x03) == 0x03:
                                        raw_mp3.extend(cbr_hdr_48k * 70)
                                        tot_sz = (4_500_000 + 1) * 192
                                        struct.pack_into(">II", raw_mp3, idx_t + 8, 1_000_000, 1)
                                        out_tmp.write_bytes(bytes(raw_mp3))
                                        with out_tmp.open("r+b") as fh_sp:
                                            os.ftruncate(fh_sp.fileno(), tot_sz)
                                    elif patch_mode == "understated_frames_only":
                                        # Strip byte-count/TOC/vbr_scale flags (xflags = 0x01 ONLY) + understated 10 frames
                                        raw_mp3[idx_t + 4 : idx_t + 192 - 4 - 17] = b"\x00" * len(
                                            raw_mp3[idx_t + 4 : idx_t + 192 - 4 - 17]
                                        )
                                        struct.pack_into(">II", raw_mp3, idx_t + 4, 0x01, 10)
                                        raw_mp3.extend(cbr_hdr_48k * 70)
                                        out_tmp.write_bytes(bytes(raw_mp3))
                                    break
                        return res

                    subprocess.run = _patch_staged_xing  # type: ignore[assignment]
                    try:
                        rejected_e2e_30h = False
                        try:
                            convert_media(
                                [m4b_path],
                                lim_sd,
                                mode="books",
                                sample_rate=48000,
                                mp3=True,
                                bitrate="64k",
                                overwrite=True,
                            )
                        except ValueError:
                            rejected_e2e_30h = True
                        assert rejected_e2e_30h, f"Expected ValueError for {patch_mode}"
                    finally:
                        subprocess.run = orig_subproc_run  # type: ignore[assignment]
                    # Original playable 16 kHz WAV, CWX, and .autoplay.state MUST remain 100% untouched byte-for-byte!
                    assert (lim_dir / lim_w0).read_bytes() == orig_lim_w0_bytes
                    assert not (lim_dir / lim_m0).exists()
                    assert lim_cwx0.read_bytes() == orig_lim_cwx0_bytes
                    assert lim_state.read_bytes() == orig_lim_state_bytes
                    assert not (lim_dir / _apmem_txn_name(Path(lim_w0).stem)).exists()
                    assert not any(
                        ".tmp." in p.name or ".stage." in p.name or ".openfw_bak" in p.name for p in lim_dir.iterdir()
                    )

                # Fault 1n (Pass-16 Finding 1: undecodable MPEG payloads — including 2x [0xFF,0xFB,0x54,0xC0 + 0xFF*188]
                # where side-info encodes big_values=511, AND side-info / Huffman corruption beyond frame 64 — MUST be
                # rejected before publication or moving originals, preserving WAV/CWX/apmem byte-for-byte):
                bad_ff_mp3 = tmp / "bad_sideinfo_ff.mp3"
                bad_ff_mp3.write_bytes((b"\xff\xfb\x54\xc0" + b"\xff" * 188) * 2)
                rejected_ff_direct = False
                try:
                    _probe_and_validate_staged_mp3(bad_ff_mp3, expected_sr=48000, expected_ch=1)
                except ValueError as exc:
                    assert "big_values" in str(exc) or "side-info" in str(exc)
                    rejected_ff_direct = True
                assert rejected_ff_direct
                bad_ff_mp3.unlink()

                for payload_fault in ("two_frame_ff_511", "frame70_sideinfo_511", "frame70_huff_trunc"):

                    def _patch_corrupt_payload(cmd_arg: Any, *p_args: Any, **p_kw: Any) -> Any:
                        res = orig_subproc_run(cmd_arg, *p_args, **p_kw)
                        if isinstance(cmd_arg, list) and "libmp3lame" in cmd_arg:
                            out_tmp = Path(cmd_arg[-1])
                            if payload_fault == "two_frame_ff_511":
                                out_tmp.write_bytes((b"\xff\xfb\x54\xc0" + b"\xff" * 188) * 2)
                                return res
                            raw_mp3 = bytearray(out_tmp.read_bytes())
                            # Append 35 silent valid 192-B frames so stream has > 72 frames, then corrupt frame 70!
                            extra_frames = 35
                            for tag_k in (b"Xing", b"Info"):
                                idx_t = raw_mp3.find(tag_k)
                                if idx_t >= 0 and idx_t + 16 <= len(raw_mp3):
                                    xf = struct.unpack_from(">I", raw_mp3, idx_t + 4)[0]
                                    if (xf & 0x03) == 0x03:
                                        old_f, old_b = struct.unpack_from(">II", raw_mp3, idx_t + 8)
                                        raw_mp3.extend(cbr_hdr_48k * extra_frames)
                                        struct.pack_into(
                                            ">II", raw_mp3, idx_t + 8, old_f + extra_frames, old_b + extra_frames * 192
                                        )
                                        break
                            # Frame 0 is 192 B Info header; audio frame 70 starts at (1 + 70) * 192:
                            f70_off = 71 * 192
                            assert f70_off + 192 <= len(raw_mp3)
                            if payload_fault == "frame70_sideinfo_511":
                                raw_mp3[f70_off + 4 : f70_off + 192] = b"\xff" * 188
                            else:
                                # Craft valid side-info header with mdb=0, p23=2, big_values=1, table_select[0]=1
                                # (table 1 codeword '000' has hlen=3 > p23=2 -> guaranteed truncated Huffman codeword!)
                                si = bytearray(17)
                                bit_acc = 0
                                bit_len = 0
                                for val_b, nb_b in (
                                    (0, 9), (0, 5), (0, 4),
                                    (2, 12), (1, 9), (0, 8), (0, 4), (0, 1), (1, 5), (1, 5), (1, 5),
                                    (0, 4), (0, 3), (0, 1), (0, 1), (0, 1),
                                    (0, 12), (0, 9), (0, 8), (0, 4), (0, 1), (0, 5), (0, 5), (0, 5),
                                    (0, 4), (0, 3), (0, 1), (0, 1), (0, 1),
                                ):
                                    bit_acc = (bit_acc << nb_b) | val_b
                                    bit_len += nb_b
                                assert bit_len == 136
                                for bi in range(17):
                                    si[bi] = (bit_acc >> (136 - 8 * (bi + 1))) & 0xFF
                                raw_mp3[f70_off : f70_off + 192] = (
                                    b"\xff\xfb\x54\xc0" + bytes(si) + b"\x00" * (192 - 4 - 17)
                                )
                            out_tmp.write_bytes(bytes(raw_mp3))
                        return res

                    subprocess.run = _patch_corrupt_payload  # type: ignore[assignment]
                    try:
                        rejected_1n = False
                        try:
                            convert_media(
                                [m4b_path],
                                lim_sd,
                                mode="books",
                                sample_rate=48000,
                                mp3=True,
                                bitrate="64k",
                                overwrite=True,
                            )
                        except ValueError:
                            rejected_1n = True
                        assert rejected_1n, f"Expected ValueError for {payload_fault}"
                    finally:
                        subprocess.run = orig_subproc_run  # type: ignore[assignment]
                    assert (lim_dir / lim_w0).read_bytes() == orig_lim_w0_bytes
                    assert not (lim_dir / lim_m0).exists()
                    assert lim_cwx0.read_bytes() == orig_lim_cwx0_bytes
                    assert lim_state.read_bytes() == orig_lim_state_bytes
                    assert not (lim_dir / _apmem_txn_name(Path(lim_w0).stem)).exists()
                    assert not any(
                        ".tmp." in p.name or ".stage." in p.name or ".openfw_bak" in p.name for p in lim_dir.iterdir()
                    )

                # Fault 1j (Pass-12 Finding 4: same-format MP3->MP3 overwrite in folder WITH .autoplay.state,
                # interrupted after publishing new MP3 before publishing new CWX -> MUST roll back BOTH MP3 and CWX,
                # NEVER mistaking existing .autoplay.state + public MP3 for firmware finalization!):
                fw_m0_p = fw_dir / fw_m0_name
                fw_cwx0_p = fw_dir / f"{Path(fw_m0_name).stem}.cwx"
                orig_fw_m0_bytes = fw_m0_p.read_bytes()
                orig_fw_cwx0_bytes = fw_cwx0_p.read_bytes() + b"\x00FW_SAME_FMT_ORIG_CWX"
                fw_cwx0_p.write_bytes(orig_fw_cwx0_bytes)

                def _kill_before_same_fmt_cwx(self_p: Path, target_p: Path) -> Path:
                    if target_p == fw_cwx0_p and ".stage." in self_p.name:
                        raise _SimulatedKillBeforeBarrier()
                    return orig_path_replace(self_p, target_p)

                Path.replace = _kill_before_same_fmt_cwx  # type: ignore[method-assign]
                try:
                    killed_1j = False
                    try:
                        convert_media([m4b_path], fw_sd, mode="books", mp3=True, bitrate="64k", overwrite=True)
                    except _SimulatedKillBeforeBarrier:
                        killed_1j = True
                    assert killed_1j
                finally:
                    Path.replace = orig_path_replace  # type: ignore[method-assign]
                assert fw_m0_p.exists() and fw_m0_p.read_bytes() != orig_fw_m0_bytes
                assert not fw_cwx0_p.exists() and (fw_dir / _apmem_bak_name(fw_cwx0_p.name)).exists()
                # Recovery on next run WITHOUT --overwrite MUST restore original 48k MP3 + original CWX!
                convert_media([m4b_path], fw_sd, mode="books", mp3=True, bitrate="48k", overwrite=False)
                assert fw_m0_p.read_bytes() == orig_fw_m0_bytes
                assert fw_cwx0_p.read_bytes() == orig_fw_cwx0_bytes
                assert not (fw_dir / _apmem_txn_name(Path(fw_m0_name).stem)).exists()

                # Concurrency test: two publishers in the same book_dir interleaved immediately after Publisher A's
                # prepare_apmem_file_migration MUST serialize on .autoplay.state.lock without rolling A back
                conc_dir = tmp / "sd_conc_mig" / "audiobooks" / "Conc Author" / "Conc Book"
                conc_ch1_in = tmp / "conc_01.wav"
                conc_ch2_in = tmp / "conc_02.wav"
                conc_ch1_in.write_bytes(build_pcm_header_44(16000, 1, 32000) + struct.pack("<h", 1200) * 16000)
                conc_ch2_in.write_bytes(build_pcm_header_44(16000, 1, 32000) + struct.pack("<h", -1200) * 16000)
                c_wav1 = convert_media(
                    [conc_ch1_in], tmp / "sd_conc_mig", mode="books", person="Conc Author", work="Conc Book"
                )[0][0]
                c_wav2 = convert_media(
                    [conc_ch2_in], tmp / "sd_conc_mig", mode="books", person="Conc Author", work="Conc Book"
                )[0][0]
                assert c_wav1.parent == conc_dir and c_wav2.parent == conc_dir and c_wav1.name != c_wav2.name
                conc_state = conc_dir / ".autoplay.state"
                subprocess.run(
                    [
                        str(apm_c_bin), "init", str(conc_state),
                        c_wav1.name, str(c_wav1.stat().st_size & 0xFFFFFFFF),
                        c_wav2.name, str(c_wav2.stat().st_size & 0xFFFFFFFF),
                    ],
                    check=True,
                )
                orig_prep = globals()["prepare_apmem_file_migration"]
                ev_a_prepared = threading.Event()
                ev_b_started = threading.Event()

                def _hooked_prepare(
                    dp: Path, oname: str, otag: int, nname: str, ntag: int, **kwargs: Any
                ) -> None:
                    orig_prep(dp, oname, otag, nname, ntag, **kwargs)
                    if dp == conc_dir and oname == c_wav1.name:
                        ev_a_prepared.set()
                        # Give Publisher B 80 ms while A is paused right after prepare (while c_wav1 still exists!):
                        # B MUST block on conc_dir/.autoplay.state.lock rather than recovering/rolling A back!
                        ev_b_started.wait(timeout=2.0)
                        time.sleep(0.08)

                globals()["prepare_apmem_file_migration"] = _hooked_prepare
                conc_errs: List[BaseException] = []
                conc_res: Dict[str, Path] = {}

                def _pub_worker(key: str, src_f: Path, is_b: bool) -> None:
                    try:
                        if is_b:
                            assert ev_a_prepared.wait(timeout=5.0)
                            ev_b_started.set()
                        r = convert_media(
                            [src_f], tmp / "sd_conc_mig", mode="books",
                            person="Conc Author", work="Conc Book",
                            mp3=True, bitrate="48k", overwrite=True,
                        )
                        conc_res[key] = r[0][0]
                    except BaseException as exc:  # pragma: no cover
                        conc_errs.append(exc)

                try:
                    ta = threading.Thread(target=_pub_worker, args=("a", conc_ch1_in, False))
                    tb = threading.Thread(target=_pub_worker, args=("b", conc_ch2_in, True))
                    ta.start()
                    tb.start()
                    ta.join(timeout=15.0)
                    tb.join(timeout=15.0)
                finally:
                    globals()["prepare_apmem_file_migration"] = orig_prep
                assert not conc_errs, f"Concurrent publish errors: {conc_errs}"
                cm1, cm2 = conc_res["a"], conc_res["b"]
                assert cm1.exists() and cm2.exists() and not c_wav1.exists() and not c_wav2.exists()
                assert _read_slot_py(conc_state, cm1.name, cm1.stat().st_size & 0xFFFFFFFF) == 0xFFFFFFFF
                assert _read_slot_py(conc_state, cm2.name, cm2.stat().st_size & 0xFFFFFFFF) == 42
                assert _read_journal_phase_py(conc_state) == _APMEM_MIG_IDLE

                # Fault 2 (post-commit finalize failure after source WAV slot clear, before IDLE journal write):
                # media MUST stay rolled forward (.mp3 published, .wav removed, DONE slot preserved on .mp3)
                orig_apmem_write = globals()["_apmem_write_at"]
                apmem_wr_cnt = [0]

                def _fail_idle_write(fd_w: int, off_w: int, data_w: bytes) -> None:
                    apmem_wr_cnt[0] += 1
                    # Write 1: COPY, Write 2: MP3 slot, Write 3: CLEAN, (commit!), Write 4: clear WAV slot,
                    # Write 5: final IDLE journal write -> inject failure!
                    if apmem_wr_cnt[0] == 5:
                        raise OSError("injected post-clear final IDLE write failure")
                    orig_apmem_write(fd_w, off_w, data_w)

                globals()["_apmem_write_at"] = _fail_idle_write
                try:
                    failed_post = False
                    try:
                        convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                    except OSError as exc:
                        assert "injected post-clear" in str(exc)
                        failed_post = True
                    assert failed_post
                finally:
                    globals()["_apmem_write_at"] = orig_apmem_write

                assert (book_dir / m0_expected_name).exists() and not (book_dir / w0_name).exists()
                m0_committed_sz = (book_dir / m0_expected_name).stat().st_size & 0xFFFFFFFF
                assert _read_slot_py(state_file, m0_expected_name, m0_committed_sz) == 0xFFFFFFFF
                assert _read_slot_py(state_file, w0_name, w0_sz) is None
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_CLEAN

                # Retry convert_media recovers the CLEAN journal to IDLE and completes Chapter 2 migration + focus
                ab_mp3_post = convert_media([m4b_path], mig_sd, mode="books", mp3=True, bitrate="48k", overwrite=True)
                assert _read_journal_phase_py(state_file) == _APMEM_MIG_IDLE
                assert len(ab_mp3_post) == 2 and ab_mp3_post[0][0].suffix == ".mp3"
                assert not (book_dir / w0_name).exists() and not (book_dir / w1_name).exists()
                m0_name, m0_sz = ab_mp3_post[0][0].name, ab_mp3_post[0][0].stat().st_size & 0xFFFFFFFF
                m1_name, m1_sz = ab_mp3_post[1][0].name, ab_mp3_post[1][0].stat().st_size & 0xFFFFFFFF
                r_am = subprocess.run(
                    [
                        str(apm_c_bin), "verify", str(state_file),
                        m0_name, str(m0_sz), m1_name, str(m1_sz), w0_name, str(w0_sz),
                    ],
                    check=True, stdout=subprocess.PIPE, text=True,
                )
                assert "APMEM_MIG_INTEROP_OK" in r_am.stdout

                # Verify --m4b verbatim pass-through preserves single chaptered .m4b without re-encoding
                m4b_sd = tmp / "sd_m4b_pass"
                res_m4b = convert_media([m4b_path], m4b_sd, mode="books", m4a=True)
                assert len(res_m4b) == 1 and res_m4b[0][0].suffix == ".m4b"
                assert res_m4b[0][0].read_bytes() == m4b_path.read_bytes()
                # Verify --m4a transcode from WAV input produces valid AAC-LC .m4a
                res_m4a_tr = convert_media([album_dir], m4b_sd, mode="music", m4a=True, bitrate="96k")
                assert len(res_m4a_tr) >= 1 and res_m4a_tr[0][0].suffix == ".m4a"
                dur_chk, sr_chk, ch_chk = _probe_and_validate_staged_m4a(res_m4a_tr[0][0])
                assert dur_chk > 0 and sr_chk == 44100 and ch_chk == 2

    print("media_to_device.py self-test PASSED (sanitize, 0xFFFE, zero-ch guard, fallback, CWX1, mono/stereo IMA-ADPCM, MP3, M4A/M4B, C interop, E2E)")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("inputs", nargs="*", type=Path, help="Input .m4b / audio file(s) or folder(s)")
    ap.add_argument("--type", "--mode", dest="mode", choices=("auto", "books", "music"), default="auto",
                    help="Target library mode (default: auto)")
    ap.add_argument("-d", "--dest", "-o", "--output-dir", dest="dest", type=Path, default=None,
                    help="Destination SD card root directory")
    ap.add_argument("--mount", type=Path, default=None,
                    help="Mounted SD card root (also provisions SD directories & README.html)")
    ap.add_argument("--author", "--artist", dest="person", default=None,
                    help="Override Author (books) or Artist (music) folder name")
    ap.add_argument("--book", "--album", dest="work", default=None,
                    help="Override Book (books) or Album (music) folder name")
    ap.add_argument("--rate", type=int, default=None,
                    help=f"Output sample rate Hz (default: 16000 books, 32000 music; valid: {VALID_DAC_RATES})")
    ap.add_argument("--channels", type=int, choices=(1, 2), default=None,
                    help="Output channels (default: 1 books, 2 music)")
    ap.add_argument("--subtitles", type=Path, default=None,
                    help="Explicit .lrc/.srt/.vtt timed-text file (sliced per chapter for .m4b)")
    fmt_grp = ap.add_mutually_exclusive_group()
    fmt_grp.add_argument("--pcm", action="store_true", help="Write 16-bit PCM WAV instead of IMA-ADPCM")
    fmt_grp.add_argument("--mp3", action="store_true", help="Write MPEG Layer III .mp3 (with LAME/Xing gapless header)")
    fmt_grp.add_argument("--m4a", "--m4b", dest="m4a", action="store_true",
                         help="Write MPEG-4 AAC-LC (.m4b books / .m4a music), copying compliant AAC-LC .m4a/.m4b verbatim with embedded chapters intact")
    ap.add_argument("--bitrate", default=None,
                    help="Audio bitrate for --mp3 or --m4a/--m4b transcoding")
    ap.add_argument("--flat", action="store_true", help="Omit Author/Artist subfolder (grouped under Other)")
    ap.add_argument("--overwrite", action="store_true", help="Overwrite existing .wav/.mp3/.cwx outputs")
    ap.add_argument("--dry-run", action="store_true", help="Show planned output paths without writing")
    ap.add_argument("--provision-sd", action="store_true", help="Create SD directories and copy README.html files")
    ap.add_argument("--self-test", action="store_true", help="Run built-in verification suite")
    args = ap.parse_args(argv)

    if args.self_test:
        return run_self_test()
    if not args.inputs:
        ap.error("Provide input file(s)/folder(s) or pass --self-test")

    if args.mount is not None:
        if not args.mount.is_dir():
            print(
                f"ERROR: Mountpoint directory does not exist: {args.mount} "
                "(use --dest/-o to create an offline directory).",
                file=sys.stderr,
            )
            return 1
    dest_root = args.mount or args.dest
    if dest_root is None:
        ap.error("Specify --mount <sd_root> or --dest/-d/-o <dir>")
    if args.bitrate is not None and not (args.mp3 or args.m4a):
        ap.error("--bitrate requires --mp3 or --m4a/--m4b")
    if args.rate is not None:
        if (args.mp3 or args.m4a) and args.rate not in VALID_MP3_RATES:
            ap.error(f"Invalid --rate {args.rate}; valid rates: {VALID_MP3_RATES}")
        if not (args.mp3 or args.m4a) and args.rate not in VALID_DAC_RATES:
            ap.error(f"Invalid --rate {args.rate}; supported DAC PLL rates: {VALID_DAC_RATES}")

    try:
        convert_media(
            args.inputs,
            dest_root=dest_root,
            mode=args.mode,
            person=args.person,
            work=args.work,
            sample_rate=args.rate,
            channels=args.channels,
            subtitles=args.subtitles,
            pcm=args.pcm,
            mp3=args.mp3,
            m4a=args.m4a,
            bitrate=args.bitrate,
            overwrite=args.overwrite,
            dry_run=args.dry_run,
            provision_sd=bool(args.provision_sd or args.mount is not None),
            flat=args.flat,
            provision_create_root=(args.mount is None),
        )
    except (ValueError, OSError, RuntimeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
