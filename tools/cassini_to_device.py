#!/usr/bin/env python3
"""Convert a Zirmeto Ogg Opus meeting file into SL6801 open_fw .wav + .cwx files.

Reads a Zirmeto portable-meeting Ogg Opus container (``org.cassini.portable-meeting/1``),
validates the Vorbis comments (OpusTags), manifest chunks, SHA-256 digests, and
selected ``cassini.words.v1`` transcript without reordering speaker turns, and writes:

  1. ``<stem>.wav`` or ``<stem>.mp3`` — 16 kHz mono Microsoft IMA-ADPCM WAV
     (default, ~8.1 KB/s), 16 kHz mono 16-bit PCM WAV (with ``--pcm``), or
     16 kHz mono MPEG-2 Layer III MP3 (with ``--mp3``, default ``48k`` ~6 KB/s),
     compatible with ``open_fw/src/wav.c`` and ``open_fw/src/mp3.c``.
  2. ``<stem>.cwx`` — compact CWX1 binary timed-word index with second-granularity
     seek table and speaker palette, compatible with ``open_fw/src/cwx.c``.

When exporting directly to a mounted OpenFW SD card (``--to-device`` or
``--mount <sd_root>``), files are placed in ``<sd_root>/record-ns/`` so they
appear in Home -> Recordings sorted by timestamp without being re-uploaded over
Bluetooth ``+XREC`` phone sync (``/record/`` is for device recordings and
``/cassini/`` is strictly internal device state).
"""

from __future__ import annotations

import argparse
import array
import base64
import contextlib
try:
    import fcntl
except ImportError:  # pragma: no cover
    fcntl = None  # type: ignore[assignment]
import gzip
import hashlib
import json
from itertools import islice
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import zlib
from pathlib import Path
from typing import Any, Callable, Dict, Iterable, Iterator, List, Optional, Sequence, Tuple

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import media_to_device  # noqa: E402
import openfw_wav  # noqa: E402
from openfw_wav import encode_ima_adpcm_mono  # noqa: E402
from openfw_cwx import (  # noqa: E402
    CWX_MAGIC, CWX_FLAG_LOW_CONF, CWX_FLAG_TURN_START, CWX_MAX_LABEL_BYTES,
    CWX_MAX_SPEAKERS, CWX_MAX_TITLE_BYTES, CWX_MAX_WORD_BYTES,
    CwxWriter, DEFAULT_SPEAKER_PALETTE_RGB, UNNAMED_SPEAKER_RGB, rgb565, sanitize_display_text,
)
import sd_provision  # noqa: E402
import usb_sync  # noqa: E402


SAMPLE_RATE_HZ = 16000
VALID_MP3_KBPS_16K: Tuple[int, ...] = (8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160)
MAX_PAYLOAD_RAW_BYTES = 64 * 1024 * 1024  # 64 MiB cap on manifest/transcript JSON

_CAS_PUBLISH_LOCKS_MUTEX = threading.Lock()
_CAS_PUBLISH_LOCAL_LOCKS: Dict[str, threading.Lock] = {}

_B64URL_RE = re.compile(rb"^[A-Za-z0-9_-]*={0,2}$")


def _ogg_crc_table() -> Tuple[int, ...]:
    table: List[int] = []
    for i in range(256):
        r = i << 24
        for _ in range(8):
            if r & 0x80000000:
                r = ((r << 1) ^ 0x04C11DB7) & 0xFFFFFFFF
            else:
                r = (r << 1) & 0xFFFFFFFF
        table.append(r)
    return tuple(table)


_OGG_CRC_TABLE = _ogg_crc_table()


def ogg_crc32(page_bytes: bytes) -> int:
    """Compute canonical Ogg page CRC-32 with CRC field zeroed."""
    buf = bytearray(page_bytes)
    if len(buf) >= 26:
        buf[22:26] = b"\x00\x00\x00\x00"
    crc = 0
    for b in buf:
        crc = ((crc << 8) ^ _OGG_CRC_TABLE[((crc >> 24) & 0xFF) ^ b]) & 0xFFFFFFFF
    return crc


def parse_ogg_packets(
    ogg_bytes: bytes,
    verify_crc: bool = True,
    max_packets: Optional[int] = None,
) -> List[bytes]:
    return list(islice((pkt for pkt, _ in _ogg_packets(ogg_bytes, verify_crc)), max_packets))


def _ogg_packets(ogg_bytes: bytes, verify_crc: bool) -> Iterator[Tuple[bytes, Optional[int]]]:
    """Yield packets and the end granule on the last packet of the stream."""
    cur_pkt = bytearray()
    pos = 0
    total = len(ogg_bytes)

    while pos < total:
        if pos + 27 > total or ogg_bytes[pos : pos + 4] != b"OggS":
            raise ValueError(f"Invalid Ogg page header at offset {pos}")
        version = ogg_bytes[pos + 4]
        if version != 0:
            raise ValueError(f"Unsupported Ogg version {version} at offset {pos}")
        header_type = ogg_bytes[pos + 5]
        page_crc = struct.unpack_from("<I", ogg_bytes, pos + 22)[0]
        num_segs = ogg_bytes[pos + 26]
        seg_table_end = pos + 27 + num_segs
        if seg_table_end > total:
            raise ValueError(f"Truncated Ogg segment table at offset {pos}")
        seg_table = ogg_bytes[pos + 27 : seg_table_end]
        payload_len = sum(seg_table)
        page_end = seg_table_end + payload_len
        if page_end > total:
            raise ValueError(f"Truncated Ogg page body at offset {pos}")

        if verify_crc:
            calc_crc = ogg_crc32(ogg_bytes[pos:page_end])
            if calc_crc != page_crc:
                raise ValueError(
                    f"Ogg CRC mismatch at offset {pos}: got 0x{calc_crc:08X}, expected 0x{page_crc:08X}"
                )

        is_cont = (header_type & 0x01) != 0
        if cur_pkt and not is_cont:
            raise ValueError(f"Unexpected non-continued Ogg page while packet open at offset {pos}")

        seg_off = seg_table_end
        for seg_len in seg_table:
            cur_pkt.extend(ogg_bytes[seg_off : seg_off + seg_len])
            seg_off += seg_len
            if seg_len < 255:
                last = header_type & 4 and seg_off == page_end
                yield bytes(cur_pkt), struct.unpack_from("<Q", ogg_bytes, pos + 6)[0] if last else None
                cur_pkt.clear()

        pos = page_end

    if cur_pkt:
        raise ValueError("Unterminated Ogg packet at EOF")


def _opus_identity(data: bytes, verify_crc: bool) -> Tuple[str, int]:
    """Portable meeting v1 hashes packet boundaries, excluding tags and the input rate hint."""
    packets = _ogg_packets(data, verify_crc)
    head, _ = next(packets)
    next(packets)  # OpusTags
    if len(head) < 19:
        raise ValueError("Truncated OpusHead")
    digest = hashlib.sha256(b"org.cassini.opus-packets/1\0")
    digest.update(b"H" + struct.pack("<Q", len(head)) + head[:12] + bytes(4) + head[16:])
    end = None
    for count, (packet, end) in enumerate(packets, 1):
        digest.update(b"A" + struct.pack("<Q", len(packet)))
        digest.update(packet)
    if end is None or end < (skip := struct.unpack_from("<H", head, 10)[0]):
        raise ValueError("Missing or invalid final Opus granule")
    samples = end - skip
    digest.update(b"E" + struct.pack("<QQ", count, samples))
    return digest.hexdigest(), samples


def _opus_comments(ogg_bytes: bytes, verify_crc: bool) -> List[Tuple[str, str]]:
    packets = parse_ogg_packets(ogg_bytes, verify_crc=verify_crc, max_packets=2)
    if len(packets) < 2:
        raise ValueError("Ogg stream has fewer than 2 packets (missing OpusTags)")
    if not packets[0].startswith(b"OpusHead"):
        raise ValueError("First Ogg packet is not OpusHead")
    tags_pkt = packets[1]
    if not tags_pkt.startswith(b"OpusTags"):
        raise ValueError("Second Ogg packet is not OpusTags")

    off = 8
    if off + 4 > len(tags_pkt):
        raise ValueError("Truncated OpusTags vendor length")
    vendor_len = struct.unpack_from("<I", tags_pkt, off)[0]
    off += 4 + vendor_len
    if off + 4 > len(tags_pkt):
        raise ValueError("Truncated OpusTags comment count")
    comment_count = struct.unpack_from("<I", tags_pkt, off)[0]
    off += 4

    comments = []
    for idx in range(comment_count):
        if off + 4 > len(tags_pkt):
            raise ValueError(f"Truncated OpusTags comment {idx} length")
        clen = struct.unpack_from("<I", tags_pkt, off)[0]
        off += 4
        if off + clen > len(tags_pkt):
            raise ValueError(f"Truncated OpusTags comment {idx} data")
        raw = tags_pkt[off : off + clen].decode("utf-8", errors="strict")
        off += clen
        if "=" not in raw:
            continue
        k, v = raw.split("=", 1)
        comments.append((k.strip().upper(), v))
    return comments


def parse_cassini_tags(ogg_bytes: bytes, verify_crc: bool = True) -> Dict[str, str]:
    return _load_meeting(ogg_bytes, None, verify_crc)[2]


def _parse_strict_decimal(val: Optional[str], name: str) -> int:
    if val is None or not re.fullmatch(r"0|[1-9][0-9]*", val):
        raise ValueError(f"Malformed decimal tag {name}: {val!r}")
    num = int(val)
    if num > (1 << 53) - 1:
        raise ValueError(f"Out-of-range decimal tag {name}: {num}")
    return num


def decode_chunked_json_payload(
    tags: Dict[str, str],
    prefix: str,
    chunk_count: Optional[int] = None,
    expected_sha256: Optional[str] = None,
    expected_raw_bytes: Optional[int] = None,
    expected_encoding: str = "base64url+gzip+utf8json",
) -> Dict[str, Any]:
    """Reassemble ``<prefix>000..`` base64url+gzip+utf8json chunks and verify integrity."""
    prefix_u = prefix.upper()
    if expected_encoding != "base64url+gzip+utf8json":
        raise ValueError(f"Unsupported meeting payload encoding: {expected_encoding}")

    # Collect matching numeric indices after prefix_u.
    chunk_pat = re.compile(rf"^{re.escape(prefix_u)}(\d+)$")
    found: Dict[int, str] = {}
    for k, v in tags.items():
        m = chunk_pat.match(k)
        if m:
            idx = int(m.group(1))
            if idx in found:
                raise ValueError(f"Duplicate chunk index {idx} for {prefix_u}")
            found[idx] = v

    if chunk_count is None:
        count_tag = tags.get(f"{prefix_u}CHUNK_COUNT") or tags.get(f"{prefix_u}COUNT") or tags.get(f"{prefix_u}CHUNKS")
        if count_tag is not None:
            chunk_count = _parse_strict_decimal(count_tag, f"{prefix_u}CHUNK_COUNT")
        else:
            chunk_count = len(found)

    if chunk_count <= 0:
        raise ValueError(f"Invalid chunk count ({chunk_count}) for prefix {prefix_u}")

    parts: List[bytes] = []
    for i in range(chunk_count):
        if i not in found:
            raise ValueError(f"Missing chunk {prefix_u}{i:03d}")
        cleaned = re.sub(r"[\x20\t\r\n]+", "", found[i]).encode("ascii")
        if not cleaned:
            raise ValueError(f"Empty chunk {prefix_u}{i:03d}")
        parts.append(cleaned)

    b64_data = b"".join(parts)
    if not _B64URL_RE.fullmatch(b64_data):
        raise ValueError(f"Invalid base64url characters in {prefix_u}")
    if b"=" not in b64_data:
        rem = len(b64_data) % 4
        if rem == 1:
            raise ValueError(f"Invalid base64url length in {prefix_u}")
        if rem:
            b64_data += b"=" * (4 - rem)
    elif len(b64_data) % 4 != 0:
        raise ValueError(f"Invalid padded base64url length in {prefix_u}")
    gz_bytes = base64.urlsafe_b64decode(b64_data)
    size = tags.get(prefix_u + "GZIP_BYTES")
    if size is not None and _parse_strict_decimal(size, prefix_u + "GZIP_BYTES") != len(gz_bytes):
        raise ValueError(f"Gzip byte size mismatch for {prefix_u}")

    if expected_raw_bytes is not None:
        if expected_raw_bytes <= 0 or expected_raw_bytes > MAX_PAYLOAD_RAW_BYTES:
            raise ValueError(
                f"Declared rawBytes ({expected_raw_bytes}) for {prefix_u} outside allowed 1..{MAX_PAYLOAD_RAW_BYTES} range"
            )
    max_raw = expected_raw_bytes if expected_raw_bytes is not None else MAX_PAYLOAD_RAW_BYTES
    decomp = zlib.decompressobj(16 + zlib.MAX_WBITS)
    raw = decomp.decompress(gz_bytes, max_raw + 1)
    if len(raw) > max_raw or decomp.unconsumed_tail:
        raise ValueError(
            f"Decompressed payload for {prefix_u} exceeds limit ({max_raw} bytes)"
        )
    raw += decomp.flush()
    if not decomp.eof or decomp.unused_data:
        raise ValueError(f"Malformed or multi-member gzip stream for {prefix_u}")
    if expected_raw_bytes is not None and len(raw) != expected_raw_bytes:
        raise ValueError(
            f"Raw byte size mismatch for {prefix_u}: got {len(raw)}, expected {expected_raw_bytes}"
        )

    actual_sha = hashlib.sha256(raw).hexdigest().lower()
    if expected_sha256 is not None and actual_sha != expected_sha256.lower():
        raise ValueError(
            f"SHA-256 mismatch for {prefix_u}: got {actual_sha}, expected {expected_sha256}"
        )

    obj = json.loads(raw.decode("utf-8"))
    if not isinstance(obj, dict):
        raise ValueError(f"Decoded payload for {prefix_u} is not a JSON object")
    return obj


def load_cassini_document(
    ogg_path: Path,
    transcript_id: Optional[str] = None,
    verify_crc: bool = True,
) -> Tuple[Dict[str, Any], Dict[str, Any], Dict[str, str]]:
    """Load Zirmeto manifest + selected transcript from an Ogg Opus container."""
    return _load_meeting(ogg_path.read_bytes(), transcript_id, verify_crc)


def _load_meeting(data: bytes, transcript_id: Optional[str], verify_crc: bool):
    comments = _opus_comments(data, verify_crc)
    errors = []
    audio = None
    # Validate each family independently. A partial update must never borrow
    # references, chunks or digests from the older copy in the same file.
    for family in ("ZIRMETO_", "CASSINI_"):
        if not any(k.startswith(family) for k, _ in comments):
            continue
        try:
            tags = {}
            for key, value in comments:
                if key.startswith(("ZIRMETO_", "CASSINI_")) and not key.startswith(family):
                    continue
                if key in tags and key.startswith(family):
                    raise ValueError(f"Duplicate load-bearing tag: {key}")
                tags.setdefault(key, value)
            manifest, tx = _decode_family(tags, family, transcript_id)
            integrity = manifest.get("integrity", {})
            hashes = [h for h in (integrity.get("opusAudioSha256"), tags.get(family + "AUDIO_OPUS_SHA256")) if h is not None]
            if hashes:
                if audio is None:
                    audio = _opus_identity(data, verify_crc)
                if any(h != audio[0] for h in hashes) or integrity.get("sampleCount", audio[1]) != audio[1]:
                    raise ValueError("Opus audio integrity mismatch")
            return manifest, tx, tags
        except (ValueError, KeyError, TypeError, AttributeError, OverflowError, zlib.error) as exc:
            errors.append(f"{family}: {exc}")
    raise ValueError("No valid meeting metadata. " + " / ".join(errors))


def _decode_family(tags: Dict[str, str], family: str, transcript_id: Optional[str]):
    if tags.get(family + "PROFILE", "ogg-opus") != "ogg-opus":
        raise ValueError("Unsupported meeting profile")
    if tags.get(family + "FORMAT") != "org.cassini.portable-meeting/1":
        raise ValueError("Unsupported meeting format")
    manifest_enc = tags.get(family + "PAYLOAD_ENCODING")
    if manifest_enc != "base64url+gzip+utf8json":
        raise ValueError(f"Missing or unsupported PAYLOAD_ENCODING: {manifest_enc!r}")

    cnt_tag = tags.get(family + "PAYLOAD_CHUNK_COUNT")
    if cnt_tag is None:
        raise ValueError("Missing required PAYLOAD_CHUNK_COUNT tag")
    manifest_cnt = _parse_strict_decimal(cnt_tag, family + "PAYLOAD_CHUNK_COUNT")
    if manifest_cnt <= 0:
        raise ValueError(f"{family}PAYLOAD_CHUNK_COUNT must be >= 1, got {manifest_cnt}")

    manifest_sha = tags.get(family + "PAYLOAD_SHA256")
    if not manifest_sha or not re.fullmatch(r"[0-9a-f]{64}", manifest_sha):
        raise ValueError(f"Missing or invalid PAYLOAD_SHA256: {manifest_sha!r}")

    manifest_raw_s = tags.get(family + "PAYLOAD_RAW_BYTES")
    manifest_raw = (
        _parse_strict_decimal(manifest_raw_s, family + "PAYLOAD_RAW_BYTES")
        if manifest_raw_s is not None
        else None
    )

    manifest = decode_chunked_json_payload(
        tags,
        prefix=family + "PAYLOAD_",
        chunk_count=manifest_cnt,
        expected_sha256=manifest_sha,
        expected_raw_bytes=manifest_raw,
        expected_encoding=manifest_enc,
    )

    if manifest.get("kind") != "cassini-portable-meeting" or manifest.get("version") != 1:
        raise ValueError("Unsupported meeting manifest")
    transcripts = manifest.get("transcripts") or []
    if not transcripts:
        raise ValueError("Zirmeto manifest contains no transcripts")

    chosen = None
    if transcript_id is not None:
        for entry in transcripts:
            if entry.get("id") == transcript_id:
                chosen = entry
                break
        if chosen is None:
            avail = [str(t.get("id")) for t in transcripts]
            raise ValueError(f"Transcript {transcript_id!r} not found (available: {avail})")
    else:
        for entry in transcripts:
            if entry.get("default") is True:
                chosen = entry
                break
        if chosen is None and tags.get(family + "TRANSCRIPT_DEFAULT"):
            wanted_id = tags[family + "TRANSCRIPT_DEFAULT"]
            for entry in transcripts:
                if entry.get("id") == wanted_id:
                    chosen = entry
                    break
        if chosen is None:
            chosen = transcripts[0]

    # Resolve every reference within this family before accepting even one transcript.
    for entry in transcripts:
        ref = entry["payloadRef"]
        prefix = ref["prefix"].upper()
        if not prefix.startswith(family + "TX_") or not prefix.endswith("_PAYLOAD_"):
            raise ValueError("Transcript prefix outside selected tag family")
        for field, suffix in (("chunkCount", "CHUNK_COUNT"), ("sha256", "SHA256"),
                              ("rawBytes", "RAW_BYTES"), ("gzipBytes", "GZIP_BYTES"),
                              ("encoding", "ENCODING")):
            key = prefix + suffix
            if key in tags and field in ref and tags[key] != str(ref[field]):
                raise ValueError(f"Transcript reference mismatch for {key}")
        body = decode_chunked_json_payload(
            tags, prefix=prefix, chunk_count=ref["chunkCount"], expected_sha256=ref["sha256"],
            expected_raw_bytes=ref["rawBytes"], expected_encoding=ref.get("encoding", "base64url+gzip+utf8json"),
        )
        if entry is chosen:
            tx_body = body
    return manifest, tx_body


def _parse_hex_rgb(val: Any) -> Optional[Tuple[int, int, int]]:
    if not isinstance(val, str):
        return None
    s = val.strip()
    if s.startswith("#") and len(s) == 7:
        try:
            return int(s[1:3], 16), int(s[3:5], 16), int(s[5:7], 16)
        except ValueError:
            return None
    return None


def build_cwx_bytes(
    manifest: Dict[str, Any],
    transcript: Dict[str, Any],
    fallback_title: str = "Meeting",
) -> bytes:
    """Serialize Zirmeto manifest + transcript into a CWX1 binary payload.

    CRITICAL: ``transcript["items"]`` is iterated in exact speaker-turn file order
    and is NEVER sorted by ``startMs``.
    """
    raw_title = (
        manifest.get("title")
        or (manifest.get("meeting") or {}).get("title")
        or fallback_title
    )
    title_bytes = sanitize_display_text(str(raw_title), CWX_MAX_TITLE_BYTES)

    # Zirmeto R7 ranks first items by start time, breaking ties in file order.
    # Only the colour/number lookup uses this rank. Preserve the CWX speaker
    # table and the transcript's original (possibly overlapping) turn order.
    items = transcript.get("items") or []
    first_starts: Dict[str, float] = {}
    for item in items:
        if item.get("speaker") is not None:
            sid = str(item["speaker"])
            if sid not in first_starts:
                first_starts[sid] = float(item.get("startMs") or 0)
    positions = {sid: i for i, sid in enumerate(sorted(first_starts, key=first_starts.__getitem__))}

    speakers_meta: List[Dict[str, Any]] = list(manifest.get("speakers") or [])
    speaker_id_to_idx: Dict[str, int] = {}
    speaker_defs: List[Tuple[int, bytes]] = []

    def add_speaker(sid: Optional[str], label: str, rgb: Tuple[int, int, int]) -> int:
        if sid is not None and sid in speaker_id_to_idx:
            return speaker_id_to_idx[sid]
        if len(speaker_defs) >= CWX_MAX_SPEAKERS:
            return CWX_MAX_SPEAKERS - 1
        idx = len(speaker_defs)
        lbl_bytes = sanitize_display_text(label or f"Speaker {idx + 1}", CWX_MAX_LABEL_BYTES)
        speaker_defs.append((rgb565(*rgb), lbl_bytes))
        if sid is not None:
            speaker_id_to_idx[sid] = idx
        return idx

    # Reserve at most 15 declared speakers upfront so Unknown fits if needed.
    for sp in speakers_meta:
        sid = sp.get("id")
        if not sid:
            continue
        position = positions.get(str(sid), len(speaker_defs))
        slot = sp.get("colourIndex")
        if type(slot) is not int or slot < 0:
            slot = position
        # A received recording can carry a generated "Speaker N" label
        # without provenance. Its old number is not a user-supplied name.
        lbl = str(sp.get("name") or "").strip()
        if not lbl:
            embedded = str(sp.get("label") or "").strip()
            if not re.fullmatch(r"Speaker [0-9]+", embedded):
                lbl = embedded
        if sp.get("provenance") == "unnamed" or not lbl:
            lbl = f"Speaker {position + 1}"
            rgb = UNNAMED_SPEAKER_RGB
        else:
            rgb = _parse_hex_rgb(sp.get("color")) or DEFAULT_SPEAKER_PALETTE_RGB[slot % len(DEFAULT_SPEAKER_PALETTE_RGB)]
        if len(speaker_defs) < CWX_MAX_SPEAKERS - 1:
            add_speaker(str(sid), lbl, rgb)

    unknown_idx: Optional[int] = None

    def resolve_speaker(sid: Any) -> int:
        nonlocal unknown_idx
        key = str(sid) if sid is not None else ""
        if key and key in speaker_id_to_idx:
            return speaker_id_to_idx[key]
        if unknown_idx is None:
            unknown_idx = add_speaker(None, "Unknown", UNNAMED_SPEAKER_RGB)
        return unknown_idx

    writer = CwxWriter()
    prev_spk: Optional[int] = None

    for item in items:
        raw_text = str(item.get("text", ""))
        text_bytes = sanitize_display_text(raw_text, CWX_MAX_WORD_BYTES)
        if not text_bytes:
            continue

        start_ms = max(0, int(round(float(item.get("startMs", 0)))))
        end_ms = max(start_ms, int(round(float(item.get("endMs", start_ms)))))
        spk_idx = resolve_speaker(item.get("speaker"))
        flags = 0
        if prev_spk is None or spk_idx != prev_spk or item.get("turnStart"):
            flags |= CWX_FLAG_TURN_START
        if item.get("lowConfidenceSpeaker") or item.get("lowConfidence"):
            flags |= CWX_FLAG_LOW_CONF
        prev_spk = spk_idx

        writer.add_word(start_ms, end_ms, spk_idx, flags, text_bytes)

    if not speaker_defs:
        add_speaker(None, "Speaker 1", UNNAMED_SPEAKER_RGB)

    dur_val = (
        (manifest.get("meeting") or {}).get("durationMs")
        or (manifest.get("audio") or {}).get("durationMs")
        or manifest.get("durationMs")
        or 0
    )
    duration_ms = int(round(float(dur_val)))
    return writer.to_bytes(title_bytes, speaker_defs, duration_ms)


def _fsync_dir(path: Path) -> None:
    media_to_device._fsync_dir(path)


@contextlib.contextmanager
def _publish_dir_lock(out_dir: Path) -> Iterator[None]:
    """Serialize destination overwrite check & WAV+CWX publication per out_dir."""
    resolved = str(out_dir.resolve())
    with _CAS_PUBLISH_LOCKS_MUTEX:
        tlock = _CAS_PUBLISH_LOCAL_LOCKS.get(resolved)
        if tlock is None:
            tlock = threading.Lock()
            _CAS_PUBLISH_LOCAL_LOCKS[resolved] = tlock
    with tlock:
        if fcntl is None:  # pragma: no cover
            if os.name == "nt":
                import msvcrt  # type: ignore[import-not-found]
                lock_file = out_dir / ".openfw_cassini.lock"
                fd = os.open(str(lock_file), os.O_CREAT | os.O_RDWR, 0o600)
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
            yield
            return
        dir_fd = os.open(str(out_dir), os.O_RDONLY)
        try:
            fcntl.flock(dir_fd, fcntl.LOCK_EX)
            try:
                yield
            finally:
                try:
                    fcntl.flock(dir_fd, fcntl.LOCK_UN)
                except OSError:
                    pass
        finally:
            os.close(dir_fd)


def _stage_write_bytes(dest_dir: Path, prefix: str, suffix: str, data: bytes) -> Path:
    dest_dir.mkdir(parents=True, exist_ok=True)
    tf = tempfile.NamedTemporaryFile(dir=dest_dir, prefix=prefix, suffix=suffix, delete=False)
    tmp_path = Path(tf.name)
    try:
        try:
            tf.write(data)
            tf.flush()
            os.fsync(tf.fileno())
        finally:
            tf.close()
        return tmp_path
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def build_pcm_wav_bytes(samples: Sequence[int], sample_rate: int = SAMPLE_RATE_HZ) -> bytes:
    if len(samples) == 0:
        raise ValueError("Audio contains zero samples")
    arr = array.array("h", samples)
    if sys.byteorder != "little":
        arr.byteswap()
    pcm_bytes = arr.tobytes()
    return openfw_wav.build_pcm_header_44(sample_rate, 1, len(pcm_bytes)) + pcm_bytes


def build_ima_adpcm_wav_bytes(samples: Sequence[int], sample_rate: int = SAMPLE_RATE_HZ) -> bytes:
    if len(samples) == 0:
        raise ValueError("Audio contains zero samples")
    adpcm_bytes, true_samples = encode_ima_adpcm_mono(samples)
    header = openfw_wav.build_ima_adpcm_header_60(
        sample_rate, 1, openfw_wav.IMA_MONO_BLOCK_ALIGN, openfw_wav.IMA_SAMPLES_PER_BLOCK,
        true_samples, len(adpcm_bytes),
    )
    return header + adpcm_bytes


def write_pcm_wav(path: Path, samples: Sequence[int], sample_rate: int = SAMPLE_RATE_HZ) -> None:
    payload = build_pcm_wav_bytes(samples, sample_rate=sample_rate)
    stage = _stage_write_bytes(path.parent, f".{path.name}.", ".tmp", payload)
    try:
        stage.replace(path)
        _fsync_dir(path.parent)
    except Exception:
        stage.unlink(missing_ok=True)
        raise


def write_ima_adpcm_wav(path: Path, samples: Sequence[int], sample_rate: int = SAMPLE_RATE_HZ) -> None:
    payload = build_ima_adpcm_wav_bytes(samples, sample_rate=sample_rate)
    stage = _stage_write_bytes(path.parent, f".{path.name}.", ".tmp", payload)
    try:
        stage.replace(path)
        _fsync_dir(path.parent)
    except Exception:
        stage.unlink(missing_ok=True)
        raise


def read_wav_mono_16k(wav_path: Path) -> List[int]:
    """Read a mono 16-bit 16 kHz PCM WAV file into int16 samples."""
    raw = wav_path.read_bytes()
    if len(raw) < 44 or raw[:4] != b"RIFF" or raw[8:12] != b"WAVE":
        raise ValueError(f"Unsupported WAV header in {wav_path}")
    off = 12
    fmt_info = None
    data_bytes = b""
    while off + 8 <= len(raw):
        cid = raw[off : off + 4]
        csz = struct.unpack_from("<I", raw, off + 4)[0]
        body = raw[off + 8 : off + 8 + csz]
        if cid == b"fmt ":
            fmt_info = struct.unpack_from("<HHIIHH", body, 0)
        elif cid == b"data":
            data_bytes = body
            break
        off += 8 + csz + (csz & 1)
    if fmt_info is None:
        raise ValueError(f"Missing fmt chunk in {wav_path}")
    audio_fmt, channels, sr, _, _, bits = fmt_info
    if audio_fmt != 1 or channels != 1 or sr != SAMPLE_RATE_HZ or bits != 16:
        raise ValueError(
            f"Expected 16 kHz mono 16-bit PCM WAV, got fmt={audio_fmt} ch={channels} sr={sr} bits={bits}"
        )
    arr = array.array("h")
    arr.frombytes(data_bytes[: len(data_bytes) & ~1])
    if sys.byteorder != "little":
        arr.byteswap()
    return list(arr)


def decode_audio_with_ffmpeg(input_path: Path) -> List[int]:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError(
            "ffmpeg not found on PATH; pass --wav-in <16k-mono.wav> or install ffmpeg"
        )
    cmd = [
        ffmpeg,
        "-v", "error",
        "-i", str(input_path),
        "-ac", "1",
        "-ar", str(SAMPLE_RATE_HZ),
        "-f", "s16le",
        "-",
    ]
    res = subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    pcm = res.stdout[: len(res.stdout) & ~1]
    arr = array.array("h")
    arr.frombytes(pcm)
    if sys.byteorder != "little":
        arr.byteswap()
    return list(arr)


def _clamp_utf8_stem(text: str, max_bytes: int = 59) -> str:
    raw = text.encode("utf-8")
    if len(raw) <= max_bytes:
        return text
    cut = max_bytes
    while cut > 0 and (raw[cut] & 0xC0) == 0x80:
        cut -= 1
    return raw[:cut].decode("utf-8", errors="strict").rstrip("._ ") or "zirmeto"


def _derive_stem(input_path: Path) -> str:
    name = input_path.name
    for suffix in (".zirmeto.opus", ".zirmeto.ogg", ".cassini.opus", ".cassini.ogg", ".opus", ".ogg"):
        if name.lower().endswith(suffix):
            name = name[: -len(suffix)]
            break
    else:
        name = input_path.stem
    safe = re.sub(r"[^A-Za-z0-9._-]+", "_", name).strip("._") or "zirmeto"
    return _clamp_utf8_stem(safe, 59)


def _validate_staged_cwx(path: Path, expected_bytes: bytes) -> None:
    actual = path.read_bytes()
    if len(actual) < 64 or actual[:4] != CWX_MAGIC or actual != expected_bytes:
        raise ValueError(f"Staged CWX validation failed for {path}")


def _validate_staged_wav(path: Path, *, pcm: bool, expected_len: int) -> None:
    st_size = path.stat().st_size
    min_hdr = 44 if pcm else 60
    if st_size != expected_len or st_size <= min_hdr or st_size > openfw_wav.MAX_WAV_FILE_BYTES:
        raise ValueError(f"Staged WAV size validation failed for {path} (got {st_size}, expected {expected_len})")
    with path.open("rb") as f:
        hdr = f.read(min_hdr)
    if len(hdr) < min_hdr or hdr[:4] != b"RIFF" or hdr[8:12] != b"WAVE":
        raise ValueError(f"Staged WAV RIFF/WAVE header invalid for {path}")
    data_tag_off = 36 if pcm else 52
    if hdr[data_tag_off : data_tag_off + 4] != b"data":
        raise ValueError(f"Staged WAV missing data chunk at offset {data_tag_off} in {path}")
    data_sz = struct.unpack_from("<I", hdr, data_tag_off + 4)[0]
    if min_hdr + data_sz != st_size:
        raise ValueError(f"Staged WAV data chunk length mismatch in {path}: {min_hdr + data_sz} != {st_size}")


def _normalize_cassini_mp3_bitrate(bitrate: Optional[str]) -> str:
    if bitrate is None:
        return "48k"
    s = str(bitrate).strip().lower()
    if s.endswith("kbps"):
        s = s[:-4].strip()
    elif s.endswith("k"):
        s = s[:-1].strip()
    elif s.isdigit() and int(s) >= 1000 and int(s) % 1000 == 0:
        s = str(int(s) // 1000)
    if not s.isdigit() or int(s) not in VALID_MP3_KBPS_16K:
        raise ValueError(
            f"Unsupported 16 kHz MP3 bitrate {bitrate!r}; valid kbps: {list(VALID_MP3_KBPS_16K)}"
        )
    return f"{int(s)}k"


def encode_mp3_mono_16k_with_ffmpeg(samples: Sequence[int], bitrate: Optional[str] = None) -> bytes:
    if len(samples) == 0:
        raise ValueError("Audio contains zero samples")
    if len(samples) > media_to_device.MP3_MAX_TOTAL_SAMPLES:
        raise ValueError(
            f"Audio sample count ({len(samples)}) exceeds firmware MP3_MAX_TOTAL_SAMPLES ({media_to_device.MP3_MAX_TOTAL_SAMPLES})"
        )
    br_arg = _normalize_cassini_mp3_bitrate(bitrate)
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg (with libmp3lame) not found on PATH; install ffmpeg to use --mp3")
    arr = array.array("h", samples)
    if sys.byteorder != "little":
        arr.byteswap()
    pcm_bytes = arr.tobytes()
    with tempfile.TemporaryDirectory(prefix="cassini_mp3_") as td:
        tmp_mp3 = Path(td) / "out.mp3"
        cmd = [
            ffmpeg,
            "-v", "error",
            "-y",
            "-f", "s16le",
            "-ar", str(SAMPLE_RATE_HZ),
            "-ac", "1",
            "-i", "pipe:0",
            "-vn",
            "-map_metadata", "-1",
            "-c:a", "libmp3lame",
            "-b:a", br_arg,
            "-write_xing", "1",
            "-id3v2_version", "0",
            "-f", "mp3",
            str(tmp_mp3),
        ]
        subprocess.run(cmd, input=pcm_bytes, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        data = tmp_mp3.read_bytes()
    if len(data) < 24 or len(data) > openfw_wav.MAX_WAV_FILE_BYTES:
        raise RuntimeError(f"ffmpeg produced invalid MP3 byte length ({len(data)} bytes)")
    return data


def _validate_staged_mp3(path: Path, expected_len: int) -> None:
    st_size = path.stat().st_size
    if st_size != expected_len or st_size < 24 or st_size > openfw_wav.MAX_WAV_FILE_BYTES:
        raise ValueError(f"Staged MP3 size validation failed for {path} (got {st_size}, expected {expected_len})")
    media_to_device._probe_and_validate_staged_mp3(path, expected_sr=SAMPLE_RATE_HZ, expected_ch=1)


def convert_cassini(
    input_path: Path,
    output_dir: Optional[Path] = None,
    transcript_id: Optional[str] = None,
    pcm: bool = False,
    mp3: bool = False,
    bitrate: Optional[str] = None,
    wav_in: Optional[Path] = None,
    cwx_only: bool = False,
    overwrite: bool = False,
) -> Tuple[Optional[Path], Path]:
    if pcm and mp3:
        raise ValueError("Cannot combine --pcm and --mp3")
    if mp3:
        _normalize_cassini_mp3_bitrate(bitrate)
    manifest, transcript, _ = load_cassini_document(input_path, transcript_id=transcript_id)
    out_dir = output_dir or input_path.parent
    out_dir.mkdir(parents=True, exist_ok=True)
    stem = _derive_stem(input_path)

    audio_ext = ".mp3" if mp3 else ".wav"
    alt_ext = ".wav" if mp3 else ".mp3"
    cwx_path = out_dir / f"{stem}.cwx"
    wav_path: Optional[Path] = None if cwx_only else (out_dir / f"{stem}{audio_ext}")
    alt_path: Optional[Path] = None if cwx_only else (out_dir / f"{stem}{alt_ext}")
    bak_wav = out_dir / media_to_device._apmem_bak_name(f"{stem}{audio_ext}")
    bak_alt = out_dir / media_to_device._apmem_bak_name(f"{stem}{alt_ext}")
    bak_cwx = out_dir / media_to_device._apmem_bak_name(f"{stem}.cwx")
    txn_path = out_dir / media_to_device._apmem_txn_name(stem)

    with _publish_dir_lock(out_dir), media_to_device._dst_publish_lock(out_dir / ".autoplay.state.lock"):
        if cwx_path.is_dir():
            raise IsADirectoryError(f"Destination CWX path is a directory: {cwx_path}")
        if wav_path is not None and wav_path.is_dir():
            raise IsADirectoryError(f"Destination audio path is a directory: {wav_path}")
        if alt_path is not None and alt_path.is_dir():
            raise IsADirectoryError(f"Destination sibling audio path is a directory: {alt_path}")
        media_to_device.finalize_apmem_file_migration(out_dir, _locked=True, sync_dir_fn=_fsync_dir)
        if not overwrite:
            if cwx_path.exists():
                raise FileExistsError(
                    f"Destination CWX already exists: {cwx_path} (pass --overwrite to replace)"
                )
            if wav_path is not None and wav_path.exists():
                raise FileExistsError(
                    f"Destination audio already exists: {wav_path} (pass --overwrite to replace)"
                )
            if alt_path is not None and alt_path.exists():
                raise FileExistsError(
                    f"Destination sibling audio already exists: {alt_path} (pass --overwrite to replace)"
                )

    cwx_bytes = build_cwx_bytes(manifest, transcript, fallback_title=stem)
    wav_bytes: Optional[bytes] = None
    if wav_path is not None:
        if wav_in is not None:
            samples = read_wav_mono_16k(wav_in)
        else:
            samples = decode_audio_with_ffmpeg(input_path)
        if mp3:
            wav_bytes = encode_mp3_mono_16k_with_ffmpeg(samples, bitrate=bitrate)
        elif pcm:
            wav_bytes = build_pcm_wav_bytes(samples, SAMPLE_RATE_HZ)
        else:
            wav_bytes = build_ima_adpcm_wav_bytes(samples, SAMPLE_RATE_HZ)

    stage_cwx: Optional[Path] = None
    stage_wav: Optional[Path] = None
    moved_wav = False
    moved_alt = False
    moved_cwx = False
    pub_wav = False
    pub_cwx = False
    try:
        stage_cwx = _stage_write_bytes(out_dir, f".{stem}.stage.", ".cwx", cwx_bytes)
        _validate_staged_cwx(stage_cwx, cwx_bytes)
        if wav_path is not None and wav_bytes is not None:
            stage_wav = _stage_write_bytes(out_dir, f".{stem}.stage.", audio_ext, wav_bytes)
            if mp3:
                _validate_staged_mp3(stage_wav, expected_len=len(wav_bytes))
            else:
                _validate_staged_wav(stage_wav, pcm=pcm, expected_len=len(wav_bytes))

        need_mig_cleanup = False
        txn_created = False
        committed_media = False
        with _publish_dir_lock(out_dir), media_to_device._dst_publish_lock(out_dir / ".autoplay.state.lock"):
            if cwx_path.is_dir():
                raise IsADirectoryError(f"Destination CWX path is a directory: {cwx_path}")
            if wav_path is not None and wav_path.is_dir():
                raise IsADirectoryError(f"Destination audio path is a directory: {wav_path}")
            if alt_path is not None and alt_path.is_dir():
                raise IsADirectoryError(f"Destination sibling audio path is a directory: {alt_path}")
            media_to_device.finalize_apmem_file_migration(out_dir, _locked=True, sync_dir_fn=_fsync_dir)
            if not overwrite:
                if cwx_path.exists():
                    raise FileExistsError(
                        f"Destination CWX already exists: {cwx_path} (pass --overwrite to replace)"
                    )
                if wav_path is not None and wav_path.exists():
                    raise FileExistsError(
                        f"Destination audio already exists: {wav_path} (pass --overwrite to replace)"
                    )
                if alt_path is not None and alt_path.exists():
                    raise FileExistsError(
                        f"Destination sibling audio already exists: {alt_path} (pass --overwrite to replace)"
                    )

            try:
                has_alt = (
                    alt_path is not None
                    and wav_path is not None
                    and wav_bytes is not None
                    and alt_path.exists()
                )
                had_new = wav_path is not None and wav_path.exists()
                had_cwx = cwx_path.exists()
                alt_old_size_tag = (alt_path.stat().st_size & 0xFFFFFFFF) if (has_alt and alt_path is not None) else 0
                dst_new_size_tag = (len(wav_bytes) & 0xFFFFFFFF) if wav_bytes is not None else 0
                journaled = False
                if has_alt:
                    assert alt_path is not None and wav_path is not None and wav_bytes is not None
                    need_mig_cleanup = True
                    journaled = bool(
                        media_to_device.prepare_apmem_file_migration(
                            out_dir,
                            alt_path.name,
                            alt_old_size_tag,
                            wav_path.name,
                            dst_new_size_tag,
                            _locked=True,
                            sync_dir_fn=_fsync_dir,
                            host_txn=True,
                            had_new=had_new,
                            had_cwx=had_cwx,
                        )
                    )
                if has_alt or had_new or had_cwx:
                    media_to_device._write_host_txn_marker(
                        out_dir,
                        txn_path,
                        phase="PREPARE",
                        apmem_journaled=journaled,
                        has_alt=has_alt,
                        alt_name=alt_path.name if (has_alt and alt_path is not None) else "",
                        alt_sz=alt_old_size_tag,
                        had_new=had_new,
                        dst_name=wav_path.name if wav_path is not None else "",
                        dst_sz=dst_new_size_tag,
                        had_cwx=had_cwx,
                        cwx_name=cwx_path.name,
                        sync_dir_fn=_fsync_dir,
                    )
                    txn_created = True
                if wav_path is not None and had_new:
                    wav_path.replace(bak_wav)
                    moved_wav = True
                if had_cwx:
                    cwx_path.replace(bak_cwx)
                    moved_cwx = True
                if wav_path is not None and stage_wav is not None:
                    stage_wav.replace(wav_path)
                    pub_wav = True
                stage_cwx.replace(cwx_path)
                pub_cwx = True
                if has_alt and alt_path is not None:
                    alt_path.replace(bak_alt)
                    moved_alt = True
                # Barrier 1: make published files and backups durable while backups remain recoverable.
                _fsync_dir(out_dir)
                if txn_created:
                    # Commit Barrier: durably advance transaction phase to COMMIT before deleting ANY backup!
                    media_to_device._write_host_txn_marker(
                        out_dir,
                        txn_path,
                        phase="COMMIT",
                        apmem_journaled=journaled,
                        has_alt=has_alt,
                        alt_name=alt_path.name if (has_alt and alt_path is not None) else "",
                        alt_sz=alt_old_size_tag,
                        had_new=had_new,
                        dst_name=wav_path.name if wav_path is not None else "",
                        dst_sz=dst_new_size_tag,
                        had_cwx=had_cwx,
                        cwx_name=cwx_path.name,
                        sync_dir_fn=_fsync_dir,
                    )
                committed_media = True
            except Exception:
                if not committed_media:
                    if txn_created and txn_path.exists():
                        try:
                            media_to_device._recover_single_host_txn(
                                out_dir,
                                txn_path,
                                stem,
                                from_live_rollback=True,
                                sync_dir_fn=_fsync_dir,
                            )
                        except OSError:
                            pass
                    else:
                        if pub_cwx:
                            try:
                                cwx_path.unlink(missing_ok=True)
                            except OSError:
                                pass
                        if pub_wav and wav_path is not None:
                            try:
                                wav_path.unlink(missing_ok=True)
                            except OSError:
                                pass
                        try:
                            _fsync_dir(out_dir)
                        except OSError:
                            pass
                        if need_mig_cleanup:
                            try:
                                media_to_device.finalize_apmem_file_migration(
                                    out_dir,
                                    _locked=True,
                                    _dir_synced=True,
                                    _skip_txn_scan=True,
                                    sync_dir_fn=_fsync_dir,
                                )
                            except OSError:
                                pass
                raise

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
                media_to_device.finalize_apmem_file_migration(
                    out_dir,
                    _locked=True,
                    _dir_synced=True,
                    _skip_txn_scan=True,
                    sync_dir_fn=_fsync_dir,
                )
            if txn_created:
                txn_path.unlink(missing_ok=True)
                _fsync_dir(out_dir)
    finally:
        if stage_cwx is not None:
            stage_cwx.unlink(missing_ok=True)
        if stage_wav is not None:
            stage_wav.unlink(missing_ok=True)

    return wav_path, cwx_path


# ---------------------------------------------------------------------------
# Self-test harness (multi-page Ogg + turn-order + C firmware interop check)
# ---------------------------------------------------------------------------

def _build_ogg_page(
    packets_segments: List[Tuple[bytes, bool]],
    serial: int,
    page_seq: int,
    continued: bool = False,
    bos: bool = False,
    eos: bool = False,
    granule: int = 0,
) -> bytes:
    """Build one canonical Ogg page with valid CRC."""
    seg_table = bytearray()
    body = bytearray()
    for chunk, terminates in packets_segments:
        # Each 255-byte lace continues; final lace < 255 terminates.
        off = 0
        while len(chunk) - off >= 255:
            seg_table.append(255)
            body.extend(chunk[off : off + 255])
            off += 255
        rem = chunk[off:]
        if terminates:
            seg_table.append(len(rem))
            body.extend(rem)
        else:
            # Must be exact multiple of 255 to continue onto next page.
            if rem:
                raise ValueError("Non-terminating segment must be multiple of 255 bytes")

    htype = (0x01 if continued else 0) | (0x02 if bos else 0) | (0x04 if eos else 0)
    hdr = struct.pack(
        "<4sBBqIIIB",
        b"OggS",
        0,
        htype,
        granule,
        serial,
        page_seq,
        0,
        len(seg_table),
    ) + bytes(seg_table) + bytes(body)
    crc = ogg_crc32(hdr)
    buf = bytearray(hdr)
    struct.pack_into("<I", buf, 22, crc)
    return bytes(buf)


def _encode_cassini_payload_chunks(obj: Dict[str, Any], chunk_size: int = 60) -> Tuple[List[str], str, int, int]:
    raw = json.dumps(obj, separators=(",", ":"), sort_keys=True).encode("utf-8")
    sha = hashlib.sha256(raw).hexdigest()
    gz = gzip.compress(raw, mtime=0)
    b64 = base64.urlsafe_b64encode(gz).decode("ascii").rstrip("=")
    chunks = [b64[i : i + chunk_size] for i in range(0, len(b64), chunk_size)]
    return chunks, sha, len(raw), len(gz)


def _build_synthetic_cassini_ogg(
    manifest: Dict[str, Any],
    transcript: Dict[str, Any],
    extra_tags: Sequence[Tuple[str, str]] = (),
    manifest_chunk_count_override: Optional[int] = None,
    family: str = "CASSINI_",
) -> bytes:
    tx_chunks, tx_sha, tx_len, tx_gz_len = _encode_cassini_payload_chunks(transcript, chunk_size=48)
    # Patch manifest payloadRef accurately before encoding manifest!
    manifest = json.loads(json.dumps(manifest))
    manifest["transcripts"][0]["payloadRef"] = {
        "prefix": family + "TX_ASR_MAIN_PAYLOAD_",
        "chunkCount": len(tx_chunks),
        "mime": "application/vnd.cassini.transcript-words+json",
        "encoding": "base64url+gzip+utf8json",
        "sha256": tx_sha,
        "rawBytes": tx_len,
        "gzipBytes": tx_gz_len,
    }
    m_chunks, m_sha, m_len, m_gz_len = _encode_cassini_payload_chunks(manifest, chunk_size=50)
    declared_m_cnt = manifest_chunk_count_override if manifest_chunk_count_override is not None else len(m_chunks)

    comments: List[str] = [
        "cassini_format=org.cassini.portable-meeting/1",  # intentionally lowercase to verify case-insensitivity
        "CASSINI_PROFILE=ogg-opus",
        "CASSINI_PAYLOAD_MIME=application/vnd.cassini.portable-meeting+json",
        "CASSINI_PAYLOAD_ENCODING=base64url+gzip+utf8json",
        f"CASSINI_PAYLOAD_CHUNK_COUNT={declared_m_cnt}",
        f"CASSINI_PAYLOAD_SHA256={m_sha}",
        f"CASSINI_PAYLOAD_RAW_BYTES={m_len}",
        f"CASSINI_PAYLOAD_GZIP_BYTES={m_gz_len}",
        f"CASSINI_TRANSCRIPT_IDS={manifest['transcripts'][0]['id']}",
        f"CASSINI_TRANSCRIPT_DEFAULT={manifest['transcripts'][0]['id']}",
        "CASSINI_TX_ASR_MAIN_PAYLOAD_MIME=application/vnd.cassini.transcript-words+json",
        "CASSINI_TX_ASR_MAIN_PAYLOAD_ENCODING=base64url+gzip+utf8json",
        f"CASSINI_TX_ASR_MAIN_PAYLOAD_CHUNK_COUNT={len(tx_chunks)}",
        f"CASSINI_TX_ASR_MAIN_PAYLOAD_SHA256={tx_sha}",
        f"CASSINI_TX_ASR_MAIN_PAYLOAD_RAW_BYTES={tx_len}",
        f"CASSINI_TX_ASR_MAIN_PAYLOAD_GZIP_BYTES={tx_gz_len}",
    ]
    for i, c in enumerate(m_chunks):
        comments.append(f"CASSINI_PAYLOAD_{i:03d}={c}")
    for i, c in enumerate(tx_chunks):
        comments.append(f"CASSINI_TX_ASR_MAIN_PAYLOAD_{i:03d}={c}")
    if family != "CASSINI_":
        comments = [family + c[len("CASSINI_"):] for c in comments]
    for k, v in extra_tags:
        comments.append(f"{k}={v}")

    opus_head = b"OpusHead" + struct.pack("<BBHIhB", 1, 1, 312, 16000, 0, 0)
    vendor = b"cassini-test"
    tags_buf = bytearray(b"OpusTags")
    tags_buf.extend(struct.pack("<I", len(vendor)))
    tags_buf.extend(vendor)
    tags_buf.extend(struct.pack("<I", len(comments)))
    for c in comments:
        cb = c.encode("utf-8")
        tags_buf.extend(struct.pack("<I", len(cb)))
        tags_buf.extend(cb)

    # Split OpusTags across TWO Ogg pages if large enough (255*2 on page 1, rest on page 2).
    split_at = min(len(tags_buf), 255 * 2)
    # Ensure non-terminating slice is multiple of 255.
    split_at = (split_at // 255) * 255

    serial = 0x51525354
    p0 = _build_ogg_page([(opus_head, True)], serial, 0, bos=True, granule=0)
    if split_at > 0 and split_at < len(tags_buf):
        p1 = _build_ogg_page([(bytes(tags_buf[:split_at]), False)], serial, 1, granule=0)
        p2 = _build_ogg_page([(bytes(tags_buf[split_at:]), True)], serial, 2, continued=True, granule=0)
        p3 = _build_ogg_page([(b"\xf8\xff\xfe", True)], serial, 3, eos=True, granule=192312)
        return p0 + p1 + p2 + p3
    p1 = _build_ogg_page([(bytes(tags_buf), True)], serial, 1, granule=0)
    p2 = _build_ogg_page([(b"\xf8\xff\xfe", True)], serial, 2, eos=True, granule=192312)
    return p0 + p1 + p2


def run_self_test() -> int:
    # 1. Overlapping speaker turn test: S0 starts at 1600ms, S1 overlaps earlier at 1200ms!
    # We MUST keep [S0: "alpha", S0: "beta", S1: "overlap"] order, NOT sort by startMs.
    manifest: Dict[str, Any] = {
        "kind": "cassini-portable-meeting",
        "version": 1,
        "profile": "ogg-opus",
        "meeting": {
            "id": "mtg_test01",
            "title": "Design Review \u2014 Q4",
            "createdAtUtc": "2026-09-02T10:00:00Z",
            "durationMs": 4000,
        },
        "audio": {
            "container": "ogg",
            "codec": "opus",
            "sampleRate": 48000,
            "channels": 1,
            "sampleCount": 192000,
            "durationMs": 4000,
        },
        "integrity": {
            "matchPolicy": "exact-opus-audio-v1",
            "opusAudioSha256": "0" * 64,
            "sampleRate": 48000,
            "channels": 1,
            "sampleCount": 192000,
            "durationMs": 4000,
        },
        "speakers": [
            {"id": "spk_0", "label": "Alice"},
            {"id": "spk_1", "label": "Bob"},
        ],
        "transcripts": [{"id": "asr_main", "default": True, "format": "cassini.words.v1", "wordCount": 4, "payloadRef": {}}],
    }
    transcript: Dict[str, Any] = {
        "format": "cassini.words.v1",
        "wordCount": 4,
        "items": [
            {"speaker": "spk_0", "startMs": 100, "endMs": 600, "text": "Hello"},
            {"speaker": "spk_0", "startMs": 1600, "endMs": 2600, "text": "everyone\u2019s"},
            {"speaker": "spk_1", "startMs": 1200, "endMs": 1800, "text": "Wait!", "lowConfidenceSpeaker": True},
            {"speaker": "spk_missing", "startMs": 2700, "endMs": 3200, "text": "Mystery"},
        ],
    }

    # Match the single silence packet in the test container.
    manifest["integrity"]["opusAudioSha256"] = _opus_identity(
        _build_synthetic_cassini_ogg(manifest, transcript), True
    )[0]
    ogg_ok = _build_synthetic_cassini_ogg(
        manifest, transcript, extra_tags=[("CASSINI_PAYLOAD_099", "stale_ignored")]
    )

    with tempfile.TemporaryDirectory(prefix="cassini_selftest_") as td:
        tmp = Path(td)
        ogg_path = tmp / "meeting_demo.cassini.opus"
        ogg_path.write_bytes(ogg_ok)

        # Generate 4 seconds of 440 Hz sine wave PCM for realistic IMA-ADPCM SNR check.
        pcm_in = [
            int(14000.0 * math.sin(2.0 * math.pi * 440.0 * i / SAMPLE_RATE_HZ))
            for i in range(SAMPLE_RATE_HZ * 4)
        ]
        wav_in_path = tmp / "source_16k.wav"
        write_pcm_wav(wav_in_path, pcm_in)

        wav_out, cwx_out = convert_cassini(
            ogg_path, output_dir=tmp / "out", wav_in=wav_in_path
        )
        assert wav_out is not None and wav_out.exists()
        assert cwx_out.exists()

        # Verify stem clamp <= 59 B (<= 63 B with .wav/.cwx) and --mount -> /record-ns/ provisioning
        long_stem = _derive_stem(tmp / ("long_meeting_name_" * 5 + ".cassini.opus"))
        assert len(long_stem.encode("utf-8")) <= 59
        assert len(f"{long_stem}.wav".encode("utf-8")) <= 63
        assert _clamp_utf8_stem("Č" * 35, 59).encode("utf-8") == ("Č" * 29).encode("utf-8")

        # Missing --mount must fail cleanly without creating directory
        missing_mnt = tmp / "missing_sd_mnt"
        assert main([str(ogg_path), "--mount", str(missing_mnt), "--wav-in", str(wav_in_path)]) != 0
        assert not missing_mnt.exists()

        sd_mnt = tmp / "sd_mnt"
        sd_mnt.mkdir()
        rc_mnt = main([str(ogg_path), "--mount", str(sd_mnt), "--wav-in", str(wav_in_path)])
        assert rc_mnt == 0
        assert (sd_mnt / "record-ns" / "meeting_demo.wav").is_file()
        assert (sd_mnt / "record-ns" / "meeting_demo.cwx").is_file()
        assert (sd_mnt / "record-ns" / "README.html").is_file()
        assert (sd_mnt / "cassini" / "README.html").is_file()
        assert not (sd_mnt / "cassini" / "meeting_demo.wav").exists()
        assert not (sd_mnt / "record" / "meeting_demo.wav").exists()

        # Colliding 59-byte stem must fail when overwrite=False without touching existing files
        col_dir = tmp / "col_out"
        stem_pref = "SamePrefix_" * 6  # >59 bytes
        ogg_a = tmp / f"{stem_pref}A.cassini.opus"
        ogg_b = tmp / f"{stem_pref}B.cassini.opus"
        ogg_a.write_bytes(ogg_ok)
        ogg_b.write_bytes(ogg_ok)
        w_a, c_a = convert_cassini(ogg_a, output_dir=col_dir, wav_in=wav_in_path)
        assert w_a is not None
        orig_w_a = w_a.read_bytes()
        orig_c_a = c_a.read_bytes()
        col_rejected = False
        try:
            convert_cassini(ogg_b, output_dir=col_dir, wav_in=wav_in_path, overwrite=False)
        except FileExistsError:
            col_rejected = True
        assert col_rejected
        assert w_a.read_bytes() == orig_w_a and c_a.read_bytes() == orig_c_a

        # Failed decode with overwrite=True must preserve existing WAV+CWX and leave no temp files
        bad_wav = tmp / "bad_zero.wav"
        bad_wav.write_bytes(b"NOT_A_WAV")
        dec_err = False
        try:
            convert_cassini(ogg_b, output_dir=col_dir, wav_in=bad_wav, overwrite=True)
        except ValueError:
            dec_err = True
        assert dec_err
        assert w_a.read_bytes() == orig_w_a and c_a.read_bytes() == orig_c_a
        assert sorted(p.name for p in col_dir.iterdir()) == [c_a.name, w_a.name]

        # Retry after interrupted overwrite succeeds cleanly
        w_retry, c_retry = convert_cassini(ogg_b, output_dir=col_dir, wav_in=wav_in_path, overwrite=True)
        assert w_retry == w_a and c_retry == c_a and w_retry.is_file() and c_retry.is_file()

        # Verify CWX binary structure in Python.
        cwx_data = cwx_out.read_bytes()
        magic, ver, spk_cnt, dur_ms, word_cnt, spk_off, seek_off, seek_cnt, words_off, title_raw = struct.unpack_from(
            "<4sHHIIIIII32s", cwx_data, 0
        )
        assert magic == b"CWX1" and ver == 1
        assert spk_cnt == 3  # Alice, Bob, Unknown
        assert dur_ms == 4000
        assert word_cnt == 4
        assert title_raw.split(b"\x00", 1)[0] == b"Design Review - Q4"
        assert seek_cnt == 5

        # Exercise the new family, mixed comment order, and fallback without
        # ever filling a missing transcript chunk from the other family.
        branded = _build_synthetic_cassini_ogg(manifest, transcript, family="ZIRMETO_")
        current = _opus_comments(branded, True)
        legacy = _opus_comments(ogg_ok, True)
        assert _derive_stem(tmp / "demo.zirmeto.opus") == "demo"
        assert _load_meeting(branded, None, True)[1] == transcript
        for extra, primary in ((current, "CASSINI_"), (legacy, "ZIRMETO_")):
            mixed = _build_synthetic_cassini_ogg(manifest, transcript, extra_tags=extra, family=primary)
            assert "ZIRMETO_FORMAT" in _load_meeting(mixed, None, True)[2]
        for damaged in (
            [(k, v) for k, v in current if k != "ZIRMETO_TX_ASR_MAIN_PAYLOAD_000"],
            current + [("ZIRMETO_AUDIO_OPUS_SHA256", "0" * 64)],
            current + [("zirmeto_format", "bad")],
        ):
            mixed = _build_synthetic_cassini_ogg(manifest, transcript, extra_tags=damaged)
            assert "CASSINI_FORMAT" in _load_meeting(mixed, None, True)[2]

        # Verify duplicate load-bearing tag rejection.
        ogg_dup = _build_synthetic_cassini_ogg(
            manifest, transcript, extra_tags=[("CASSINI_FORMAT", "org.cassini.portable-meeting/1")]
        )
        try:
            parse_cassini_tags(ogg_dup)
            raise AssertionError("Duplicate load-bearing tag was not rejected")
        except ValueError as e:
            assert "Duplicate load-bearing" in str(e)

        # Verify missing manifest chunk (e.g., CHUNK_COUNT higher than available chunks) rejection.
        ogg_missing_chunk = tmp / "missing_chunk.cassini.opus"
        ogg_missing_chunk.write_bytes(
            _build_synthetic_cassini_ogg(manifest, transcript, manifest_chunk_count_override=99)
        )
        try:
            load_cassini_document(ogg_missing_chunk)
            raise AssertionError("Missing manifest chunk was not rejected")
        except ValueError as e:
            assert "Missing chunk" in str(e)

        # Verify SHA-256 mismatch rejection.
        try:
            decode_chunked_json_payload(
                parse_cassini_tags(ogg_ok),
                prefix="CASSINI_PAYLOAD_",
                expected_sha256="0" * 64,
            )
            raise AssertionError("Bad SHA-256 was not rejected")
        except ValueError as e:
            assert "SHA-256 mismatch" in str(e)

        # Compile and run real C interop test against open_fw/src/wav.c & open_fw/src/cwx.c!
        repo_root = Path(__file__).resolve().parent.parent
        c_test_src = tmp / "cwx_wav_interop.c"
        c_test_bin = tmp / "cwx_wav_interop"
        c_test_src.write_text(
            r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw_wav.h"
#include "openfw_cwx.h"

typedef struct {
    FILE *fp;
} file_stream_t;

static int fs_cwx_read(void *user, uint32_t offset, void *dst, uint32_t len, uint32_t *out_read) {
    file_stream_t *fs = (file_stream_t *)user;
    if (fseek(fs->fp, (long)offset, SEEK_SET) != 0) return -1;
    size_t got = fread(dst, 1, len, fs->fp);
    if (out_read) *out_read = (uint32_t)got;
    return 0;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    FILE *fw = fopen(argv[1], "rb");
    FILE *fc = fopen(argv[2], "rb");
    assert(fw && fc);

    uint8_t wav_hdr[256];
    size_t hdr_len = fread(wav_hdr, 1, sizeof(wav_hdr), fw);
    assert(hdr_len >= 60);

    wav_stream_info_t wi;
    assert(wav_parse_stream(wav_hdr, (uint32_t)hdr_len, &wi) == 0);
    assert(wi.format_tag == WAV_FMT_IMA_ADPCM);
    assert(wi.channels == 1);
    assert(wi.sample_rate == 16000);
    assert(wi.block_align == 256);
    assert(wi.samples_per_block == 505);

    /* Decode first 8 blocks (~4040 samples) and measure SNR against 440 Hz reference. */
    uint8_t blk[256];
    int16_t pcm[505];
    double err_e = 0.0, sig_e = 0.0;
    size_t sample_idx = 0;
    for (int b = 0; b < 8; b++) {
        assert(fseek(fw, (long)(wi.data_offset + (uint32_t)(b * 256)), SEEK_SET) == 0);
        size_t got = fread(blk, 1, 256, fw);
        assert(got == 256);
        int n = wav_decode_ima_adpcm_block(blk, 256, 1, pcm, 505);
        assert(n == 505);
        for (int i = 0; i < n; i++, sample_idx++) {
            double ref = 14000.0 * sin(2.0 * 3.14159265358979323846 * 440.0 * (double)sample_idx / 16000.0);
            double diff = (double)pcm[i] - ref;
            sig_e += ref * ref;
            err_e += diff * diff;
        }
    }
    double snr_db = 10.0 * log10(sig_e / (err_e + 1e-9));
    assert(snr_db > 30.0);

    assert(fseek(fc, 0, SEEK_END) == 0);
    long cwx_sz = ftell(fc);
    assert(cwx_sz > 64);

    file_stream_t cfs = { fc };
    cwx_stream_t cs;
    assert(cwx_open(&cs, fs_cwx_read, &cfs, (uint32_t)cwx_sz) == 0);
    assert(cs.speaker_count == 3);
    assert(cs.word_count == 4);
    assert(cs.duration_ms == 4000);
    assert(strcmp(cs.title, "Design Review - Q4") == 0);
    assert(strcmp(cwx_speaker_label(&cs, 0), "Alice") == 0);
    assert(strcmp(cwx_speaker_label(&cs, 1), "Bob") == 0);
    assert(strcmp(cwx_speaker_label(&cs, 2), "Unknown") == 0);

    cwx_word_t words[8];
    int active_idx = -1;
    int nw = cwx_read_window(&cs, 1700, words, 8, &active_idx);
    assert(nw == 4);
    /* Verify EXACT turn order even though Wait! starts before everyone's! */
    assert(strcmp(words[0].text, "Hello") == 0 && (words[0].flags & CWX_FLAG_TURN_START));
    assert(strcmp(words[1].text, "everyone's") == 0 && !(words[1].flags & CWX_FLAG_TURN_START));
    assert(words[1].start_ms == 1600);
    assert(strcmp(words[2].text, "Wait!") == 0 && (words[2].flags & CWX_FLAG_TURN_START) && (words[2].flags & CWX_FLAG_LOW_CONF));
    assert(words[2].start_ms == 1200);
    assert(strcmp(words[3].text, "Mystery") == 0 && words[3].speaker_idx == 2);
    assert(active_idx == 1 || active_idx == 2);

    printf("C_INTEROP_OK snr=%.1fdB words=%d active=%d\n", snr_db, nw, active_idx);
    fclose(fw);
    fclose(fc);
    return 0;
}
'''
        )

        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            raise RuntimeError("No host C compiler found for CWX/WAV interop verification")
        subprocess.run(
            [
                cc,
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{repo_root / 'open_fw' / 'include'}",
                str(c_test_src),
                str(repo_root / "open_fw" / "src" / "wav.c"),
                str(repo_root / "open_fw" / "src" / "cwx.c"),
                "-lm",
                "-o",
                str(c_test_bin),
            ],
            check=True,
        )
        res = subprocess.run(
            [str(c_test_bin), str(wav_out), str(cwx_out)],
            check=True,
            stdout=subprocess.PIPE,
            text=True,
        )
        line = res.stdout.strip()
        assert "C_INTEROP_OK" in line, f"Unexpected C test output: {line}"

        ffmpeg_bin = shutil.which("ffmpeg")
        if ffmpeg_bin:
            mp3_enc = subprocess.run(
                [ffmpeg_bin, "-hide_banner", "-encoders"],
                check=False, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
            )
            if "libmp3lame" in (mp3_enc.stdout or ""):
                rec_ns_dir = sd_mnt / "record-ns"
                wav_prev = rec_ns_dir / "meeting_demo.wav"
                wav_prev_sz = wav_prev.stat().st_size & 0xFFFFFFFF
                # Seed an autoplay .autoplay.state bookmark + focus on meeting_demo.wav before MP3 replacement
                st_img = bytearray(media_to_device._APMEM_FILE_BYTES)
                sec0 = bytearray(512)
                sec0[8] = 0
                media_to_device._apmem_hdr_set_focus(sec0, "meeting_demo.wav")
                media_to_device._apmem_sec_seal(sec0, 0, 1)
                st_img[0:512] = sec0
                wh = media_to_device._apmem_name_hash("meeting_demo.wav")
                wlsec = media_to_device._apmem_slot_lsec(wh)
                wsec = bytearray(512)
                wsec[8] = wlsec
                media_to_device._apmem_slot_set(wsec, wh, wav_prev_sz, 314, 1)
                media_to_device._apmem_sec_seal(wsec, wlsec, 2)
                st_img[wlsec * 1024 : wlsec * 1024 + 512] = wsec
                state_p = rec_ns_dir / ".autoplay.state"
                state_p.write_bytes(bytes(st_img))

                # Verify convert_cassini() rejects undecodable 16 kHz / 48 kbps MP3 payloads (big_values=511)
                # end-to-end before moving/deleting existing WAV, CWX, or .autoplay.state:
                keep_wav_bytes = wav_prev.read_bytes()
                keep_cwx_bytes = (rec_ns_dir / "meeting_demo.cwx").read_bytes()
                keep_state_bytes = state_p.read_bytes()
                orig_cas_enc_mp3 = globals()["encode_mp3_mono_16k_with_ffmpeg"]
                globals()["encode_mp3_mono_16k_with_ffmpeg"] = (
                    lambda *_a, **_kw: (b"\xff\xf3\x68\xc0" + b"\xff" * 212) * 2
                )
                try:
                    cas_rejected_bad = False
                    try:
                        convert_cassini(
                            ogg_path, output_dir=rec_ns_dir, wav_in=wav_in_path, mp3=True, bitrate="48k", overwrite=True
                        )
                    except ValueError as exc:
                        assert "big_values" in str(exc)
                        cas_rejected_bad = True
                    assert cas_rejected_bad
                finally:
                    globals()["encode_mp3_mono_16k_with_ffmpeg"] = orig_cas_enc_mp3
                assert wav_prev.read_bytes() == keep_wav_bytes
                assert (rec_ns_dir / "meeting_demo.cwx").read_bytes() == keep_cwx_bytes
                assert state_p.read_bytes() == keep_state_bytes
                assert not (rec_ns_dir / "meeting_demo.mp3").exists()
                assert not (rec_ns_dir / media_to_device._apmem_txn_name("meeting_demo")).exists()

                # Fault check: barrier failure + source-restoration failure preserves .mp3, .openfw_bak, and journal
                cas_bak_p = rec_ns_dir / media_to_device._apmem_bak_name("meeting_demo.wav")
                orig_cas_fsync = globals()["_fsync_dir"]
                orig_cas_replace = Path.replace
                cas_fail_barrier = [True]
                cas_fail_restore = [True]

                def _cas_fail_fsync(p_d: Path) -> None:
                    if p_d == rec_ns_dir and cas_fail_barrier[0] and cas_bak_p.exists():
                        cas_fail_barrier[0] = False
                        raise OSError("cassini injected barrier failure")
                    orig_cas_fsync(p_d)

                def _cas_fail_rep(self_p: Path, target_p: Path) -> Path:
                    if cas_fail_restore[0] and self_p == cas_bak_p and target_p == wav_prev:
                        raise OSError("cassini injected restore failure")
                    return orig_cas_replace(self_p, target_p)

                globals()["_fsync_dir"] = _cas_fail_fsync
                Path.replace = _cas_fail_rep  # type: ignore[method-assign]
                try:
                    cas_failed = False
                    try:
                        convert_cassini(
                            ogg_path, output_dir=rec_ns_dir, wav_in=wav_in_path, mp3=True, bitrate="48k", overwrite=True
                        )
                    except OSError as exc:
                        assert "cassini injected barrier failure" in str(exc)
                        cas_failed = True
                    assert cas_failed
                    assert cas_bak_p.exists() and (rec_ns_dir / "meeting_demo.mp3").exists()
                finally:
                    Path.replace = orig_cas_replace  # type: ignore[method-assign]
                    globals()["_fsync_dir"] = orig_cas_fsync

                # Next run self-recovers the incomplete rollback and then migrates meeting_demo.wav -> meeting_demo.mp3!
                rc_mp3 = main([str(ogg_path), "--mount", str(sd_mnt), "--wav-in", str(wav_in_path), "--mp3", "--bitrate", "48k", "--overwrite"])
                assert rc_mp3 == 0
                mp3_out_p = rec_ns_dir / "meeting_demo.mp3"
                assert mp3_out_p.is_file()
                assert not wav_prev.exists()
                assert (rec_ns_dir / "meeting_demo.cwx").is_file()

                # Also verify convert_cassini() rejects undecodable 16 kHz / 48 kbps MP3 payloads (big_values=511)
                # end-to-end before moving/deleting existing audio, CWX, or .autoplay.state:
                keep_mp3_bytes = mp3_out_p.read_bytes()
                keep_cwx_bytes = (rec_ns_dir / "meeting_demo.cwx").read_bytes()
                keep_state_bytes = state_p.read_bytes()
                orig_cas_enc_mp3 = globals()["encode_mp3_mono_16k_with_ffmpeg"]
                globals()["encode_mp3_mono_16k_with_ffmpeg"] = (
                    lambda *_a, **_kw: (b"\xff\xf3\x68\xc0" + b"\xff" * 212) * 2
                )
                try:
                    cas_rejected_bad = False
                    try:
                        convert_cassini(
                            ogg_path, output_dir=rec_ns_dir, wav_in=wav_in_path, mp3=True, bitrate="48k", overwrite=True
                        )
                    except ValueError as exc:
                        assert "big_values" in str(exc)
                        cas_rejected_bad = True
                    assert cas_rejected_bad
                finally:
                    globals()["encode_mp3_mono_16k_with_ffmpeg"] = orig_cas_enc_mp3
                assert mp3_out_p.read_bytes() == keep_mp3_bytes
                assert (rec_ns_dir / "meeting_demo.cwx").read_bytes() == keep_cwx_bytes
                assert state_p.read_bytes() == keep_state_bytes
                assert not (rec_ns_dir / media_to_device._apmem_txn_name("meeting_demo")).exists()

                # Verify exact-identity bookmark (314) + focus migrated to meeting_demo.mp3 and WAV slot cleared
                post_img = state_p.read_bytes()
                c0, _ = media_to_device._apmem_pick_copy(post_img[0:1024], 0)
                assert c0 >= 0
                s0 = post_img[512:1024] if c0 == 1 else post_img[0:512]
                assert media_to_device._apmem_hdr_get_focus(s0) == "meeting_demo.mp3"
                assert struct.unpack_from("<H", s0, media_to_device._APMEM_OFF_MIG_JOURNAL)[0] == media_to_device._APMEM_MIG_IDLE
                mh = media_to_device._apmem_name_hash("meeting_demo.mp3")
                mlsec = media_to_device._apmem_slot_lsec(mh)
                cm, _ = media_to_device._apmem_pick_copy(post_img[mlsec * 1024 : (mlsec + 1) * 1024], mlsec)
                assert cm >= 0
                sm = post_img[mlsec * 1024 + (512 if cm == 1 else 0) : mlsec * 1024 + (1024 if cm == 1 else 512)]
                assert media_to_device._apmem_slot_get(sm, mh, mp3_out_p.stat().st_size & 0xFFFFFFFF) == 314
                cw, _ = media_to_device._apmem_pick_copy(post_img[wlsec * 1024 : (wlsec + 1) * 1024], wlsec)
                assert cw >= 0
                sw = post_img[wlsec * 1024 + (512 if cw == 1 else 0) : wlsec * 1024 + (1024 if cw == 1 else 512)]
                assert media_to_device._apmem_slot_get(sw, wh, wav_prev_sz) is None

        print(f"PASSED ({line})")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input", nargs="?", type=Path, help="Input Zirmeto or legacy Cassini meeting (.opus or .ogg)")
    dest_grp = ap.add_mutually_exclusive_group()
    dest_grp.add_argument(
        "-o", "--output-dir",
        type=Path,
        default=None,
        help="Output directory (for device SD exports, use /record-ns/, never /cassini/)",
    )
    dest_grp.add_argument(
        "--mount",
        type=Path,
        default=None,
        help="Mounted OpenFW SD root: provisions SD dirs/README.html and writes into <mount>/record-ns/",
    )
    dest_grp.add_argument(
        "--to-device",
        action="store_true",
        help="Auto-detect mounted OpenFW SD card, provision it, and write into /record-ns/",
    )
    ap.add_argument("--transcript", default=None, help="Transcript ID to export")
    fmt_grp = ap.add_mutually_exclusive_group()
    fmt_grp.add_argument("--pcm", action="store_true", help="Write 16-bit PCM WAV instead of IMA-ADPCM")
    fmt_grp.add_argument("--mp3", action="store_true", help="Write 16 kHz mono MPEG Layer III .mp3 instead of IMA-ADPCM WAV")
    ap.add_argument("--bitrate", default=None, help="MP3 bitrate for --mp3 (default: 48k at 16 kHz mono)")
    ap.add_argument("--wav-in", type=Path, default=None, help="Pre-decoded 16 kHz mono WAV audio source")
    ap.add_argument("--cwx-only", action="store_true", help="Write only .cwx (skip .wav/.mp3)")
    ap.add_argument("--overwrite", action="store_true", help="Overwrite existing .wav/.mp3/.cwx outputs")
    ap.add_argument("--self-test", action="store_true", help="Run built-in verification suite")
    args = ap.parse_args(argv)

    if args.self_test:
        return run_self_test()
    if args.input is None:
        ap.error("input file is required unless --self-test is specified")

    if args.bitrate is not None and not args.mp3:
        ap.error("--bitrate requires --mp3")

    out_dir = args.output_dir
    if args.mount is not None or args.to_device:
        if args.mount is not None:
            if not args.mount.is_dir():
                print(
                    f"ERROR: Mountpoint directory does not exist: {args.mount} "
                    "(use -o/--output-dir to create an offline directory).",
                    file=sys.stderr,
                )
                return 1
            mount_root = args.mount
        else:
            try:
                mount_root = usb_sync.find_recorder_mountpoint(require_record=False)
            except RuntimeError as exc:
                print(f"ERROR: {exc}", file=sys.stderr)
                return 1
        if mount_root is None:
            print("ERROR: No mounted SL6801/OpenFW SD volume found; pass --mount <dir> or -o <dir>.", file=sys.stderr)
            return 1
        sd_provision.provision_sd_dir(mount_root, create_root=False)
        out_dir = mount_root / "record-ns"

    try:
        wav_path, cwx_path = convert_cassini(
            args.input,
            output_dir=out_dir,
            transcript_id=args.transcript,
            pcm=args.pcm,
            mp3=args.mp3,
            bitrate=args.bitrate,
            wav_in=args.wav_in,
            cwx_only=args.cwx_only,
            overwrite=args.overwrite,
        )
    except (ValueError, OSError, RuntimeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    if wav_path is not None:
        print(f"Wrote {wav_path} ({wav_path.stat().st_size} bytes)")
    print(f"Wrote {cwx_path} ({cwx_path.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
