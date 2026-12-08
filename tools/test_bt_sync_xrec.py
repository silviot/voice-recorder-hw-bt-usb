#!/usr/bin/env python3
"""
Offline tests for tools/bt_sync.py +XREC transfers against a scripted fake device (no Bluetooth):
  - put_file / upload_cwx: happy path, late OK after a timeout (never one reply behind), lost PUTEND reply
    (idempotent PUTEND on current firmware, LS check on older firmware), refused header + resync (current and old
    firmware), fatal SDIO, CRC retry, NOENT, local name checks
  - get_burst / download_file: EOF inside a burst (short frame, no N=0 frame), short first frame at EOF (timeout),
    MTU-clamped frames, file shorter than its LS size
  - XREZ v1 codec + +XREC:GETZ: CONST/RAW/RICE (mono/stereo, orders 0..3, escapes), malformed inputs,
    256 KiB / 16 KiB windows, sector alignment, shrunk EOF, GETZ,STOP + \r\n binary drain, fallback to GETS

Run: python3 tools/test_bt_sync_xrec.py   (also run by `make test-host` in open_fw/)
SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import math
import re
import struct
import sys
import tempfile
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import bt_sync  # noqa: E402

TIMEOUT = object()   # queue marker: the next recv() times out
DEVICE_CRC = bt_sync.crc16_ccitt_false   # the device side always checks with the real CRC


def _z_zigzag16(ures: int) -> int:
    ures &= 0xFFFF
    return ((ures << 1) ^ (0xFFFF if (ures & 0x8000) else 0)) & 0xFFFF


def _z_predict(order: int, s1: int, s2: int, s3: int) -> int:
    if order == 1:
        return s1
    if order == 2:
        return 2 * s1 - s2
    if order == 3:
        return 3 * s1 - 3 * s2 + s3
    return 0


class _ZBitWriter:
    def __init__(self):
        self.out = bytearray()
        self.acc = 0
        self.bits = 0

    def write_bits(self, nbits: int, val: int) -> None:
        if nbits == 0:
            return
        self.acc = (self.acc << nbits) | (val & ((1 << nbits) - 1))
        self.bits += nbits
        while self.bits >= 8:
            self.bits -= 8
            self.out.append((self.acc >> self.bits) & 0xFF)
            self.acc &= (1 << self.bits) - 1

    def flush(self) -> bytes:
        if self.bits > 0:
            self.out.append((self.acc << (8 - self.bits)) & 0xFF)
            self.bits = 0
            self.acc = 0
        return bytes(self.out)


def _z_part_cost_rice(zz: list[int], k: int) -> int:
    bits = 4
    for v in zz:
        q = v >> k
        bits += (q + 1 + k) if q < 15 else 32
    return bits


def _z_pick_best_k(zz: list[int]) -> tuple[int, int]:
    mean = sum(zz) // len(zz)
    est = (mean * 11) >> 4
    k0 = min(14, max(0, (est.bit_length() - 1) if est > 1 else 0))
    best_k = 15
    best_bits = 4 + 16 * len(zz)
    k_lo = max(0, k0 - 2)
    k_hi = min(14, k0 + 2)
    cands = ([0] if k_lo > 0 else []) + list(range(k_lo, k_hi + 1))
    for k in cands:
        c = _z_part_cost_rice(zz, k)
        if c < best_bits:
            best_bits = c
            best_k = k
    return best_k, best_bits


def _z_load_s16(raw: bytes, frame_idx: int, ch_idx: int, n_ch: int) -> int:
    off = (frame_idx * n_ch + ch_idx) * 2
    return struct.unpack_from("<h", raw, off)[0]


def xrec_z_encode(raw: bytes, pcm_channels: int) -> tuple[int, int, bytes]:
    """Reference Python XREZ v1 encoder matching open_fw/src/xrec_z.c."""
    raw_len = len(raw)
    if pcm_channels not in (1, 2) or raw_len < 2 or (raw_len % (2 * pcm_channels)) != 0:
        return bt_sync.XREZ_KIND_RAW, 0, raw

    s16 = [struct.unpack_from("<h", raw, i)[0] for i in range(0, raw_len, 2)]
    if raw_len > 2 and all(v == s16[0] for v in s16):
        return bt_sync.XREZ_KIND_CONST, 0, raw[:2]

    n_frames = raw_len // (2 * pcm_channels)
    if n_frames < 4 or n_frames > bt_sync.XREZ_MAX_BLOCK // 2:
        return bt_sync.XREZ_KIND_RAW, 0, raw

    sum_zz = [0, 0, 0, 0]
    for c in range(pcm_channels):
        s1 = s2 = s3 = 0
        for i in range(n_frames):
            s = _z_load_s16(raw, i, c, pcm_channels)
            for ord_ in range(4):
                if i >= ord_:
                    pred = _z_predict(ord_, s1, s2, s3)
                    sum_zz[ord_] += _z_zigzag16(s - pred)
            s3, s2, s1 = s2, s1, s

    best_ord = 0
    best_cost = 1 << 30
    for ord_ in range(4):
        if n_frames <= ord_:
            break
        res_n = (n_frames - ord_) * pcm_channels
        avg = sum_zz[ord_] // res_n
        est = ord_ * pcm_channels * 16 + res_n * (2 + max(0, (avg + 1).bit_length() - 1))
        if est < best_cost:
            best_cost = est
            best_ord = ord_

    bw = _ZBitWriter()
    total_bits = pcm_channels * best_ord * 16
    per_ch = []
    for c in range(pcm_channels):
        s1 = s2 = s3 = 0
        warm = []
        zz = []
        for i in range(n_frames):
            s = _z_load_s16(raw, i, c, pcm_channels)
            if i < best_ord:
                warm.append(s & 0xFFFF)
            else:
                pred = _z_predict(best_ord, s1, s2, s3)
                zz.append(_z_zigzag16(s - pred))
            s3, s2, s1 = s2, s1, s
        parts = []
        for off in range(0, len(zz), bt_sync.XREZ_PART_SAMPLES):
            chunk = zz[off : off + bt_sync.XREZ_PART_SAMPLES]
            k, bits = _z_pick_best_k(chunk)
            total_bits += bits
            parts.append((k, chunk))
        per_ch.append((warm, parts))

    if ((total_bits + 7) >> 3) >= raw_len:
        return bt_sync.XREZ_KIND_RAW, 0, raw

    for warm, parts in per_ch:
        for w in warm:
            bw.write_bits(16, w)
        for k, chunk in parts:
            bw.write_bits(4, k)
            if k == 15:
                for v in chunk:
                    bw.write_bits(16, v)
            else:
                mask = (1 << k) - 1 if k > 0 else 0
                for v in chunk:
                    q = v >> k
                    if q < 15:
                        unary = ((1 << q) - 1) << 1 if q > 0 else 0
                        bw.write_bits(q + 1, unary)
                        bw.write_bits(k, v & mask)
                    else:
                        bw.write_bits(16, 0xFFFE)
                        bw.write_bits(16, v)

    wire = bw.flush()
    kind_hdr = bt_sync.XREZ_KIND_RICE | ((pcm_channels - 1) << 3) | (best_ord << 5)
    return kind_hdr, 0, wire


def xrec_z_pack_frame(req_id: int, offset: int, wire: bytes, raw_len: int, kind_hdr: int, param: int, pcm_crc: int) -> bytes:
    crc_region = struct.pack("<HIHHBBH", req_id, offset, raw_len, len(wire), kind_hdr, param, pcm_crc) + wire
    wire_crc = DEVICE_CRC(crc_region)
    return struct.pack("<4sH", b"XREZ", wire_crc) + crc_region


def _parse_wav_pcm_bounds(data: bytes) -> tuple[int, int, int] | None:
    """Match firmware parse_wav_pcm_bounds() in open_fw/src/xrec_proto.c."""
    if len(data) < 44 or data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        return None
    pos = 12
    limit = min(len(data), 512)
    ch = 0
    while pos + 8 <= limit:
        cid = data[pos : pos + 4]
        csz = struct.unpack_from("<I", data, pos + 4)[0]
        body = pos + 8
        if cid == b"fmt " and csz >= 16 and body + 16 <= limit:
            fmt, n_ch, _, _, _, bps = struct.unpack_from("<HHIIHH", data, body)
            if fmt != 1 or bps != 16 or n_ch not in (1, 2):
                return None
            ch = n_ch
        elif cid == b"data":
            if ch == 0 or csz == 0:
                return None
            pcm_end = min(len(data), body + csz)
            if pcm_end <= body:
                return None
            return ch, body, pcm_end
        step = 8 + csz + (csz & 1)
        if step < 8 or pos + step > limit:
            break
        pos += step
    return None


class FakeDevice:
    """Reactive stand-in for the RFCOMM socket: sendall() feeds a small model of the open_fw +XREC PUT/GETS
    handlers, recv() pops queued replies (TIMEOUT or an empty queue raises socket.timeout)."""

    def __init__(self, files=None, old_fw=False, putend_idempotent=True, getz=True, mp3=True):
        self.files = dict(files or {})          # "/record/NAME" -> bytes (what the card holds)
        self.old_fw = old_fw                    # no REC target (ERR,ARG) and payload fed to the line parser
        self.putend_idempotent = putend_idempotent
        self.getz = getz
        self.mp3 = mp3 and not old_fw
        self.corrupt_ls_size_for = {}           # NAME -> reported LS size override
        self.inbuf = bytearray()
        self.out = []                           # queued recv() items: bytes or TIMEOUT
        self.put_sends = []                     # (offset, len) of every PUT header received
        self.staged = None                      # [name, bytearray] of the staged REC upload
        self.last = None                        # (off, len, crc, name) of the last written chunk
        self.done_total = None
        self.delay_put_reply_at = set()         # offsets whose (first) reply arrives after one timeout
        self.lose_putend_reply = 0              # PUTEND replies to swallow (a timeout instead)
        self.fail_put_at = {}                   # offset -> error sent instead of OK (once)
        self.corrupt_put_at = set()             # offsets whose payload arrives corrupted once
        self.gets_frames = None                 # override: list of payload sizes the next GETS answers with
        self.gets_reqs = []                     # (off, tot, chunk, name)
        self.getz_reqs = []                     # (req_id, off, tot, max_blk, name)
        self.getz_stops = []                    # req_ids sent to +XREC:GETZ,STOP
        self.corrupt_getz_wire_at = set()       # offsets whose GETZ wire CRC is corrupted once (plus CRLF binary trail)
        self.corrupt_getz_pcm_at = set()        # offsets whose GETZ PCM CRC is corrupted once
        self.force_xrec_in_getz = False         # cross-mode fault: answer GETZ with XREC frame
        self.dbg_calls = 0                      # +XREC:DBG (bench images)
        self.recording = self.rec_done = False
        self.stereo = False                     # with recording: a stereo recording (GETS -> LATER, pace 30000)
        self.rtc_sets = 0
        self.pace_bps = 48000
        self.gets_bytes = 0
        self.getz_wire_bytes = 0
        self.dels = 0
        self.force_putend_fmt_err = False
        self.corrupt_after_putend = False

    # --- socket API ---
    def settimeout(self, t):
        pass

    def close(self):
        pass

    def recv(self, n):
        if not self.out:
            raise bt_sync.socket.timeout()
        item = self.out.pop(0)
        if item is TIMEOUT:
            raise bt_sync.socket.timeout()
        return item

    def sendall(self, data):
        self.inbuf.extend(data)
        self._run()

    # --- device model ---
    def _reply(self, line):
        self.out.append(line.encode("ascii") + b"\r\n")

    def _run(self):
        while True:
            m = re.match(rb"\+XREC:PUT,(\d+),(\d+),(\d+),([^:\r]*):", bytes(self.inbuf))
            if m:
                off, ln, crc, tgt = int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4).decode()
                if len(self.inbuf) < m.end() + ln:
                    return
                payload = bytes(self.inbuf[m.end() : m.end() + ln])
                del self.inbuf[: m.end() + ln]
                self._put(off, ln, crc, tgt, payload)
                continue
            cr = self.inbuf.find(b"\r")
            if cr < 0:
                return
            line = bytes(self.inbuf[:cr]).decode("ascii", errors="replace").lstrip("\n")
            del self.inbuf[: cr + 1]
            if len(line) >= 192:
                self._reply("+XREC:ERR,LINE")
            elif line:
                self._cmd(line)

    def _put(self, off, ln, crc, tgt, payload):
        self.put_sends.append((off, ln))
        if not tgt.startswith("REC,") or self.old_fw:
            self._reply("+XREC:ERR,ARG")
            if self.old_fw:   # old firmware: the payload goes to the line parser
                self.inbuf[0:0] = payload
            return
        name = tgt[4:]
        is_cwx = bool(re.fullmatch(r"[\x20-\x7e]{1,26}\.[cC][wW][xX]", name)) and not name.startswith(".")
        is_mp3 = self.mp3 and bool(re.fullmatch(r"[\x20-\x7e]{1,26}\.[mM][pP]3", name)) and not name.startswith(".")
        if not (is_cwx or is_mp3):
            self._reply("+XREC:ERR,NAME")
            return
        if off in self.corrupt_put_at:
            self.corrupt_put_at.discard(off)
            payload = bytes([payload[0] ^ 0xFF]) + payload[1:]
        if DEVICE_CRC(payload) != crc:
            self._reply("+XREC:ERR,CRC")
            return
        if off in self.fail_put_at:
            err = self.fail_put_at.pop(off)
            if err == "+XREC:ERR,SDIO":
                self.staged = None
            self._reply(err)
            return
        self.done_total = None
        if self.staged and self.last == (off, ln, crc, name):
            self._put_ok(off, ln)
            return
        if off == 0:
            stem = name[:-4]
            if is_mp3 and self.recording and stem.lower() == "rec_0001":
                self._reply("+XREC:ERR,BUSY")
                return
            wav = "/record/" + stem + ".wav"
            mp3_p = "/record/" + stem + ".mp3"
            has_src = any(k.lower() == wav.lower() or (self.mp3 and k.lower() == mp3_p.lower()) for k in self.files)
            if not has_src:
                self._reply("+XREC:ERR,NOENT")
                return
            self.staged = [name, bytearray()]
        elif not self.staged or self.staged[0] != name or off != len(self.staged[1]):
            self._reply("+XREC:ERR,OFF")
            return
        self.staged[1].extend(payload)
        self.last = (off, ln, crc, name)
        self._put_ok(off, ln)

    def _put_ok(self, off, ln):
        if off in self.delay_put_reply_at:
            self.delay_put_reply_at.discard(off)
            self.out.append(TIMEOUT)
        self._reply(f"+XREC:OK,PUT,{off},{ln}")

    def _cmd(self, line):
        if line == "+XREC:PING":
            if self.old_fw:
                caps = ""
            else:
                caps = ",live=1,lst=1,sync=1"
                if self.getz:
                    caps += ",getz=1"
                if self.mp3:
                    caps += ",mp3=1"
            self._reply(f"+XREC:PONG,openfw_v5,v5,bound=1,auth=1,pair=0{caps}")
        elif line == "+XREC:PUTEND":
            if self.staged:
                name, data = self.staged
                if name.lower().endswith(".mp3"):
                    if self.force_putend_fmt_err or len(data) < 24 or not (data[0] == 0xFF and (data[1] & 0xE0) == 0xE0):
                        self.staged, self.last = None, None
                        self._reply("+XREC:ERR,FMT")
                        return
                committed_bytes = bytearray(data)
                if self.corrupt_after_putend and committed_bytes:
                    committed_bytes[-1] ^= 0xFF
                self.files["/record/" + name] = bytes(committed_bytes)
                self.staged, self.last = None, None
                self.done_total = len(data) if self.putend_idempotent else None
                total = len(data)
            elif self.done_total is not None:
                total = self.done_total
            else:
                self._reply("+XREC:ERR,NOPUT")
                return
            if self.lose_putend_reply:
                self.lose_putend_reply -= 1
                self.out.append(TIMEOUT)
                return
            self._reply(f"+XREC:OK,PUTEND,{total}")
        elif line == "+XREC:LS":
            for k, v in self.files.items():
                if k.startswith("/record/"):
                    fn = k[len("/record/"):]
                    sz = self.corrupt_ls_size_for.get(fn, len(v))
                    self._reply(f"+XREC:F,{sz},{fn}")
            self._reply("+XREC:END")
        elif line == "+XREC:LS,T":
            if self.old_fw:
                self._reply("+XREC:ERR,ARGS")
                return
            for k, v in self.files.items():
                if k.startswith("/record/"):
                    self._reply(f"+XREC:FT,{len(v)},2026-11-25T10:00:00,{k[len('/record/'):]}")
            self._reply("+XREC:END")
        elif line == "+XREC:DBG,PACE" or line.startswith("+XREC:DBG,PACE,"):
            if line != "+XREC:DBG,PACE":
                self.pace_bps = int(line.split(",")[2])
            self._reply(f"+XREC:DBG,PACE,rate={self.pace_bps},budget_us=5000,ring_waits=0,budget_stops=0,cap_stops=0,"
                        "later=0,busy=0,rec_b=0")
        elif line == "+XREC:DBG" or line.startswith("+XREC:DBG,"):
            self.dbg_calls += 1
            if line == "+XREC:DBG":
                self._reply(f"+XREC:DBG,LIVE,seq=1,file=REC_0001.wav,rec={int(self.recording)},ov=0,gets_tot={self.gets_bytes}")
            elif line == "+XREC:DBG,REC,0" and self.rec_done:
                self._reply("+XREC:DBG,REC,0,seq=1,file=REC_0001.wav,rec=0,ov=0,acct=0")
            else:
                self._reply("+XREC:ERR,NOENT")
        elif line == "+XREC:STAT":
            # open_fw with sync while recording: fields 9 (rec_idx), 10 (pace_ms), 11 (rec_bytes); old_fw: 8 fields
            pace = 30000 if self.stereo else 342
            rec_bytes = len(self.files.get("/record/REC_0001.wav", b""))
            self._reply("+XREC:STAT,80,3900,0,0,1,12,1000,30000" + ("" if self.old_fw else
                                                                    (f",1,{pace},{rec_bytes}" if self.recording else ",0,0,0")))
        elif line.startswith("+XREC:RTC,"):
            if self.recording and not self.old_fw:
                self._reply("+XREC:OK,RTC,LATER")
            else:
                self.rtc_sets += 1
                self._reply("+XREC:OK,RTC")
        elif line == "+XREC:RTC":
            self._reply("+XREC:RTC,2026-11-25 10:00:00,2")
        elif line.startswith("+XREC:DEL,"):
            self.dels += 1
            del_name = line[len("+XREC:DEL,") :]
            want_k = ("/record/" + del_name).lower()
            hit_k = next((k for k in self.files if k.lower() == want_k), None)
            if hit_k is None:
                self._reply("+XREC:ERR,DEL")
            else:
                del self.files[hit_k]
                if hit_k.lower().endswith((".wav", ".mp3")):
                    stem_l = Path(hit_k).stem.lower()
                    has_sib = any(
                        Path(k).stem.lower() == stem_l and k.lower().endswith((".wav", ".mp3"))
                        for k in self.files
                    )
                    if not has_sib:
                        cwx_k = next(
                            (k for k in self.files if Path(k).stem.lower() == stem_l and k.lower().endswith(".cwx")),
                            None,
                        )
                        if cwx_k is not None:
                            del self.files[cwx_k]
                self._reply("+XREC:OK,DEL")
        elif line == "+XREC:RECSTART":
            self.recording = True
            self._reply("+XREC:OK,RECSTART,REC_0001.wav")
        elif line == "+XREC:RECSTOP":
            self.recording, self.rec_done = False, True
            self._reply("+XREC:OK,RECSTOP")
        elif line.startswith("+XREC:GETS,"):
            off, tot, chunk, name = line[len("+XREC:GETS,") :].split(",", 3)
            self.gets_reqs.append((int(off), int(tot), int(chunk), name))
            self._gets(int(off), int(tot), int(chunk), name)
        elif line.startswith("+XREC:GETZ,STOP,"):
            arg = line[len("+XREC:GETZ,STOP,") :]
            if not arg.isdigit() or int(arg) > 0xFFFF:
                self._reply("+XREC:ERR,ARGS")
            else:
                self.getz_stops.append(int(arg))
                self._reply(f"+XREC:OK,GETZ,STOP,{int(arg)}")
        elif line.startswith("+XREC:GETZ,"):
            req_s, off_s, tot_s, blk_s, name = line[len("+XREC:GETZ,") :].split(",", 4)
            req_id, off, tot, blk = int(req_s), int(off_s), int(tot_s), int(blk_s)
            if req_id <= 0 or req_id > 0xFFFF or tot <= 0 or blk <= 0 or blk > bt_sync.XREZ_MAX_BLOCK:
                self._reply("+XREC:ERR,ARGS")
            else:
                self.getz_reqs.append((req_id, off, tot, blk, name))
                self._getz(req_id, off, tot, blk, name)
        elif line.startswith("+XREC:"):
            self._reply("+XREC:ERR,CMD")

    def _frame(self, off, payload):
        crc = DEVICE_CRC(payload)
        self.out.append(struct.pack("<4sIHH", b"XREC", off, len(payload), crc) + payload)

    def _gets(self, off, tot, chunk, name):
        data = self.files.get("/record/" + name)
        if data is None:
            self._reply("+XREC:ERR,NOENT")
            return
        if self.recording and not self.old_fw and name.lower() == "rec_0001.wav":
            self._reply("+XREC:ERR,BUSY")        # the file being recorded (F7)
            return
        if self.recording and self.stereo and not self.old_fw:
            self._reply("+XREC:ERR,LATER,30000")  # no transfers during a stereo recording
            return
        if self.gets_frames is not None:
            chunk = self.gets_frames      # MTU clamp emulation: frame size the device really uses
        rem = tot
        if off >= len(data):
            self._frame(off, b"")
            return
        # xrec_poll: frames of min(rem, chunk); a short read (EOF) ends the burst without an N=0 frame
        while rem > 0:
            want = min(rem, chunk)
            got = data[off : off + want]
            self.gets_bytes += len(got)
            self._frame(off, got)
            off += len(got)
            rem -= len(got)
            if len(got) < want:
                break

    def _getz(self, req_id, off, tot, max_blk, name):
        data = self.files.get("/record/" + name)
        if data is None:
            self._reply("+XREC:ERR,NOENT")
            return
        if self.recording and not self.old_fw and name.lower() == "rec_0001.wav":
            self._reply("+XREC:ERR,BUSY")
            return
        if self.recording and self.stereo and not self.old_fw:
            self._reply("+XREC:ERR,LATER,30000")
            return
        if self.force_xrec_in_getz:
            self._frame(off, data[off : off + min(64, max(0, len(data) - off))])
            return

        wav_info = _parse_wav_pcm_bounds(data) if name.lower().endswith(".wav") else None
        cur = off
        rem = tot
        while rem > 0:
            want = min(rem, max_blk)
            pcm_ch = 0
            if wav_info is not None:
                ch, pcm_start, pcm_end = wav_info
                fb = 2 * ch
                if cur < pcm_start:
                    want = min(want, pcm_start - cur)
                elif cur < pcm_end:
                    rem_pcm = pcm_end - cur
                    mis = (cur - pcm_start) % fb
                    if mis == 0 and rem_pcm >= fb and want >= fb:
                        pcm_ch = ch
                        want = min(want, rem_pcm)
                        if (cur & 511) != 0:
                            to_sec = 512 - (cur & 511)
                            if want > to_sec >= fb and (to_sec % fb) == 0:
                                want = to_sec
                        want = (want // fb) * fb
                    else:
                        if mis != 0:
                            want = min(want, fb - mis)
                        want = min(want, rem_pcm)

            raw = data[cur : cur + want]
            if not raw:
                frame = xrec_z_pack_frame(req_id, cur, b"", 0, bt_sync.XREZ_KIND_END, 0, DEVICE_CRC(b""))
                self.getz_wire_bytes += len(frame)
                self.out.append(frame)
                return

            enc_ch = pcm_ch if (pcm_ch and (len(raw) % (2 * pcm_ch)) == 0) else 0
            kind_hdr, param, wire_payload = xrec_z_encode(raw, enc_ch)
            pcm_crc = DEVICE_CRC(raw)
            frame = xrec_z_pack_frame(req_id, cur, wire_payload, len(raw), kind_hdr, param, pcm_crc)

            if cur in self.corrupt_getz_wire_at:
                self.corrupt_getz_wire_at.discard(cur)
                bad = bytearray(frame)
                bad[6] ^= 0x5A
                # Trailing binary frames embed \r\n bytes to ensure stop_getz() drains binary data safely.
                trailing = xrec_z_pack_frame(req_id, cur + len(raw), b"\r\n+FAKE\n\r\n", 10, bt_sync.XREZ_KIND_RAW, 0, DEVICE_CRC(b"\r\n+FAKE\n\r\n"))
                self.out.append(bytes(bad) + trailing[:8])
                self.out.append(trailing[8:])
                return
            if cur in self.corrupt_getz_pcm_at:
                self.corrupt_getz_pcm_at.discard(cur)
                bad_pcm = xrec_z_pack_frame(req_id, cur, wire_payload, len(raw), kind_hdr, param, pcm_crc ^ 0x0001)
                trailing = xrec_z_pack_frame(req_id, cur + len(raw), b"\r\n", 2, bt_sync.XREZ_KIND_RAW, 0, DEVICE_CRC(b"\r\n"))
                self.out.append(bad_pcm + trailing)
                return

            self.getz_wire_bytes += len(frame)
            self.out.append(frame)
            cur += len(raw)
            rem -= len(raw)


def client_for(dev: FakeDevice) -> bt_sync.XRecRFCOMMClient:
    c = bt_sync.XRecRFCOMMClient("02:CA:55:00:01:1D", transport="native")
    c.sock = dev  # type: ignore[assignment]
    return c


def expect_raises(fn, *needles):
    try:
        fn()
    except (RuntimeError, ValueError, OSError) as exc:
        for n in needles:
            assert n in str(exc), f"{n!r} not in {exc!r}"
        return str(exc)
    raise AssertionError(f"expected an exception containing {needles}")


def cwx_bytes(n: int) -> bytes:
    return b"CWX1" + bytes((i * 7) & 0xFF for i in range(n - 4))


def test_put_happy_and_late_replies(td: Path) -> None:
    data = cwx_bytes(1500)
    src = td / "REC_0007.cwx"
    src.write_bytes(data)

    dev = FakeDevice({"/record/REC_0007.wav": b"w" * 100})
    assert client_for(dev).upload_cwx(src, "REC_0007.cwx") == 1500
    assert dev.files["/record/REC_0007.cwx"] == data and dev.put_sends == [(0, 600), (600, 600), (1200, 300)]

    # late OK for chunk 600: client times out and resends, device acks the identical resend again. The stale
    # duplicate must be dropped, not taken as the reply to the next chunk or to PUTEND.
    dev = FakeDevice({"/record/REC_0007.wav": b"w"})
    dev.delay_put_reply_at = {600}
    assert client_for(dev).upload_cwx(src, "REC_0007.cwx") == 1500
    assert dev.files["/record/REC_0007.cwx"] == data
    assert dev.put_sends == [(0, 600), (600, 600), (600, 600), (1200, 300)], dev.put_sends
    assert not dev.out

    # same, on the last chunk (the stale OK sits in front of the PUTEND reply)
    dev = FakeDevice({"/record/REC_0007.wav": b"w"})
    dev.delay_put_reply_at = {1200}
    assert client_for(dev).upload_cwx(src, "REC_0007.cwx") == 1500

    # lost PUTEND reply: current firmware answers the repeated PUTEND with the same OK
    dev = FakeDevice({"/record/REC_0007.wav": b"w"})
    dev.lose_putend_reply = 1
    assert client_for(dev).upload_cwx(src, "REC_0007.cwx") == 1500
    # older firmware: repeated PUTEND -> ERR,NOPUT, the client confirms the commit with LS (name + size)
    dev = FakeDevice({"/record/REC_0007.wav": b"w"}, putend_idempotent=False)
    dev.lose_putend_reply = 1
    assert client_for(dev).upload_cwx(src, "REC_0007.cwx") == 1500

    # payload corrupted on the link once: ERR,CRC is retried with the same chunk
    dev = FakeDevice({"/record/REC_0007.wav": b"w"})
    dev.corrupt_put_at = {600}
    assert client_for(dev).put_file("REC,REC_0007.cwx", data) == 1500
    assert dev.files["/record/REC_0007.cwx"] == data and dev.put_sends.count((600, 600)) == 2
    print("[PASS] bt_sync put_file: chunks, late OK after timeout, lost PUTEND reply (both firmwares), CRC retry")


def test_put_errors(td: Path) -> None:
    data = cwx_bytes(1500)
    src = td / "x.cwx"
    src.write_bytes(data)

    # SDIO mid-upload: fatal at once, the real error is reported (not ERR,OFF after futile retries)
    dev = FakeDevice({"/record/REC_0001.wav": b"w"})
    dev.fail_put_at = {600: "+XREC:ERR,SDIO"}
    expect_raises(lambda: client_for(dev).upload_cwx(src, "REC_0001.cwx"), "ERR,SDIO", "offset 600")
    assert dev.put_sends == [(0, 600), (600, 600)]

    # no recording for that stem
    dev = FakeDevice({})
    expect_raises(lambda: client_for(dev).upload_cwx(src, "REC_0009.cwx"), "no matching recording")

    # refused header (ERR,NAME from the device): resync with CR + PING, the session stays usable
    dev = FakeDevice({"/record/REC_0001.wav": b"w"})
    c = client_for(dev)
    expect_raises(lambda: c.put_file("REC,REC_0001.cwx.wav.cwx" + "x" * 10 + ".cwx", data), "refused", "ERR,NAME")
    assert c.ping().startswith("+XREC:PONG") and not dev.out

    # old firmware: ERR,ARG, the 600 B payload went to its line parser (extra ERR,LINE / ERR,CMD replies). The
    # client reports "too old" and drains everything up to its PONG.
    dev = FakeDevice({"/record/REC_0001.wav": b"w"}, old_fw=True)
    payload = b"CWX1" + b"y" * 300 + b"\r+XREC:FOO\r" + b"z" * 285
    src2 = td / "y.cwx"
    src2.write_bytes(payload)
    c = client_for(dev)
    expect_raises(lambda: c.upload_cwx(src2, "REC_0001.cwx"), "firmware too old")
    assert dev.put_sends == [(0, 600)]
    assert c.ping().startswith("+XREC:PONG") and not dev.out and not c.rx_buf

    # local name checks (never sent)
    dev = FakeDevice({})
    c = client_for(dev)
    for bad in ("REC_0001.wav", ".x.cwx", "a/b.cwx", "a:b.cwx", "x" * 27 + ".cwx", "é.cwx", ".cwx"):
        expect_raises(lambda b=bad: c.upload_cwx(src, b), "invalid sidecar name")
    (td / "notcwx.cwx").write_bytes(b"RIFF....")
    expect_raises(lambda: c.upload_cwx(td / "notcwx.cwx", "REC_0001.cwx"), "not a CWX1")
    assert dev.put_sends == []
    print("[PASS] bt_sync put_file: SDIO fatal, NOENT, refused header resync (current + old firmware), name checks")


def test_get_burst_eof(td: Path) -> None:
    data = bytes((i * 31) & 0xFF for i in range(1380))
    # EOF inside a burst: frames 640, 640, 100 and no N=0 frame (file shorter than requested)
    dev = FakeDevice({"/record/A.wav": data})
    c = client_for(dev)
    assert c.get_burst("A.wav", 0, 3840, 640) == data and not dev.out
    # short first frame that is EOF: ends on the timeout with the partial data
    dev = FakeDevice({"/record/A.wav": data})
    assert client_for(dev).get_burst("A.wav", 1300, 640, 640) == data[1300:]
    # MTU-clamped frames (device sends 500 B frames for chunk 640): a short first frame is not EOF
    dev = FakeDevice({"/record/A.wav": data})
    dev.gets_frames = 500
    assert client_for(dev).get_burst("A.wav", 0, 1380, 640) == data and not dev.out
    # at EOF: one N=0 frame
    dev = FakeDevice({"/record/A.wav": data})
    assert client_for(dev).get_burst("A.wav", 1380, 640, 640) == b""
    # download_file of a file that shrank after LS (LS said 5000): saves what the card holds, no retries/raise
    dev = FakeDevice({"/record/A.wav": data})
    dst = td / "A.wav"
    client_for(dev).download_file("A.wav", 5000, dst)
    assert dst.read_bytes() == data
    # download_file error unlinks orphaned .part temp file
    c_fail = client_for(FakeDevice({"/record/FAIL.wav": data}))
    c_fail.get_chunk = lambda *a, **kw: (_ for _ in ()).throw(bt_sync.socket.timeout("drop"))  # type: ignore[method-assign]
    dst_fail = td / "FAIL.wav"
    expect_raises(lambda: c_fail.download_file("FAIL.wav", 1024, dst_fail, burst_size=640, chunk_size=640), "drop")
    assert not dst_fail.exists() and not dst_fail.with_suffix(".wav.part").exists()
    print("[PASS] bt_sync get_burst: EOF inside a burst, short EOF first frame, MTU-clamped frames, shrunk file, .part cleanup")


def test_bench_dbg_and_load() -> None:
    dev = FakeDevice({"/record/OLD.wav": bytes(range(256)) * 20})
    c = client_for(dev)
    d = c.dbg()
    assert d["rec"] == "0" and d["file"] == "REC_0001.wav" and d["_line"].startswith("+XREC:DBG,LIVE,")
    expect_raises(lambda: c.dbg(0), "DBG failed", "NOENT")
    lines = []
    res = c.bench_load(0.4, "OLD.wav", 5120, burst_size=3840, chunk_size=640, kbps=0, dbg_every=0.1, rec=True,
                       log=lines.append)
    assert res["bytes"] > 5120 and res["errors"] == 0, res                 # wrapped around the file at least once
    assert dev.dbg_calls >= 4 and dev.rec_done, dev.dbg_calls               # polls + the final REC,0
    assert "RECSTART REC_0001.wav" in lines[0] and any("RECSTOP" in ln for ln in lines)
    assert any("+XREC:DBG,REC,0," in ln for ln in lines) and "LOAD bytes=" in lines[-1]
    # capped: about kbps * seconds (one burst of slack)
    dev = FakeDevice({"/record/OLD.wav": bytes(10000)})
    res = client_for(dev).bench_load(0.5, "OLD.wav", 10000, burst_size=1024, chunk_size=512, kbps=8, dbg_every=0,
                                     log=lambda s: None, storm_every=0.1)
    assert res["bytes"] <= 8 * 1024 * 0.5 + 1024 + 1, res
    assert res["storms"] >= 3 and dev.dels == res["storms"] and dev.files, res   # DEL of a missing name only
    # STAT: 11 fields from current firmware (rec_idx, pace_ms, rec_bytes), 8 from older firmware (keys left out)
    dev = FakeDevice({"/record/REC_0001.wav": bytes(1234)})
    c = client_for(dev)
    st = c.get_stat()
    assert st["total_mb"] == 30000 and st["rec_idx"] == 0 and st["pace_ms"] == 0 and st["rec_bytes"] == 0, st
    dev.recording = True
    st = c.get_stat()
    assert st["rec_idx"] == 1 and st["pace_ms"] == 342 and st["rec_bytes"] == 1234, st
    st = client_for(FakeDevice({}, old_fw=True)).get_stat()
    assert st["total_mb"] == 30000 and "rec_idx" not in st and "pace_ms" not in st and "rec_bytes" not in st, st
    # +XREC:LS,T + automatic fallback to +XREC:LS on older firmware
    assert client_for(FakeDevice({"/record/REC_0001.wav": bytes(42)})).list_files_with_time() == [
        ("REC_0001.wav", 42, "2026-11-25T10:00:00")
    ]
    assert client_for(FakeDevice({"/record/REC_0001.wav": bytes(42)}, old_fw=True)).list_files_with_time() == [
        ("REC_0001.wav", 42, "-")
    ]
    # DBG,PACE: read / set, and bench_load(pace_bps=...) sets the cap first and logs the counters last
    assert c.pace()["rate"] == "48000"
    assert c.pace(24000)["rate"] == "24000" and dev.pace_bps == 24000
    dev = FakeDevice({"/record/OLD.wav": bytes(4000)})
    lines = []
    client_for(dev).bench_load(0.2, "OLD.wav", 4000, burst_size=1024, chunk_size=512, dbg_every=0, log=lines.append,
                               pace_bps=64000)
    assert dev.pace_bps == 64000 and "+XREC:DBG,PACE,rate=64000" in lines[0], lines
    assert sum("+XREC:DBG,PACE," in ln for ln in lines) == 2, lines
    # exFAT in 0:\record is case-insensitive: --load-file / --for-recording resolve the device's on-card name & size
    files = client_for(FakeDevice({"/record/REC_0001.wav": bytes(4321)})).list_files()
    assert bt_sync.find_remote_file(files, "rec_0001.WAV") == ("REC_0001.wav", 4321)
    assert bt_sync.find_remote_file(files, "missing.wav") is None
    print("[PASS] bt_sync +XREC:DBG and --bench-load (RECSTART, GETS loop with wrap and cap, DBG polls, STAT/LS/DEL storm, RECSTOP, STAT 8/10 fields, DBG,PACE)")


def test_sync_while_recording(td: Path) -> None:
    old = bytes((i * 7) & 0xFF for i in range(3000))
    grow = bytes(1500)
    files = {"/record/OLD_0001.wav": old, "/record/REC_0001.wav": grow}
    # mono recording: the active file (STAT rec_idx) is skipped, the others download
    dev = FakeDevice(files)
    dev.recording = True
    c = client_for(dev)
    d1 = td / "mono"
    d1.mkdir()
    synced, skipped = c.sync_files(c.list_files(), d1, burst_size=3840, chunk_size=640)
    assert synced == 1 and skipped == ["REC_0001.wav"], (synced, skipped)
    assert (d1 / "OLD_0001.wav").read_bytes() == old and not (d1 / "REC_0001.wav").exists()
    # older firmware (8 STAT fields) never answers BUSY: everything downloads as before
    dev = FakeDevice(files, old_fw=True)
    dev.recording = True
    d2 = td / "oldfw"
    d2.mkdir()
    c = client_for(dev)
    assert c.sync_files(c.list_files(), d2, burst_size=3840, chunk_size=640) == (2, [])
    # a BUSY the STAT did not predict (the recording started after STAT): that file is skipped, the run goes on
    dev = FakeDevice(files)
    c = client_for(dev)
    lst = c.list_files()
    st0 = c.get_stat()
    assert st0["rec_idx"] == 0
    dev.recording = True
    real_stat = c.get_stat
    c.get_stat = lambda: st0                   # type: ignore[method-assign]
    d3 = td / "late"
    d3.mkdir()
    synced, skipped = c.sync_files(lst, d3, burst_size=3840, chunk_size=640)
    assert synced == 1 and skipped == ["REC_0001.wav"], (synced, skipped)
    assert not list(d3.glob("*.part")), list(d3.iterdir())
    c.get_stat = real_stat                     # type: ignore[method-assign]
    # stereo recording: no downloads at all
    dev = FakeDevice(files)
    dev.recording = dev.stereo = True
    d4 = td / "stereo"
    d4.mkdir()
    c = client_for(dev)
    synced, skipped = c.sync_files(c.list_files(), d4, burst_size=3840, chunk_size=640)
    assert synced == 0 and sorted(skipped) == ["OLD_0001.wav", "REC_0001.wav"] and dev.gets_bytes == 0
    # LATER answered to a GETS (stereo began after STAT): skipped, no retries, no exception
    dev = FakeDevice(files)
    c = client_for(dev)
    lst = c.list_files()
    st0 = c.get_stat()
    dev.recording = dev.stereo = True
    c.get_stat = lambda: st0                   # type: ignore[method-assign]
    d5 = td / "later"
    d5.mkdir()
    synced, skipped = c.sync_files(lst, d5, burst_size=3840, chunk_size=640)
    assert synced == 0 and len(skipped) == 2 and not list(d5.iterdir())
    # RTC set while recording: OK,RTC,LATER -> not applied, no exception; idle: applied
    from datetime import datetime
    dev = FakeDevice({})
    dev.recording = True
    c = client_for(dev)
    assert c.set_rtc(datetime(2026, 11, 25, 10, 0, 0)) is False and dev.rtc_sets == 0
    dev.recording = False
    assert c.set_rtc(datetime(2026, 11, 25, 10, 0, 0)) is True and dev.rtc_sets == 1
    # recycled filename collision: local REC_0001.wav has different size -> saved to REC_0001_2.wav, never overwritten
    d6 = td / "collision"
    d6.mkdir()
    prior_rec = b"PRIOR_ARCHIVE_900" * 50
    (d6 / "REC_0001.wav").write_bytes(prior_rec)
    new_rec = bytes((i * 11) & 0xFF for i in range(1500))
    dev = FakeDevice({"/record/REC_0001.wav": new_rec})
    c = client_for(dev)
    synced, skipped = c.sync_files(c.list_files(), d6, burst_size=3840, chunk_size=640)
    assert synced == 1 and skipped == []
    assert (d6 / "REC_0001.wav").read_bytes() == prior_rec
    assert (d6 / "REC_0001_2.wav").read_bytes() == new_rec
    synced2, skipped2 = client_for(FakeDevice({"/record/REC_0001.wav": new_rec})).sync_files(
        [("REC_0001.wav", len(new_rec))], d6, burst_size=3840, chunk_size=640
    )
    assert synced2 == 0 and skipped2 == []
    print("[PASS] bt_sync while recording: active file skipped (rec_idx / BUSY), stereo skips all (pace / LATER), "
          "RTC OK,RTC,LATER not applied, collision suffix")


def build_pcm_wav(n_frames: int, channels: int = 1, rate: int = 16000) -> bytes:
    """Build a valid 16-bit LE PCM WAV with silence (CONST), smooth audio (RICE), and transients."""
    pcm = bytearray()
    for i in range(n_frames):
        for ch in range(channels):
            if i < 600:
                s = 0  # triggers CONST
            elif (i // 512) % 3 == 0:
                # Smooth triangle/sine mix (order 1..3 speech-like)
                s = int(6000.0 * math.sin(0.11 * i + 0.4 * ch) + 1200.0 * math.sin(0.27 * i))
            elif (i // 512) % 3 == 1:
                # Cubic-like smooth contour + rare large transient (tests Rice escape q >= 15)
                t = (i % 64) - 32
                s = (t * t * t) // 8 + (ch * 150)
                if i % 512 == 250:
                    s = 30000 if (ch == 0) else -30000
            else:
                # High-entropy segment triggering k=15 partition / RAW block fallback
                s = ((i * 22695477 + (ch + 1) * 12345) >> 16) & 0xFFFF
                if s & 0x8000:
                    s -= 0x10000
            pcm.extend(struct.pack("<h", max(-32768, min(32767, s))))
    data_sz = len(pcm)
    byte_rate = rate * channels * 2
    block_align = channels * 2
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + data_sz,
        b"WAVE",
        b"fmt ",
        16,
        1,
        channels,
        rate,
        byte_rate,
        block_align,
        16,
        b"data",
        data_sz,
    )
    return hdr + bytes(pcm)


def test_xrez_codec_roundtrip_and_malformed() -> None:
    # CONST
    const_raw = b"\x34\x12" * 512
    kh, par, wire = xrec_z_encode(const_raw, 1)
    assert kh == bt_sync.XREZ_KIND_CONST and len(wire) == 2
    assert bt_sync.xrec_z_decode(wire, len(const_raw), kh, par) == const_raw

    # RAW (odd length / uncompressible)
    odd_raw = bytes((i * 73) & 0xFF for i in range(511))
    kh, par, wire = xrec_z_encode(odd_raw, 0)
    assert kh == bt_sync.XREZ_KIND_RAW and bt_sync.xrec_z_decode(wire, len(odd_raw), kh, par) == odd_raw

    # RICE mono & stereo, plus large escape spike + k=15 partition within same block
    for ch in (1, 2):
        # Smooth sine + occasional huge spike forcing q >= 15 escape
        blk = bytearray()
        for i in range(256):
            for c in range(ch):
                v = 18000 if i == 40 else int(3500.0 * math.sin(0.08 * i + 0.5 * c))
                blk.extend(struct.pack("<h", v))
        raw = bytes(blk)
        kh, par, wire = xrec_z_encode(raw, ch)
        assert (kh & 0x07) == bt_sync.XREZ_KIND_RICE and len(wire) < len(raw)
        assert bt_sync.xrec_z_decode(wire, len(raw), kh, par) == raw

    # RICE containing an explicit k=15 partition inside a mostly smooth block
    mixed = bytearray()
    for i in range(256):
        if i < 128:
            v = int(500.0 * math.sin(0.1 * i))
        else:
            x = (i * 1103515245 + 12345) & 0xFFFF
            v = x - 0x10000 if (x & 0x8000) else x
        mixed.extend(struct.pack("<h", v))
    kh, par, wire = xrec_z_encode(bytes(mixed), 1)
    assert bt_sync.xrec_z_decode(wire, len(mixed), kh, par) == bytes(mixed)

    # Explicit RICE order 0..3 decode parity
    for order in range(4):
        kh_ord = bt_sync.XREZ_KIND_RICE | (order << 5)
        bw = _ZBitWriter()
        for _ in range(order):
            bw.write_bits(16, 0x0100)
        bw.write_bits(4, 0)  # k=0 partition for remaining samples
        for _ in range(10 - order):
            bw.write_bits(1, 0)  # zz=0 -> zero residual
        w_ord = bw.flush()
        dec = bt_sync.xrec_z_decode(w_ord, 20, kh_ord, 0)
        assert len(dec) == 20

    # END
    assert bt_sync.xrec_z_decode(b"", 0, bt_sync.XREZ_KIND_END, 0) == b""

    # Malformed inputs
    expect_raises(lambda: bt_sync.xrec_z_decode(wire, len(mixed), kh, 1), "Bad XREZ")
    expect_raises(lambda: bt_sync.xrec_z_decode(wire, 1025, kh, 0), "Bad XREZ")
    expect_raises(lambda: bt_sync.xrec_z_decode(b"", 1, bt_sync.XREZ_KIND_END, 0), "END")
    expect_raises(lambda: bt_sync.xrec_z_decode(b"\x00\x00", 3, bt_sync.XREZ_KIND_CONST, 0), "CONST")
    expect_raises(lambda: bt_sync.xrec_z_decode(wire[:-1], len(mixed), kh, 0), "Truncated")
    expect_raises(lambda: bt_sync.xrec_z_decode(wire + b"\x00", len(mixed), kh, 0), "Trailing")
    expect_raises(lambda: bt_sync.xrec_z_decode(wire, len(mixed), kh | 0x80, 0), "Malformed")
    # Non-zero padding bits & bad Rice escape terminator (k=0 with 16 x 1-bit)
    bw_bad_pad = _ZBitWriter()
    bw_bad_pad.write_bits(4, 0)  # k=0
    for _ in range(4):
        bw_bad_pad.write_bits(1, 0)  # 4 frames zero residual = 8 bits total -> Wait: 8 bits has 0 pad! Use 5 frames = 9 bits!
    bw_bad_pad.write_bits(1, 0)
    bw_bad_pad.write_bits(7, 1)  # set non-zero LSB padding bit
    expect_raises(lambda: bt_sync.xrec_z_decode(bytes(bw_bad_pad.out), 10, bt_sync.XREZ_KIND_RICE, 0), "Non-zero")

    bw_bad_esc = _ZBitWriter()
    bw_bad_esc.write_bits(4, 0)
    bw_bad_esc.write_bits(16, 0xFFFF)  # 15 ones + 1 (invalid escape terminator)
    expect_raises(lambda: bt_sync.xrec_z_decode(bw_bad_esc.flush(), 8, bt_sync.XREZ_KIND_RICE, 0), "escape terminator")
    print("[PASS] bt_sync XREZ codec: CONST/RAW/RICE (mono/stereo, orders 0..3, escapes, k=15) & malformed rejections")


def test_getz_download_resume_stop_and_fallback(td: Path) -> None:
    mono_wav = build_pcm_wav(175000, channels=1)   # ~350 KiB (> 256 KiB single GETZ window)
    stereo_wav = build_pcm_wav(88000, channels=2)  # ~352 KiB

    # Verify WAV header split + 512 B sector alignment on FakeDevice GETZ stream
    dev_align = FakeDevice({"/record/MONO.wav": mono_wav})
    dev_align._getz(7, 0, 2048, 1024, "MONO.wav")
    raw_lens = [struct.unpack_from("<H", f, 12)[0] for f in dev_align.out]
    assert raw_lens == [44, 468, 1024, 512], raw_lens

    # 1) Happy multi-window 256 KiB GETZ downloads (mono + stereo)
    dev = FakeDevice({"/record/MONO.wav": mono_wav, "/record/STEREO.wav": stereo_wav})
    c = client_for(dev)
    pong = c.ping()
    assert ",getz=1" in pong and c.getz_supported and c.is_openfw
    d_ok = td / "ok"
    d_ok.mkdir()
    synced, skipped = c.sync_files(c.list_files(), d_ok)
    assert synced == 2 and skipped == []
    assert (d_ok / "MONO.wav").read_bytes() == mono_wav
    assert (d_ok / "STEREO.wav").read_bytes() == stereo_wav
    assert dev.getz_reqs[0][2] == bt_sync.DEFAULT_GETZ_WINDOW  # 262144
    assert dev.getz_wire_bytes < int(0.75 * (len(mono_wav) + len(stereo_wav)))

    # 2) Shrunk file on card (LS reports 120000, on-card WAV is shorter): stops cleanly on END in 1 request
    shrunk_wav = build_pcm_wav(20600, channels=1)
    assert len(shrunk_wav) == 41244
    dev_s = FakeDevice({"/record/SHRUNK.wav": shrunk_wav})
    c_s = client_for(dev_s)
    c_s.ping()
    dst_s = td / "SHRUNK.wav"
    c_s.download_file("SHRUNK.wav", 120000, dst_s)
    assert dst_s.read_bytes() == shrunk_wav and len(dev_s.getz_reqs) == 1

    # 3) Mid-window wire CRC fault with trailing \r\n binary frames -> GETZ,STOP resync + exact resume
    dev_w = FakeDevice({"/record/MONO.wav": mono_wav})
    dev_w.corrupt_getz_wire_at = {1536}
    c_w = client_for(dev_w)
    c_w.ping()
    dst_w = td / "WIRE_ERR.wav"
    c_w.download_file("MONO.wav", len(mono_wav), dst_w)
    assert dst_w.read_bytes() == mono_wav
    assert len(dev_w.getz_stops) == 1
    assert dev_w.getz_reqs[1][1] == 1536, dev_w.getz_reqs  # resumed at exact failed frame, zero duplicate frames

    # 4) Mid-window PCM CRC fault -> GETZ,STOP recovery + exact output
    dev_p = FakeDevice({"/record/MONO.wav": mono_wav})
    dev_p.corrupt_getz_pcm_at = {1536}
    c_p = client_for(dev_p)
    c_p.ping()
    dst_p = td / "PCM_ERR.wav"
    c_p.download_file("MONO.wav", len(mono_wav), dst_p)
    assert dst_p.read_bytes() == mono_wav and len(dev_p.getz_stops) == 1

    # 5) Repeated GETZ failures (cross-mode XREC) -> falls back to 64 KiB GETS
    dev_f = FakeDevice({"/record/MONO.wav": mono_wav[:90000]})
    dev_f.force_xrec_in_getz = True
    c_f = client_for(dev_f)
    c_f.ping()
    dst_f = td / "FALLBACK.wav"
    c_f.download_file("MONO.wav", 90000, dst_f)
    assert dst_f.read_bytes() == mono_wav[:90000]
    assert len(dev_f.getz_reqs) == 2 and len(dev_f.getz_stops) == 2
    assert dev_f.gets_reqs[0][1] == bt_sync.OPENFW_GETS_WINDOW

    # 6) --no-getz (allow_getz=False): uses 64 KiB GETS even when device advertises getz=1
    dev_ng = FakeDevice({"/record/MONO.wav": mono_wav[:90000]})
    c_ng = bt_sync.XRecRFCOMMClient("02:CA:55:00:01:1D", transport="native", allow_getz=False)
    c_ng.sock = dev_ng  # type: ignore[assignment]
    c_ng.ping()
    assert not c_ng.getz_supported and c_ng.is_openfw
    dst_ng = td / "NO_GETZ.wav"
    c_ng.download_file("MONO.wav", 90000, dst_ng)
    assert dst_ng.read_bytes() == mono_wav[:90000]
    assert dev_ng.getz_reqs == [] and dev_ng.gets_reqs[0][1] == bt_sync.OPENFW_GETS_WINDOW

    # 7) Recording-paced sync_files uses 16 KiB GETZ window on non-active files
    dev_rec = FakeDevice({"/record/OLD_0001.wav": mono_wav[:40000], "/record/REC_0001.wav": mono_wav[:10000]})
    dev_rec.recording = True
    c_rec = client_for(dev_rec)
    c_rec.ping()
    d_rec = td / "rec_getz"
    d_rec.mkdir()
    synced, skipped = c_rec.sync_files(c_rec.list_files(), d_rec)
    assert synced == 1 and skipped == ["REC_0001.wav"]
    assert (d_rec / "OLD_0001.wav").read_bytes() == mono_wav[:40000]
    assert dev_rec.getz_reqs[0][2] == bt_sync.RECORDING_GETZ_WINDOW  # 16384
    print("[PASS] bt_sync +XREC:GETZ: 256 KiB/16 KiB windows, sector align, shrunk END, GETZ,STOP + \\r\\n drain, GETS fallback, --no-getz")


def test_upload_rec_mp3_and_safe_delete_wav(td: Path) -> None:
    mp3_frame = b"\xff\xf3\x48\xc4" + (b"\x00" * 140)  # 144-byte MPEG-2 16 kHz mono 32 kbps frame
    mp3_payload = mp3_frame * 8  # 1,152 bytes (multi-chunk)
    mp3_file = td / "REC_0007.mp3"
    mp3_file.write_bytes(mp3_payload)

    # 1) Happy path with delete_wav=True: validates all frames, uploads, confirms LS + SHA-256 readback, deletes .wav
    dev = FakeDevice({"/record/REC_0007.wav": b"RIFF" + b"0" * 4000, "/record/REC_0007.cwx": cwx_bytes(200)})
    c = client_for(dev)
    c.ping()
    assert c.mp3_supported is True
    n, deleted = c.upload_rec_mp3(mp3_file, "REC_0007.mp3", delete_wav=True)
    assert n == len(mp3_payload) and deleted == "REC_0007.wav"
    assert "/record/REC_0007.wav" not in dev.files
    assert dev.files["/record/REC_0007.mp3"] == mp3_payload
    assert "/record/REC_0007.cwx" in dev.files

    # 2) Firmware without mp3=1 refuses immediately without sending PUT or touching .wav
    dev_nomp3 = FakeDevice({"/record/REC_0007.wav": b"RIFF_KEEP"}, mp3=False)
    c_nomp3 = client_for(dev_nomp3)
    c_nomp3.ping()
    assert c_nomp3.mp3_supported is False
    expect_raises(
        lambda: c_nomp3.upload_rec_mp3(mp3_file, "REC_0007.mp3", delete_wav=True),
        "does not advertise mp3=1",
    )
    assert dev_nomp3.put_sends == [] and dev_nomp3.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a) Valid 70-frame prefix followed by corruption beyond frame 64 is rejected BEFORE PUT; .wav untouched
    tail_corrupt = td / "tail_corrupt.mp3"
    tail_corrupt.write_bytes(mp3_frame * 70 + b"\x33" * 144)
    dev_tc = FakeDevice({"/record/REC_0007.wav": b"RIFF_KEEP"})
    c_tc = client_for(dev_tc)
    c_tc.ping()
    expect_raises(
        lambda: c_tc.upload_rec_mp3(tail_corrupt, "REC_0007.mp3", delete_wav=True),
        "corrupt or mismatched MPEG frame",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-ii) Partial trailing 3rd frame (2 valid frames + 32-byte truncated header) is rejected BEFORE PUT
    trunc_tail = td / "trunc_tail.mp3"
    trunc_tail.write_bytes(mp3_frame * 2 + mp3_frame[:32])
    expect_raises(
        lambda: c_tc.upload_rec_mp3(trunc_tail, "REC_0007.mp3", delete_wav=True),
        "corrupt or mismatched MPEG frame",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-iii) Frame 0 referencing unavailable bit-reservoir bytes (main_data_begin > 0) is rejected BEFORE PUT
    bad_res_f0 = bytearray(mp3_frame)
    bad_res_f0[4] = 0x10  # MPEG-2 main_data_begin = 16 bytes with 0 reservoir available
    bad_res = td / "bad_res.mp3"
    bad_res.write_bytes(bytes(bad_res_f0) + mp3_frame)
    expect_raises(
        lambda: c_tc.upload_rec_mp3(bad_res, "REC_0007.mp3", delete_wav=True),
        "bit-reservoir underflow",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-iv) Layer-III granule whose scalefactor bits exceed part_23_length=0 is rejected BEFORE PUT
    bad_scf_f0 = bytearray(mp3_frame)
    # MPEG-2 mono side-info (9 B at offsets 4..12): mdb=0 (8b), priv=0 (1b), p23=0 (12b), big_v=0 (9b),
    # gain=0 (8b), scalefac_compress=1 (9b at bit 38..46 -> byte 4+5 = 9, bit 1 -> 0x02 -> scf_size != 0 while p23=0)
    bad_scf_f0[9] = 0x02
    bad_scf = td / "bad_scf.mp3"
    bad_scf.write_bytes(bytes(bad_scf_f0) + mp3_frame)
    expect_raises(
        lambda: c_tc.upload_rec_mp3(bad_scf, "REC_0007.mp3", delete_wav=True),
        "scalefactor/Huffman bits exceed part_23_length",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-v) Incomplete Layer-III Huffman codeword (big_values=1, table 1, part_23_length=1, payload bit '0') rejected BEFORE PUT
    bad_huff_f0 = bytearray(144)
    bad_huff_f0[0:4] = b"\xff\xf3\x48\xc4"
    bad_huff_f0[6] = 0x08   # part_23_length = 1
    bad_huff_f0[7] = 0x04   # big_values = 1
    bad_huff_f0[10] = 0x08  # table_select[0] = 1
    bad_huff_f0[13] = 0x00  # bit '0' -> 3-bit code in table 1, truncated by part_23_length=1
    bad_huff = td / "bad_huff.mp3"
    bad_huff.write_bytes(bytes(bad_huff_f0) + mp3_frame)
    expect_raises(
        lambda: c_tc.upload_rec_mp3(bad_huff, "REC_0007.mp3", delete_wav=True),
        "truncated Layer-III Huffman",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-vi) Fake APEv2 footer (claiming has_header=1, ape_sz=32) disguising a 32-byte partial 3rd frame rejected BEFORE PUT
    fake_ape_ftr = b"APETAGEX" + struct.pack("<IIII", 2000, 32, 0, 0x80000000) + b"\x00" * 8
    fake_ape = td / "fake_ape.mp3"
    fake_ape.write_bytes(mp3_frame * 2 + mp3_frame[:32] + fake_ape_ftr)
    expect_raises(
        lambda: c_tc.upload_rec_mp3(fake_ape, "REC_0007.mp3", delete_wav=True),
        "corrupt or mismatched MPEG frame",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-vii) Layer-I 12-sample-group overrun (two 32-byte FF FF 14 C0 frames with first alloc nibble 0xE:
    #         134 alloc/scf bits + 12*15=180 sample bits = 314 > 224 payload bits) rejected BEFORE PUT
    bad_l1_frame = b"\xff\xff\x14\xc0\xe0" + b"\x00" * 27
    bad_l1_12g = td / "bad_l1_12g.mp3"
    bad_l1_12g.write_bytes(bad_l1_frame * 2)
    expect_raises(
        lambda: c_tc.upload_rec_mp3(bad_l1_12g, "REC_0007.mp3", delete_wav=True),
        "Layer-1 subband samples overrun frame",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-viii) Frame-boundary-truncated Xing stream (144 B Xing frame advertising 12 frames + only 2 frames) rejected BEFORE PUT
    xing_12_hdr = bytearray(144)
    xing_12_hdr[0:4] = b"\xff\xf3\x48\xc4"
    xing_12_hdr[13:17] = b"Xing"
    xing_12_hdr[20] = 0x01
    xing_12_hdr[24] = 12
    trunc_xing = td / "trunc_xing.mp3"
    trunc_xing.write_bytes(bytes(xing_12_hdr) + mp3_frame * 2)
    expect_raises(
        lambda: c_tc.upload_rec_mp3(trunc_xing, "REC_0007.mp3", delete_wav=True),
        "does not match Xing/VBRI header",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3a-ix) Metadata-only 144 B Xing file with ZERO following audio frames (both decl_frames=12 and xflags=0) rejected BEFORE PUT
    only_xing_12 = td / "only_xing_12.mp3"
    only_xing_12.write_bytes(bytes(xing_12_hdr))
    expect_raises(
        lambda: c_tc.upload_rec_mp3(only_xing_12, "REC_0007.mp3", delete_wav=True),
        "zero playable audio frames",
    )
    xing_0_hdr = bytearray(xing_12_hdr)
    xing_0_hdr[20] = 0x00
    xing_0_hdr[24] = 0x00
    only_xing_0 = td / "only_xing_0.mp3"
    only_xing_0.write_bytes(bytes(xing_0_hdr))
    expect_raises(
        lambda: c_tc.upload_rec_mp3(only_xing_0, "REC_0007.mp3", delete_wav=True),
        "zero playable audio frames",
    )
    assert dev_tc.put_sends == [] and dev_tc.files["/record/REC_0007.wav"] == b"RIFF_KEEP"

    # 3b) Device PUTEND rejection (+XREC:ERR,FMT) preserves lossless .wav
    dev_fmt = FakeDevice({"/record/REC_0007.wav": b"RIFF_KEEP"})
    dev_fmt.force_putend_fmt_err = True
    c_fmt = client_for(dev_fmt)
    c_fmt.ping()
    expect_raises(
        lambda: c_fmt.upload_rec_mp3(mp3_file, "REC_0007.mp3", delete_wav=True),
        "invalid or unsupported MP3",
        "ERR,FMT",
    )
    assert dev_fmt.files["/record/REC_0007.wav"] == b"RIFF_KEEP" and "/record/REC_0007.mp3" not in dev_fmt.files

    # 4a) LS size mismatch after PUTEND -> MUST refuse to delete lossless .wav!
    dev_ls = FakeDevice({"/record/REC_0007.wav": b"RIFF_KEEP"})
    dev_ls.corrupt_ls_size_for["REC_0007.mp3"] = len(mp3_payload) - 1
    c_ls = client_for(dev_ls)
    c_ls.ping()
    expect_raises(
        lambda: c_ls.upload_rec_mp3(mp3_file, "REC_0007.mp3", delete_wav=True),
        "Refusing to delete lossless WAV",
    )
    assert dev_ls.files["/record/REC_0007.wav"] == b"RIFF_KEEP" and dev_ls.dels == 0

    # 4b) Readback SHA-256 mismatch after PUTEND (even with matching LS size) -> MUST refuse to delete lossless .wav!
    dev_sha = FakeDevice({"/record/REC_0007.wav": b"RIFF_KEEP"})
    dev_sha.corrupt_after_putend = True
    c_sha = client_for(dev_sha)
    c_sha.ping()
    expect_raises(
        lambda: c_sha.upload_rec_mp3(mp3_file, "REC_0007.mp3", delete_wav=True),
        "readback SHA-256 mismatch",
    )
    assert dev_sha.files["/record/REC_0007.wav"] == b"RIFF_KEEP" and dev_sha.dels == 0

    # 5) Local format & name guards
    wav_disguised = td / "fake.mp3"
    wav_disguised.write_bytes(b"RIFF" + b"\x00" * 64)
    expect_raises(lambda: c.upload_rec_mp3(wav_disguised, "REC_0007.mp3"), "not an MP3 stream")
    for bad_name in ("REC_0007.wav", "REC_0007.cwx", ".hidden.mp3", "a/b.mp3", "x" * 27 + ".mp3", "bad .mp3"):
        expect_raises(lambda bn=bad_name: c.upload_rec_mp3(mp3_file, bn), "invalid MP3 name")
    print("[PASS] bt_sync upload_rec_mp3: full-stream validate, PUT+PUTEND+LS+SHA256 readback before DEL .wav, ERR,FMT safety")


def main() -> int:
    test_xrez_codec_roundtrip_and_malformed()
    with tempfile.TemporaryDirectory(prefix="test_bt_sync_xrec_") as t:
        td = Path(t)
        test_put_happy_and_late_replies(td)
        test_put_errors(td)
        test_get_burst_eof(td)
        test_sync_while_recording(td)
        test_getz_download_resume_stop_and_fallback(td)
        test_upload_rec_mp3_and_safe_delete_wav(td)
    test_bench_dbg_and_load()
    print("bt_sync +XREC transfer tests: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
