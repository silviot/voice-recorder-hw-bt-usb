#!/usr/bin/env python3
"""
Bluetooth RFCOMM File Sync Client (`+XREC` protocol) for Smartlink SL6801 (`HW_76`).

Primary target: open_fw (`Zirmeto_XX`, native SPP on RFCOMM channel 1, no HFP handshake; docs/XREC_PROTOCOL.md).
Also works with the legacy `fw_mod/bt_filesync.c` stock-firmware patch (`HW_XX`), completing its HFP Service Level
Connection (`SLC_OPEN`) first (--transport auto/hfp). It uses the custom `+XREC:` commands to:
  - Ping the device (`+XREC:PING`)
  - List all recordings in `0:\record` with exact sizes (`+XREC:LS`)
  - Download recordings as bit-exact binary chunks with CRC-16 verification (`+XREC:GET` / `+XREC:GETS` / `+XREC:GETZ`)
  - Skip files that already exist locally with the same filename and byte size (stateless, rsync-style).
  - Upload a CWX1 transcript sidecar next to a recording (`+XREC:PUT,...,REC,<stem>.cwx:` + `+XREC:PUTEND`, open_fw).
  - Upload a compressed MP3 replacement for a transcribed recording (`+XREC:PUT,...,REC,<stem>.mp3:` + `+XREC:PUTEND`,
    open_fw `mp3=1`) and optionally delete the lossless `.wav` once `LS` confirms the committed `.mp3`.

SPDX-License-Identifier: MIT
"""
import argparse
import hashlib
import hmac
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Tuple


DEFAULT_NAME_PREFIX = "HW_"
DEFAULT_NAME_PREFIXES = ("Zirmeto_", "Cassini_", "HW_")
DEFAULT_KEY_FILE = Path.home() / ".config" / "hw76-sync" / "keys.json"
CHUNK_SIZE = 640  # 12 B header + 640 B = 652 B <= 660 B RFCOMM MTU (with bt-rfcomm-turbo; use 480 on stock MTU)
PUT_CHUNK_SIZE = 600  # +XREC:PUT payload (<= 640); header + payload stays one ~650 B write, one chunk in flight
DEFAULT_BURST_SIZE = 3840  # 6 x 640 B frames per +XREC:GETS burst (stock firmware's window; open_fw takes any size)
OPENFW_GETS_WINDOW = 65536
DEFAULT_GETZ_WINDOW = 262144
RECORDING_GETZ_WINDOW = 16384

XREZ_HEADER_BYTES = 20
XREZ_MAX_BLOCK = 1024
XREZ_PART_SAMPLES = 128
XREZ_KIND_RAW = 0
XREZ_KIND_CONST = 1
XREZ_KIND_RICE = 2
XREZ_KIND_END = 3


def load_device_key(key_file: Path, mac: str) -> Optional[bytes]:
    if not key_file.is_file():
        return None
    try:
        data = json.loads(key_file.read_text(encoding="utf-8"))
        hex_key = data.get(mac.upper())
        if isinstance(hex_key, str) and len(hex_key) == 64:
            return bytes.fromhex(hex_key)
    except Exception:
        return None
    return None


def save_device_key(key_file: Path, mac: str, key: bytes) -> None:
    key_file.parent.mkdir(parents=True, exist_ok=True)
    data: Dict[str, str] = {}
    if key_file.is_file():
        try:
            loaded = json.loads(key_file.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                data = loaded
        except Exception:
            pass
    data[mac.upper()] = key.hex()
    payload = (json.dumps(data, indent=2) + "\n").encode("utf-8")
    tmp_file = key_file.with_suffix(key_file.suffix + ".tmp")
    fd = os.open(tmp_file, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        os.fchmod(fd, 0o600)
        mv = memoryview(payload)
        written = 0
        while written < len(mv):
            n = os.write(fd, mv[written:])
            if n <= 0:
                raise OSError(f"Short write ({n} bytes) while writing {tmp_file}")
            written += n
        os.fsync(fd)
    finally:
        os.close(fd)
    os.replace(tmp_file, key_file)


def crc16_ccitt_false(data: bytes, init: int = 0xFFFF) -> int:
    crc = init
    for b in data:
        t = ((crc >> 8) ^ b) & 0xFF
        t ^= t >> 4
        crc = ((crc << 8) ^ t ^ (t << 5) ^ (t << 12)) & 0xFFFF
    return crc


class _ZBitReader:
    """MSB-first bitstream reader matching open_fw/src/xrec_z.c."""

    __slots__ = ("buf", "length", "pos", "acc", "bits")

    def __init__(self, buf: bytes):
        self.buf = buf
        self.length = len(buf)
        self.pos = 0
        self.acc = 0
        self.bits = 0

    def read_bits(self, n: int) -> int:
        if n == 0:
            return 0
        while self.bits < n:
            if self.pos >= self.length:
                raise RuntimeError("Truncated XREZ Rice bitstream")
            self.acc = (self.acc << 8) | self.buf[self.pos]
            self.pos += 1
            self.bits += 8
        self.bits -= n
        val = (self.acc >> self.bits) & ((1 << n) - 1)
        self.acc &= (1 << self.bits) - 1
        return val

    def finish(self) -> None:
        if self.pos != self.length:
            raise RuntimeError("Trailing bytes after XREZ Rice payload")
        if self.bits > 0 and (self.acc & ((1 << self.bits) - 1)) != 0:
            raise RuntimeError("Non-zero XREZ padding bits")


def xrec_z_decode(wire: bytes, raw_len: int, kind_hdr: int, param: int) -> bytes:
    """Decode one lossless XREZ v1 payload matching open_fw/src/xrec_z.c bit-for-bit."""
    if param != 0 or raw_len < 0 or raw_len > XREZ_MAX_BLOCK:
        raise RuntimeError(f"Bad XREZ parameters raw={raw_len} wire={len(wire)} param={param}")

    kind = kind_hdr & 0x07
    if kind == XREZ_KIND_END:
        if kind_hdr != XREZ_KIND_END or raw_len != 0 or len(wire) != 0:
            raise RuntimeError("Malformed XREZ END frame")
        return b""
    if kind == XREZ_KIND_RAW:
        if kind_hdr != XREZ_KIND_RAW or raw_len == 0 or len(wire) != raw_len:
            raise RuntimeError("Malformed XREZ RAW frame")
        return bytes(wire)
    if kind == XREZ_KIND_CONST:
        if kind_hdr != XREZ_KIND_CONST or raw_len < 2 or (raw_len & 1) != 0 or len(wire) != 2:
            raise RuntimeError("Malformed XREZ CONST frame")
        return bytes(wire) * (raw_len // 2)
    if kind != XREZ_KIND_RICE:
        raise RuntimeError(f"Unsupported XREZ block kind {kind}")

    if (kind_hdr & 0x90) != 0 or len(wire) == 0 or len(wire) >= raw_len or raw_len < 4:
        raise RuntimeError(f"Malformed XREZ RICE header kind=0x{kind_hdr:02x} wire={len(wire)} raw={raw_len}")

    n_ch = ((kind_hdr >> 3) & 1) + 1
    order = (kind_hdr >> 5) & 3
    frame_bytes = 2 * n_ch
    if raw_len % frame_bytes != 0:
        raise RuntimeError(f"Unaligned XREZ RICE raw_len={raw_len} ch={n_ch}")
    n_frames = raw_len // frame_bytes
    if n_frames <= order:
        raise RuntimeError(f"Too few frames ({n_frames}) for XREZ order {order}")

    out = bytearray(raw_len)
    br = _ZBitReader(wire)
    for c in range(n_ch):
        s1 = 0
        s2 = 0
        s3 = 0
        i = 0
        while i < order:
            w = br.read_bits(16)
            s = w - 0x10000 if (w & 0x8000) else w
            off = (i * n_ch + c) * 2
            out[off] = w & 0xFF
            out[off + 1] = (w >> 8) & 0xFF
            s3, s2, s1 = s2, s1, s
            i += 1
        while i < n_frames:
            k = br.read_bits(4)
            p_len = min(XREZ_PART_SAMPLES, n_frames - i)
            for _ in range(p_len):
                if k == 15:
                    zz = br.read_bits(16)
                else:
                    q = 0
                    while q < 15 and br.read_bits(1) == 1:
                        q += 1
                    if q == 15:
                        if br.read_bits(1) != 0:
                            raise RuntimeError("Malformed XREZ Rice escape terminator")
                        zz = br.read_bits(16)
                    else:
                        rem = br.read_bits(k) if k > 0 else 0
                        zz = (q << k) | rem
                ures = (zz >> 1) ^ (0xFFFF if (zz & 1) else 0)
                if order == 1:
                    pred = s1
                elif order == 2:
                    pred = 2 * s1 - s2
                elif order == 3:
                    pred = 3 * s1 - 3 * s2 + s3
                else:
                    pred = 0
                u = (pred + ures) & 0xFFFF
                s = u - 0x10000 if (u & 0x8000) else u
                off = (i * n_ch + c) * 2
                out[off] = u & 0xFF
                out[off + 1] = (u >> 8) & 0xFF
                s3, s2, s1 = s2, s1, s
                i += 1
    br.finish()
    return bytes(out)


def find_remote_file(files: List[Tuple[str, int]], name: str) -> Optional[Tuple[str, int]]:
    """Case-insensitive lookup in 0:\\record (exFAT), returning the device's (on_card_name, size)."""
    want = name.lower()
    for fn, sz in files:
        if fn.lower() == want:
            return fn, sz
    return None


def discover_hw_mac(explicit_mac: Optional[str] = None) -> Optional[str]:
    if explicit_mac:
        return explicit_mac
    try:
        out = subprocess.check_output(["bluetoothctl", "devices"], text=True)
        for line in out.splitlines():
            m = re.search(r"Device ([0-9A-F:]{17}) (.*)", line)
            if m and m.group(2).strip().startswith(DEFAULT_NAME_PREFIXES):
                return m.group(1)
    except Exception:
        pass
    return None


NATIVE_SPP_PROBE_S = 1.5  # OpenFW (native SPP) sends nothing after RFCOMM open; the stock HFP unit sends AT+BRSF at once


# STAT pace_ms of a stereo recording (no transfers until it stops) and the wait of ERR,LATER
LATER_PACE_MS = 30000


class DeviceRefused(RuntimeError):
    """+XREC:ERR,BUSY (the file being recorded) or +XREC:ERR,LATER,<ms> (stereo recording): skip the file for now."""

    def __init__(self, msg: str, reply: str):
        super().__init__(msg)
        self.reply = reply


_MP3_HALFRATE_KBPS = (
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
_MP3_BASE_HZ = (44100, 48000, 32000)


def _mp3_hdr_info(b: bytes, off: int) -> Optional[Tuple[int, int, int, int, int]]:
    """Parse 4-byte MPEG audio header at b[off:off+4] -> (ver_key, layer, hz, ch, frame_bytes) or None."""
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
    hz = (_MP3_BASE_HZ[sr_idx] >> (1 - is_mpeg1)) >> (1 - is_not_25)
    layer = 4 - layer_bits
    kbps = 2 * _MP3_HALFRATE_KBPS[is_mpeg1][layer_bits - 1][br_idx]
    spf = 384 if layer == 1 else (576 if (not is_mpeg1 and layer == 3) else 1152)
    fb = (spf * kbps * 125) // hz
    if layer == 1:
        fb &= ~3
    pad = (4 if layer == 1 else 1) if (h2 & 0x02) else 0
    total = fb + pad
    ch = 1 if (h3 & 0xC0) == 0xC0 else 2
    crc = 2 if (h1 & 0x01) == 0 else 0
    side = (17 if ch == 1 else 32) if is_mpeg1 else (9 if ch == 1 else 17)
    min_hdr = 4 + crc + (side if layer == 3 else 4)
    if total < max(24, min_hdr) or total > 2040:
        return None
    ver_key = ((h1 & 0xFE) << 8) | (h2 & 0x0C) | (1 if ch == 1 else 2)
    return ver_key, layer, hz, ch, total


def validate_mp3_bytes(data: bytes, label: str = "MP3") -> None:
    """Verify complete MPEG frame-chain integrity across 100% of an MP3 payload before uploading/deleting WAV."""
    if len(data) < 24:
        raise ValueError(f"{label} is too small to be a playable MP3 ({len(data)} bytes)")
    if len(data) >= 0xFFFFFFFF:
        raise ValueError(f"{label} exceeds 4 GiB exFAT/MP3 limit ({len(data)} bytes)")
    if data[:4] in (b"RIFF", b"CWX1", b"OggS", b"fLaC"):
        raise ValueError(f"{label} is not an MP3 stream (detected {data[:4]!r} header)")

    pos = 0
    for _ in range(32):
        if pos + 10 > len(data) or data[pos : pos + 3] != b"ID3":
            break
        ver, rev, flags = data[pos + 3], data[pos + 4], data[pos + 5]
        s0, s1, s2, s3 = data[pos + 6], data[pos + 7], data[pos + 8], data[pos + 9]
        if ver < 2 or ver > 4 or rev == 0xFF or ((s0 | s1 | s2 | s3) & 0x80):
            raise ValueError(f"{label} has a malformed ID3v2 header at offset {pos}")
        if (ver == 2 and (flags & 0x3F)) or (ver == 3 and (flags & 0x1F)) or (ver == 4 and (flags & 0x0F)):
            raise ValueError(f"{label} has invalid ID3v2 flags at offset {pos}")
        tsz = (s0 << 21) | (s1 << 14) | (s2 << 7) | s3
        has_footer = ver == 4 and bool(flags & 0x10)
        tag_total = 10 + tsz + (10 if has_footer else 0)
        if pos + tag_total + 24 > len(data):
            raise ValueError(f"{label} has truncated ID3v2 tag at offset {pos}")
        if has_footer:
            ft = pos + 10 + tsz
            if data[ft : ft + 3] != b"3DI" or data[ft + 3 : ft + 10] != data[pos + 3 : pos + 10]:
                raise ValueError(f"{label} has invalid ID3v2.4 3DI footer")
        pos += tag_total
    if pos + 3 <= len(data) and data[pos : pos + 3] == b"ID3":
        raise ValueError(f"{label} exceeds 32 chained ID3v2 tags")

    def _validate_ape_tag(cur_end: int) -> Optional[int]:
        if cur_end - pos < 56 or data[cur_end - 32 : cur_end - 24] != b"APETAGEX":
            return None
        ape_ver, ape_sz, item_cnt, ape_flags = struct.unpack_from("<IIII", data, cur_end - 24)
        if ape_ver not in (1000, 2000) or ape_sz < 32 or ape_sz > 16 * 1024 * 1024:
            return None
        if (ape_flags & 0x20000000) != 0 or (ape_flags & 0x1FFFFFF8) != 0:
            return None
        if data[cur_end - 8 : cur_end] != b"\x00" * 8:
            return None
        body_bytes = ape_sz - 32
        if item_cnt > 4096 or item_cnt > body_bytes // 10 or (item_cnt == 0 and body_bytes != 0):
            return None
        has_hdr = ape_ver == 2000 and bool(ape_flags & 0x80000000)
        ape_tot = ape_sz + (32 if has_hdr else 0)
        if cur_end - pos < ape_tot + 24:
            return None
        if has_hdr:
            hoff = cur_end - ape_tot
            if data[hoff : hoff + 8] != b"APETAGEX" or data[hoff + 24 : hoff + 32] != b"\x00" * 8:
                return None
            h_ver, h_sz, h_cnt, h_flags = struct.unpack_from("<IIII", data, hoff + 8)
            if h_ver != ape_ver or h_sz != ape_sz or h_cnt != item_cnt:
                return None
            if (h_flags & 0xA0000000) != 0xA0000000 or (h_flags & 0x1FFFFFF8) != 0:
                return None
        items_end = cur_end - 32
        ipos = cur_end - ape_sz
        for _ in range(item_cnt):
            if items_end - ipos < 10:
                return None
            val_len, iflags = struct.unpack_from("<II", data, ipos)
            if (iflags & 0xFFFFFFF8) != 0:
                return None
            nul = data.find(b"\x00", ipos + 8, min(items_end, ipos + 8 + 256))
            if nul < 0 or nul == ipos + 8:
                return None
            if any(c < 0x20 or c > 0x7E for c in data[ipos + 8 : nul]):
                return None
            after_key = nul + 1
            if after_key + val_len > items_end:
                return None
            ipos = after_key + val_len
        return ape_tot if ipos == items_end else None

    end = len(data)
    prev_id3v1 = False
    for _ in range(8):
        if prev_id3v1 and end - pos >= 251 and data[end - 227 : end - 223] == b"TAG+":
            end -= 227
            prev_id3v1 = False
            continue
        prev_id3v1 = False
        if end - pos >= 152 and data[end - 128 : end - 125] == b"TAG":
            end -= 128
            prev_id3v1 = True
            continue
        ape_tot = _validate_ape_tag(end)
        if ape_tot is not None:
            end -= ape_tot
            continue
        if end - pos >= 39 and data[end - 9 : end] == b"LYRICS200" and data[end - 15 : end - 9].isdigit():
            lsz = int(data[end - 15 : end - 9].decode("ascii"))
            if lsz >= 11 and end - pos >= lsz + 15 + 24 and data[end - 15 - lsz : end - 4 - lsz] == b"LYRICSBEGIN":
                end -= lsz + 15
                continue
        break

    scan_lim = min(end, pos + 16384)
    found: Optional[Tuple[int, int, int, int, int, int]] = None
    for off in range(pos, max(pos, scan_lim - 3)):
        hi = _mp3_hdr_info(data, off)
        if hi is None:
            continue
        vkey, layer, hz, ch, flen = hi
        if off + flen > end:
            continue
        nxt = off + flen
        if nxt + 4 > end:
            if off == pos and (end - nxt) < 4 and all(b == 0 for b in data[nxt:end]):
                end = nxt
                found = (off, vkey, layer, hz, ch, flen)
                break
        else:
            hi2 = _mp3_hdr_info(data, nxt)
            if hi2 is not None and hi2[0] == vkey:
                found = (off, vkey, layer, hz, ch, flen)
                break
            if off == pos and (end - nxt) <= 512 and all(b == 0 for b in data[nxt:end]):
                end = nxt
                found = (off, vkey, layer, hz, ch, flen)
                break

    if found is None:
        raise ValueError(f"{label} contains no valid MPEG audio frame sync")

    f_off, vkey, layer, _hz, ch, f0_len = found
    if f_off > pos and (f_off - pos > 4096 or not all(b == 0 for b in data[pos:f_off])):
        raise ValueError(f"{label} has unverified leading bytes before first MPEG frame")

    _SCF_PART = (
        (6, 5, 5, 5, 6, 5, 5, 5, 6, 5, 7, 3, 11, 10, 0, 0, 7, 7, 7, 0, 6, 6, 6, 3, 8, 8, 5, 0),
        (8, 9, 6, 12, 6, 9, 9, 9, 6, 9, 12, 6, 15, 18, 0, 0, 6, 15, 12, 0, 6, 12, 9, 6, 6, 18, 9, 0),
        (9, 9, 6, 12, 9, 9, 9, 9, 9, 9, 12, 6, 18, 18, 0, 0, 12, 12, 12, 0, 12, 9, 9, 6, 15, 12, 9, 0),
    )
    _SCFC_DEC = (0, 1, 2, 3, 12, 5, 6, 7, 9, 10, 11, 13, 14, 15, 18, 19)
    _SCF_MOD = (5, 5, 4, 4, 5, 5, 4, 1, 4, 3, 1, 1, 5, 6, 6, 1, 4, 4, 4, 1, 4, 3, 1, 1)
    _L12_BA_TAB = (
        0, 17, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
        0, 17, 18, 3, 19, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 16,
        0, 17, 18, 3, 19, 4, 5, 16,
        0, 17, 18, 16,
        0, 17, 18, 19, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
        0, 17, 18, 3, 19, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
        0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
    )

    _L3_SFB_LONG = (
        (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32, 38, 46, 52, 60, 68, 58, 54, 0),
        (12, 12, 12, 12, 12, 12, 16, 20, 24, 28, 32, 40, 48, 56, 64, 76, 90, 2, 2, 2, 2, 2, 0),
        (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32, 38, 46, 52, 60, 68, 58, 54, 0),
        (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 18, 22, 26, 32, 38, 46, 54, 62, 70, 76, 36, 0),
        (6, 6, 6, 6, 6, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32, 38, 46, 52, 60, 68, 58, 54, 0),
        (4, 4, 4, 4, 4, 4, 6, 6, 8, 8, 10, 12, 16, 20, 24, 28, 34, 42, 50, 54, 76, 158, 0),
        (4, 4, 4, 4, 4, 4, 6, 6, 6, 8, 10, 12, 16, 18, 22, 28, 34, 40, 46, 54, 54, 192, 0),
        (4, 4, 4, 4, 4, 4, 6, 6, 8, 10, 12, 16, 20, 24, 30, 38, 46, 56, 68, 84, 102, 26, 0),
    )
    _L3_SFB_SHORT = (
        (4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
        (8,8,8,8,8,8,8,8,8,12,12,12,16,16,16,20,20,20,24,24,24,28,28,28,36,36,36,2,2,2,2,2,2,2,2,2,26,26,26,0),
        (4,4,4,4,4,4,4,4,4,6,6,6,6,6,6,8,8,8,10,10,10,14,14,14,18,18,18,26,26,26,32,32,32,42,42,42,18,18,18,0),
        (4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,32,32,32,44,44,44,12,12,12,0),
        (4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
        (4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,22,22,22,30,30,30,56,56,56,0),
        (4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,6,6,6,10,10,10,12,12,12,14,14,14,16,16,16,20,20,20,26,26,26,66,66,66,0),
        (4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,12,12,12,16,16,16,20,20,20,26,26,26,34,34,34,42,42,42,12,12,12,0),
    )
    _L3_SFB_MIXED = (
        (6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
        (12,12,12,12,12,12,12,12,12,16,16,16,20,20,20,24,24,24,28,28,28,36,36,36,2,2,2,2,2,2,2,2,2,26,26,26,0),
        (6,6,6,6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,14,14,14,18,18,18,26,26,26,32,32,32,42,42,42,18,18,18,0),
        (6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,32,32,32,44,44,44,12,12,12,0),
        (6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0),
        (4,4,4,4,4,4,6,6,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,22,22,22,30,30,30,56,56,56,0),
        (4,4,4,4,4,4,6,6,4,4,4,6,6,6,6,6,6,10,10,10,12,12,12,14,14,14,16,16,16,20,20,20,26,26,26,66,66,66,0),
        (4,4,4,4,4,4,6,6,4,4,4,6,6,6,8,8,8,12,12,12,16,16,16,20,20,20,26,26,26,34,34,34,42,42,42,12,12,12,0),
    )
    _L3_HUFF_TABS = (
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
    _L3_TAB32 = (130,162,193,209,44,28,76,140,9,9,9,9,9,9,9,9,190,254,222,238,126,94,157,157,109,61,173,205)
    _L3_TAB33 = (252,236,220,204,188,172,156,140,124,108,92,76,60,44,28,12)
    _L3_TABINDEX = (
        0,32,64,98,0,132,180,218,292,364,426,538,648,746,0,1126,
        1460,1460,1460,1460,1460,1460,1460,1460,1842,1842,1842,1842,1842,1842,1842,1842,
    )
    _L3_LINBITS = (0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,4,6,8,10,13,4,5,6,7,8,9,11,13)

    def _l3_validate_granule_huff(
        mbuf: bytes,
        gr_bit_start: int,
        p23: int,
        part2_bits: int,
        big_v: int,
        sfb_row: Tuple[int, ...],
        tabsel: Tuple[int, int, int],
        regcnt: Tuple[int, int, int],
        c1_tab: int,
        frame_off: int,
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
            cb_base = _L3_TABINDEX[tnum]
            linb = _L3_LINBITS[tnum]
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
                            raise ValueError(f"{label} truncated Layer-III Huffman pair at offset {frame_off}")
                        w = 5
                        leaf = _L3_HUFF_TABS[cb_base + peek(bpos, w)]
                        while leaf < 0:
                            if bpos + w >= gr_limit:
                                raise ValueError(f"{label} truncated Layer-III Huffman tree walk at offset {frame_off}")
                            bpos += w
                            w = leaf & 7
                            leaf = _L3_HUFF_TABS[cb_base + peek(bpos, w) - (leaf >> 3)]
                        hlen = leaf >> 8
                        if hlen <= 0 or bpos + hlen > gr_limit:
                            raise ValueError(f"{label} truncated Layer-III Huffman codeword at offset {frame_off}")
                        bpos += hlen
                        l0 = leaf & 0x0F
                        l1 = (leaf >> 4) & 0x0F
                        need = (linb + 1 if l0 == 15 else (1 if l0 else 0)) + (linb + 1 if l1 == 15 else (1 if l1 else 0))
                        if bpos + need > gr_limit:
                            raise ValueError(f"{label} truncated Layer-III Huffman linbits/sign at offset {frame_off}")
                        bpos += need
                bv_left -= np
                if bv_left <= 0:
                    break
                scnt -= 1
                if scnt < 0:
                    break
        if bv_left > 0:
            raise ValueError(f"{label} incomplete Layer-III big_values at offset {frame_off}")

        cb_c1 = _L3_TAB33 if c1_tab else _L3_TAB32
        line = big_v * 2
        while line < 576 and bpos < gr_limit:
            p4 = peek(bpos, 4)
            leaf = cb_c1[p4]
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
                    raise ValueError(f"{label} truncated Layer-III count1 codeword at offset {frame_off}")
                break
            if bpos + hlen + s01 + s23 > gr_limit:
                raise ValueError(f"{label} truncated Layer-III count1 sign bits at offset {frame_off}")
            bpos += hlen + s01 + s23
            line += 4

    def _l3_side_info(frame_off: int, frame_len: int):
        h1, h2, h3 = data[frame_off + 1], data[frame_off + 2], data[frame_off + 3]
        is_m1 = bool(h1 & 0x08)
        crc_b = 2 if (h1 & 0x01) == 0 else 0
        side_b = (17 if ch == 1 else 32) if is_m1 else (9 if ch == 1 else 17)
        ovh = 4 + crc_b + side_b
        if frame_len < ovh or (frame_len - ovh) > 1600:
            raise ValueError(f"{label} has invalid Layer-III frame payload size at offset {frame_off}")
        sb = data[frame_off + 4 + crc_b : frame_off + ovh]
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
        gr_list = []
        for igr in range(ngr):
            for c_idx in range(ch):
                p23 = gb(12)
                big_v = gb(9)
                if big_v > 288:
                    raise ValueError(f"{label} has invalid big_values ({big_v}) at offset {frame_off}")
                gb(8)
                scfc = gb(4 if is_m1 else 9)
                n_long_sfb = 22
                n_short_sfb = 0
                sfb_row = _L3_SFB_LONG[sr_idx]
                scfsi_cur = scfsi_ch[c_idx] if (is_m1 and igr == 1) else 0
                if gb(1):
                    btype = gb(2)
                    if btype == 0:
                        raise ValueError(f"{label} has reserved block_type=0 at offset {frame_off}")
                    mixed = gb(1)
                    rc0, rc1, rc2 = 7, 255, 255
                    if btype == 2:
                        scfsi_cur = 0
                        scfsi_ch[c_idx] = 0
                        if not mixed:
                            rc0 = 8
                            sfb_row = _L3_SFB_SHORT[sr_idx]
                            n_long_sfb, n_short_sfb = 0, 39
                        else:
                            sfb_row = _L3_SFB_MIXED[sr_idx]
                            n_long_sfb, n_short_sfb = (8 if is_m1 else 6), 30
                    t0, t1, t2 = gb(5), gb(5), 0
                    gb(9)
                else:
                    t0, t1, t2 = gb(5), gb(5), gb(5)
                    rc0, rc1, rc2 = gb(4), gb(3), 255
                if t0 in (4, 14) or t1 in (4, 14) or t2 in (4, 14):
                    raise ValueError(f"{label} uses reserved Huffman table at offset {frame_off}")
                if is_m1:
                    gb(1)
                gb(1)
                c1_tab = gb(1)

                part_row = _SCF_PART[(1 if n_short_sfb else 0) + (1 if not n_long_sfb else 0)]
                if is_m1:
                    pdec = _SCFC_DEC[scfc & 15]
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
                            scf_sz[mi] = (sfc // modprod) % _SCF_MOD[k + mi]
                            modprod *= _SCF_MOD[k + mi]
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
                    raise ValueError(f"{label} granule scalefactor/Huffman bits exceed part_23_length at offset {frame_off}")
                p23_sum += p23
                gr_list.append((p23, part2_bits, big_v, sfb_row, (t0, t1, t2), (rc0, rc1, rc2), c1_tab))
        return mdb, p23_sum, frame_len - ovh, ovh, gr_list

    def _l12_validate_frame(frame_off: int, frame_len: int) -> None:
        h1, h2, h3 = data[frame_off + 1], data[frame_off + 2], data[frame_off + 3]
        crc_b = 2 if (h1 & 0x01) == 0 else 0
        if frame_len < 4 + crc_b + 4:
            raise ValueError(f"{label} has undersized Layer-{layer} frame at offset {frame_off}")
        mode = (h3 >> 6) & 3
        stereo_bands = 0 if mode == 3 else ((((h3 >> 4) & 3) << 2) + 4 if mode == 1 else 32)
        is_m1 = bool(h1 & 0x08)
        if layer == 1:
            alloc = ((76, 4, 32),)
            nbands = 32
        elif not is_m1:
            alloc = ((60, 4, 4), (44, 3, 7), (44, 2, 19))
            nbands = 30
        else:
            sr_idx = (h2 >> 2) & 3
            br_idx = (h2 >> 4) & 0x0F
            kbps = (2 * _MP3_HALFRATE_KBPS[1][((h1 >> 1) & 3) - 1][br_idx]) >> (1 if mode != 3 else 0)
            if kbps < 56:
                alloc = ((44, 4, 2), (44, 3, 10))
                nbands = 12 if sr_idx == 2 else 8
            else:
                alloc = ((0, 4, 3), (16, 4, 8), (32, 3, 12), (40, 2, 7))
                nbands = 30 if (kbps >= 96 and sr_idx != 1) else 27
        stereo_bands = min(stereo_bands, nbands)
        fb = data[frame_off + 4 + crc_b : frame_off + frame_len]
        limit_bits = len(fb) * 8
        bpos = 0

        def gb(nb: int) -> int:
            nonlocal bpos
            if bpos + nb > limit_bits:
                raise ValueError(f"{label} Layer-{layer} header/scale info overruns frame at offset {frame_off}")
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
            ba = _L12_BA_TAB[tab_off + gb(ba_bits)]
            if layer == 1 and ba == 16:
                raise ValueError(f"{label} Layer-I frame uses forbidden 0xF bitalloc at offset {frame_off}")
            bitalloc[2 * band] = ba
            if band < stereo_bands:
                ba = _L12_BA_TAB[tab_off + gb(ba_bits)]
                if layer == 1 and ba == 16:
                    raise ValueError(f"{label} Layer-I frame uses forbidden 0xF bitalloc at offset {frame_off}")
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
            raise ValueError(f"{label} Layer-{layer} subband samples overrun frame at offset {frame_off}")

    audio_start = f_off
    has_decl_frames = False
    decl_frames = 0
    has_decl_bytes = False
    decl_bytes = 0
    lame_delay = 0
    lame_pad = 0
    have_lame_gap = False
    if layer == 3:
        _l3_side_info(f_off, f0_len)
        is_mpeg1 = bool(data[f_off + 1] & 0x08)
        crc = 2 if (data[f_off + 1] & 0x01) == 0 else 0
        side = (17 if ch == 1 else 32) if is_mpeg1 else (9 if ch == 1 else 17)
        xoff = f_off + 4 + crc + side
        voff = f_off + 4 + crc + 32
        if xoff + 8 <= f_off + f0_len and data[xoff : xoff + 4] in (b"Xing", b"Info"):
            xflags = struct.unpack_from(">I", data, xoff + 4)[0]
            xp = xoff + 8
            if xflags & 1:
                if xp + 4 > f_off + f0_len:
                    raise ValueError(f"{label} has truncated Xing frame count field")
                has_decl_frames = True
                decl_frames = struct.unpack_from(">I", data, xp)[0]
                xp += 4
            if xflags & 2:
                if xp + 4 > f_off + f0_len:
                    raise ValueError(f"{label} has truncated Xing byte count field")
                has_decl_bytes = True
                decl_bytes = struct.unpack_from(">I", data, xp)[0]
                xp += 4
            if (xflags & 4) and xp + 100 <= f_off + f0_len:
                xp += 100
            if (xflags & 8) and xp + 4 <= f_off + f0_len:
                xp += 4
            if xp + 24 <= f_off + f0_len and data[xp : xp + 4] in (b"LAME", b"Lavc", b"Lavf", b"GOGO"):
                d0, d1, d2 = data[xp + 21], data[xp + 22], data[xp + 23]
                d_enc = (d0 << 4) | (d1 >> 4)
                p_enc = ((d1 & 0x0F) << 8) | d2
                if d_enc <= 2880 and p_enc <= 5760:
                    lame_delay = d_enc
                    lame_pad = p_enc
                    have_lame_gap = True
            audio_start = min(end, f_off + f0_len)
        elif voff + 26 <= f_off + f0_len and data[voff : voff + 4] == b"VBRI" and struct.unpack_from(">H", data, voff + 4)[0] == 1:
            vbri_delay = struct.unpack_from(">H", data, voff + 6)[0]
            has_decl_bytes = True
            decl_bytes = struct.unpack_from(">I", data, voff + 10)[0]
            has_decl_frames = True
            decl_frames = struct.unpack_from(">I", data, voff + 14)[0]
            if 0 < vbri_delay <= 2880:
                lame_delay = vbri_delay
                lame_pad = 0
                have_lame_gap = True
            audio_start = min(end, f_off + f0_len)
        if has_decl_bytes and decl_bytes > 0:
            phys_span = end - f_off
            if decl_bytes <= f0_len or decl_bytes > phys_span or (phys_span - decl_bytes) > 4096 or (
                decl_bytes < phys_span and not all(b == 0 for b in data[f_off + decl_bytes : end])
            ):
                raise ValueError(f"{label} byte length ({phys_span}) mismatches Xing/VBRI count ({decl_bytes})")

    cur = audio_start
    walked = 0
    reserv_bytes = b""
    max_reserv = 511 if bool(data[f_off + 1] & 0x08) else 255
    while cur < end:
        rem = end - cur
        if rem < 4:
            if not all(b == 0 for b in data[cur:end]):
                raise ValueError(f"{label} has truncated trailing bytes at offset {cur}")
            break
        if data[cur : cur + 4] == b"\x00\x00\x00\x00":
            if rem > 4096 or not all(b == 0 for b in data[cur:end]):
                raise ValueError(f"{label} has zeroed/corrupt mid-stream bytes at offset {cur}")
            break
        hi = _mp3_hdr_info(data, cur)
        if hi is None or hi[0] != vkey or cur + hi[4] > end:
            raise ValueError(f"{label} has corrupt or mismatched MPEG frame at offset {cur}")
        if layer == 3:
            mdb, p23_sum, fmain, ovh, gr_list = _l3_side_info(cur, hi[4])
            avail_reserv = len(reserv_bytes)
            if mdb > avail_reserv:
                raise ValueError(f"{label} has bit-reservoir underflow (need {mdb} B, have {avail_reserv} B) at offset {cur}")
            tot_main = mdb + fmain
            if p23_sum > tot_main * 8:
                raise ValueError(f"{label} granule part_23_length ({p23_sum} bits) exceeds payload ({tot_main * 8} bits) at offset {cur}")
            mbuf = (reserv_bytes[avail_reserv - mdb :] if mdb else b"") + data[cur + ovh : cur + hi[4]]
            gr_bit = 0
            for p23, part2_b, big_v, sfb_row, tabsel, regcnt, c1_tab in gr_list:
                _l3_validate_granule_huff(mbuf, gr_bit, p23, part2_b, big_v, sfb_row, tabsel, regcnt, c1_tab, cur)
                gr_bit += p23
            used_b = (p23_sum + 7) // 8
            keep_b = min(max_reserv, tot_main - used_b)
            reserv_bytes = mbuf[tot_main - keep_b : tot_main] if keep_b > 0 else b""
        else:
            _l12_validate_frame(cur, hi[4])
        cur += hi[4]
        walked += 1

    if walked == 0:
        raise ValueError(f"{label} contains zero playable audio frames")
    if (has_decl_frames and (decl_frames == 0 or walked != decl_frames)) or (decl_frames > 0 and walked != decl_frames):
        raise ValueError(f"{label} frame count ({walked}) does not match Xing/VBRI header ({decl_frames})")
    spf_val = 384 if layer == 1 else (576 if (not bool(data[f_off + 1] & 0x08) and layer == 3) else 1152)
    samples64 = walked * spf_val
    if have_lame_gap and layer == 3 and has_decl_frames:
        lead = lame_delay + 529
        tail = (lame_pad - 529) if lame_pad > 529 else 0
        if lead <= 0xFFFF and tail <= 0xFFFF and samples64 > lead + tail:
            samples64 -= lead + tail
    if samples64 <= 0 or samples64 > 0xFFFF0000:
        raise ValueError(f"{label} total samples ({samples64}) outside firmware MP3_MAX_TOTAL_SAMPLES (0xFFFF0000)")


class XRecRFCOMMClient:
    def __init__(
        self,
        mac: str,
        channel: int = 1,
        timeout: float = 8.0,
        transport: str = "auto",
        allow_getz: bool = True,
    ):
        self.mac = mac
        self.channel = channel
        self.timeout = timeout
        self.transport = transport  # "auto" | "native" (OpenFW SPP, no HFP) | "hfp" (stock HW_76 + bt_filesync)
        self.allow_getz = allow_getz
        self.getz_supported = False
        self.mp3_supported = False
        self.is_openfw = False
        self._pong_seen = False
        self._next_req_id = 1
        self.sock: Optional[socket.socket] = None
        self.rx_buf = bytearray()

    def connect_and_handshake(self) -> None:
        self.sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_STREAM, socket.BTPROTO_RFCOMM)
        self.sock.settimeout(self.timeout)
        print(f"Connecting RFCOMM {self.mac} ch {self.channel}...")
        self.sock.connect((self.mac, self.channel))
        first = b""
        if self.transport == "native":
            print("Native SPP (OpenFW): no HFP handshake.")
            return
        if self.transport == "auto":
            # OpenFW (the BT=1 Bluedroid SPP server; earlier the legacy bt_spp.c) speaks +XREC directly on channel 1 and stays
            # silent until a command arrives; the stock firmware's HFP unit starts the SLC with AT+BRSF immediately.
            self.sock.settimeout(NATIVE_SPP_PROBE_S)
            try:
                first = self.sock.recv(256)
            except (TimeoutError, socket.timeout):
                first = b""
            finally:
                self.sock.settimeout(self.timeout)
            if not first:
                print("Native SPP (OpenFW): device silent after connect, skipping the HFP handshake.")
                return
            if not first.lstrip().startswith(b"AT"):
                # Not HFP either: keep the bytes for the +XREC reader.
                self.rx_buf.extend(first)
                print("Native SPP (OpenFW): no AT command after connect, skipping the HFP handshake.")
                return

        def send_ag(lines: List[str]) -> None:
            assert self.sock is not None
            for line in lines:
                self.sock.sendall(f"\r\n{line}\r\n".encode("ascii"))
                time.sleep(0.05)

        # Complete HFP Service Level Connection until SLC_OPEN (after AT+CMER)
        buf = first.decode("ascii", errors="replace")
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if "\r" in buf:
                chunk = ""
            else:
                chunk = self.sock.recv(256).decode("ascii", errors="replace")
                if not chunk:
                    raise ConnectionError("RFCOMM closed during HFP handshake")
            buf += chunk
            while "\r" in buf:
                line, buf = buf.split("\r", 1)
                line = line.strip()
                if not line:
                    continue
                if line.startswith("AT+BRSF="):
                    send_ag(["+BRSF: 1007", "OK"])
                elif line.startswith("AT+BAC="):
                    send_ag(["OK"])
                elif line == "AT+CIND=?":
                    send_ag([
                        '+CIND: ("service",(0,1)),("call",(0,1)),("callsetup",(0,3)),("callheld",(0,2)),("signal",(0,5)),("roam",(0,1)),("battchg",(0,5))',
                        "OK",
                    ])
                elif line == "AT+CIND?":
                    send_ag(["+CIND: 1,0,0,0,5,0,5", "OK"])
                elif line.startswith("AT+CMER="):
                    send_ag(["OK"])
                    print("HFP SLC_OPEN established!")
                    time.sleep(0.15)
                    return
                else:
                    send_ag(["OK"])
        raise TimeoutError("Timed out completing HFP SLC_OPEN handshake")

    def close(self) -> None:
        if self.sock:
            try:
                self.sock.close()
            finally:
                self.sock = None

    def _recv_into_buf(self) -> None:
        assert self.sock is not None
        data = self.sock.recv(1024)
        if not data:
            raise ConnectionError("RFCOMM peer disconnected")
        self.rx_buf.extend(data)

    def _read_line(self) -> str:
        while True:
            nl = self.rx_buf.find(b"\n")
            if nl != -1:
                line = bytes(self.rx_buf[: nl + 1]).decode("ascii", errors="replace").strip()
                del self.rx_buf[: nl + 1]
                if line:
                    return line
                continue
            self._recv_into_buf()

    def _send_cmd(self, cmd: str) -> None:
        assert self.sock is not None
        self.sock.sendall((cmd + "\r").encode("ascii"))

    def ping(self) -> str:
        self._send_cmd("+XREC:PING")
        line = self._read_line()
        if line.startswith("+XREC:PONG"):
            parts = line.split(",")
            self._pong_seen = True
            self.is_openfw = len(parts) > 1 and parts[1].startswith("openfw")
            self.getz_supported = self.allow_getz and ("getz=1" in parts)
            self.mp3_supported = "mp3=1" in parts
        return line

    def pair(self, pin: str, key: bytes) -> None:
        if len(pin) != 6 or not pin.isdigit():
            raise ValueError("PIN must be exactly 6 digits")
        if len(key) != 32:
            raise ValueError("Key must be 32 bytes")
        self._send_cmd(f"+XREC:PAIR,{pin},{key.hex()}")
        resp = self._read_line()
        if resp != "+XREC:OK,PAIR":
            raise RuntimeError(f"Pairing failed: {resp}")

    def authenticate(self, key: bytes) -> None:
        self._send_cmd("+XREC:CHAL")
        line = self._read_line()
        if not line.startswith("+XREC:CHAL,"):
            raise RuntimeError(f"Challenge failed: {line}")
        nonce = bytes.fromhex(line[len("+XREC:CHAL,") :].strip())
        mac_hex = hmac.new(key, nonce, hashlib.sha256).hexdigest()
        self._send_cmd(f"+XREC:AUTH,{mac_hex}")
        resp = self._read_line()
        if resp != "+XREC:OK,AUTH":
            raise RuntimeError(f"Authentication failed: {resp}")

    def list_files(self) -> List[Tuple[str, int]]:
        self._send_cmd("+XREC:LS")
        files: List[Tuple[str, int]] = []
        while True:
            line = self._read_line()
            if line == "+XREC:END":
                break
            if line.startswith("+XREC:ERR,"):
                raise RuntimeError(f"Device error listing files: {line}")
            if line.startswith("+XREC:F,"):
                parts = line.split(",", 2)
                if len(parts) == 3:
                    files.append((parts[2], int(parts[1])))
        return files

    def list_files_with_time(self) -> List[Tuple[str, int, str]]:
        """List recordings with ISO-8601 local timestamps (+XREC:LS,T), falling back to +XREC:LS on older firmware."""
        self._send_cmd("+XREC:LS,T")
        files: List[Tuple[str, int, str]] = []
        while True:
            line = self._read_line()
            if line == "+XREC:END":
                break
            if line == "+XREC:ERR,ARGS":
                return [(name, sz, "-") for name, sz in self.list_files()]
            if line.startswith("+XREC:ERR,"):
                raise RuntimeError(f"Device error listing files: {line}")
            if line.startswith("+XREC:FT,"):
                parts = line.split(",", 3)
                if len(parts) == 4:
                    files.append((parts[3], int(parts[1]), parts[2]))
        return files

    def delete_file(self, filename: str) -> None:
        self._send_cmd(f"+XREC:DEL,{filename}")
        line = self._read_line()
        if line != "+XREC:OK,DEL":
            raise RuntimeError(f"Failed to delete {filename}: {line}")

    def read_rtc(self) -> str:
        self._send_cmd("+XREC:RTC")
        line = self._read_line()
        if not line.startswith("+XREC:RTC,"):
            raise RuntimeError(f"Failed to read RTC: {line}")
        return line[len("+XREC:RTC,") :]

    def set_rtc(self, dt: datetime) -> bool:
        """Sets the clock. False: the device records and did not change it (+XREC:OK,RTC,LATER; set it again after
        the recording, docs/XREC_PROTOCOL.md 5.5)."""
        cmd = f"+XREC:RTC,{dt.year},{dt.month},{dt.day},{dt.hour},{dt.minute},{dt.second},{dt.weekday()}"
        self._send_cmd(cmd)
        line = self._read_line()
        if line == "+XREC:OK,RTC,LATER":
            return False
        if line != "+XREC:OK,RTC":
            raise RuntimeError(f"Failed to set RTC: {line}")
        return True

    def rec_start(self, filename: Optional[str] = None) -> str:
        cmd = f"+XREC:RECSTART,{filename}" if filename else "+XREC:RECSTART"
        self._send_cmd(cmd)
        line = self._read_line()
        if not line.startswith("+XREC:OK,RECSTART,"):
            raise RuntimeError(f"Failed to start recording: {line}")
        return line[len("+XREC:OK,RECSTART,") :]

    def rec_stop(self) -> None:
        self._send_cmd("+XREC:RECSTOP")
        line = self._read_line()
        if line != "+XREC:OK,RECSTOP":
            raise RuntimeError(f"Failed to stop recording: {line}")

    def reboot(self) -> None:
        self._send_cmd("+XREC:REBOOT")
        try:
            line = self._read_line()
            if line != "+XREC:OK,REBOOT":
                raise RuntimeError(f"Failed to reboot: {line}")
        except (TimeoutError, ConnectionError, OSError):
            # Device may reset the PMU/BT link immediately before the ACK flushes.
            pass

    def ota_upload_and_flash(self, update_up_path: Path, chunk_size: int = 440) -> None:
        """Upload 0:\\update.up over Bluetooth (+XREC:PUT) and trigger zero-button OTA (+XREC:OTA)."""
        data = update_up_path.read_bytes()
        total = len(data)
        t0 = time.monotonic()
        offset = 0
        assert self.sock is not None

        while offset < total:
            chunk = data[offset : offset + chunk_size]
            crc = crc16_ccitt_false(chunk)
            header = f"+XREC:PUT,{offset},{len(chunk)},{crc},OTA:".encode("ascii")
            for attempt in range(3):
                try:
                    self.sock.sendall(header + chunk)
                    resp = self._read_line()
                    if resp == f"+XREC:OK,PUT,{offset},{len(chunk)}":
                        break
                    err_msg = resp
                except TimeoutError as exc:
                    err_msg = str(exc)
                    self.rx_buf.clear()
                if attempt == 2:
                    raise RuntimeError(f"OTA PUT failed at offset {offset}: {err_msg}")
                print(f"\n  Retry {attempt + 1} at offset {offset}: {err_msg}")
            offset += len(chunk)
            elapsed = max(time.monotonic() - t0, 0.001)
            rate = (offset / 1024.0) / elapsed
            pct = offset * 100.0 / total
            print(
                f"\r  OTA upload: {offset:,}/{total:,} B ({pct:5.1f}%) @ {rate:5.1f} KB/s",
                end="",
                flush=True,
            )
        print("\nUpload complete! Triggering bootloader SD-OTA (+XREC:OTA)...")
        self._send_cmd("+XREC:OTA")
        resp = self._read_line()
        if resp != "+XREC:OK,OTA":
            raise RuntimeError(f"OTA trigger failed: {resp}")
        print("Device acknowledged +XREC:OTA — rebooting to flash 0:\\update.up and auto-boot new firmware!")

    _PUT_OK_RE = re.compile(r"\+XREC:OK,PUT,(\d+),(\d+)")

    def _read_put_reply(self, offset: int) -> str:
        """Next reply line for the PUT chunk at `offset` (or for PUTEND when offset is the total). A late
        +XREC:OK,PUT for an earlier chunk (its first reply arrived after we timed out and resent it; the device
        answers the identical resend again) is dropped, so the client never falls one reply behind."""
        while True:
            line = self._read_line()
            m = self._PUT_OK_RE.fullmatch(line)
            if m and int(m.group(1)) < offset:
                continue
            return line

    def _resync_after_refused_header(self) -> None:
        """After a refused PUT header. Current firmware discards the payload of a refused header whose length it
        parsed; older firmware fed it to the line parser, which may answer with extra ERR,LINE (or other) lines.
        A bare CR ends any partial line; then drain every reply up to our own PONG."""
        assert self.sock is not None
        self.sock.sendall(b"\r+XREC:PING\r")
        try:
            for _ in range(64):
                if self._read_line().startswith("+XREC:PONG"):
                    return
        except (TimeoutError, socket.timeout):
            self.rx_buf.clear()

    # PUT chunk errors worth a resend of the same chunk; every other error is final
    _PUT_RETRY_ERRS = ("+XREC:ERR,CRC",)
    _PUT_HEADER_ERRS = ("+XREC:ERR,ARG", "+XREC:ERR,UNSUP", "+XREC:ERR,NAME")

    def put_file(self, target: str, data: bytes, chunk_size: int = PUT_CHUNK_SIZE) -> int:
        """Staged upload: stop-and-wait +XREC:PUT chunks (one in flight: the device RX ring is 2 KiB) then
        +XREC:PUTEND, which commits atomically. target is "REC,<stem>.cwx" (sidecar next to /record/<stem>.wav) or
        "CAS,<name>" (/cassini/<name>). Returns the committed size."""
        assert self.sock is not None
        if not data:
            raise ValueError("nothing to upload (empty file)")
        if not 1 <= chunk_size <= PUT_CHUNK_SIZE:
            raise ValueError(f"PUT chunk size must be 1..{PUT_CHUNK_SIZE}")
        total = len(data)
        offset = 0
        while offset < total:
            chunk = data[offset : offset + chunk_size]
            header = f"+XREC:PUT,{offset},{len(chunk)},{crc16_ccitt_false(chunk)},{target}:".encode("ascii")
            want = f"+XREC:OK,PUT,{offset},{len(chunk)}"
            err_msg = ""
            for attempt in range(3):
                try:
                    self.sock.sendall(header + chunk)
                    resp = self._read_put_reply(offset)
                    if resp == want:
                        break
                    err_msg = resp
                    if resp in self._PUT_HEADER_ERRS:
                        self._resync_after_refused_header()
                        if offset == 0 and resp != "+XREC:ERR,NAME" and target.startswith("REC,"):
                            raise RuntimeError(f"recorder firmware too old for REC upload ({resp})")
                        if offset == 0 and resp == "+XREC:ERR,NAME" and target.startswith("REC,") and target.lower().endswith(".mp3") and self._pong_seen and not self.mp3_supported:
                            raise RuntimeError(f"recorder firmware does not advertise mp3=1 ({resp})")
                        raise RuntimeError(f"PUT {target} refused: {resp}")
                    if resp == "+XREC:ERR,NOENT" and target.startswith("REC,"):
                        raise RuntimeError(f"PUT {target} refused: no matching recording in 0:\\record")
                    if resp not in self._PUT_RETRY_ERRS:
                        # SDIO / NOSD / LOCKED / OFF ...: the device dropped the staged upload, a resend cannot help
                        raise RuntimeError(f"PUT {target} failed at offset {offset}: {resp}")
                except (TimeoutError, socket.timeout) as exc:
                    # keep rx_buf: a partial late reply completes later and is then matched or dropped as stale
                    err_msg = f"timeout ({exc})" if str(exc) else "timeout"
                if attempt == 2:
                    raise RuntimeError(f"PUT {target} failed at offset {offset}: {err_msg}")
                # resending the same chunk (same offset/len/crc/name) is acknowledged without a second write
                print(f"\n  Retry {attempt + 1} at offset {offset}: {err_msg}")
            offset += len(chunk)
            print(f"\r  PUT {target}: {offset:,}/{total:,} B", end="", flush=True)
        print()
        want_end = f"+XREC:OK,PUTEND,{total}"
        resp = ""
        for attempt in range(3):
            self._send_cmd("+XREC:PUTEND")
            try:
                resp = self._read_put_reply(total)
            except (TimeoutError, socket.timeout):
                resp = "timeout"
                continue   # PUTEND is idempotent on current firmware: a repeat answers the same OK
            if resp == want_end:
                return total
            if resp == "+XREC:ERR,NOPUT" and attempt > 0 and target.startswith("REC,"):
                # older firmware after a lost PUTEND reply: the commit happened iff LS shows the name with this size
                name = target[len("REC,") :]
                if any(n.lower() == name.lower() and sz == total for n, sz in self.list_files()):
                    return total
            if resp == "+XREC:ERR,FMT":
                raise RuntimeError(f"PUTEND failed for {target}: invalid or unsupported MP3 stream ({resp})")
            break
        raise RuntimeError(f"PUTEND failed for {target}: {resp}")

    def upload_cwx(self, cwx_path: Path, remote_name: str, chunk_size: int = PUT_CHUNK_SIZE) -> int:
        """Upload a CWX1 transcript sidecar as /record/<remote_name> (must end in .cwx) via the REC target."""
        data = cwx_path.read_bytes()
        if data[:4] != b"CWX1":
            raise ValueError(f"{cwx_path} is not a CWX1 file")
        if not re.fullmatch(r"[\x20-\x7e]{1,26}\.[cC][wW][xX]", remote_name) or remote_name.startswith(".") or \
                any(ch in remote_name for ch in '/\\:*?"<>|'):
            raise ValueError(f"invalid sidecar name {remote_name!r} (printable ASCII, <= 30 chars, ends in .cwx)")
        return self.put_file(f"REC,{remote_name}", data, chunk_size)

    def _readback_remote_bytes(self, remote_name: str, total_size: int) -> bytes:
        """Read back an entire /record/<remote_name> file into memory to verify SHA-256 content parity."""
        out = bytearray()
        while len(out) < total_size:
            rem = total_size - len(out)
            win = min(OPENFW_GETS_WINDOW, rem)
            if self.getz_supported:
                part, _eof = self.get_burst_z(remote_name, len(out), win)
            else:
                part = self.get_burst(remote_name, len(out), win)
            if not part:
                break
            out.extend(part)
        return bytes(out)

    def upload_rec_mp3(
        self,
        mp3_path: Path,
        remote_name: str,
        *,
        delete_wav: bool = False,
        source_wav_name: Optional[str] = None,
        chunk_size: int = PUT_CHUNK_SIZE,
    ) -> Tuple[int, Optional[str]]:
        """Upload a playable MP3 replacement as /record/<remote_name> via REC,<stem>.mp3, and optionally delete
        the lossless <stem>.wav ONLY after full local + device stream validation, LS confirmation, and SHA-256 readback."""
        if self._pong_seen and not self.mp3_supported:
            raise RuntimeError(
                "Recorder firmware does not advertise mp3=1 in +XREC:PONG; update open_fw before uploading MP3 files."
            )
        stem_part = remote_name[:-4] if len(remote_name) > 4 else ""
        if (
            not re.fullmatch(r"[\x20-\x7e]{1,26}\.[mM][pP]3", remote_name)
            or remote_name.startswith(".")
            or stem_part.endswith((".", " "))
            or any(ch in remote_name for ch in '/\\:*?"<>|')
        ):
            raise ValueError(f"invalid MP3 name {remote_name!r} (printable ASCII, <= 30 chars, ends in .mp3)")
        data = mp3_path.read_bytes()
        validate_mp3_bytes(data, str(mp3_path))

        committed = self.put_file(f"REC,{remote_name}", data, chunk_size)
        deleted_wav: Optional[str] = None
        if delete_wav:
            after_files = self.list_files()
            mp3_hit = find_remote_file(after_files, remote_name)
            if mp3_hit is None or mp3_hit[1] != len(data):
                raise RuntimeError(
                    f"Refusing to delete lossless WAV: {remote_name} not confirmed in LS with size {len(data)}"
                )
            readback = self._readback_remote_bytes(mp3_hit[0], len(data))
            if len(readback) != len(data) or hashlib.sha256(readback).digest() != hashlib.sha256(data).digest():
                raise RuntimeError(
                    f"Refusing to delete lossless WAV: {remote_name} readback SHA-256 mismatch on device"
                )
            want_wav = source_wav_name or (Path(remote_name).stem + ".wav")
            if not want_wav.lower().endswith(".wav"):
                want_wav = Path(want_wav).stem + ".wav"
            wav_hit = find_remote_file(after_files, want_wav)
            if wav_hit is not None and wav_hit[0].lower().endswith(".wav"):
                self.delete_file(wav_hit[0])
                deleted_wav = wav_hit[0]
        return committed, deleted_wav

    def get_stat(self) -> Dict[str, int]:
        self._send_cmd("+XREC:STAT")
        line = self._read_line()
        if not line.startswith("+XREC:STAT,"):
            raise RuntimeError(f"Failed to query status: {line}")
        parts = [int(x) for x in line[len("+XREC:STAT,") :].split(",")]
        # fields 9 / 10 (open_fw with sync while recording, docs/XREC_PROTOCOL.md): the active REC_NNNN number (0 = not
        # recording) and the shortest interval between GETS window starts (0 = none; the device paces itself, no pause
        # after a window); older firmware sends 8 fields: keys left out
        keys = ("battery_pct", "voltage_mv", "charge_status", "vbus", "media_status", "rec_sec", "free_mb", "total_mb",
                "rec_idx", "pace_ms", "rec_bytes")
        return dict(zip(keys, parts))

    def pace(self, rate_bps: int = 0, budget_us: int = 0) -> Dict[str, str]:
        """+XREC:DBG,PACE[,<bytes/s>[,<budget us>]] (bench images only, after AUTH): read / set the firmware's GETS cap
        while recording (design M3 runs at 24 / 48 / 64 / 96 KB/s) and its pacing counters; "_line" = raw reply."""
        cmd = "+XREC:DBG,PACE"
        if rate_bps > 0:
            cmd += f",{int(rate_bps)}"
            if budget_us > 0:
                cmd += f",{int(budget_us)}"
        self._send_cmd(cmd)
        line = self._read_line()
        if not line.startswith("+XREC:DBG,PACE,"):
            raise RuntimeError(f"DBG,PACE failed: {line} (bench image with sync-while-recording pacing only)")
        kv = dict(t.split("=", 1) for t in line.split(",") if "=" in t)
        kv["_line"] = line
        return kv

    def dbg(self, rec: Optional[int] = None) -> Dict[str, str]:
        """+XREC:DBG (bench images only, after AUTH): the recorder's measurement counters as a dict, "_line" = the raw
        reply. rec=None: the running (else the last) recording plus CPU / GETS totals; rec=i: the i-th latest
        finished recording. Field list: open_fw/include/openfw_bench_meas.h."""
        self._send_cmd("+XREC:DBG" if rec is None else f"+XREC:DBG,REC,{int(rec)}")
        line = self._read_line()
        if not line.startswith("+XREC:DBG,"):
            raise RuntimeError(f"DBG failed: {line} (bench image only: make -C open_fw BT=1 BENCH=1)")
        kv = dict(t.split("=", 1) for t in line.split(",") if "=" in t)
        kv["_line"] = line
        return kv

    def bench_load(
        self,
        seconds: float,
        load_file: Optional[str] = None,
        load_size: int = 0,
        burst_size: int = DEFAULT_BURST_SIZE,
        chunk_size: int = CHUNK_SIZE,
        kbps: float = 0.0,
        dbg_every: float = 5.0,
        rec: bool = False,
        log=print,
        storm_every: float = 0.0,
        pace_bps: int = 0,
    ) -> Dict[str, float]:
        """Measurement session (docs/BT_HW_RESULTS.md, "Sync during recording"): hold this link for `seconds`,
        optionally RECSTART first / RECSTOP last, pull GETS bursts of load_file in a loop (from 0 again at its end;
        kbps > 0 caps the average rate in KiB/s, 0 = as fast as the link goes) and log a +XREC:DBG line every
        dbg_every s (0 = only at the end). storm_every > 0: every storm_every s also STAT, LS and a DEL of a name that
        does not exist (ERR,DEL: the directory scan without deleting anything; while recording, firmware with sync
        while recording answers ERR,LATER without touching the card), design M3. pace_bps > 0 first sets the
        firmware's own GETS cap while recording (+XREC:DBG,PACE), and the pacing counters are logged at the end.
        Returns the bytes / seconds / KiB/s actually moved."""
        if pace_bps > 0:
            log(f"{0.0:8.1f} {self.pace(pace_bps)['_line']}")
        t0 = time.monotonic()
        nstorm = t0 + storm_every if storm_every > 0 else float("inf")
        storms = 0
        if rec:
            log(f"{0.0:8.1f} RECSTART {self.rec_start()}")
        nxt = t0 + dbg_every if dbg_every > 0 else float("inf")
        off = moved = errors = 0
        while True:
            now = time.monotonic()
            if now - t0 >= seconds:
                break
            if now >= nxt:
                log(f"{now - t0:8.1f} {self.dbg()['_line']}")
                nxt += dbg_every
                continue
            if now >= nstorm:
                self.get_stat()
                self.list_files()
                try:
                    self.delete_file("STORM_NO_SUCH_FILE.WAV")
                except RuntimeError:
                    pass
                storms += 1
                nstorm += storm_every
                continue
            if not load_file or load_size <= 0:
                time.sleep(min(0.05, max(0.0, nxt - now)))
                continue
            if kbps > 0 and moved > kbps * 1024.0 * (now - t0):
                time.sleep(0.005)
                continue
            req = min(burst_size, load_size - off)
            try:
                if self.getz_supported and burst_size > chunk_size:
                    data, _ = self.get_burst_z(load_file, off, req)
                else:
                    data = self.get_burst(load_file, off, req, chunk_size)
            except (RuntimeError, TimeoutError, OSError) as exc:
                errors += 1
                log(f"{now - t0:8.1f} {'GETZ' if self.getz_supported else 'GETS'} error at {off}: {exc}")
                if self.getz_supported:
                    self.stop_getz()
                else:
                    self.rx_buf.clear()
                time.sleep(0.2)
                continue
            moved += len(data)
            off += len(data)
            if not data or off >= load_size:
                off = 0
        el = time.monotonic() - t0
        if rec:
            self.rec_stop()
            log(f"{el:8.1f} RECSTOP")
            log(f"{el:8.1f} {self.dbg(0)['_line']}")
        else:
            log(f"{el:8.1f} {self.dbg()['_line']}")
        if pace_bps > 0:
            log(f"{el:8.1f} {self.pace()['_line']}")
        res = {"bytes": float(moved), "seconds": el, "kib_s": moved / 1024.0 / max(el, 1e-6), "errors": float(errors),
               "storms": float(storms)}
        log(f"{el:8.1f} LOAD bytes={moved} kib_s={res['kib_s']:.1f} errors={errors} storms={storms}")
        return res

    def _read_xrec_frame(self, expected_offset: int, filename: str) -> bytes:
        # Wait for either 12-byte binary header "XREC" or text error "+XREC:ERR," (even if split across recv chunks)
        while True:
            while self.rx_buf and self.rx_buf[0] in (0x0D, 0x0A):
                del self.rx_buf[0]
            if self.rx_buf.startswith(b"+"):
                line = self._read_line()
                if line == "+XREC:ERR,BUSY" or line.startswith("+XREC:ERR,LATER"):
                    raise DeviceRefused(f"Device refused {filename}@{expected_offset}: {line}", line)
                if line.startswith("+XREC:"):
                    raise RuntimeError(f"Device error reading {filename}@{expected_offset}: {line}")
                continue
            if len(self.rx_buf) >= 4:
                break
            self._recv_into_buf()

        # Sync to "XREC" header (ignoring any stray HFP CR/LF)
        while True:
            idx = self.rx_buf.find(b"XREC")
            if idx != -1:
                if idx > 0:
                    del self.rx_buf[:idx]
                break
            self._recv_into_buf()

        while len(self.rx_buf) < 12:
            self._recv_into_buf()

        magic, rx_off, rx_len, rx_crc = struct.unpack_from("<4sIHH", self.rx_buf, 0)
        if magic != b"XREC":
            raise RuntimeError(f"Bad chunk magic: {magic!r}")

        while len(self.rx_buf) < 12 + rx_len:
            self._recv_into_buf()

        payload = bytes(self.rx_buf[12 : 12 + rx_len])
        del self.rx_buf[: 12 + rx_len]

        if rx_off != expected_offset:
            raise RuntimeError(f"Offset mismatch: expected {expected_offset}, got {rx_off}")
        calc_crc = crc16_ccitt_false(payload)
        if calc_crc != rx_crc:
            raise RuntimeError(f"CRC-16 mismatch at offset {expected_offset}: expected 0x{rx_crc:04X}, calc 0x{calc_crc:04X}")
        return payload

    def get_chunk(self, filename: str, offset: int, length: int = CHUNK_SIZE) -> bytes:
        self._send_cmd(f"+XREC:GET,{offset},{length},{filename}")
        return self._read_xrec_frame(offset, filename)

    def get_burst(self, filename: str, offset: int, total_len: int, chunk_size: int = CHUNK_SIZE) -> bytes:
        """One +XREC:GETS burst. total_len must not run past the file's LS size. The device may lower the frame size
        to its RFCOMM MTU - 12, so a short FIRST frame is not EOF; but every frame of a burst except the last has
        the same size, so a frame shorter than the first one ends the burst (EOF inside the burst: the device sends
        no N=0 frame after it). The burst also ends when total_len bytes arrived, on an empty frame (read at/after
        EOF), or on a timeout after at least one frame (a short first frame that was EOF)."""
        self._send_cmd(f"+XREC:GETS,{offset},{total_len},{chunk_size},{filename}")
        out = bytearray()
        cur = offset
        first_len = 0
        while len(out) < total_len:
            try:
                frame = self._read_xrec_frame(cur, filename)
            except (TimeoutError, socket.timeout):
                if not out:
                    raise
                self.rx_buf.clear()   # the device is done; drop any partial bytes
                break
            if not frame:
                break  # N=0: at/after EOF (the file is shorter than its LS size)
            out.extend(frame)
            cur += len(frame)
            if not first_len:
                first_len = len(frame)
            elif len(frame) < first_len:
                break  # EOF inside the burst
        return bytes(out)

    def _alloc_req_id(self) -> int:
        rid = self._next_req_id
        self._next_req_id = 1 if rid >= 0xFFFF else rid + 1
        return rid

    def _effective_burst_size(
        self,
        burst_size: Optional[int],
        *,
        use_getz: bool,
        recording_paced: bool,
    ) -> int:
        if burst_size is not None:
            return burst_size
        if use_getz:
            return RECORDING_GETZ_WINDOW if recording_paced else DEFAULT_GETZ_WINDOW
        if self.is_openfw:
            return RECORDING_GETZ_WINDOW if recording_paced else OPENFW_GETS_WINDOW
        return DEFAULT_BURST_SIZE

    def stop_getz(self, req_id: int = 0) -> None:
        """Cancel an active GETZ stream and resync past in-flight binary XREZ frames to +XREC:PONG."""
        assert self.sock is not None
        self.sock.sendall(f"\r+XREC:GETZ,STOP,{req_id}\r+XREC:PING\r".encode("ascii"))
        sock_gettimeout = getattr(self.sock, "gettimeout", None)
        old_timeout = sock_gettimeout() if callable(sock_gettimeout) else None
        self.sock.settimeout(min(self.timeout, 2.0))
        drained = 0
        max_drain = 512 * 1024
        try:
            while drained < max_drain:
                pong_idx = self.rx_buf.find(b"+XREC:PONG")
                if pong_idx != -1:
                    nl_idx = self.rx_buf.find(b"\n", pong_idx)
                    if nl_idx != -1:
                        del self.rx_buf[: nl_idx + 1]
                        return
                elif len(self.rx_buf) > 4096:
                    drop = len(self.rx_buf) - 32
                    del self.rx_buf[:drop]
                before = len(self.rx_buf)
                self._recv_into_buf()
                drained += len(self.rx_buf) - before
            self.rx_buf.clear()
        except (TimeoutError, socket.timeout):
            self.rx_buf.clear()
        finally:
            self.sock.settimeout(old_timeout if old_timeout is not None else self.timeout)

    def _read_xrez_frame(self, req_id: int, expected_offset: int, filename: str) -> Tuple[bytes, int, bool]:
        while True:
            while self.rx_buf and self.rx_buf[0] in (0x0D, 0x0A):
                del self.rx_buf[0]
            if self.rx_buf.startswith(b"+"):
                line = self._read_line()
                if line == "+XREC:ERR,BUSY" or line.startswith("+XREC:ERR,LATER"):
                    raise DeviceRefused(f"Device refused {filename}@{expected_offset}: {line}", line)
                if line.startswith("+XREC:"):
                    raise RuntimeError(f"Device error reading {filename}@{expected_offset}: {line}")
                continue
            if len(self.rx_buf) >= 4:
                break
            self._recv_into_buf()

        head = bytes(self.rx_buf[:4])
        if head == b"XREC":
            raise RuntimeError("Unexpected uncompressed XREC frame during GETZ")
        if head != b"XREZ":
            raise RuntimeError(f"Bad XREZ chunk magic: {head!r}")

        while len(self.rx_buf) < XREZ_HEADER_BYTES:
            self._recv_into_buf()

        magic, wire_crc, rx_req_id, rx_off, raw_len, wire_len, kind_hdr, param, pcm_crc = struct.unpack_from(
            "<4sHHIHHBBH", self.rx_buf, 0
        )
        if magic != b"XREZ":
            raise RuntimeError(f"Bad XREZ chunk magic: {magic!r}")
        if raw_len > XREZ_MAX_BLOCK or wire_len > XREZ_MAX_BLOCK:
            raise RuntimeError(f"Invalid XREZ frame lengths raw={raw_len} wire={wire_len}")

        while len(self.rx_buf) < XREZ_HEADER_BYTES + wire_len:
            self._recv_into_buf()

        crc_region = bytes(self.rx_buf[6 : XREZ_HEADER_BYTES + wire_len])
        wire_payload = crc_region[14:]
        del self.rx_buf[: XREZ_HEADER_BYTES + wire_len]

        calc_wire_crc = crc16_ccitt_false(crc_region)
        if calc_wire_crc != wire_crc:
            raise RuntimeError(
                f"Wire CRC-16 mismatch at offset {expected_offset}: expected 0x{wire_crc:04X}, calc 0x{calc_wire_crc:04X}"
            )
        if rx_req_id != req_id:
            raise RuntimeError(f"Request ID mismatch: expected {req_id}, got {rx_req_id}")
        if rx_off != expected_offset:
            raise RuntimeError(f"Offset mismatch: expected {expected_offset}, got {rx_off}")

        pcm = xrec_z_decode(wire_payload, raw_len, kind_hdr, param)
        calc_pcm_crc = crc16_ccitt_false(pcm)
        if calc_pcm_crc != pcm_crc:
            raise RuntimeError(
                f"PCM CRC-16 mismatch at offset {expected_offset}: expected 0x{pcm_crc:04X}, calc 0x{calc_pcm_crc:04X}"
            )
        return pcm, XREZ_HEADER_BYTES + wire_len, (kind_hdr & 0x07) == XREZ_KIND_END

    def get_burst_z(
        self,
        filename: str,
        offset: int,
        total_len: int,
        max_block: int = XREZ_MAX_BLOCK,
        req_id: Optional[int] = None,
        on_frame=None,
    ) -> Tuple[bytes, int]:
        """One +XREC:GETZ lossless compressed burst. Returns (decoded_bytes, wire_bytes)."""
        if req_id is None:
            req_id = self._alloc_req_id()
        self._send_cmd(f"+XREC:GETZ,{req_id},{offset},{total_len},{max_block},{filename}")
        out = bytearray()
        cur = offset
        got_pcm = 0
        wire_total = 0
        while got_pcm < total_len:
            pcm, frame_wire, is_end = self._read_xrez_frame(req_id, cur, filename)
            wire_total += frame_wire
            if on_frame is not None:
                on_frame(pcm, frame_wire)
            if is_end:
                break
            if on_frame is None:
                out.extend(pcm)
            got_pcm += len(pcm)
            cur += len(pcm)
        return bytes(out), wire_total

    def download_file(
        self,
        filename: str,
        total_size: int,
        dst_path: Path,
        burst_size: Optional[int] = None,
        chunk_size: int = CHUNK_SIZE,
        recording_paced: bool = False,
    ) -> str:
        tmp_path = dst_path.with_suffix(dst_path.suffix + ".part")
        h = hashlib.sha256()
        offset = 0
        wire_bytes = 0
        getz_used = False
        use_getz = self.getz_supported and (burst_size is None or burst_size > 0)
        consecutive_failures = 0
        total_retries = 0
        t0 = time.monotonic()
        last_print_t = t0

        def print_progress(force: bool = False) -> None:
            nonlocal last_print_t
            now = time.monotonic()
            if not force and (now - last_print_t) < 0.15:
                return
            last_print_t = now
            elapsed = max(now - t0, 0.001)
            rate_kbs = (offset / 1024.0) / elapsed
            pct = (offset * 100.0 / total_size) if total_size else 100.0
            z_note = ""
            if getz_used and wire_bytes > 0 and offset > 0:
                ratio = offset / wire_bytes
                wire_kbs = (wire_bytes / 1024.0) / elapsed
                z_note = f" [Z {ratio:.2f}x, {wire_kbs:4.1f} KB/s wire]"
            print(
                f"\r  {filename}: {offset:,}/{total_size:,} B ({pct:5.1f}%) @ {rate_kbs:5.1f} KB/s{z_note}",
                end="",
                flush=True,
            )

        try:
            with open(tmp_path, "wb") as f:
                while offset < total_size:
                    before = offset
                    if use_getz:
                        eff_burst = self._effective_burst_size(
                            burst_size, use_getz=True, recording_paced=recording_paced
                        )
                        req = min(max(eff_burst, 1), total_size - offset)
                        rid = self._alloc_req_id()

                        def _on_z_frame(pcm: bytes, frame_wire: int) -> None:
                            nonlocal offset, wire_bytes, getz_used
                            wire_bytes += frame_wire
                            if pcm:
                                f.write(pcm)
                                h.update(pcm)
                                offset += len(pcm)
                                getz_used = True
                                print_progress()

                        try:
                            self.get_burst_z(
                                filename,
                                offset,
                                req,
                                max_block=XREZ_MAX_BLOCK,
                                req_id=rid,
                                on_frame=_on_z_frame,
                            )
                            consecutive_failures = 0
                            print_progress(force=True)
                            if (offset - before) < req:
                                break  # END frame received cleanly (EOF)
                        except DeviceRefused:
                            raise
                        except Exception as exc:
                            self.stop_getz(rid)
                            consecutive_failures = 1 if offset > before else consecutive_failures + 1
                            total_retries += 1
                            if consecutive_failures >= 2:
                                print(f"\n  Falling back to +XREC:GETS at offset {offset} after GETZ error: {exc}")
                                use_getz = False
                                consecutive_failures = 0
                                continue
                            if total_retries > 16:
                                raise
                            print(f"\n  GETZ retry at offset {offset}: {exc}")
                    else:
                        eff_burst = self._effective_burst_size(
                            burst_size, use_getz=False, recording_paced=recording_paced
                        )
                        use_burst = eff_burst > chunk_size
                        req = min(eff_burst if use_burst else chunk_size, total_size - offset)
                        try:
                            if use_burst:
                                chunk = self.get_burst(filename, offset, req, chunk_size)
                            else:
                                chunk = self.get_chunk(filename, offset, req)
                            consecutive_failures = 0
                        except DeviceRefused:
                            raise                    # BUSY / LATER: not a transfer error, no retry
                        except Exception as exc:
                            consecutive_failures = 1 if offset > before else consecutive_failures + 1
                            total_retries += 1
                            if consecutive_failures >= 3 or total_retries > 16:
                                raise
                            print(f"\n  Retry {consecutive_failures} at offset {offset}: {exc}")
                            self.rx_buf.clear()
                            continue
                        if not chunk:
                            break
                        f.write(chunk)
                        h.update(chunk)
                        offset += len(chunk)
                        print_progress(force=True)
                f.flush()
                os.fsync(f.fileno())
        except BaseException:
            tmp_path.unlink(missing_ok=True)
            raise

        print()
        tmp_path.replace(dst_path)
        return h.hexdigest()

    def sync_files(
        self,
        files: List[Tuple[str, int]],
        dest_root: Path,
        burst_size: Optional[int] = None,
        chunk_size: int = CHUNK_SIZE,
    ) -> Tuple[int, List[str]]:
        """Downloads the listed files not yet in dest_root. While the device records (docs/XREC_PROTOCOL.md 5.5) the
        file being recorded (STAT rec_idx) is skipped, a stereo recording (pace_ms >= 30000) skips every download,
        and a file the device answers BUSY / LATER for is skipped for this run. Returns (downloaded, skipped)."""
        rec_name = ""
        skip_all = False
        try:
            st = self.get_stat()
        except (RuntimeError, ValueError, OSError):
            st = {}
        if st.get("rec_idx", 0):
            rec_name = f"REC_{st['rec_idx']:04d}.wav".lower()
        pace_ms = st.get("pace_ms", 0)
        recording_paced = 0 < pace_ms < LATER_PACE_MS
        if pace_ms >= LATER_PACE_MS:
            skip_all = True
            print("The recorder records in stereo: no downloads until it stops.")
        synced = 0
        skipped: List[str] = []
        for name, sz in files:
            base_dst = safe_dest_path(dest_root, name)
            dst = base_dst
            if dst.is_file() and dst.stat().st_size == sz:
                print(f"Skipping already synced: {name} ({sz:,} bytes)")
                continue
            if dst.exists():
                suffix_idx = 2
                found_match = False
                while True:
                    cand = safe_dest_path(dest_root, f"{base_dst.stem}_{suffix_idx}{base_dst.suffix}")
                    if cand.is_file() and cand.stat().st_size == sz:
                        print(f"Skipping already synced: {name} -> {cand.name} ({sz:,} bytes)")
                        found_match = True
                        break
                    if not cand.exists():
                        dst = cand
                        break
                    suffix_idx += 1
                if found_match:
                    continue
            if skip_all or name.lower() == rec_name:
                print(f"Skipping {name}: " + ("stereo recording" if skip_all else "being recorded"))
                skipped.append(name)
                continue
            try:
                digest = self.download_file(
                    name,
                    sz,
                    dst,
                    burst_size=burst_size,
                    chunk_size=chunk_size,
                    recording_paced=recording_paced,
                )
            except DeviceRefused as exc:
                print(f"\n  Skipping {name} for now ({exc.reply})")
                self.rx_buf.clear()
                skipped.append(name)
                continue
            print(f"  -> Saved {dst} (SHA-256: {digest[:16]}...)")
            synced += 1
        return synced, skipped


def safe_dest_path(dest_root: Path, remote_name: str) -> Path:
    """Validate a device-supplied filename against path traversal and control characters."""
    if not remote_name or remote_name in (".", ".."):
        raise ValueError(f"Unsafe remote filename: {remote_name!r}")
    if "/" in remote_name or "\\" in remote_name or Path(remote_name).name != remote_name:
        raise ValueError(f"Unsafe remote filename (path separator): {remote_name!r}")
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in remote_name):
        raise ValueError(f"Unsafe remote filename (control char): {remote_name!r}")
    root = dest_root.resolve()
    dst = (root / remote_name).resolve()
    if dst.parent != root:
        raise ValueError(f"Remote filename escapes destination directory: {remote_name!r}")
    return dst


def main() -> None:
    parser = argparse.ArgumentParser(description="Download recordings from HW_76 over Bluetooth RFCOMM (+XREC).")
    parser.add_argument("--mac", type=str, default=None, help="Bluetooth MAC address of HW_76")
    parser.add_argument(
        "--transport",
        choices=("auto", "native", "hfp"),
        default="auto",
        help="RFCOMM start-up: native = OpenFW SPP (no HFP), hfp = stock firmware HFP SLC handshake, "
        f"auto = native unless the device sends AT commands within {NATIVE_SPP_PROBE_S} s (default)",
    )
    parser.add_argument(
        "-d", "--dest",
        type=Path,
        default=Path.home() / "Recordings" / "HW_76",
        help="Destination directory for downloaded recordings",
    )
    parser.add_argument("--ping", action="store_true", help="Only ping the +XREC firmware extension")
    parser.add_argument("--list", action="store_true", help="Only list recordings on 0:\\record")
    parser.add_argument("--delete", metavar="FILENAME", help="Delete a single recording from 0:\\record")
    parser.add_argument("--rtc-read", action="store_true", help="Read hardware RTC over Bluetooth")
    parser.add_argument("--rtc-sync", action="store_true", help="Sync device hardware RTC to host local clock over Bluetooth")
    parser.add_argument("--rtc-set", metavar="YYYY-MM-DD HH:MM:SS", help="Set device hardware RTC to explicit local timestamp")
    parser.add_argument("--stat", action="store_true", help="Query battery %%, voltage, charge state, recording state & SD free space")
    parser.add_argument("--rec-start", nargs="?", const="", metavar="FILENAME", help="Start a local stereo WAV recording (optional custom filename)")
    parser.add_argument("--rec-stop", action="store_true", help="Stop an active local stereo WAV recording")
    parser.add_argument("--reboot", action="store_true", help="Cleanly reboot the device over Bluetooth (+XREC:REBOOT)")
    parser.add_argument("--ota", type=Path, metavar="UPDATE_UP", help="Upload 0:\\update.up over Bluetooth (+XREC:PUT) and auto-flash (+XREC:OTA)")
    parser.add_argument(
        "--upload-cwx",
        type=Path,
        metavar="CWX_FILE",
        help="Upload a CWX1 transcript sidecar into 0:\\record via +XREC:PUT REC,<stem>.cwx (open_fw). The remote "
        "name is <stem of --for-recording>.cwx, else the local file name",
    )
    parser.add_argument(
        "--upload-mp3",
        type=Path,
        metavar="MP3_FILE",
        help="Upload a compressed MP3 replacement into 0:\\record via +XREC:PUT REC,<stem>.mp3 (open_fw mp3=1). "
        "Preserves the original recording timestamp and any <stem>.cwx sidecar",
    )
    parser.add_argument(
        "--delete-wav",
        action="store_true",
        help="With --upload-mp3: delete the lossless 0:\\record\\<stem>.wav after PUTEND succeeds and LS confirms "
        "the committed <stem>.mp3 byte size",
    )
    parser.add_argument(
        "--for-recording",
        metavar="REC_NAME",
        help="Recording the --upload-cwx sidecar or --upload-mp3 replacement belongs to (e.g. REC_0001.wav); checked against LS",
    )
    parser.add_argument("--dbg", action="store_true", help="Bench images: print +XREC:DBG (recording / CPU counters)")
    parser.add_argument("--dbg-rec", type=int, metavar="I", help="Bench images: +XREC:DBG,REC,I (I-th latest recording)")
    parser.add_argument(
        "--bench-load",
        type=float,
        metavar="SECONDS",
        help="Bench images: hold the link SECONDS, polling +XREC:DBG every --dbg-every s; with --load-file pull GETS "
        "bursts of that file in a loop (--load-kbps cap), with --load-rec RECSTART first and RECSTOP last",
    )
    parser.add_argument("--load-file", metavar="NAME", help="--bench-load: file in 0:\\record to pull repeatedly")
    parser.add_argument("--load-kbps", type=float, default=0.0, help="--bench-load: average GETS cap in KiB/s (0 = full)")
    parser.add_argument("--load-rec", action="store_true", help="--bench-load: RECSTART at the start, RECSTOP at the end")
    parser.add_argument("--load-storm", type=float, default=0.0,
                        help="--bench-load: every N s also STAT + LS + DEL of a missing name (0 = off)")
    parser.add_argument("--load-pace", type=int, default=0, metavar="BYTES_S",
                        help="--bench-load: set the firmware's GETS cap while recording first (+XREC:DBG,PACE; M3)")
    parser.add_argument("--dbg-every", type=float, default=5.0, help="--bench-load: DBG poll period in s (0 = end only)")
    parser.add_argument("--dbg-log", type=Path, help="--bench-load / --dbg: also append the lines to this file")
    parser.add_argument("--pair", metavar="PIN", help="Bind to recorder using the 6-digit PIN shown on its Bluetooth menu LCD (v5)")
    parser.add_argument(
        "--key-file",
        type=Path,
        default=DEFAULT_KEY_FILE,
        help=f"Local JSON keystore for v5 device secrets (default: {DEFAULT_KEY_FILE})",
    )
    parser.add_argument(
        "--burst-size",
        type=int,
        default=None,
        help="Burst window size in bytes (0 to use single-chunk +XREC:GET; default auto: 256 KiB on GETZ, "
        f"64 KiB on open_fw GETS, {DEFAULT_BURST_SIZE} B on stock firmware)",
    )
    parser.add_argument(
        "--no-getz",
        action="store_true",
        help="Disable lossless +XREC:GETZ (XREZ) compression even when the device advertises getz=1",
    )
    parser.add_argument(
        "--chunk-size",
        type=int,
        default=CHUNK_SIZE,
        help=f"Per-frame +XREC:GET/GETS payload size in bytes (default {CHUNK_SIZE}; up to 640 with bt-rfcomm-turbo)",
    )
    parser.add_argument(
        "--ota-chunk-size",
        type=int,
        default=560,
        help="Per-packet +XREC:PUT payload size in bytes (default 560 with bt-rfcomm-turbo; use 440 on stock MTU)",
    )
    args = parser.parse_args()
    if args.delete_wav and not args.upload_mp3:
        parser.error("--delete-wav requires --upload-mp3")

    mac = discover_hw_mac(args.mac)
    if not mac:
        print("Could not find Zirmeto_*, Cassini_* or HW_* in BlueZ paired devices. Pass --mac XX:XX:XX:XX:XX:XX.")
        sys.exit(1)

    client = XRecRFCOMMClient(mac, transport=args.transport, allow_getz=not args.no_getz)
    try:
        client.connect_and_handshake()
        pong = client.ping()
        print(f"Ping response: {pong}")
        if args.ping:
            return

        if args.pair:
            new_key = os.urandom(32)
            client.pair(args.pair.strip(), new_key)
            save_device_key(args.key_file, mac, new_key)
            print(f"Paired & bound {mac} successfully! Secret saved to {args.key_file} (0600).")
            return

        if ",v5," in pong:
            key = load_device_key(args.key_file, mac)
            if not key:
                print(
                    f"Recorder is locked (v5) and no key is stored for {mac} in {args.key_file}.\n"
                    "Open the Bluetooth menu on the recorder to display the 6-digit PIN, then run:\n"
                    f"  python3 tools/bt_sync.py --mac {mac} --pair <6-digit-PIN>"
                )
                sys.exit(2)
            client.authenticate(key)
            print("Authenticated (HMAC-SHA256 challenge-response OK).")

        def out(line: str) -> None:
            print(line, flush=True)
            if args.dbg_log:
                with open(args.dbg_log, "a", encoding="ascii", errors="replace") as fh:
                    fh.write(line + "\n")

        if args.dbg or args.dbg_rec is not None:
            out(client.dbg(args.dbg_rec)["_line"])
            return
        if args.bench_load is not None:
            size = 0
            load_file = args.load_file
            if load_file:
                hit = find_remote_file(client.list_files(), load_file)
                if hit is None or hit[1] <= 0:
                    print(f"{load_file} is not in 0:\\record (LS); no GETS load.")
                    sys.exit(1)
                load_file, size = hit
            eff_bench_burst = client._effective_burst_size(
                args.burst_size,
                use_getz=client.getz_supported,
                recording_paced=args.load_rec,
            )
            client.bench_load(args.bench_load, load_file, size, burst_size=max(eff_bench_burst, args.chunk_size),
                              chunk_size=args.chunk_size, kbps=args.load_kbps, dbg_every=args.dbg_every,
                              rec=args.load_rec, log=out, storm_every=args.load_storm, pace_bps=args.load_pace)
            return
        if args.rtc_read:
            print(f"Device RTC: {client.read_rtc()}")
            return
        if args.rtc_sync or args.rtc_set:
            target = datetime.now().replace(microsecond=0) if args.rtc_sync else datetime.strptime(args.rtc_set, "%Y-%m-%d %H:%M:%S")
            if not client.set_rtc(target):
                print(f"The recorder records: the clock was not changed (set it again after the recording). "
                      f"Device RTC: {client.read_rtc()}")
                return
            print(f"Device RTC updated: {client.read_rtc()}")
            return
        if args.delete:
            client.delete_file(args.delete)
            print(f"Deleted 0:\\record\\{args.delete}")
            return
        if args.stat:
            st = client.get_stat()
            chg_names = {0: "discharging", 1: "charging", 2: "full"}
            chg = chg_names.get(st.get("charge_status", -1), str(st.get("charge_status")))
            print(
                f"Battery: {st['battery_pct']}% ({st['voltage_mv']} mV, {chg}, vbus={st['vbus']}) | "
                f"Media: 0x{st['media_status']:02X} (rec={st['rec_sec']}s) | "
                f"SD: {st['free_mb']:,} / {st['total_mb']:,} MB free"
            )
            return
        if args.rec_start is not None:
            fn = client.rec_start(args.rec_start or None)
            print(f"Started local stereo recording: 0:\\record\\{fn}")
            return
        if args.rec_stop:
            client.rec_stop()
            print("Stopped local stereo recording.")
            return
        if args.reboot:
            client.reboot()
            print("Device rebooting...")
            return
        if args.ota:
            client.ota_upload_and_flash(args.ota, chunk_size=args.ota_chunk_size)
            return
        if args.upload_cwx:
            if args.for_recording:
                hit = find_remote_file(client.list_files(), args.for_recording)
                if hit is None:
                    print(f"{args.for_recording} is not in 0:\\record (LS); not uploading.")
                    sys.exit(1)
                remote = Path(hit[0]).stem + ".cwx"
            else:
                remote = args.upload_cwx.name
            n = client.upload_cwx(args.upload_cwx, remote)
            print(f"Uploaded transcript 0:\\record\\{remote} ({n:,} bytes)")
            return
        if args.upload_mp3:
            ls_before = client.list_files()
            src_wav: Optional[str] = None
            if args.for_recording:
                hit = find_remote_file(ls_before, args.for_recording)
                if hit is None:
                    print(f"{args.for_recording} is not in 0:\\record (LS); not uploading.")
                    sys.exit(1)
                remote = Path(hit[0]).stem + ".mp3"
                src_wav = hit[0] if hit[0].lower().endswith(".wav") else (Path(hit[0]).stem + ".wav")
            else:
                remote = args.upload_mp3.name
                src_wav = args.upload_mp3.stem + ".wav"
                if find_remote_file(ls_before, src_wav) is None and find_remote_file(ls_before, remote) is None:
                    print(f"No matching recording ({src_wav} or {remote}) in 0:\\record (LS); not uploading.")
                    sys.exit(1)
            n, deleted_wav = client.upload_rec_mp3(
                args.upload_mp3,
                remote,
                delete_wav=args.delete_wav,
                source_wav_name=src_wav,
            )
            msg = f"Uploaded compressed recording 0:\\record\\{remote} ({n:,} bytes)"
            if deleted_wav:
                msg += f" and deleted lossless 0:\\record\\{deleted_wav}"
            print(msg)
            return

        files_t = client.list_files_with_time()
        print(f"Found {len(files_t)} file(s) in 0:\\record:")
        for name, sz, iso in files_t:
            ts_note = f", {iso}" if iso != "-" else ""
            print(f"  - {name} ({sz:,} bytes{ts_note})")
        if args.list:
            return
        files = [(name, sz) for name, sz, _ in files_t]

        args.dest.mkdir(parents=True, exist_ok=True)
        dest_root = args.dest.resolve()
        synced, skipped = client.sync_files(files, dest_root, burst_size=args.burst_size, chunk_size=args.chunk_size)
        note = f", {len(skipped)} skipped while recording" if skipped else ""
        print(f"Bluetooth sync complete ({synced} new file(s) downloaded to {args.dest}{note}).")
    finally:
        client.close()


if __name__ == "__main__":
    main()
