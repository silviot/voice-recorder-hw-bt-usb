#!/usr/bin/env python3
"""Convert audiobooks (.m4b / audio folders) and music albums for Cassini OpenFW.

Converts `.m4b` chaptered audiobooks or folders of `.mp3`, `.flac`, `.m4a`,
`.m4b`, `.opus`, `.ogg`, `.wav` files (with optional `.lrc`, `.srt`, or `.vtt`
timed-text sidecars) into SL6801 OpenFW layout-compliant Microsoft IMA-ADPCM
`.wav` files and optional `CWX1` `.cwx` sidecars under:

  - `<dest>/audiobooks/<Author>/<Book>/<NN> <Chapter>.wav` (default 16 kHz mono)
  - `<dest>/music/<Artist>/<Album>/<NN> <Track>.wav` (default 32 kHz stereo)

Cleanroom MIT implementation compatible with `open_fw/src/wav.c`,
`open_fw/src/cwx.c`, `open_fw/src/audio_dac.c`, and `open_fw/src/exfat.c`.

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
) -> Tuple[str, str, List[str]]:
    """Plan exFAT-safe, <=63 B filename and <=159 B SD-relative path outputs with collision dedup.

    Returns `(safe_person, safe_work, filenames)` where each `filename` ends with `.wav`
    (`<= 63` UTF-8 B) and `/{lib_root}/[person/]{work}/{filename}` is `<= 159` UTF-8 B.
    """
    assert lib_root in ("audiobooks", "music")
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

        cand = f"{stem}.wav"
        if cand.casefold() in seen_ci:
            suffix_idx = 2
            while True:
                sfx = f"_{suffix_idx}"
                base_avail = max_stem_bytes - utf8_len(sfx)
                base_stem = truncate_utf8(stem, base_avail) or pad[:max(1, base_avail)]
                cand = f"{base_stem}{sfx}.wav"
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
        valid_ch = _valid_chapters((probe or {}).get("chapters") or [])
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
                    )
                )

    if loose_files:
        non_chapter_loose: List[Path] = []
        chapter_offsets: Dict[Tuple[str, str], int] = {}
        for af in loose_files:
            probe = probes[af]
            valid_ch = _valid_chapters((probe or {}).get("chapters") or [])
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
                    )
                )

    return resolved_mode, items


def convert_item_audio(
    item: SourceItem,
    dst_wav: Path,
    sample_rate: int,
    channels: int,
    pcm: bool = False,
) -> int:
    """Convert one SourceItem to OpenFW WAV at dst_wav. Returns output duration_ms."""
    if item.start_sec is not None and item.end_sec is not None and item.end_sec <= item.start_sec:
        raise ValueError(
            f"Refusing zero-or-negative duration slice ({item.start_sec}..{item.end_sec}) for {item.title!r}"
        )
    if item.start_sec is None and item.end_sec is not None and item.end_sec <= 0.0:
        raise ValueError(
            f"Refusing zero-or-negative duration slice (0..{item.end_sec}) for {item.title!r}"
        )

    ffmpeg = shutil.which("ffmpeg")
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
    overwrite: bool = False,
    dry_run: bool = False,
    provision_sd: bool = False,
    flat: bool = False,
    provision_create_root: bool = True,
) -> List[Tuple[Path, Optional[Path]]]:
    """Convert media inputs into OpenFW /audiobooks or /music layout."""
    resolved_mode, items = plan_sources(
        inputs,
        mode=mode,
        person_override=person,
        work_override=work,
        subtitles_override=subtitles,
    )
    lib_root = "audiobooks" if resolved_mode == "books" else "music"
    sr = sample_rate if sample_rate is not None else (16000 if resolved_mode == "books" else 32000)
    ch = channels if channels is not None else (1 if resolved_mode == "books" else 2)
    if sr not in VALID_DAC_RATES:
        raise ValueError(f"Unsupported sample rate {sr}; valid DAC PLL rates: {VALID_DAC_RATES}")
    if ch not in (1, 2):
        raise ValueError(f"Unsupported channel count {ch}; must be 1 or 2")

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
                    cand = f"{base_stem}{sfx}.wav"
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
            lock_path = dst_wav.parent / f".{dst_wav.name}.lock"
            skip_precheck = False
            skipped_cwx_res: Optional[Path] = None
            with _dst_publish_lock(lock_path):
                if dst_wav.is_dir():
                    raise IsADirectoryError(f"Destination WAV path is a directory: {dst_wav}")
                if stale_cwx.is_dir():
                    raise IsADirectoryError(f"Destination CWX path is a directory: {stale_cwx}")
                if not overwrite and (dst_wav.exists() or stale_cwx.exists()):
                    skip_precheck = True
                    skipped_cwx_res = stale_cwx if stale_cwx.exists() else None
                    if dst_wav.exists():
                        print(f"[SKIP] {dst_wav} (already exists; pass --overwrite to replace)")
                    else:
                        print(f"[SKIP] {dst_wav} (orphan {stale_cwx.name} already exists; pass --overwrite to replace)")
            if skip_precheck:
                results.append((dst_wav, skipped_cwx_res))
                continue

            uniq = f"{os.getpid()}.{threading.get_ident()}"
            stage_wav = dst_wav.parent / f".{dst_wav.name}.stage.{uniq}.wav"
            stage_cwx: Optional[Path] = None
            bak_wav = dst_wav.parent / f".{dst_wav.name}.bak.{uniq}"
            bak_cwx = dst_wav.parent / f".{dst_wav.name}.cwx.bak.{uniq}"
            moved_wav = False
            moved_cwx = False
            pub_wav = False
            pub_cwx = False
            cwx_bytes: Optional[bytes] = None
            skipped_under_lock = False
            staged_wav_bytes = 0
            try:
                dur_ms = convert_item_audio(it, stage_wav, sr, ch, pcm=pcm)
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

            with _dst_publish_lock(lock_path):
                try:
                    if dst_wav.is_dir():
                        raise IsADirectoryError(f"Destination WAV path is a directory: {dst_wav}")
                    if stale_cwx.is_dir():
                        raise IsADirectoryError(f"Destination CWX path is a directory: {stale_cwx}")
                    if not overwrite and (dst_wav.exists() or stale_cwx.exists()):
                        skipped_under_lock = True
                        skipped_cwx_res = stale_cwx if stale_cwx.exists() else None
                        if dst_wav.exists():
                            print(f"[SKIP] {dst_wav} (already exists; pass --overwrite to replace)")
                        else:
                            print(f"[SKIP] {dst_wav} (orphan {stale_cwx.name} already exists; pass --overwrite to replace)")
                    else:
                        if dst_wav.exists():
                            dst_wav.replace(bak_wav)
                            moved_wav = True
                        if stale_cwx.exists():
                            stale_cwx.replace(bak_cwx)
                            moved_cwx = True
                        stage_wav.replace(dst_wav)
                        pub_wav = True
                        if stage_cwx is not None and dst_cwx is not None and cwx_bytes is not None:
                            stage_cwx.replace(dst_cwx)
                            pub_cwx = True
                except Exception:
                    if pub_cwx and dst_cwx is not None:
                        dst_cwx.unlink(missing_ok=True)
                    if moved_cwx and bak_cwx.exists():
                        try:
                            bak_cwx.replace(stale_cwx)
                        except OSError:
                            pass
                    if pub_wav:
                        if moved_wav and bak_wav.exists():
                            try:
                                bak_wav.replace(dst_wav)
                            except OSError:
                                pass
                        else:
                            dst_wav.unlink(missing_ok=True)
                    elif moved_wav and bak_wav.exists():
                        try:
                            bak_wav.replace(dst_wav)
                        except OSError:
                            pass
                    stage_wav.unlink(missing_ok=True)
                    if stage_cwx is not None:
                        stage_cwx.unlink(missing_ok=True)
                    raise

            if skipped_under_lock:
                stage_wav.unlink(missing_ok=True)
                if stage_cwx is not None:
                    stage_cwx.unlink(missing_ok=True)
                results.append((dst_wav, skipped_cwx_res))
                continue

            if moved_wav:
                try:
                    bak_wav.unlink(missing_ok=True)
                except OSError:
                    pass
            if moved_cwx:
                try:
                    bak_cwx.unlink(missing_ok=True)
                except OSError:
                    pass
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

    print("media_to_device.py self-test PASSED (sanitize, 0xFFFE, zero-ch guard, fallback, CWX1, mono/stereo IMA-ADPCM, C interop, E2E)")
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
    ap.add_argument("--pcm", action="store_true", help="Write 16-bit PCM WAV instead of IMA-ADPCM")
    ap.add_argument("--flat", action="store_true", help="Omit Author/Artist subfolder (grouped under Other)")
    ap.add_argument("--overwrite", action="store_true", help="Overwrite existing .wav/.cwx outputs")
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
    if args.rate is not None and args.rate not in VALID_DAC_RATES:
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
