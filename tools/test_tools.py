#!/usr/bin/env python3
"""
Offline regression tests for host safety tools:
  - tools/bt_sync.py: remote filename guard, native-SPP (OpenFW) vs stock HFP start-up detection
  - tools/usb_sync.py: content-hashed collision handling & deduplication
  - tools/fix_exfat_boundary.py: tail-cluster allocation bitmap check,
    MBR/VBR geometry validation, shrink, and idempotency on re-run
  - tools/rf_audio_check.py: its synthetic self-test (clean vs spur / dropout / phase step / AM / noise, and the
    --band-split injections: rumble PASS / thumps REVIEW / BT-like artefacts next to rumble FAIL; needs numpy)

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
from pathlib import Path
from types import SimpleNamespace
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import bt_sync  # noqa: E402
import cassini_to_device  # noqa: E402
import dev_cycle  # noqa: E402
import fix_exfat_boundary  # noqa: E402
import flash_ranges  # noqa: E402
import media_to_device  # noqa: E402
import openfw_cwx  # noqa: E402
import openfw_usb  # noqa: E402
import openfw_wav  # noqa: E402
import sd_provision  # noqa: E402
import usb_rtc_sync  # noqa: E402
import usb_sync  # noqa: E402


def test_bt_sync_path_traversal() -> None:
    with tempfile.TemporaryDirectory(prefix="test_bt_sync_") as td:
        root = Path(td)
        ok = bt_sync.safe_dest_path(root, "REC_0001.wav")
        assert ok == root.resolve() / "REC_0001.wav"
        for bad in ("", ".", "..", "../evil.wav", "sub/a.wav", "sub\\a.wav", "/etc/passwd", "REC\x00.wav", "REC\n.wav"):
            rejected = False
            try:
                bt_sync.safe_dest_path(root, bad)
            except ValueError:
                rejected = True
            assert rejected, f"Expected safe_dest_path to reject {bad!r}"
    print("[PASS] bt_sync.py remote filename traversal & control-char guard")


class _FakeRfcomm:
    """Scripted stand-in for the AF_BLUETOOTH RFCOMM socket: recv() pops the script (None = timeout)."""

    def __init__(self, script):
        self.script = list(script)
        self.sent = bytearray()
        self.timeouts = []

    def settimeout(self, t):
        self.timeouts.append(t)

    def connect(self, addr):
        self.addr = addr

    def recv(self, n):
        if not self.script:
            raise bt_sync.socket.timeout()
        item = self.script.pop(0)
        if item is None:
            raise bt_sync.socket.timeout()
        return item

    def sendall(self, data):
        self.sent.extend(data)

    def close(self):
        pass


def _run_handshake(script, transport="auto"):
    fake = _FakeRfcomm(script)
    real_socket, real_sleep = bt_sync.socket.socket, bt_sync.time.sleep
    bt_sync.socket.socket = lambda *a, **k: fake
    bt_sync.time.sleep = lambda s: None
    try:
        c = bt_sync.XRecRFCOMMClient("02:CA:55:00:01:1D", transport=transport)
        c.connect_and_handshake()
    finally:
        bt_sync.socket.socket, bt_sync.time.sleep = real_socket, real_sleep
    return c, fake


def test_bt_sync_transport_detection() -> None:
    # OpenFW: silent after RFCOMM open -> native SPP, nothing sent, probe timeout used once
    c, fake = _run_handshake([None])
    assert fake.sent == b"" and bt_sync.NATIVE_SPP_PROBE_S in fake.timeouts and c.rx_buf == b""
    # forced native: no probe at all
    c, fake = _run_handshake([], transport="native")
    assert fake.sent == b"" and bt_sync.NATIVE_SPP_PROBE_S not in fake.timeouts
    # unexpected non-AT bytes: native, bytes kept for the +XREC reader
    c, fake = _run_handshake([b"+XREC:PONG,x\r\n"])
    assert fake.sent == b"" and bytes(c.rx_buf) == b"+XREC:PONG,x\r\n"
    # stock HW_76 HFP unit: AT+BRSF in the probe read, rest of the SLC after it
    c, fake = _run_handshake([b"AT+BRSF=", b"20\rAT+CIND=?\r", b"AT+CIND?\rAT+CMER=3,0,0,1\r"])
    sent = bytes(fake.sent)
    assert b"+BRSF: 1007" in sent and b"+CIND: 1,0,0,0,5,0,5" in sent and sent.endswith(b"\r\nOK\r\n")
    print("[PASS] bt_sync.py native-SPP (OpenFW) vs stock HFP start-up detection")


def test_bt_sync_split_error_and_keyfile_perms() -> None:
    # 1. Split +XREC:ERR frame must raise RuntimeError immediately instead of misparsing "XREC:ERR,NOE" as binary
    c, _ = _run_handshake([], transport="native")
    assert c.sock is not None
    c.sock.script = [b"+XREC:", b"ERR,NOENT\r\n"]  # type: ignore[attr-defined]
    got_err = ""
    try:
        c.get_chunk("MISSING.WAV", 0, 64)
    except RuntimeError as exc:
        got_err = str(exc)
    assert "NOENT" in got_err, f"Expected NOENT RuntimeError on split error frame, got {got_err!r}"

    # 2. save_device_key must create keyfile atomically with 0600 permissions even under permissive umask / stale .tmp
    with tempfile.TemporaryDirectory(prefix="test_bt_key_") as td:
        kf = Path(td) / "keys.json"
        stale_tmp = kf.with_suffix(".json.tmp")
        old_umask = bt_sync.os.umask(0o000)
        try:
            stale_tmp.write_text("stale\n", encoding="utf-8")
            bt_sync.os.chmod(stale_tmp, 0o666)
            bt_sync.save_device_key(kf, "02:ca:55:00:01:1d", bytes(range(32)))
        finally:
            bt_sync.os.umask(old_umask)
        mode = kf.stat().st_mode & 0o777
        assert mode == 0o600, f"Expected keyfile mode 0o600, got {oct(mode)}"
        assert not stale_tmp.exists(), "Expected .tmp file to be atomically replaced"
        assert bt_sync.load_device_key(kf, "02:CA:55:00:01:1D") == bytes(range(32))
    print("[PASS] bt_sync.py split +XREC:ERR frame handling & 0600 atomic keyfile write")


def test_usb_sync_collisions() -> None:
    with tempfile.TemporaryDirectory(prefix="test_usb_sync_") as td:
        root = Path(td)
        mp = root / "mnt"
        (mp / "record").mkdir(parents=True)
        dest = root / "dest"

        # 1. Initial import + delete
        (mp / "record" / "REC_0001.wav").write_bytes(b"A" * 100)
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert (dest / "REC_0001.wav").read_bytes() == b"A" * 100
        assert not (mp / "record" / "REC_0001.wav").exists()

        # 2. Same filename, SAME byte length, DIFFERENT content -> must NOT skip or overwrite
        (mp / "record" / "REC_0001.wav").write_bytes(b"B" * 100)
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert (dest / "REC_0001.wav").read_bytes() == b"A" * 100
        assert (dest / "REC_0001_2.wav").read_bytes() == b"B" * 100

        # 3. Same filename, DIFFERENT length, DIFFERENT content -> must NOT overwrite
        (mp / "record" / "REC_0001.wav").write_bytes(b"C" * 200)
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert (dest / "REC_0001.wav").read_bytes() == b"A" * 100
        assert (dest / "REC_0001_2.wav").read_bytes() == b"B" * 100
        assert (dest / "REC_0001_3.wav").read_bytes() == b"C" * 200

        # 4. Identical content already archived -> deduplicate cleanly
        (mp / "record" / "REC_0001.wav").write_bytes(b"B" * 100)
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert not (dest / "REC_0001_4.wav").exists()
        assert not (mp / "record" / "REC_0001.wav").exists()

        # 5. Destination aliasing device record/ dir (direct or symlink) -> MUST refuse and preserve file
        only_copy = mp / "record" / "REC_ONLY.wav"
        only_copy.write_bytes(b"IRREPLACEABLE")
        for bad_dest in (mp / "record", root / "record_alias"):
            if bad_dest == root / "record_alias":
                bad_dest.symlink_to(mp / "record")
            refused = False
            try:
                usb_sync.sync_recordings(mp, bad_dest, delete_after_sync=True)
            except ValueError:
                refused = True
            assert refused, f"Expected ValueError when dest aliases record/: {bad_dest}"
            assert only_copy.exists() and only_copy.read_bytes() == b"IRREPLACEABLE"

        # 6. Companion .cwx sidecar syncing, collision suffixing, and delete-after-sync cleanup + /cassini mount marker
        (mp / "cassini").mkdir()
        (mp / "record" / "SIDE_0001.wav").write_bytes(b"W1" * 60)
        (mp / "record" / "SIDE_0001.cwx").write_bytes(b"CWX1sidecar_one")
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert (dest / "SIDE_0001.wav").read_bytes() == b"W1" * 60
        assert (dest / "SIDE_0001.cwx").read_bytes() == b"CWX1sidecar_one"
        assert not (mp / "record" / "SIDE_0001.wav").exists() and not (mp / "record" / "SIDE_0001.cwx").exists()
        (mp / "record" / "SIDE_0001.wav").write_bytes(b"W2" * 80)
        (mp / "record" / "SIDE_0001.cwx").write_bytes(b"CWX1sidecar_two")
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert (dest / "SIDE_0001_2.wav").read_bytes() == b"W2" * 80
        assert (dest / "SIDE_0001_2.cwx").read_bytes() == b"CWX1sidecar_two"
        assert not (mp / "record" / "SIDE_0001.wav").exists() and not (mp / "record" / "SIDE_0001.cwx").exists()

        # 7. Corrupt staged .cwx copy under delete_after_sync=True must abort and preserve device files
        bad_wav_src = mp / "record" / "CORR_0001.wav"
        bad_cwx_src = mp / "record" / "CORR_0001.cwx"
        bad_wav_src.write_bytes(b"CORR_WAV")
        bad_cwx_src.write_bytes(b"CORR_CWX")
        orig_sha = usb_sync.sha256_file
        def _corrupt_cwx_part(path: Path) -> str:
            if path.name.endswith(".part") and ".cwx." in path.name:
                return "0" * 64
            return orig_sha(path)
        usb_sync.sha256_file = _corrupt_cwx_part  # type: ignore[assignment]
        saw_cwx_corr = False
        try:
            usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        except RuntimeError:
            saw_cwx_corr = True
        finally:
            usb_sync.sha256_file = orig_sha  # type: ignore[assignment]
        assert saw_cwx_corr
        assert bad_wav_src.read_bytes() == b"CORR_WAV" and bad_cwx_src.read_bytes() == b"CORR_CWX"
        assert not (dest / "CORR_0001.wav").exists() and not (dest / "CORR_0001.cwx").exists()
        assert not [p for p in dest.iterdir() if p.name.endswith(".part")]

        # 8. Failed dest_dir fsync must propagate on BOTH normal and already_archived branches before unlink
        orig_fsync_dir = usb_sync._fsync_dir
        def _fail_fsync_dir(_p: Path) -> None:
            raise OSError("simulated dir fsync failure")
        usb_sync._fsync_dir = _fail_fsync_dir  # type: ignore[assignment]
        saw_fsync_normal = False
        try:
            usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        except OSError:
            saw_fsync_normal = True
        finally:
            usb_sync._fsync_dir = orig_fsync_dir  # type: ignore[assignment]
        assert saw_fsync_normal and bad_wav_src.exists() and bad_cwx_src.exists()
        bad_wav_src.unlink()
        bad_cwx_src.unlink()

        # already_archived branch attaching a new .cwx sidecar
        arch_wav = dest / "ARCH_0001.wav"
        arch_wav.write_bytes(b"ARCH_AUDIO")
        src_arch_wav = mp / "record" / "ARCH_0001.wav"
        src_arch_cwx = mp / "record" / "ARCH_0001.cwx"
        src_arch_wav.write_bytes(b"ARCH_AUDIO")
        src_arch_cwx.write_bytes(b"ARCH_CWX")
        usb_sync._fsync_dir = _fail_fsync_dir  # type: ignore[assignment]
        saw_fsync_arch = False
        try:
            usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        except OSError:
            saw_fsync_arch = True
        finally:
            usb_sync._fsync_dir = orig_fsync_dir  # type: ignore[assignment]
        assert saw_fsync_arch and src_arch_wav.exists() and src_arch_cwx.exists()
        src_arch_wav.unlink()
        src_arch_cwx.unlink()

        # 9. Orphan .cwx in dest must be preserved; new WAV+CWX gets _2 pair
        (dest / "ORPH_0001.cwx").write_bytes(b"ORPHAN_KEEP")
        (mp / "record" / "ORPH_0001.wav").write_bytes(b"ORPH_WAV")
        (mp / "record" / "ORPH_0001.cwx").write_bytes(b"NEW_CWX")
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert (dest / "ORPH_0001.cwx").read_bytes() == b"ORPHAN_KEEP"
        assert not (dest / "ORPH_0001.wav").exists()
        assert (dest / "ORPH_0001_2.wav").read_bytes() == b"ORPH_WAV"
        assert (dest / "ORPH_0001_2.cwx").read_bytes() == b"NEW_CWX"

        # 10. Identical WAV with different .cwx -> preserve first .cwx, allocate _2 pair, idempotent on re-sync
        (mp / "record" / "SAME_0001.wav").write_bytes(b"IDENTICAL_AUDIO")
        (mp / "record" / "SAME_0001.cwx").write_bytes(b"CWX_V1")
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        (mp / "record" / "SAME_0001.wav").write_bytes(b"IDENTICAL_AUDIO")
        (mp / "record" / "SAME_0001.cwx").write_bytes(b"CWX_V2")
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert (dest / "SAME_0001.wav").read_bytes() == b"IDENTICAL_AUDIO"
        assert (dest / "SAME_0001.cwx").read_bytes() == b"CWX_V1"
        assert (dest / "SAME_0001_2.wav").read_bytes() == b"IDENTICAL_AUDIO"
        assert (dest / "SAME_0001_2.cwx").read_bytes() == b"CWX_V2"
        # Re-syncing V2 is deduplicated idempotently without creating _3
        (mp / "record" / "SAME_0001.wav").write_bytes(b"IDENTICAL_AUDIO")
        (mp / "record" / "SAME_0001.cwx").write_bytes(b"CWX_V2")
        usb_sync.sync_recordings(mp, dest, delete_after_sync=True)
        assert not (dest / "SAME_0001_3.wav").exists()

        # 11. Concurrent syncs from two mounts into one dest with colliding basename -> both survive
        mp2 = root / "mnt2"
        (mp2 / "record").mkdir(parents=True)
        (mp / "record" / "CONC_0001.wav").write_bytes(b"CONC_AUDIO_1")
        (mp / "record" / "CONC_0001.cwx").write_bytes(b"CONC_CWX_1")
        (mp2 / "record" / "CONC_0001.wav").write_bytes(b"CONC_AUDIO_2")
        (mp2 / "record" / "CONC_0001.cwx").write_bytes(b"CONC_CWX_2")
        conc_errs: list[BaseException] = []
        barrier = threading.Barrier(2)
        def _conc_sync(src_mp: Path) -> None:
            try:
                barrier.wait(timeout=5.0)
                usb_sync.sync_recordings(src_mp, dest, delete_after_sync=True)
            except BaseException as exc:
                conc_errs.append(exc)
        t1 = threading.Thread(target=_conc_sync, args=(mp,))
        t2 = threading.Thread(target=_conc_sync, args=(mp2,))
        t1.start()
        t2.start()
        t1.join(timeout=10.0)
        t2.join(timeout=10.0)
        assert not t1.is_alive() and not t2.is_alive() and not conc_errs, conc_errs
        got_pairs = {
            ((dest / "CONC_0001.wav").read_bytes(), (dest / "CONC_0001.cwx").read_bytes()),
            ((dest / "CONC_0001_2.wav").read_bytes(), (dest / "CONC_0001_2.cwx").read_bytes()),
        }
        assert got_pairs == {(b"CONC_AUDIO_1", b"CONC_CWX_1"), (b"CONC_AUDIO_2", b"CONC_CWX_2")}
        assert not [p for p in dest.iterdir() if p.name.startswith(".")]

        # 12. Case-insensitive .CWX in dest_dir (already_archived conflict, matching uppercase .CWX, and orphan .CWX)
        dest_uc = root / "dest_upper_cwx"
        mp_uc = root / "mnt_upper_cwx"
        (mp_uc / "record").mkdir(parents=True)
        dest_uc.mkdir()

        # 12a. Identical WAV + matching uppercase .CWX -> already_archived without writing duplicate lowercase .cwx
        (dest_uc / "REC_0001.WAV").write_bytes(b"UC_AUDIO")
        (dest_uc / "REC_0001.CWX").write_bytes(b"OLD_UPPER_CWX")
        (mp_uc / "record" / "REC_0001.WAV").write_bytes(b"UC_AUDIO")
        (mp_uc / "record" / "REC_0001.CWX").write_bytes(b"OLD_UPPER_CWX")
        usb_sync.sync_recordings(mp_uc, dest_uc, delete_after_sync=True)
        assert sorted(p.name for p in dest_uc.iterdir()) == ["REC_0001.CWX", "REC_0001.WAV"]
        assert not (mp_uc / "record" / "REC_0001.WAV").exists()
        assert not (mp_uc / "record" / "REC_0001.CWX").exists()

        # 12b. Identical WAV + conflicting uppercase .CWX -> must allocate _2 pair instead of writing REC_0001.cwx alongside REC_0001.CWX
        (mp_uc / "record" / "REC_0001.WAV").write_bytes(b"UC_AUDIO")
        (mp_uc / "record" / "REC_0001.CWX").write_bytes(b"NEW_UPPER_CWX")
        usb_sync.sync_recordings(mp_uc, dest_uc, delete_after_sync=True)
        assert sorted(p.name for p in dest_uc.iterdir()) == [
            "REC_0001.CWX", "REC_0001.WAV", "REC_0001_2.WAV", "REC_0001_2.cwx",
        ]
        assert (dest_uc / "REC_0001.CWX").read_bytes() == b"OLD_UPPER_CWX"
        assert (dest_uc / "REC_0001_2.CWX" if (dest_uc / "REC_0001_2.CWX").exists() else dest_uc / "REC_0001_2.cwx").read_bytes() == b"NEW_UPPER_CWX"

        # 12c. Orphan uppercase .CWX in dest_dir -> preserved, new WAV+CWX gets _2 pair
        (dest_uc / "ORPH_UC.CWX").write_bytes(b"ORPHAN_UPPER")
        (mp_uc / "record" / "ORPH_UC.wav").write_bytes(b"ORPH_UC_WAV")
        (mp_uc / "record" / "ORPH_UC.cwx").write_bytes(b"ORPH_UC_NEW_CWX")
        usb_sync.sync_recordings(mp_uc, dest_uc, delete_after_sync=True)
        assert (dest_uc / "ORPH_UC.CWX").read_bytes() == b"ORPHAN_UPPER"
        assert not (dest_uc / "ORPH_UC.wav").exists() and not (dest_uc / "ORPH_UC.cwx").exists()
        assert (dest_uc / "ORPH_UC_2.wav").read_bytes() == b"ORPH_UC_WAV"
        assert (dest_uc / "ORPH_UC_2.cwx").read_bytes() == b"ORPH_UC_NEW_CWX"
    print("[PASS] usb_sync.py collision, .cwx sidecar sync/delete, deduplication & alias-path safety")


def _make_fake_sys_block_dev(
    sys_block_root: Path,
    disk_name: str,
    part_name: str,
    vid: str,
    pid: str,
) -> None:
    usb_node = sys_block_root.parent / f"usb_{disk_name}"
    target_dir = usb_node / "host0" / "block"
    target_dir.mkdir(parents=True, exist_ok=True)
    (usb_node / "idVendor").write_text(f"{vid}\n", encoding="ascii")
    (usb_node / "idProduct").write_text(f"{pid}\n", encoding="ascii")
    disk_dir = sys_block_root / disk_name
    disk_dir.mkdir(parents=True, exist_ok=True)
    (disk_dir / "device").symlink_to(usb_node)
    part_dir = sys_block_root / part_name
    part_dir.mkdir(parents=True, exist_ok=True)
    (part_dir / "device").symlink_to(usb_node)


def test_usb_sync_volume_autodetect() -> None:
    with tempfile.TemporaryDirectory(prefix="test_usb_autodet_") as td:
        root = Path(td)
        sys_block = root / "sys_block"
        sys_block.mkdir()

        mp_generic = root / "mp_generic"
        (mp_generic / "record").mkdir(parents=True)
        mp_vfat = root / "mp_vfat"
        (mp_vfat / "record").mkdir(parents=True)
        mp_openfw = root / "mp_openfw"
        mp_openfw.mkdir(parents=True)
        mp_stock = root / "mp_stock"
        (mp_stock / "record").mkdir(parents=True)

        _make_fake_sys_block_dev(sys_block, "sda", "sda1", "0bda", "0129")
        _make_fake_sys_block_dev(sys_block, "sdb", "sdb1", "301a", "2801")
        _make_fake_sys_block_dev(sys_block, "sdc", "sdc1", "1209", "0001")
        _make_fake_sys_block_dev(sys_block, "sdd", "sdd1", "301a", "2801")

        fake_lsblk = {"blockdevices": []}
        orig_check_output = usb_sync.subprocess.check_output
        usb_sync.subprocess.check_output = lambda *a, **kw: json.dumps(fake_lsblk)  # type: ignore[assignment]
        try:
            # 1. Generic CARDREADER (0bda:0129) with mounted exFAT + record/ -> rejected
            fake_lsblk = {
                "blockdevices": [{
                    "name": "sda", "kname": "sda", "vendor": "Generic", "model": "CARDREADER",
                    "children": [{"name": "sda1", "kname": "sda1", "fstype": "exfat", "mountpoint": str(mp_generic)}],
                }]
            }
            assert usb_sync.find_recorder_mountpoint(sys_block_root=sys_block) is None

            # 2. Valid VID/PID with non-exFAT (vfat) child + record/ -> rejected
            fake_lsblk = {
                "blockdevices": [{
                    "name": "sdb", "kname": "sdb", "vendor": "SMTLINK", "model": "CARDREADER",
                    "children": [{"name": "sdb1", "kname": "sdb1", "fstype": "vfat", "mountpoint": str(mp_vfat)}],
                }]
            }
            assert usb_sync.find_recorder_mountpoint(sys_block_root=sys_block) is None

            # 3. Valid VID/PID (1209:0001) with exFAT missing record/ -> require_record enforces uniformly
            fake_lsblk = {
                "blockdevices": [{
                    "name": "sdc", "kname": "sdc", "vendor": "Cassini", "model": "OpenFW",
                    "children": [{"name": "sdc1", "kname": "sdc1", "fstype": "exfat", "mountpoint": str(mp_openfw)}],
                }]
            }
            assert usb_sync.find_recorder_mountpoint(require_record=True, sys_block_root=sys_block) is None
            assert usb_sync.find_recorder_mountpoint(require_record=False, sys_block_root=sys_block) == mp_openfw

            # 4. Two valid readers (1209:0001 + 301a:2801) -> RuntimeError (ambiguous)
            fake_lsblk = {
                "blockdevices": [
                    {
                        "name": "sdc", "kname": "sdc", "vendor": "Cassini", "model": "OpenFW",
                        "children": [{"name": "sdc1", "kname": "sdc1", "fstype": "exfat", "mountpoint": str(mp_openfw)}],
                    },
                    {
                        "name": "sdd", "kname": "sdd", "vendor": "SMTLINK", "model": "CARDREADER",
                        "children": [{"name": "sdd1", "kname": "sdd1", "fstype": "exfat", "mountpoint": str(mp_stock)}],
                    },
                ]
            }
            saw_ambig = False
            try:
                usb_sync.find_recorder_mountpoint(require_record=False, sys_block_root=sys_block)
            except RuntimeError:
                saw_ambig = True
            assert saw_ambig, "Expected RuntimeError on two matching recorder volumes"
        finally:
            usb_sync.subprocess.check_output = orig_check_output  # type: ignore[assignment]
    print("[PASS] usb_sync.py strict VID/PID + exFAT + require_record + ambiguity autodetection")


def _make_mbr_exfat_image(td: Path, total_sec: int = 4096, p1_start: int = 64) -> tuple[Path, int]:
    p1_size = total_sec - p1_start
    part_img = td / "part.img"
    disk_img = td / "disk.img"
    subprocess.run(
        ["dd", "if=/dev/zero", f"of={part_img}", "bs=512", f"count={p1_size}", "status=none"],
        check=True,
    )
    mkfs = shutil.which("mkfs.exfat") or "/usr/sbin/mkfs.exfat"
    subprocess.run([mkfs, "-q", "-b", "4096", "-c", "4096", str(part_img)], check=True)
    pb = bytearray(part_img.read_bytes())
    for base in (0, 12):
        off = base * 512
        struct.pack_into("<Q", pb, off + 0x40, p1_start)
        cs = fix_exfat_boundary.exfat_vbr_checksum(bytes(pb[off : off + 11 * 512]))
        pb[off + 11 * 512 : off + 12 * 512] = struct.pack("<I", cs) * 128
    mbr = bytearray(512)
    mbr[0x1BE + 4] = 0x07
    struct.pack_into("<II", mbr, 0x1BE + 8, p1_start, p1_size)
    mbr[510:512] = b"\x55\xaa"
    with open(disk_img, "wb") as f:
        f.write(mbr)
        f.write(b"\x00" * ((p1_start - 1) * 512))
        f.write(pb)
    return disk_img, p1_size


def test_fix_exfat_boundary() -> None:
    with tempfile.TemporaryDirectory(prefix="test_exfat_fix_") as td:
        root = Path(td)
        disk_img, p1_size = _make_mbr_exfat_image(root)

        # 1. Mark tail cluster allocated in bitmap -> MUST refuse to shrink
        with open(disk_img, "r+b", buffering=0) as disk:
            disk.seek(64 * 512)
            vbr = disk.read(512)
            vol_off, vol_len, fat_off, fat_len, clus_off, clus_cnt, root_clus = struct.unpack_from(
                "<QQIIIII", vbr, 0x40
            )
            spc = 1 << vbr[0x6D]
            heap_lba = 64 + clus_off
            bmap_cls, bmap_len = fix_exfat_boundary.find_exfat_bitmap(disk, heap_lba, root_clus, spc)
            tail_idx = clus_cnt - 1
            bmap_byte_off = (heap_lba + (bmap_cls - 2) * spc) * 512 + (tail_idx // 8)
            disk.seek(bmap_byte_off)
            orig_b = disk.read(1)[0]
            disk.seek(bmap_byte_off)
            disk.write(bytes([orig_b | (1 << (tail_idx % 8))]))

        refused = False
        try:
            fix_exfat_boundary.fix_device(disk_img, dry_run=False)
        except RuntimeError as exc:
            refused = "ALLOCATED" in str(exc)
        assert refused, "Expected fix_device to refuse shrinking an allocated tail cluster"

        # Restore free tail cluster bit
        with open(disk_img, "r+b", buffering=0) as disk:
            disk.seek(bmap_byte_off)
            disk.write(bytes([orig_b]))

        # 2. dry_run=True must leave the disk image completely untouched
        before_dry = disk_img.read_bytes()
        assert fix_exfat_boundary.parse_args(["/dev/null", "--dry-run"]).dry_run is True
        fix_exfat_boundary.fix_device(disk_img, dry_run=True)
        assert disk_img.read_bytes() == before_dry

        # 3. NoFatChain (flags=0x03) on 0x81 bitmap entry still resolves cleanly
        with open(disk_img, "r+b", buffering=0) as disk:
            bmap_clus, bmap_len, no_fat = fix_exfat_boundary.find_exfat_bitmap_info(disk, heap_lba, root_clus, spc)
            assert bmap_clus >= 2 and bmap_len >= 63 and no_fat is False

        # 4. Clean shrink by 1 cluster
        fix_exfat_boundary.fix_device(disk_img, dry_run=False)
        _, sz1 = struct.unpack_from("<II", disk_img.read_bytes()[:512], 0x1BE + 8)
        assert sz1 == p1_size - 8

        # 5. Second run must be idempotent
        fix_exfat_boundary.fix_device(disk_img, dry_run=False)
        _, sz2 = struct.unpack_from("<II", disk_img.read_bytes()[:512], 0x1BE + 8)
        assert sz2 == sz1
    print("[PASS] fix_exfat_boundary.py allocated-tail refusal, dry-run, shrink, and idempotency")


def test_rf_audio_check() -> None:
    try:
        import numpy  # noqa: F401
    except ImportError:
        print("[SKIP] rf_audio_check.py self-test (numpy not installed)")
        return
    import rf_audio_check  # noqa: E402

    assert rf_audio_check.self_test() == 0, "rf_audio_check self-test failed"
    print("[PASS] rf_audio_check.py synthetic self-test")


def _build_valid_test_2m_image(
    firm_pad_bytes: bytes = b"=== Zirmeto OpenFW\x00" + (b"\x11\x22\x33\x44" * 1024),
) -> bytes:
    firm_hdr = bytearray(dev_cycle.FIRM_HEADER_SIZE)
    ram_body = (b"\x00" * dev_cycle.FIRM_PAD_SIZE) + firm_pad_bytes
    load_len = min(0x1000, len(ram_body))
    ram_crc = flash_ranges.crc16_ccitt_false(ram_body[:load_len])
    struct.pack_into(
        "<8I",
        firm_hdr,
        0,
        dev_cycle.FIRM_HEADER_SIZE,
        0,
        0,
        0,
        dev_cycle.FIRM_RAM_LOAD,
        dev_cycle.FIRM_RAM_LOAD | 1,
        load_len,
        ram_crc,
    )
    firm = bytes(firm_hdr) + ram_body
    img = bytearray(b"\xff" * 0x20000)
    img[dev_cycle.FIRM_PART_OFF : dev_cycle.FIRM_PART_OFF + len(firm)] = firm
    pt_crc = flash_ranges.crc16_ccitt_false(firm)
    struct.pack_into("<III", img, dev_cycle.PARTITION_TABLE_OFF, 2, 0, 0)
    struct.pack_into(
        "<4sIIH",
        img,
        dev_cycle.PARTITION_TABLE_OFF + 0x10,
        b"FIRM",
        dev_cycle.FIRM_PART_OFF,
        len(firm),
        pt_crc,
    )
    return bytes(img)


def test_dev_cycle_preflight_unmount_retry_and_pid_guard() -> None:
    with tempfile.TemporaryDirectory(prefix="test_dev_cycle_ops_") as td:
        root = Path(td)
        valid_img = _build_valid_test_2m_image()
        img_path = root / "fw_2m.bin"
        firm_bin_path = root / "open_fw_firm.bin"
        firm_bin_path.write_bytes(b"FIRM_FALLBACK_MUST_NOT_BE_USED" * 100)

        # Spy counters for all device operations
        counts = {"dfu_reboots": 0, "openfw_opens": 0, "bootrom_opens": 0, "erases": 0, "writes": 0}

        orig_img_2m = dev_cycle.IMAGE_2M
        orig_firm_bin = dev_cycle.FIRM_BIN
        orig_require_mode = dev_cycle.require_unique_usb_mode
        orig_detect_devs = dev_cycle.detect_usb_devices
        orig_open_retry = dev_cycle.open_openfw_with_retry
        orig_open_br = dev_cycle.flash_ranges.open_bootrom_client
        orig_exec_plan = dev_cycle.flash_ranges.execute_flash_plan
        orig_open_live = dev_cycle.openfw_usb.open_live_transport
        orig_sleep = dev_cycle.time.sleep

        class _SpyBootrom(flash_ranges.BootromFlashClient):
            def erase_4k(self, offset: int) -> None:
                counts["erases"] += 1
            def write_page(self, offset: int, data: bytes) -> None:
                counts["writes"] += 1

        def _spy_open_br(*a, **kw):
            counts["bootrom_opens"] += 1
            return _SpyBootrom()

        def _spy_exec_plan(client, image, ranges, **kw):
            counts["erases"] += 1
            counts["writes"] += 1
            return {"ranges": len(ranges), "sectors_erased": 1, "chunks_written": 1, "bytes_written": 4096, "bytes_verified": 4096}

        def _spy_open_retry(*a, **kw):
            counts["openfw_opens"] += 1
            raise AssertionError("Should not open OpenFW during invalid-image test")

        # 1. R5-1: Negative image validation cases -> ZERO device ops
        dev_cycle.IMAGE_2M = img_path
        dev_cycle.FIRM_BIN = firm_bin_path
        dev_cycle.require_unique_usb_mode = lambda *a, **kw: "DFU"  # type: ignore[assignment]
        dev_cycle.open_openfw_with_retry = _spy_open_retry  # type: ignore[assignment]
        dev_cycle.flash_ranges.open_bootrom_client = _spy_open_br  # type: ignore[assignment]
        dev_cycle.flash_ranges.execute_flash_plan = _spy_exec_plan  # type: ignore[assignment]
        dev_cycle.time.sleep = lambda _s: None  # type: ignore[assignment]
        try:
            bad_cases: list[tuple[str, bytes]] = []
            # Invalid pt_magic even with FIRM_BIN present on disk
            b_magic = bytearray(valid_img)
            b_magic[dev_cycle.PARTITION_TABLE_OFF + 0x10 : dev_cycle.PARTITION_TABLE_OFF + 0x14] = b"XXXX"
            bad_cases.append(("bad_magic", bytes(b_magic)))
            # Wrong pt_off
            b_off = bytearray(valid_img)
            struct.pack_into("<I", b_off, dev_cycle.PARTITION_TABLE_OFF + 0x14, 0x00F000)
            bad_cases.append(("bad_off", bytes(b_off)))
            # pt_len < 0x430
            b_len = bytearray(valid_img)
            struct.pack_into("<I", b_len, dev_cycle.PARTITION_TABLE_OFF + 0x18, 0x200)
            bad_cases.append(("bad_pt_len", bytes(b_len)))
            # Truncated image (< pt_off + pt_len and < aligned end)
            _, pt_off, pt_len = struct.unpack_from("<4sII", valid_img, dev_cycle.PARTITION_TABLE_OFF + 0x10)
            bad_cases.append(("trunc_pt", valid_img[: pt_off + pt_len - 1]))
            start_off, flash_len = dev_cycle.validate_openfw_flash_image(valid_img)
            bad_cases.append(("trunc_aligned", valid_img[: start_off + flash_len - 1]))
            # Bad pt_crc
            b_ptcrc = bytearray(valid_img)
            b_ptcrc[dev_cycle.PARTITION_TABLE_OFF + 0x1C] ^= 0x01
            bad_cases.append(("bad_pt_crc", bytes(b_ptcrc)))
            # Bad FIRM ram_load
            b_rload = bytearray(valid_img)
            struct.pack_into("<I", b_rload, dev_cycle.FIRM_PART_OFF + 0x10, 0x00800000)
            struct.pack_into("<H", b_rload, dev_cycle.PARTITION_TABLE_OFF + 0x1C, flash_ranges.crc16_ccitt_false(bytes(b_rload[pt_off : pt_off + pt_len])))
            bad_cases.append(("bad_ram_load", bytes(b_rload)))
            # Bad FIRM ram_crc
            b_rcrc = bytearray(valid_img)
            b_rcrc[dev_cycle.FIRM_PART_OFF + 0x1C] ^= 0x01
            struct.pack_into("<H", b_rcrc, dev_cycle.PARTITION_TABLE_OFF + 0x1C, flash_ranges.crc16_ccitt_false(bytes(b_rcrc[pt_off : pt_off + pt_len])))
            bad_cases.append(("bad_ram_crc", bytes(b_rcrc)))
            # CRC-correct entry_addr outside RAM load window (0xffffffff)
            b_bad_entry = bytearray(valid_img)
            struct.pack_into("<I", b_bad_entry, dev_cycle.FIRM_PART_OFF + 0x14, 0xFFFFFFFF)
            bad_e_load_len = struct.unpack_from("<I", b_bad_entry, dev_cycle.FIRM_PART_OFF + 0x18)[0]
            struct.pack_into(
                "<H",
                b_bad_entry,
                dev_cycle.PARTITION_TABLE_OFF + 0x1C,
                flash_ranges.crc16_ccitt_false(bytes(b_bad_entry[pt_off : pt_off + pt_len])),
            )
            bad_cases.append(("crc_valid_bad_entry_addr", bytes(b_bad_entry)))
            # CRC-correct load_len exceeding FIRM_MAX_RAM (0x28000)
            huge_firm = bytearray(dev_cycle.FIRM_HEADER_SIZE + dev_cycle.FIRM_MAX_RAM + 0x100)
            huge_load_len = dev_cycle.FIRM_MAX_RAM + 4
            huge_ram_crc = flash_ranges.crc16_ccitt_false(bytes(huge_firm[dev_cycle.FIRM_HEADER_SIZE : dev_cycle.FIRM_HEADER_SIZE + huge_load_len]))
            struct.pack_into(
                "<8I",
                huge_firm,
                0,
                dev_cycle.FIRM_HEADER_SIZE,
                0,
                0,
                0,
                dev_cycle.FIRM_RAM_LOAD,
                dev_cycle.FIRM_RAM_LOAD | 1,
                huge_load_len,
                huge_ram_crc,
            )
            b_huge = bytearray(b"\xff" * 0x40000)
            b_huge[dev_cycle.FIRM_PART_OFF : dev_cycle.FIRM_PART_OFF + len(huge_firm)] = huge_firm
            struct.pack_into("<III", b_huge, dev_cycle.PARTITION_TABLE_OFF, 2, 0, 0)
            struct.pack_into(
                "<4sIIH",
                b_huge,
                dev_cycle.PARTITION_TABLE_OFF + 0x10,
                b"FIRM",
                dev_cycle.FIRM_PART_OFF,
                len(huge_firm),
                flash_ranges.crc16_ccitt_false(bytes(huge_firm)),
            )
            bad_cases.append(("crc_valid_excess_load_len", bytes(b_huge)))
            # Erased partition-table header (0xFFFFFFFF count/version) even with valid FIRM entry
            b_erased_pt = bytearray(valid_img)
            b_erased_pt[dev_cycle.PARTITION_TABLE_OFF : dev_cycle.PARTITION_TABLE_OFF + 0x10] = b"\xff" * 16
            bad_cases.append(("erased_pt_hdr", bytes(b_erased_pt)))
            # LOGS=0 image lacking "=== Zirmeto OpenFW" banner -> MUST refuse to flash developer device (AGENTS.md)
            bad_cases.append(("logs0_no_banner", _build_valid_test_2m_image(b"\x11\x22\x33\x44" * 1024)))

            flash_args = argparse.Namespace(build=False, no_verify=False, no_reboot=True, provision_sd=False)
            for label, payload in bad_cases:
                img_path.write_bytes(payload)
                saw_val_err = False
                try:
                    dev_cycle.cmd_flash(flash_args)
                except ValueError:
                    saw_val_err = label != "logs0_no_banner"
                except SystemExit as exc:
                    saw_val_err = label == "logs0_no_banner" and "Refusing to flash LOGS=0" in str(exc)
                assert saw_val_err, f"Expected rejection for {label}"
                assert all(v == 0 for v in counts.values()), f"Device ops occurred for {label}: {counts}"
        finally:
            dev_cycle.IMAGE_2M = orig_img_2m
            dev_cycle.FIRM_BIN = orig_firm_bin
            dev_cycle.require_unique_usb_mode = orig_require_mode
            dev_cycle.open_openfw_with_retry = orig_open_retry
            dev_cycle.flash_ranges.open_bootrom_client = orig_open_br
            dev_cycle.flash_ranges.execute_flash_plan = orig_exec_plan
            dev_cycle.time.sleep = orig_sleep

        # 2. R5-14: open_openfw_with_retry retries DeviceNotFoundError, fails fast on DevicePermissionError
        attempts = [0]
        def _retry_then_ok(**kw):
            attempts[0] += 1
            if attempts[0] < 3:
                raise openfw_usb.DeviceNotFoundError("not ready yet")
            return openfw_usb._MockOpenFwTransport()
        dev_cycle.openfw_usb.open_live_transport = _retry_then_ok  # type: ignore[assignment]
        dev_cycle.time.sleep = lambda _s: None  # type: ignore[assignment]
        try:
            cli = dev_cycle.open_openfw_with_retry(timeout_s=2.0)
            assert attempts[0] == 3 and cli.get_info().magic == openfw_usb.INFO_MAGIC
            cli.close()
        finally:
            dev_cycle.openfw_usb.open_live_transport = orig_open_live
            dev_cycle.time.sleep = orig_sleep

        perm_attempts = [0]
        def _perm_denied(**kw):
            perm_attempts[0] += 1
            raise openfw_usb.DevicePermissionError("EACCES")
        dev_cycle.openfw_usb.open_live_transport = _perm_denied  # type: ignore[assignment]
        dev_cycle.time.sleep = lambda _s: (_ for _ in ()).throw(AssertionError("Must not sleep on DevicePermissionError"))  # type: ignore[assignment]
        saw_perm = False
        try:
            dev_cycle.open_openfw_with_retry(timeout_s=2.0)
        except openfw_usb.DevicePermissionError:
            saw_perm = True
        finally:
            dev_cycle.openfw_usb.open_live_transport = orig_open_live
            dev_cycle.time.sleep = orig_sleep
        assert saw_perm and perm_attempts[0] == 1

        # Also test actual LibUsbCtypesBulkTransport LIBUSB_ERROR_ACCESS (-3) -> DevicePermissionError
        import ctypes as _ctypes
        class _FakeFn:
            def __init__(self, fn) -> None:
                self._fn = fn
                self.argtypes: list[Any] = []
                self.restype: Any = None
            def __call__(self, *a):
                return self._fn(*a)
        _keep_dev_arr = (_ctypes.c_void_p * 1)(0x1234)
        class _FakeLibUsb:
            def __init__(self) -> None:
                self.libusb_init = _FakeFn(lambda _p: 0)
                self.libusb_exit = _FakeFn(lambda _ctx: None)
                def _get_list(_ctx, out_pp):
                    _ctypes.cast(out_pp, _ctypes.POINTER(_ctypes.c_void_p))[0] = _ctypes.cast(_keep_dev_arr, _ctypes.c_void_p).value
                    return 1
                self.libusb_get_device_list = _FakeFn(_get_list)
                self.libusb_free_device_list = _FakeFn(lambda _l, _u: None)
                def _get_desc(_dev, buf_ptr):
                    addr = buf_ptr.value if hasattr(buf_ptr, "value") else buf_ptr
                    arr = (_ctypes.c_ubyte * 18).from_address(addr)
                    arr[8], arr[9] = 0x09, 0x12
                    arr[10], arr[11] = 0x01, 0x00
                    return 0
                self.libusb_get_device_descriptor = _FakeFn(_get_desc)
                self.libusb_open = _FakeFn(lambda _dev, _h: -3)  # LIBUSB_ERROR_ACCESS
                self.libusb_open_device_with_vid_pid = _FakeFn(lambda *a: 0)
                self.libusb_kernel_driver_active = _FakeFn(lambda *a: 0)
                self.libusb_detach_kernel_driver = _FakeFn(lambda *a: 0)
                self.libusb_attach_kernel_driver = _FakeFn(lambda *a: 0)
                self.libusb_claim_interface = _FakeFn(lambda *a: 0)
                self.libusb_release_interface = _FakeFn(lambda *a: 0)
                self.libusb_bulk_transfer = _FakeFn(lambda *a: -1)
                self.libusb_close = _FakeFn(lambda *a: None)
                self.libusb_get_device = _FakeFn(lambda *a: 0)
                self.libusb_control_transfer = _FakeFn(lambda *a: -1)
        orig_cdll = openfw_usb.ctypes.CDLL
        orig_find_sg = openfw_usb.find_sg_device
        openfw_usb.ctypes.CDLL = lambda _name: _FakeLibUsb()  # type: ignore[assignment]
        openfw_usb.find_sg_device = lambda *a, **k: None  # type: ignore[assignment]
        saw_ctypes_perm = False
        try:
            openfw_usb.open_live_transport()
        except openfw_usb.DevicePermissionError:
            saw_ctypes_perm = True
        finally:
            openfw_usb.ctypes.CDLL = orig_cdll  # type: ignore[assignment]
            openfw_usb.find_sg_device = orig_find_sg  # type: ignore[assignment]
        assert saw_ctypes_perm, "LIBUSB_ERROR_ACCESS (-3) must map to DevicePermissionError"

        # Also test mocked PyUsbBulkTransport EACCES (USBError errno=EACCES / backend_error_code=-3) -> DevicePermissionError
        import errno as _errno
        import types as _pyusb_types

        class _FakePyUsbError(OSError):
            def __init__(self, msg: str, error_code: int | None = None, err_no: int | None = None) -> None:
                super().__init__(err_no, msg)
                self.backend_error_code = error_code

        fake_pyusb_pkg = _pyusb_types.ModuleType("usb")
        fake_pyusb_core = _pyusb_types.ModuleType("usb.core")
        fake_pyusb_util = _pyusb_types.ModuleType("usb.util")
        fake_pyusb_core.USBError = _FakePyUsbError  # type: ignore[attr-defined]
        class _FakePyUsbDev:
            def is_kernel_driver_active(self, _intf: int) -> bool:
                return False
        fake_pyusb_core.find = lambda idVendor=0, idProduct=0: _FakePyUsbDev()  # type: ignore[attr-defined]
        def _deny_claim(_dev: Any, _intf: int) -> None:
            raise _FakePyUsbError("Access denied (insufficient permissions)", -3, _errno.EACCES)
        fake_pyusb_util.claim_interface = _deny_claim  # type: ignore[attr-defined]
        fake_pyusb_util.release_interface = lambda _d, _i: None  # type: ignore[attr-defined]
        fake_pyusb_pkg.core = fake_pyusb_core  # type: ignore[attr-defined]
        fake_pyusb_pkg.util = fake_pyusb_util  # type: ignore[attr-defined]

        orig_pyusb_mods = {k: sys.modules.get(k) for k in ("usb", "usb.core", "usb.util")}
        orig_libusb_cls = openfw_usb.LibUsbCtypesBulkTransport
        openfw_usb.find_sg_device = lambda *a, **k: None  # type: ignore[assignment]
        class _MissingLibUsb:
            def __init__(self, *a: Any, **k: Any) -> None:
                raise FileNotFoundError("no libusb")
        openfw_usb.LibUsbCtypesBulkTransport = _MissingLibUsb  # type: ignore[assignment,misc]
        sys.modules["usb"] = fake_pyusb_pkg
        sys.modules["usb.core"] = fake_pyusb_core
        sys.modules["usb.util"] = fake_pyusb_util
        saw_pyusb_perm = False
        try:
            openfw_usb.open_live_transport()
        except openfw_usb.DevicePermissionError:
            saw_pyusb_perm = True
        finally:
            openfw_usb.LibUsbCtypesBulkTransport = orig_libusb_cls  # type: ignore[assignment,misc]
            openfw_usb.find_sg_device = orig_find_sg  # type: ignore[assignment]
            for k, v in orig_pyusb_mods.items():
                if v is None:
                    sys.modules.pop(k, None)
                else:
                    sys.modules[k] = v
        assert saw_pyusb_perm, "PyUsbBulkTransport EACCES USBError must map to DevicePermissionError"

        # Also test PyUsbBulkTransport ENODEV (-4), ENOENT, NoBackendError -> DeviceNotFoundError (+ retry), while EBUSY (-6) stays distinct
        class _FakeNoBackendError(ValueError):
            pass

        fake_pyusb_core.NoBackendError = _FakeNoBackendError  # type: ignore[attr-defined]
        openfw_usb.find_sg_device = lambda *a, **k: None  # type: ignore[assignment]
        openfw_usb.LibUsbCtypesBulkTransport = _MissingLibUsb  # type: ignore[assignment,misc]
        sys.modules["usb"] = fake_pyusb_pkg
        sys.modules["usb.core"] = fake_pyusb_core
        sys.modules["usb.util"] = fake_pyusb_util
        try:
            for stage in ("find", "active", "detach", "claim", "find_nobackend", "find_code_only"):
                class _StageDev:
                    def __init__(self, st: str) -> None:
                        self._st = st
                        self.reattached = False
                    def is_kernel_driver_active(self, _intf: int) -> bool:
                        if self._st == "active":
                            raise _FakePyUsbError("No such device", -4, _errno.ENODEV)
                        return self._st in ("detach", "claim")
                    def detach_kernel_driver(self, _intf: int) -> None:
                        if self._st == "detach":
                            raise _FakePyUsbError("No such device", -4, _errno.ENODEV)
                    def attach_kernel_driver(self, _intf: int) -> None:
                        self.reattached = True
                if stage == "find":
                    fake_pyusb_core.find = lambda idVendor=0, idProduct=0: (_ for _ in ()).throw(_FakePyUsbError("No such device", -4, _errno.ENODEV))  # type: ignore[attr-defined]
                elif stage == "find_code_only":
                    fake_pyusb_core.find = lambda idVendor=0, idProduct=0: (_ for _ in ()).throw(_FakePyUsbError("No such device", -4, None))  # type: ignore[attr-defined]
                elif stage == "find_nobackend":
                    fake_pyusb_core.find = lambda idVendor=0, idProduct=0: (_ for _ in ()).throw(_FakeNoBackendError("No backend available"))  # type: ignore[attr-defined]
                else:
                    fake_pyusb_core.find = lambda idVendor=0, idProduct=0, _st=stage: _StageDev(_st)  # type: ignore[attr-defined]
                if stage == "claim":
                    fake_pyusb_util.claim_interface = lambda _d, _i: (_ for _ in ()).throw(_FakePyUsbError("No such device", -4, _errno.ENODEV))  # type: ignore[attr-defined]
                else:
                    fake_pyusb_util.claim_interface = lambda _d, _i: None  # type: ignore[attr-defined]

                saw_not_found = False
                try:
                    openfw_usb.open_live_transport()
                except openfw_usb.DeviceNotFoundError:
                    saw_not_found = True
                assert saw_not_found, f"PyUsbBulkTransport stage={stage} ENODEV/-4 must raise DeviceNotFoundError"

            # dev_cycle.open_openfw_with_retry retries transient PyUsbBulkTransport ENODEV across find/detach/claim
            retry_errs = [
                ("find", _FakePyUsbError("No such device", -4, _errno.ENODEV)),
                ("detach", _FakePyUsbError("No such device", -4, _errno.ENODEV)),
                ("claim", _FakePyUsbError("No such device", -4, _errno.ENODEV)),
            ]
            class _FakeEp:
                def __init__(self, addr: int) -> None:
                    self.bEndpointAddress = addr
            class _RetryDev:
                def __init__(self, st: str | None, err: Exception | None) -> None:
                    self._st = st
                    self._err = err
                def is_kernel_driver_active(self, _intf: int) -> bool:
                    return self._st == "detach"
                def detach_kernel_driver(self, _intf: int) -> None:
                    if self._st == "detach" and self._err is not None:
                        raise self._err
                def attach_kernel_driver(self, _intf: int) -> None:
                    pass
                def get_active_configuration(self) -> dict[tuple[int, int], list[_FakeEp]]:
                    return {(0, 0): [_FakeEp(0x02), _FakeEp(0x82)]}
            retry_idx = [0]
            def _retry_find(idVendor=0, idProduct=0):
                idx = retry_idx[0]
                retry_idx[0] += 1
                if idx < len(retry_errs):
                    st, err = retry_errs[idx]
                    if st == "find":
                        raise err
                    return _RetryDev(st, err)
                return _RetryDev(None, None)
            def _retry_claim(dev: Any, _intf: int) -> None:
                if getattr(dev, "_st", None) == "claim" and getattr(dev, "_err", None) is not None:
                    raise dev._err
            fake_pyusb_core.find = _retry_find  # type: ignore[attr-defined]
            fake_pyusb_util.claim_interface = _retry_claim  # type: ignore[attr-defined]
            fake_pyusb_util.ENDPOINT_OUT = 0x00  # type: ignore[attr-defined]
            fake_pyusb_util.ENDPOINT_IN = 0x80  # type: ignore[attr-defined]
            fake_pyusb_util.endpoint_direction = lambda addr: addr & 0x80  # type: ignore[attr-defined]
            fake_pyusb_util.find_descriptor = lambda intf, custom_match=None: next((e for e in intf if custom_match(e)), None)  # type: ignore[attr-defined]
            dev_cycle.time.sleep = lambda _s: None  # type: ignore[assignment]
            retry_cli = dev_cycle.open_openfw_with_retry(timeout_s=2.0)
            assert retry_idx[0] == 4, f"Expected 4 attempts (3 ENODEV + 1 success), got {retry_idx[0]}"
            retry_cli.close()

            # EBUSY (-6) must NOT be misclassified as DevicePermissionError
            fake_pyusb_core.find = lambda idVendor=0, idProduct=0: _StageDev("ok")  # type: ignore[attr-defined]
            fake_pyusb_util.claim_interface = lambda _d, _i: (_ for _ in ()).throw(_FakePyUsbError("Resource busy", -6, _errno.EBUSY))  # type: ignore[attr-defined]
            saw_ebusy = False
            try:
                openfw_usb.open_live_transport()
            except openfw_usb.DevicePermissionError:
                raise AssertionError("EBUSY (-6) must NOT map to DevicePermissionError")
            except _FakePyUsbError as exc:
                saw_ebusy = getattr(exc, "errno", None) == _errno.EBUSY
            assert saw_ebusy, "EBUSY (-6) must propagate distinctly"
        finally:
            dev_cycle.time.sleep = orig_sleep
            openfw_usb.LibUsbCtypesBulkTransport = orig_libusb_cls  # type: ignore[assignment,misc]
            openfw_usb.find_sg_device = orig_find_sg  # type: ignore[assignment]
            for k, v in orig_pyusb_mods.items():
                if v is None:
                    sys.modules.pop(k, None)
                else:
                    sys.modules[k] = v

        # Also verify LibUsbCtypesBulkTransport LIBUSB_ERROR_NO_DEVICE (-4) on detach/claim -> DeviceNotFoundError (and -6 != PermissionError)
        class _FakeLibUsbDetachNoDev(_FakeLibUsb):
            def __init__(self, detach_rc: int, claim_rc: int) -> None:
                super().__init__()
                self.libusb_open = _FakeFn(lambda _dev, out_h: (_ctypes.cast(out_h, _ctypes.POINTER(_ctypes.c_void_p)).__setitem__(0, 0x5678), 0)[1])
                self.libusb_kernel_driver_active = _FakeFn(lambda *a: 1 if detach_rc != 0 else 0)
                self.libusb_detach_kernel_driver = _FakeFn(lambda *a: detach_rc)
                self.libusb_claim_interface = _FakeFn(lambda *a: claim_rc)
        for d_rc, c_rc in ((-4, 0), (0, -4)):
            openfw_usb.ctypes.CDLL = lambda _name, _d=d_rc, _c=c_rc: _FakeLibUsbDetachNoDev(_d, _c)  # type: ignore[assignment]
            openfw_usb.find_sg_device = lambda *a, **k: None  # type: ignore[assignment]
            saw_ctypes_nodev = False
            try:
                openfw_usb.open_live_transport()
            except openfw_usb.DeviceNotFoundError:
                saw_ctypes_nodev = True
            finally:
                openfw_usb.ctypes.CDLL = orig_cdll  # type: ignore[assignment]
                openfw_usb.find_sg_device = orig_find_sg  # type: ignore[assignment]
            assert saw_ctypes_nodev, f"LibUsbCtypesBulkTransport detach={d_rc}/claim={c_rc} must map to DeviceNotFoundError"
        openfw_usb.ctypes.CDLL = lambda _name: _FakeLibUsbDetachNoDev(0, -6)  # type: ignore[assignment]
        openfw_usb.find_sg_device = lambda *a, **k: None  # type: ignore[assignment]
        saw_ctypes_busy = False
        try:
            openfw_usb.open_live_transport()
        except openfw_usb.DevicePermissionError:
            raise AssertionError("LibUsbCtypesBulkTransport LIBUSB_ERROR_BUSY (-6) must NOT map to DevicePermissionError")
        except OSError as exc:
            saw_ctypes_busy = getattr(exc, "errno", None) == _errno.EBUSY
        finally:
            openfw_usb.ctypes.CDLL = orig_cdll  # type: ignore[assignment]
            openfw_usb.find_sg_device = orig_find_sg  # type: ignore[assignment]
        assert saw_ctypes_busy, "LibUsbCtypesBulkTransport LIBUSB_ERROR_BUSY (-6) must propagate as EBUSY"

        # 3. R5-2: cmd_dfu busy-mount abort, lsblk discovery-failure abort, and clean unmount
        sys_block = root / "dfu_sys_block"
        sys_block.mkdir()
        _make_fake_sys_block_dev(sys_block, "sda", "sda1", "1209", "0001")
        mount_state = [[{"name": "sda", "kname": "sda", "children": [{"name": "sda1", "kname": "sda1", "mountpoint": "/run/media/u/OPENFW"}]}]]

        orig_find_mounts = dev_cycle.find_mounted_usb_partitions
        orig_unmount = dev_cycle.unmount_recorder_filesystems
        orig_wait_mode = dev_cycle.wait_for_usb_mode

        # Busy mount -> raises RuntimeError, 0 OpenFW opens / 0 reboots
        busy_opens = [0]
        dev_cycle.require_unique_usb_mode = lambda *a, **kw: "OPENFW"  # type: ignore[assignment]
        dev_cycle.open_openfw_with_retry = lambda *a, **kw: (busy_opens.__setitem__(0, busy_opens[0] + 1), None)[1]  # type: ignore[assignment]
        def _busy_unmount(**kw):
            return dev_cycle.unmount_recorder_filesystems.__wrapped__(**kw) if hasattr(dev_cycle.unmount_recorder_filesystems, "__wrapped__") else orig_unmount(
                sys_block_root=sys_block,
                lsblk_runner=lambda: mount_state[0],
                run_cmd=lambda *a, **k: SimpleNamespace(returncode=1, stdout="", stderr="target is busy"),
                has_udisksctl=False,
            )
        dev_cycle.unmount_recorder_filesystems = _busy_unmount  # type: ignore[assignment]
        saw_busy = False
        try:
            dev_cycle.cmd_dfu(argparse.Namespace(timeout=1.0))
        except RuntimeError as exc:
            saw_busy = "busy" in str(exc) and "/run/media/u/OPENFW" in str(exc)
        finally:
            dev_cycle.require_unique_usb_mode = orig_require_mode
            dev_cycle.open_openfw_with_retry = orig_open_retry
            dev_cycle.unmount_recorder_filesystems = orig_unmount
        assert saw_busy and busy_opens[0] == 0

        # lsblk discovery failure must abort DFU instead of proceeding with empty mount list
        dev_cycle.require_unique_usb_mode = lambda *a, **kw: "OPENFW"  # type: ignore[assignment]
        dev_cycle.open_openfw_with_retry = lambda *a, **kw: (busy_opens.__setitem__(0, busy_opens[0] + 1), None)[1]  # type: ignore[assignment]
        dev_cycle.unmount_recorder_filesystems = lambda **kw: orig_unmount(
            sys_block_root=sys_block,
            lsblk_runner=lambda: (_ for _ in ()).throw(OSError("lsblk unavailable")),
        )  # type: ignore[assignment]
        saw_disc_err = False
        try:
            dev_cycle.cmd_dfu(argparse.Namespace(timeout=1.0))
        except RuntimeError as exc:
            saw_disc_err = "inspect mounted recorder filesystems" in str(exc)
        finally:
            dev_cycle.require_unique_usb_mode = orig_require_mode
            dev_cycle.open_openfw_with_retry = orig_open_retry
            dev_cycle.unmount_recorder_filesystems = orig_unmount
        assert saw_disc_err and busy_opens[0] == 0

        # Malformed lsblk JSON {"blockdevices": null} in production parser must also abort DFU
        orig_lsblk_co = dev_cycle.subprocess.check_output
        dev_cycle.subprocess.check_output = lambda *a, **kw: '{"blockdevices": null}'  # type: ignore[assignment]
        saw_null_lsblk = False
        try:
            dev_cycle.unmount_recorder_filesystems(sys_block_root=sys_block)
        except RuntimeError as exc:
            saw_null_lsblk = "Unexpected lsblk JSON payload" in str(exc)
        finally:
            dev_cycle.subprocess.check_output = orig_lsblk_co  # type: ignore[assignment]
        assert saw_null_lsblk

        # Clean unmount -> unmounts first, then sends REBOOT->DFU
        mock_tr = openfw_usb._MockOpenFwTransport()
        events_seq: list[str] = []
        def _clean_run_cmd(cmd, **kw):
            events_seq.append(f"unmount:{cmd[0]}")
            mount_state[0] = [{"name": "sda", "kname": "sda", "children": [{"name": "sda1", "kname": "sda1", "mountpoint": None}]}]
            return SimpleNamespace(returncode=0, stdout="", stderr="")
        def _clean_unmount(**kw):
            return orig_unmount(
                sys_block_root=sys_block,
                lsblk_runner=lambda: mount_state[0],
                run_cmd=_clean_run_cmd,
                has_udisksctl=False,
            )
        def _spy_open_for_dfu(*a, **kw):
            events_seq.append("openfw_open")
            return openfw_usb.OpenFwUsbClient(mock_tr)
        dev_cycle.require_unique_usb_mode = lambda *a, **kw: "OPENFW"  # type: ignore[assignment]
        dev_cycle.unmount_recorder_filesystems = _clean_unmount  # type: ignore[assignment]
        dev_cycle.open_openfw_with_retry = _spy_open_for_dfu  # type: ignore[assignment]
        dev_cycle.wait_for_usb_mode = lambda *a, **kw: "DFU"  # type: ignore[assignment]
        dev_cycle.time.sleep = lambda _s: None  # type: ignore[assignment]
        try:
            rc_dfu = dev_cycle.cmd_dfu(argparse.Namespace(timeout=1.0))
            assert rc_dfu == 0
            assert events_seq == ["unmount:umount", "openfw_open"]
            assert mock_tr.last_reboot_mode == openfw_usb.REBOOT_MODES["dfu"]
        finally:
            dev_cycle.require_unique_usb_mode = orig_require_mode
            dev_cycle.unmount_recorder_filesystems = orig_unmount
            dev_cycle.open_openfw_with_retry = orig_open_retry
            dev_cycle.wait_for_usb_mode = orig_wait_mode
            dev_cycle.time.sleep = orig_sleep

        # 4. R5-17: Behavioral mocked-transport PID guard tests (stock 301a:2801 only & simultaneous 2800+2801 / 2800+1209:0001)
        img_path.write_bytes(valid_img)
        pid_counts = {"br_open": 0, "br_plan": 0, "ofw_open": 0}
        sys_usb_stock = root / "usb_stock"
        (sys_usb_stock / "1-1").mkdir(parents=True)
        (sys_usb_stock / "1-1" / "idVendor").write_text("301a\n", encoding="ascii")
        (sys_usb_stock / "1-1" / "idProduct").write_text("2801\n", encoding="ascii")

        sys_usb_ambig = root / "usb_ambig"
        (sys_usb_ambig / "1-1").mkdir(parents=True)
        (sys_usb_ambig / "1-1" / "idVendor").write_text("301a\n", encoding="ascii")
        (sys_usb_ambig / "1-1" / "idProduct").write_text("2801\n", encoding="ascii")
        (sys_usb_ambig / "1-2").mkdir(parents=True)
        (sys_usb_ambig / "1-2" / "idVendor").write_text("301a\n", encoding="ascii")
        (sys_usb_ambig / "1-2" / "idProduct").write_text("2800\n", encoding="ascii")

        sys_usb_ambig2 = root / "usb_ambig2"
        (sys_usb_ambig2 / "1-1").mkdir(parents=True)
        (sys_usb_ambig2 / "1-1" / "idVendor").write_text("1209\n", encoding="ascii")
        (sys_usb_ambig2 / "1-1" / "idProduct").write_text("0001\n", encoding="ascii")
        (sys_usb_ambig2 / "1-2").mkdir(parents=True)
        (sys_usb_ambig2 / "1-2" / "idVendor").write_text("301a\n", encoding="ascii")
        (sys_usb_ambig2 / "1-2" / "idProduct").write_text("2800\n", encoding="ascii")

        dev_cycle.IMAGE_2M = img_path
        dev_cycle.flash_ranges.open_bootrom_client = lambda *a, **k: (pid_counts.__setitem__("br_open", pid_counts["br_open"] + 1), None)[1]  # type: ignore[assignment]
        dev_cycle.flash_ranges.execute_flash_plan = lambda *a, **k: (pid_counts.__setitem__("br_plan", pid_counts["br_plan"] + 1), {})[1]  # type: ignore[assignment]
        dev_cycle.openfw_usb.open_live_transport = lambda *a, **k: (pid_counts.__setitem__("ofw_open", pid_counts["ofw_open"] + 1), None)[1]  # type: ignore[assignment]
        dev_cycle.time.sleep = lambda _s: None  # type: ignore[assignment]

        try:
            # Case A: 301a:2801 stock-only
            dev_cycle.detect_usb_devices = lambda sys_usb_root=sys_usb_stock: orig_detect_devs(sys_usb_stock)  # type: ignore[assignment]
            for fn, arg in (
                (dev_cycle.cmd_boot, argparse.Namespace(timeout=0.05)),
                (dev_cycle.cmd_dfu, argparse.Namespace(timeout=0.05)),
            ):
                got_exit = False
                try:
                    fn(arg)
                except SystemExit:
                    got_exit = True
                assert got_exit
            got_tmo = False
            orig_mono = dev_cycle.time.monotonic
            t_box = [0.0]
            def _adv_mono() -> float:
                t_box[0] += 3.0
                return t_box[0]
            dev_cycle.time.monotonic = _adv_mono  # type: ignore[assignment]
            try:
                dev_cycle.cmd_flash(argparse.Namespace(build=False, no_verify=False, no_reboot=True, provision_sd=False))
            except TimeoutError:
                got_tmo = True
            finally:
                dev_cycle.time.monotonic = orig_mono  # type: ignore[assignment]
            assert got_tmo
            assert pid_counts == {"br_open": 0, "br_plan": 0, "ofw_open": 0}, pid_counts

            # Case B: simultaneous 301a:2800 + 301a:2801, and 301a:2800 + 1209:0001
            for amb_root in (sys_usb_ambig, sys_usb_ambig2):
                dev_cycle.detect_usb_devices = lambda _unused=None, r=amb_root: orig_detect_devs(r)  # type: ignore[assignment]
                for fn, arg in (
                    (dev_cycle.cmd_boot, argparse.Namespace(timeout=0.05)),
                    (dev_cycle.cmd_dfu, argparse.Namespace(timeout=0.05)),
                    (dev_cycle.cmd_flash, argparse.Namespace(build=False, no_verify=False, no_reboot=True, provision_sd=False)),
                ):
                    got_exit = False
                    try:
                        fn(arg)
                    except SystemExit:
                        got_exit = True
                    assert got_exit, f"Expected ambiguous SystemExit for {amb_root}"
            assert pid_counts == {"br_open": 0, "br_plan": 0, "ofw_open": 0}, pid_counts
        finally:
            dev_cycle.IMAGE_2M = orig_img_2m
            dev_cycle.detect_usb_devices = orig_detect_devs
            dev_cycle.flash_ranges.open_bootrom_client = orig_open_br
            dev_cycle.flash_ranges.execute_flash_plan = orig_exec_plan
            dev_cycle.openfw_usb.open_live_transport = orig_open_live
            dev_cycle.time.sleep = orig_sleep

        # 5. Mocked usb_rtc_sync._open_openfw_client(): 301a:2801 guard + permission-fatal error
        import types as _types
        fake_usb_mod = _types.ModuleType("usb")
        fake_usb_core = _types.ModuleType("usb.core")
        fake_usb_core.find = lambda idVendor=0, idProduct=0: object() if (idVendor, idProduct) == (0x301A, 0x2801) else None  # type: ignore[attr-defined]
        fake_usb_mod.core = fake_usb_core  # type: ignore[attr-defined]
        orig_usb_mods = {k: sys.modules.get(k) for k in ("usb", "usb.core")}
        sys.modules["usb"] = fake_usb_mod
        sys.modules["usb.core"] = fake_usb_core
        orig_rtc_open = usb_rtc_sync.openfw_usb.open_live_transport
        try:
            usb_rtc_sync.openfw_usb.open_live_transport = lambda *a, **k: (_ for _ in ()).throw(openfw_usb.DeviceNotFoundError("no openfw"))  # type: ignore[assignment]
            got_2801_msg = ""
            try:
                usb_rtc_sync._open_openfw_client()
            except SystemExit as exc:
                got_2801_msg = str(exc)
            assert "301a:2801" in got_2801_msg, got_2801_msg

            usb_rtc_sync.openfw_usb.open_live_transport = lambda *a, **k: (_ for _ in ()).throw(openfw_usb.DevicePermissionError("EACCES_RTC"))  # type: ignore[assignment]
            got_perm_msg = ""
            try:
                usb_rtc_sync._open_openfw_client()
            except SystemExit as exc:
                got_perm_msg = str(exc)
            assert "EACCES_RTC" in got_perm_msg and "301a:2801" not in got_perm_msg, got_perm_msg
        finally:
            usb_rtc_sync.openfw_usb.open_live_transport = orig_rtc_open
            for k, v in orig_usb_mods.items():
                if v is None:
                    sys.modules.pop(k, None)
                else:
                    sys.modules[k] = v

    print("[PASS] dev_cycle.py flash preflight, unmount-before-DFU, retry/perm errors & mocked PID guard")


def test_bootrom_pid_guard_and_selftests() -> None:
    # Runtime PID guard assertions on flash_ranges BootROM clients
    for cls in (flash_ranges.PyUsbBootromClient, flash_ranges.LibUsbCtypesBootromClient):
        for bad_pid in (0x2801, 0x0001):
            rejected = False
            try:
                cls(pid=bad_pid)
            except ValueError:
                rejected = True
            assert rejected, f"Expected {cls.__name__}(pid=0x{bad_pid:04x}) to raise ValueError"

    # usb_rtc_sync.py RTC wire packing
    import datetime as _dt
    sample_dt = _dt.datetime(2026, 11, 25, 14, 30, 45)
    packed = usb_rtc_sync.pack_rtc_time(sample_dt)
    unpacked_dt, wd = usb_rtc_sync.unpack_rtc_time(packed)
    assert len(packed) == 8 and unpacked_dt == sample_dt and wd == sample_dt.weekday()

    # Execute all offline tool self-tests
    for script, flag in (
        ("flash_ranges.py", "--self-test"),
        ("openfw_usb.py", "--self-test"),
        ("dev_cycle.py", "--self-test"),
        ("asr_prep.py", "--self-test"),
        ("cassini_to_device.py", "--self-test"),
        ("sd_provision.py", "--self-test"),
        ("media_to_device.py", "--self-test"),
        ("bt_probe_report.py", "--self-test"),
        ("bt_entropy_unpack.py", "--self-test"),
        ("usb_rtc_sync.py", "--dry-run"),
    ):
        subprocess.run([sys.executable, "-I", str(TOOLS_DIR / script), flag], check=True)
    print("[PASS] AGENTS.md BootROM PID guard & all tool --self-test runners")


def test_sdcard_skeleton_and_provisioning() -> None:
    repo_root = TOOLS_DIR.parent
    sdcard_dir = repo_root / "sdcard"
    sd_provision.validate_sdcard_skeleton(sdcard_dir)

    wavs = [p for p in sdcard_dir.rglob("*") if p.is_file() and p.suffix.lower() == ".wav"]
    assert not wavs, f"Unexpected .wav files in sdcard/: {wavs}"

    for rel in sd_provision.SD_README_REL_PATHS:
        html_txt = (sdcard_dir / rel).read_text(encoding="utf-8")
        assert "<!DOCTYPE html>" in html_txt
        assert '<meta charset="utf-8">' in html_txt
        assert "<style>" in html_txt and "</html>" in html_txt
        assert len(html_txt.encode("utf-8")) < 4096

    with tempfile.TemporaryDirectory(prefix="test_sd_prov_") as td:
        root = Path(td)
        # Missing --mount must fail cleanly without creating directory
        missing_mnt = root / "missing_mnt"
        res_missing = subprocess.run(
            [sys.executable, "-I", str(TOOLS_DIR / "sd_provision.py"), "--mount", str(missing_mnt)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert res_missing.returncode != 0 and not missing_mnt.exists()

        # usb_sync.find_recorder_mountpoint require_record semantics + --provision-only
        empty_mnt = root / "empty_mnt"
        empty_mnt.mkdir()
        assert usb_sync.find_recorder_mountpoint(empty_mnt, require_record=True) is None
        assert usb_sync.find_recorder_mountpoint(empty_mnt, require_record=False) == empty_mnt

        subprocess.run(
            [sys.executable, "-I", str(TOOLS_DIR / "usb_sync.py"), "--mount", str(empty_mnt), "--provision-only"],
            check=True,
        )
        for d in sd_provision.SD_DIRS:
            assert (empty_mnt / d).is_dir()
        for rel in sd_provision.SD_README_REL_PATHS:
            assert (empty_mnt / rel).read_bytes() == (sdcard_dir / rel).read_bytes()

        # Verify all named private files & recordings survive overwrite=False and overwrite=True
        private_seeds = {
            "cassini/settings.bin": b"SETTINGS_KEEP",
            "cassini/last_loc.bin": b"OFL2_KEEP",
            "cassini.key": bytes(range(32)),
            "bt_bonds.bin": b"BT_BONDS_KEEP",
            "record/REC_0001.wav": b"REC_ONLY_1",
            "record/REC_0002.wav": b"REC_ONLY_2",
        }
        for rel_p, payload in private_seeds.items():
            (empty_mnt / rel_p).write_bytes(payload)
        (empty_mnt / "README.html").write_text("CUSTOM_ROOT", encoding="utf-8")
        (empty_mnt / "record" / "README.html").write_text("CUSTOM_REC", encoding="utf-8")

        sd_provision.provision_sd_dir(empty_mnt, overwrite=False, create_root=False)
        assert (empty_mnt / "README.html").read_text(encoding="utf-8") == "CUSTOM_ROOT"
        assert (empty_mnt / "record" / "README.html").read_text(encoding="utf-8") == "CUSTOM_REC"
        for rel_p, payload in private_seeds.items():
            assert (empty_mnt / rel_p).read_bytes() == payload

        sd_provision.provision_sd_dir(empty_mnt, overwrite=True, create_root=False)
        for rel in sd_provision.SD_README_REL_PATHS:
            assert (empty_mnt / rel).read_bytes() == (sdcard_dir / rel).read_bytes()
        for rel_p, payload in private_seeds.items():
            assert (empty_mnt / rel_p).read_bytes() == payload

        # Verify sync_recordings still reads only /record (never /record-ns)
        (empty_mnt / "record-ns" / "EXT_0001.wav").write_bytes(b"EXT_ONLY")
        synced = usb_sync.sync_recordings(empty_mnt, root / "synced_dest", delete_after_sync=False)
        assert sorted(p.name for p in synced) == ["REC_0001.wav", "REC_0002.wav"]
        assert not (root / "synced_dest" / "EXT_0001.wav").exists()

    print("[PASS] sdcard/ skeleton (6 README.html, 0 .wav), sd_provision, & usb_sync --provision-only")


def test_cassini_to_device_mount_record_ns() -> None:
    manifest = {
        "kind": "cassini-portable-meeting",
        "version": 1,
        "meeting": {"id": "m1", "title": "Weekly Sync", "durationMs": 1000},
        "speakers": [{"id": "s0", "label": "Alice"}],
        "transcripts": [{"id": "t0", "default": True, "format": "cassini.words.v1", "wordCount": 1, "payloadRef": {}}],
    }
    tx = {"format": "cassini.words.v1", "wordCount": 1, "items": [{"speaker": "s0", "startMs": 0, "endMs": 500, "text": "Hi"}]}
    ogg_bytes = cassini_to_device._build_synthetic_cassini_ogg(manifest, tx)

    with tempfile.TemporaryDirectory(prefix="test_cas_mnt_") as td:
        tmp = Path(td)
        ogg = tmp / "weekly.cassini.opus"
        ogg.write_bytes(ogg_bytes)
        wav_in = tmp / "in.wav"
        samps = [int(8000 * math.sin(2 * math.pi * 440 * i / 16000)) for i in range(16000)]
        cassini_to_device.write_pcm_wav(wav_in, samps)

        # 1. Missing --mount must fail non-zero and NOT create directory; offline -o creates directory
        missing_mnt = tmp / "missing_sd"
        assert cassini_to_device.main([str(ogg), "--mount", str(missing_mnt), "--wav-in", str(wav_in)]) != 0
        assert not missing_mnt.exists()

        offline_out = tmp / "offline_out"
        assert cassini_to_device.main([str(ogg), "-o", str(offline_out), "--wav-in", str(wav_in)]) == 0
        assert (offline_out / "weekly.wav").is_file() and (offline_out / "weekly.cwx").is_file()

        mnt = tmp / "sd"
        mnt.mkdir()
        rc = cassini_to_device.main([str(ogg), "--mount", str(mnt), "--wav-in", str(wav_in)])
        assert rc == 0
        assert (mnt / "record-ns" / "weekly.wav").is_file()
        assert (mnt / "record-ns" / "weekly.cwx").is_file()
        assert (mnt / "record" / "README.html").is_file()
        assert not (mnt / "cassini" / "weekly.wav").exists()
        assert not (mnt / "record" / "weekly.wav").exists()

        # 2. Colliding 59-byte stems, failed decode preservation, and retry after interruption
        col_dir = tmp / "col_cas"
        long_p = "Prefix_" * 10
        ogg_a = tmp / f"{long_p}A.cassini.opus"
        ogg_b = tmp / f"{long_p}B.cassini.opus"
        ogg_a.write_bytes(ogg_bytes)
        ogg_b.write_bytes(ogg_bytes)
        w1, c1 = cassini_to_device.convert_cassini(ogg_a, output_dir=col_dir, wav_in=wav_in)
        assert w1 is not None and len(w1.name.encode("utf-8")) <= 63
        orig_w1, orig_c1 = w1.read_bytes(), c1.read_bytes()

        saw_exists = False
        try:
            cassini_to_device.convert_cassini(ogg_b, output_dir=col_dir, wav_in=wav_in, overwrite=False)
        except FileExistsError:
            saw_exists = True
        assert saw_exists and w1.read_bytes() == orig_w1 and c1.read_bytes() == orig_c1

        orig_ffmpeg = cassini_to_device.decode_audio_with_ffmpeg
        cassini_to_device.decode_audio_with_ffmpeg = lambda _p: (_ for _ in ()).throw(RuntimeError("decode fail"))  # type: ignore[assignment]
        saw_dec_fail = False
        try:
            cassini_to_device.convert_cassini(ogg_b, output_dir=col_dir, overwrite=True)
        except RuntimeError:
            saw_dec_fail = True
        finally:
            cassini_to_device.decode_audio_with_ffmpeg = orig_ffmpeg  # type: ignore[assignment]
        assert saw_dec_fail and w1.read_bytes() == orig_w1 and c1.read_bytes() == orig_c1
        assert sorted(p.name for p in col_dir.iterdir()) == [c1.name, w1.name]

        # Interruption during atomic publish rolls back cleanly; retry succeeds
        orig_rep = Path.replace
        def _fail_cwx_pub(self_p: Path, target_p: Any) -> Path:
            if target_p == c1 and ".stage." in self_p.name:
                raise OSError("simulated interrupt")
            return orig_rep(self_p, target_p)
        Path.replace = _fail_cwx_pub  # type: ignore[method-assign]
        saw_int = False
        try:
            cassini_to_device.convert_cassini(ogg_b, output_dir=col_dir, wav_in=wav_in, overwrite=True)
        except OSError:
            saw_int = True
        finally:
            Path.replace = orig_rep  # type: ignore[method-assign]
        assert saw_int and w1.read_bytes() == orig_w1 and c1.read_bytes() == orig_c1
        w2, c2 = cassini_to_device.convert_cassini(ogg_b, output_dir=col_dir, wav_in=wav_in, overwrite=True)
        assert w2 == w1 and c2 == c1 and w2.is_file() and c2.is_file()

        # 3. Overlong Cassini title / speaker / word / filename + empty/oversized WAV guards (E2E-16)
        long_man = {
            "kind": "cassini-portable-meeting",
            "version": 1,
            "meeting": {"id": "m2", "title": "T" * 400, "durationMs": 1000},
            "speakers": [{"id": "s0", "label": "S" * 300}],
            "transcripts": [{"id": "t0", "default": True, "format": "cassini.words.v1", "wordCount": 1, "payloadRef": {}}],
        }
        long_tx = {"format": "cassini.words.v1", "wordCount": 1, "items": [{"speaker": "s0", "startMs": 0, "endMs": 500, "text": "W" * 500}]}
        long_ogg = tmp / ("X" * 240 + ".cassini.opus")
        long_ogg.write_bytes(cassini_to_device._build_synthetic_cassini_ogg(long_man, long_tx))
        lw, lc = cassini_to_device.convert_cassini(long_ogg, output_dir=tmp / "long_cas", wav_in=wav_in)
        assert lw is not None and len(lw.name.encode("utf-8")) <= 63 and len(lc.name.encode("utf-8")) <= 63
        cwx_raw = lc.read_bytes()
        _, _, spk_cnt, _, wc, spk_off, _, _, woff, title_raw = struct.unpack_from("<4sHHIIIIII32s", cwx_raw, 0)
        assert len(title_raw.split(b"\x00", 1)[0]) <= 31
        assert spk_cnt == 1 and len(cwx_raw[spk_off : spk_off + 24][4:24].split(b"\x00", 1)[0]) <= 19
        for _ in range(wc):
            _, _, _, _, tl = struct.unpack_from("<IIBBB", cwx_raw, woff)
            assert tl <= 47
            woff += 11 + tl
        zero_rejected = False
        try:
            cassini_to_device.build_ima_adpcm_wav_bytes([])
        except ValueError:
            zero_rejected = True
        assert zero_rejected

        orig_cas_max = openfw_wav.MAX_WAV_FILE_BYTES
        openfw_wav.MAX_WAV_FILE_BYTES = 100
        oversize_cas = False
        try:
            cassini_to_device.build_ima_adpcm_wav_bytes([0] * 600)
        except ValueError:
            oversize_cas = True
        finally:
            openfw_wav.MAX_WAV_FILE_BYTES = orig_cas_max
        assert oversize_cas

        # Reject declared rawBytes > MAX_PAYLOAD_RAW_BYTES before decompressing
        oversize_payload_rejected = False
        try:
            cassini_to_device.decode_chunked_json_payload(
                cassini_to_device.parse_cassini_tags(ogg_bytes),
                prefix="CASSINI_PAYLOAD_",
                expected_raw_bytes=cassini_to_device.MAX_PAYLOAD_RAW_BYTES + 1,
            )
        except ValueError as exc:
            oversize_payload_rejected = "Declared rawBytes" in str(exc)
        assert oversize_payload_rejected

        # Concurrent Cassini exports on same stem with overwrite=False -> exactly 1 succeeds, 1 raises FileExistsError
        conc_cas_dir = tmp / "conc_cas"
        conc_results: list[str] = []
        conc_bar = threading.Barrier(2)
        def _conc_cas(inp: Path) -> None:
            try:
                conc_bar.wait(timeout=5.0)
                cassini_to_device.convert_cassini(inp, output_dir=conc_cas_dir, wav_in=wav_in, overwrite=False)
                conc_results.append("ok")
            except FileExistsError:
                conc_results.append("exists")
        ct1 = threading.Thread(target=_conc_cas, args=(ogg_a,))
        ct2 = threading.Thread(target=_conc_cas, args=(ogg_b,))
        ct1.start()
        ct2.start()
        ct1.join(timeout=10.0)
        ct2.join(timeout=10.0)
        assert sorted(conc_results) == ["exists", "ok"], conc_results

    print("[PASS] cassini_to_device.py --mount, collision/rollback & overlong bounds")


def test_zirmeto_speaker_colours() -> None:
    root = TOOLS_DIR.parent
    subprocess.run([sys.executable, root / "open_fw/tools/gen_eez_project.py", "--check"], check=True)
    tokens = json.loads((root / "assets/zirmeto-colors.json").read_text(encoding="utf-8"))["tokens"]
    colours = [tuple(bytes.fromhex(tokens[f"speaker-{i}"]["dark"][1:])) for i in range(7)]
    assert colours[0] == openfw_cwx.UNNAMED_SPEAKER_RGB
    assert tuple(colours[1:]) == openfw_cwx.DEFAULT_SPEAKER_PALETTE_RGB
    pixels = [openfw_cwx.rgb565(*rgb) for rgb in colours]

    def speakers(data: bytes) -> list[tuple[int, str]]:
        count = struct.unpack_from("<H", data, 6)[0]
        start = struct.unpack_from("<I", data, 16)[0]
        rows = [struct.unpack_from("<Hxx20s", data, start + i * 24) for i in range(count)]
        return [(colour, name.rstrip(b"\0").decode()) for colour, name in rows]

    sample = (root / "web_emu/samples/cassini-final-moments.cwx").read_bytes()
    assert [colour for colour, _ in speakers(sample)] == pixels[1:5]
    people = [
        {"id": "b", "name": "Bob"},
        {"id": "a", "label": "Alice"},
        {"id": "c", "name": "Chris", "colourIndex": 10},
        {"id": "d", "provenance": "unnamed", "colourIndex": 5, "label": "Stale"},
        {"id": "e", "label": "Eve", "color": "#FF82AA"},
    ]
    # B is first in file order. A's first word starts earlier and C ties B.
    words = [{"speaker": sid, "startMs": at, "endMs": at + 50, "text": sid}
             for sid, at in (("b", 200), ("a", 100), ("c", 200), ("d", 300), ("e", 400))]
    data = cassini_to_device.build_cwx_bytes({"speakers": people}, {"items": words})
    assert speakers(data) == [(pixels[2], "Bob"), (pixels[1], "Alice"), (pixels[5], "Chris"),
                              (pixels[0], "Speaker 4"), (openfw_cwx.rgb565(255, 130, 170), "Eve")]
    people[3].update(name="Dave", provenance="user")
    named = cassini_to_device.build_cwx_bytes({"speakers": people}, {"items": words})
    assert speakers(named)[3] == (pixels[6], "Dave")
    # Received recordings may have a generic label with stale numbering, or
    # a real name that takes precedence over that label.
    people[1].update(label="Speaker 9", colourIndex=7, color="#FF82AA")
    received = cassini_to_device.build_cwx_bytes({"speakers": people}, {"items": words})
    assert speakers(received)[1] == (pixels[0], "Speaker 1")
    people[1].update(name="Alice", color=None)
    renamed = cassini_to_device.build_cwx_bytes({"speakers": people}, {"items": words})
    assert speakers(renamed)[1] == (pixels[2], "Alice")
    print("[PASS] Zirmeto speaker slots, first speech, unnamed, explicit colours and sample")


def test_converter_format_parity() -> None:
    """The two import paths produced these exact device files before sharing writers."""
    # One full IMA block and a partial one: exercise step carry, padding, and fact count.
    samples = [(i * 331) % 65536 - 32768 for i in range(508)]
    with tempfile.TemporaryDirectory() as td:
        wav = Path(td) / "fixture.wav"
        for pcm, cassini_encode, expected in (
            (False, cassini_to_device.build_ima_adpcm_wav_bytes, "a1f705a602d286d9a7d06215ee543ed6fdda510efe154064f856f287bf8777dd"),
            (True, cassini_to_device.build_pcm_wav_bytes, "d371505eb9ba03946ec597ed3cf3ffa661208c812d9a07b77ba8944fe6954883"),
        ):
            media_to_device.write_ima_adpcm_wav_from_pcm_samples(wav, samples, 16000, 1, pcm=pcm)
            payload = cassini_encode(samples)
            assert wav.read_bytes() == payload
            assert hashlib.sha256(payload).hexdigest() == expected

    # Non-ASCII word ending *on* a seek boundary, and a final second with no words.
    cues = [media_to_device.TimedCue(250, 1000, "hé"), media_to_device.TimedCue(1250, 1700, "end")]
    subtitle_cwx = media_to_device.cues_to_cwx_bytes(cues, "Q&A", duration_ms=3000)
    meeting_cwx = cassini_to_device.build_cwx_bytes(
        {"title": "Q&A", "durationMs": 3000, "speakers": [{"id": "s", "label": "Text"}]},
        {"items": [{"text": cue.text, "speaker": "s", "turnStart": True,
                    "startMs": cue.start_ms, "endMs": cue.end_ms} for cue in cues]},
    )
    assert subtitle_cwx == meeting_cwx
    assert hashlib.sha256(meeting_cwx).hexdigest() == "224bd763c56eacc1ed40babb5f9bc34dfbea0480e5e127985bf80aabc36e4066"
    print("[PASS] Zirmeto and media converter WAV/CWX byte compatibility")


def test_media_to_device() -> None:
    import math

    # 1. Tag fallback, zero-padding (N=9 vs N=105), 63 B / 159 B UTF-8 clamping & collision dedup
    p1, w1, fn_9 = media_to_device.build_safe_output_paths(
        "books" if False else "audiobooks",
        "",
        "Short Book",
        [(i, f"Ch {i}") for i in range(1, 10)],
    )
    assert p1 == "Unknown Author" and w1 == "Short Book"
    assert fn_9[0] == "01 Ch 1.wav" and fn_9[-1] == "09 Ch 9.wav"

    p2, w2, fn_105 = media_to_device.build_safe_output_paths(
        "music",
        "Artist " + "Ž" * 50,
        "Album " + "Ω" * 50,
        [(1, "Same Title " + "é" * 50), (1, "Same Title " + "é" * 50)] + [(i, f"T{i}") for i in range(2, 106)],
    )
    assert p2 != "Unknown Artist"
    assert fn_105[0].startswith("001 ") and "_2.wav" in fn_105[1] and fn_105[-1].startswith("105 ")
    for fn in fn_105:
        assert len(fn.encode("utf-8")) <= 63
        assert len(f"/music/{p2}/{w2}/{fn}".encode("utf-8")) <= 159

    # 2. LRC/SRT/VTT word splitting (<= 47 B) & CWX1 turn-start / seek monotonicity
    cues_vtt = media_to_device.parse_vtt(
        "WEBVTT\n\n00:00.500 --> 00:02.500\nLine one words\n\n00:03.000 --> 00:05.000\n"
        + ("Antidisestablishmentarianism" * 3) + "\n"
    )
    assert len(cues_vtt) == 2
    cwx_raw = media_to_device.cues_to_cwx_bytes(cues_vtt, title="VTT Test", speaker_label="Lyrics", duration_ms=5500)
    magic, ver, spk_cnt, dur_ms, word_cnt, spk_off, seek_off, seek_cnt, words_off, _ = struct.unpack_from(
        "<4sHHIIIIII32s", cwx_raw, 0
    )
    assert magic == b"CWX1" and ver == 1 and spk_cnt == 1 and dur_ms == 5500 and word_cnt >= 5
    seek_entries = [struct.unpack_from("<II", cwx_raw, seek_off + i * 8) for i in range(seek_cnt)]
    assert all(seek_entries[i][0] <= seek_entries[i + 1][0] and seek_entries[i][1] <= seek_entries[i + 1][1] for i in range(len(seek_entries) - 1))

    # 2b. LRC UTF-8 BOM + [offset:...] & mixed enhanced LRC leading text preservation -> CWX1
    cues_bom = media_to_device.parse_lrc("\ufeff[offset:1000]\n[00:01.00]Hello\n")
    assert len(cues_bom) == 1 and cues_bom[0].start_ms == 2000 and cues_bom[0].text == "Hello"

    cues_enh = media_to_device.parse_lrc("[00:01.00]Lead <00:01.50>word <00:02.00>two\n")
    assert len(cues_enh) == 1 and cues_enh[0].text == "Lead word two"
    assert cues_enh[0].words is not None
    assert [(w.text, w.start_ms, w.end_ms, w.turn_start) for w in cues_enh[0].words] == [
        ("Lead", 1000, 1500, True),
        ("word", 1500, 2000, False),
        ("two", 2000, 7000, False),
    ]
    cwx_enh = media_to_device.cues_to_cwx_bytes(cues_enh, title="Enhanced", speaker_label="Lyrics", duration_ms=7000)
    _, _, _, _, e_wc, _, _, _, e_woff, _ = struct.unpack_from("<4sHHIIIIII32s", cwx_enh, 0)
    assert e_wc == 3
    parsed_words = []
    pos = e_woff
    for _ in range(e_wc):
        ws, we, _spk, flg, tlen = struct.unpack_from("<IIBBB", cwx_enh, pos)
        pos += 11
        parsed_words.append((ws, we, flg, cwx_enh[pos : pos + tlen].decode("utf-8")))
        pos += tlen
    assert parsed_words == [
        (1000, 1500, 1, "Lead"),
        (1500, 2000, 0, "word"),
        (2000, 7000, 0, "two"),
    ]

    cues_enh_multi = media_to_device.parse_lrc("[00:01.00]Lead in <00:01.60>word\n")
    assert cues_enh_multi[0].words is not None
    assert [w.text for w in cues_enh_multi[0].words] == ["Lead", "in", "word"]
    assert cues_enh_multi[0].words[0].turn_start is True
    assert all(w.turn_start is False for w in cues_enh_multi[0].words[1:])

    cues_enh_clamp = media_to_device.parse_lrc("[00:01.00]Lead <00:00.50>word\n")
    assert cues_enh_clamp[0].words is not None
    assert cues_enh_clamp[0].words[0].start_ms == 1000 and cues_enh_clamp[0].words[0].end_ms == 1000

    cues_enh_trailing_off = media_to_device.parse_lrc("[00:01.00]Lead <00:01.50>word\n[offset:1000]\n")
    assert cues_enh_trailing_off[0].start_ms == 1000
    assert cues_enh_trailing_off[0].words is not None
    assert [(w.text, w.start_ms, w.end_ms) for w in cues_enh_trailing_off[0].words] == [
        ("Lead", 1000, 1500),
        ("word", 1500, 7000),
    ]

    cues_enh_long_word = media_to_device.parse_lrc("[00:01.00]Lead <00:09.00>word", duration_ms=12000)
    assert cues_enh_long_word[0].end_ms >= 9200
    sliced_enh = media_to_device.slice_cues_for_chapter(cues_enh_long_word, 8000, 12000)
    assert len(sliced_enh) == 1 and sliced_enh[0].words is not None
    assert [w.text for w in sliced_enh[0].words] == ["Lead", "word"]

    # Finding 3: enhanced cues whose TimedWords all filter out must be dropped (not fallback to words=[]),
    # and surviving enhanced cue bounds tighten to [words[0].start_ms, words[-1].end_ms].
    assert media_to_device.slice_cues_for_chapter(
        media_to_device.parse_lrc("[00:00.00]<00:05.00>later\n", duration_ms=10000), 0, 3000
    ) == []
    sliced_tight = media_to_device.slice_cues_for_chapter(
        media_to_device.parse_lrc("[00:00.00]<00:01.00>first <00:04.00>second\n", duration_ms=10000),
        2000,
        6000,
    )
    assert len(sliced_tight) == 1 and sliced_tight[0].words is not None
    assert [w.text for w in sliced_tight[0].words] == ["first", "second"]
    assert sliced_tight[0].start_ms == sliced_tight[0].words[0].start_ms == 0
    assert sliced_tight[0].end_ms == sliced_tight[0].words[-1].end_ms == 4000
    assert sliced_tight[0].words[0].turn_start is True

    # Finding 5: multi-word distribution after single <mm:ss.xx> tag, monotonic timestamps, and duration_ms clamping
    cues_multi_seg = media_to_device.parse_lrc("[00:01.00]<00:02.00>two words <00:04.00>next\n")
    assert cues_multi_seg[0].words is not None
    assert [(w.text, w.start_ms, w.end_ms) for w in cues_multi_seg[0].words] == [
        ("two", 2000, 2750),
        ("words", 2750, 4000),
        ("next", 4000, 7000),
    ]

    cues_mono = media_to_device.parse_lrc("[00:01.00]<00:04.00>a <00:02.00>b\n")
    assert cues_mono[0].words is not None
    for idx in range(len(cues_mono[0].words)):
        w = cues_mono[0].words[idx]
        assert w.start_ms <= w.end_ms
        if idx > 0:
            assert cues_mono[0].words[idx - 1].end_ms <= w.start_ms

    cues_cross_mono = media_to_device.parse_lrc("[00:00.00]<00:05.00>late\n[00:01.00]<00:01.00>early\n")
    flat_words = [w for c in cues_cross_mono for w in (c.words or [])]
    assert [w.text for w in flat_words] == ["late", "early"]
    assert flat_words[0].end_ms <= flat_words[1].start_ms <= flat_words[1].end_ms

    cues_dur_bound = media_to_device.parse_lrc("[00:00.50]early\n[00:02.00]late\n", duration_ms=1000)
    assert len(cues_dur_bound) == 1
    assert cues_dur_bound[0].text == "early" and cues_dur_bound[0].start_ms == 500 and cues_dur_bound[0].end_ms == 1000
    assert media_to_device.parse_lrc("[00:00.00]<00:05.00>later\n", duration_ms=3000) == []
    cues_short_pair = media_to_device.parse_lrc("[00:00.00]first\n[00:00.10]second", duration_ms=200)
    assert [(c.text, c.start_ms, c.end_ms) for c in cues_short_pair] == [("first", 0, 100), ("second", 100, 200)]

    # Codex P2 regression: >47 B enhanced LRC token splits into sequential (non-overlapping) CWX word intervals
    long_tok = "x" * 48
    long_cues = [media_to_device.TimedCue(0, 1000, long_tok, words=[media_to_device.TimedWord(0, 1000, long_tok, True)])]
    long_cwx = media_to_device.cues_to_cwx_bytes(long_cues, title="Split", duration_ms=1000)
    _, _, _, _, lwc, _, _, _, lwoff, _ = struct.unpack_from("<4sHHIIIIII32s", long_cwx, 0)
    assert lwc == 2
    lp = lwoff
    split_intervals = []
    for _ in range(lwc):
        ws, we, _, _, tl = struct.unpack_from("<IIBBB", long_cwx, lp)
        lp += 11 + tl
        split_intervals.append((ws, we, tl))
    assert split_intervals[0][0] == 0 and split_intervals[0][1] <= split_intervals[1][0] and split_intervals[1][1] == 1000

    # Codex P2 regressions: CWX clips cues beyond duration_ms and empty PCM fallback returns []
    srt_over = media_to_device.parse_srt("1\n00:00:25,000 --> 00:00:35,000\nclip\n\n2\n00:01:00,000 --> 00:01:05,000\ndrop me\n")
    cwx_over = media_to_device.cues_to_cwx_bytes(srt_over, title="Clip", duration_ms=30000)
    _, _, _, over_dur, over_wc, _, _, _, _, _ = struct.unpack_from("<4sHHIIIIII32s", cwx_over, 0)
    assert over_dur == 30000 and over_wc == 1
    assert media_to_device._resample_or_remix_pcm([], 16000, 1, 16000, 1) == []

    # Boundary zero-duration leading word must stay in [1000, 3000) rather than dropping from both chapters
    assert media_to_device.slice_cues_for_chapter(cues_enh_clamp, 0, 1000) == []
    assert media_to_device.slice_cues_for_chapter(cues_enh_clamp, 1000, 1000) == []
    assert media_to_device.slice_cues_for_chapter(cues_enh_clamp, 2000, 1000) == []
    sliced_zero_lead = media_to_device.slice_cues_for_chapter(cues_enh_clamp, 1000, 3000)
    assert len(sliced_zero_lead) == 1 and sliced_zero_lead[0].words is not None
    assert [(w.text, w.start_ms, w.end_ms) for w in sliced_zero_lead[0].words] == [
        ("Lead", 0, 0),
        ("word", 0, 2000),
    ]

    # Zero-duration trailing word at cue.end_ms == ch_start_ms must also carry into [1000, 3000)
    cues_trail_zero = media_to_device.parse_lrc("[00:00.00]<00:00.00>held <00:01.00>end <00:01.00>\n[00:01.00]next\n")
    s_tz_1 = media_to_device.slice_cues_for_chapter(cues_trail_zero, 0, 1000)
    s_tz_2 = media_to_device.slice_cues_for_chapter(cues_trail_zero, 1000, 3000)
    assert [w.text for c in s_tz_1 for w in (c.words or [])] == ["held"]
    assert [c.text for c in s_tz_2] == ["end", "next"]

    # Iter 3 regression: multi-chapter audio + shared .lrc via convert_media() generates .cwx for ALL chapters
    with tempfile.TemporaryDirectory(prefix="test_m2d_ch_lrc_") as ch_td:
        ch_tmp = Path(ch_td)
        ch_wav = ch_tmp / "multi.wav"
        ch_pcm = [int(8000 * math.sin(2 * math.pi * 440 * i / 16000)) for i in range(16000 * 4)]
        cassini_to_device.write_pcm_wav(ch_wav, ch_pcm)
        (ch_tmp / "multi.lrc").write_text("[00:00.50]Chapter one text\n[00:02.00]Chapter two text\n", encoding="utf-8")
        ch_probe = {
            "format": {"duration": "4.0", "tags": {"album_artist": "Ch Auth", "album": "Ch Book"}},
            "streams": [],
            "chapters": [
                {"start_time": "0.0", "end_time": "2.0", "tags": {"title": "Ch1"}},
                {"start_time": "2.0", "end_time": "4.0", "tags": {"title": "Ch2"}},
            ],
        }
        orig_probe = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda _p: ch_probe  # type: ignore[assignment]
        try:
            ch_dest = ch_tmp / "sd"
            ch_dry = media_to_device.convert_media([ch_wav], ch_dest, mode="books", dry_run=True)
            assert [(w.name, c.name if c else None) for w, c in ch_dry] == [
                ("01 Ch1.wav", "01 Ch1.cwx"),
                ("02 Ch2.wav", "02 Ch2.cwx"),
            ]
            if media_to_device.shutil.which("ffmpeg"):
                ch_res = media_to_device.convert_media([ch_wav], ch_dest, mode="books")
                assert [(w.name, c.name if c else None) for w, c in ch_res] == [
                    ("01 Ch1.wav", "01 Ch1.cwx"),
                    ("02 Ch2.wav", "02 Ch2.cwx"),
                ]
                for idx_c, expected_words in enumerate((["Chapter", "one", "text"], ["Chapter", "two", "text"])):
                    cwx_b = ch_res[idx_c][1].read_bytes()
                    _, _, _, _, wc, _, _, _, woff, _ = struct.unpack_from("<4sHHIIIIII32s", cwx_b, 0)
                    got_words = []
                    p = woff
                    for _ in range(wc):
                        _, _, _, _, tl = struct.unpack_from("<IIBBB", cwx_b, p)
                        p += 11
                        got_words.append(cwx_b[p : p + tl].decode("utf-8"))
                        p += tl
                    assert got_words == expected_words, f"Ch{idx_c+1} words={got_words}"

                # Finding 4.2: --overwrite removes stale .cwx when revised .lrc yields 0 cues
                (ch_tmp / "multi.lrc").write_text("", encoding="utf-8")
                ch_res2 = media_to_device.convert_media([ch_wav], ch_dest, mode="books", overwrite=True)
                assert ch_res2[0][1] is None and ch_res2[1][1] is None
                assert not (ch_res[0][1]).exists() and not (ch_res[1][1]).exists(), "Stale .cwx must be removed on --overwrite"
        finally:
            media_to_device._probe_with_ffprobe = orig_probe

    # 3. End-to-end PCM WAV folder -> Books (16 kHz mono) & Music (22050 Hz stereo) + dry-run
    with tempfile.TemporaryDirectory(prefix="test_m2d_") as td:
        tmp = Path(td)
        src_book = tmp / "Untagged Book"
        src_book.mkdir()
        pcm_samples = [int(9000 * math.sin(2 * math.pi * 440 * i / 16000)) for i in range(16000)]
        src_wav = src_book / "01 Opening.wav"
        cassini_to_device.write_pcm_wav(src_wav, pcm_samples)
        (src_book / "01 Opening.lrc").write_text("[00:00.10]Hello book\n", encoding="utf-8")

        sd_dest = tmp / "sd"
        dry_res = media_to_device.convert_media([src_book], sd_dest, mode="books", dry_run=True)
        assert len(dry_res) == 1 and not dry_res[0][0].exists()

        book_res = media_to_device.convert_media([src_book], sd_dest, mode="books", provision_sd=True)
        out_wav, out_cwx = book_res[0]
        assert out_wav.parent == sd_dest / "audiobooks" / "Unknown Author" / "Untagged Book"
        assert out_wav.is_file() and out_cwx is not None and out_cwx.is_file()
        hdr_b = out_wav.read_bytes()[:60]
        assert hdr_b[52:56] == b"data"
        ftag, ch, sr, br, ba, bits = struct.unpack_from("<HHIIHH", hdr_b, 20)
        cb_size, spb = struct.unpack_from("<HH", hdr_b, 36)
        assert (ftag, ch, sr, bits, cb_size) == (0x0011, 1, 16000, 4, 2)
        assert 4 <= ba <= 4096 and spb == ((ba - 4) * 2) + 1 and br == (sr * ba) // spb

        mus_res = media_to_device.convert_media([src_book], sd_dest, mode="music", sample_rate=22050, flat=True)
        mw, _ = mus_res[0]
        assert mw.parent == sd_dest / "music" / "Untagged Book"
        mhdr = mw.read_bytes()[:60]
        assert mhdr[52:56] == b"data"
        mftag, mch, msr, mbr, mba, mbits = struct.unpack_from("<HHIIHH", mhdr, 20)
        mcb, mspb = struct.unpack_from("<HH", mhdr, 36)
        assert (mftag, mch, msr, mbits, mcb) == (0x0011, 2, 22050, 4, 2)
        assert 8 <= mba <= 4096 and ((mba - 8) & 7) == 0 and mspb == ((mba - 8) * 2) // 2 + 1 and mbr == (msr * mba) // mspb

        # Codex P2 regression: --flat mode with two artists sharing the same album & track name must dedup, not collide
        art1 = tmp / "Art1" / "Live"
        art2 = tmp / "Art2" / "Live"
        art1.mkdir(parents=True)
        art2.mkdir(parents=True)
        cassini_to_device.write_pcm_wav(art1 / "01 Intro.wav", pcm_samples)
        cassini_to_device.write_pcm_wav(art2 / "01 Intro.wav", pcm_samples)
        flat_res = media_to_device.convert_media([art1, art2], sd_dest / "flat_dedup", mode="music", flat=True, dry_run=True)
        assert len(flat_res) == 2 and flat_res[0][0] != flat_res[1][0]
        assert len({p[0].name.casefold() for p in flat_res}) == 2

        # Codex P2 regression: two long book titles differing after byte 63 must get distinct output directories
        long_prefix = "Very_Long_Audiobook_Title_Prefix_Exceeding_Sixty_Three_Bytes_Limit_"
        b1 = tmp / "Same Author" / (long_prefix + "Part_One")
        b2 = tmp / "Same Author" / (long_prefix + "Part_Two")
        b1.mkdir(parents=True)
        b2.mkdir(parents=True)
        cassini_to_device.write_pcm_wav(b1 / "01 Intro.wav", pcm_samples)
        cassini_to_device.write_pcm_wav(b2 / "01 Intro.wav", pcm_samples)
        long_book_res = media_to_device.convert_media([b1, b2], sd_dest / "book_dedup", mode="books", dry_run=True)
        assert len(long_book_res) == 2 and long_book_res[0][0].parent != long_book_res[1][0].parent
        long_book_solo = media_to_device.convert_media([b2], sd_dest / "book_dedup", mode="books", dry_run=True)
        assert long_book_solo[0][0] == long_book_res[1][0]
        long_flat_res = media_to_device.convert_media([b1, b2], sd_dest / "book_flat_dedup", mode="books", flat=True, dry_run=True)
        assert len(long_flat_res) == 2 and long_flat_res[0][0].parent != long_flat_res[1][0].parent
        assert all(len(p[0].parent.name.encode("utf-8")) <= 63 for p in long_flat_res), long_flat_res
        long_flat_solo = media_to_device.convert_media([b2], sd_dest / "book_flat_dedup", mode="books", flat=True, dry_run=True)
        assert long_flat_solo[0][0] == long_flat_res[1][0]

        # Codex P2 regression: artist-only override across 2 album directories must preserve distinct albums
        alb_a = tmp / "Album_A"
        alb_b = tmp / "Album_B"
        alb_a.mkdir()
        alb_b.mkdir()
        cassini_to_device.write_pcm_wav(alb_a / "01 One.wav", pcm_samples)
        cassini_to_device.write_pcm_wav(alb_b / "01 Two.wav", pcm_samples)
        art_override_res = media_to_device.convert_media([alb_a, alb_b], sd_dest / "art_ov", mode="music", person="Shared Artist", dry_run=True)
        assert [p[0].parent.name for p in art_override_res] == ["Album_A", "Album_B"]
        assert all(p[0].parent.parent.name == "Shared Artist" for p in art_override_res)

        # Codex P2 regression: auto mode without ffprobe must classify >=30-min WAV as books via header duration
        long_wav = tmp / "Long Narration.wav"
        short_wav = tmp / "Short Song.wav"
        # Minimal valid RIFF/WAVE PCM headers claiming 45 min vs 5 min (no ffprobe available)
        def _write_fake_pcm_hdr(p: Path, secs: int) -> None:
            data_sz = secs * 16000 * 2
            hdr = bytearray(44)
            hdr[0:4] = b"RIFF"
            struct.pack_into("<I", hdr, 4, 36 + data_sz)
            hdr[8:16] = b"WAVEfmt "
            struct.pack_into("<IHHIIHH", hdr, 16, 16, 1, 1, 16000, 32000, 2, 16)
            hdr[36:40] = b"data"
            struct.pack_into("<I", hdr, 40, data_sz)
            with p.open("wb") as f:
                f.write(hdr)
                f.truncate(44 + data_sz)
        _write_fake_pcm_hdr(long_wav, 45 * 60)
        _write_fake_pcm_hdr(short_wav, 5 * 60)
        auto_long_mode, auto_long_items = media_to_device.plan_sources([long_wav], mode="auto", probe_fn=lambda _p: None)
        assert auto_long_mode == "books" and auto_long_items[0].duration_ms == 45 * 60 * 1000, (auto_long_mode, auto_long_items)
        auto_short_mode, auto_short_items = media_to_device.plan_sources([short_wav], mode="auto", probe_fn=lambda _p: None)
        assert auto_short_mode == "music" and auto_short_items[0].duration_ms == 5 * 60 * 1000, (auto_short_mode, auto_short_items)

        # 4. Pure-Python ffmpeg-absent fallback path (mono -> stereo & stereo -> mono, ADPCM & PCM)
        stereo_src_dir = tmp / "Stereo Source"
        stereo_src_dir.mkdir()
        stereo_pcm = []
        for i in range(22050):
            s = int(8000 * math.sin(2 * math.pi * 440 * i / 22050))
            stereo_pcm.extend((s, -s))
        media_to_device.write_ima_adpcm_wav_from_pcm_samples(
            stereo_src_dir / "01 Dual.wav", stereo_pcm, 22050, 2, pcm=True,
        )
        real_which = media_to_device.shutil.which
        media_to_device.shutil.which = lambda _cmd: None  # type: ignore[assignment]
        try:
            fb_dest = tmp / "fb_sd"
            fb_book = media_to_device.convert_media([stereo_src_dir], fb_dest, mode="books")
            assert len(fb_book) == 1
            fb_bw = fb_book[0][0]
            bhdr = fb_bw.read_bytes()[:60]
            assert bhdr[52:56] == b"data"
            assert struct.unpack_from("<HHIIHHHH", bhdr, 20) == (0x0011, 1, 16000, (16000 * 256) // 505, 256, 4, 2, 505)

            fb_mus = media_to_device.convert_media([src_book], fb_dest, mode="music", sample_rate=32000)
            fb_mw = fb_mus[0][0]
            mh2 = fb_mw.read_bytes()[:60]
            assert mh2[52:56] == b"data"
            assert struct.unpack_from("<HHIIHHHH", mh2, 20) == (0x0011, 2, 32000, (32000 * 512) // 505, 512, 4, 2, 505)

            fb_pcm = media_to_device.convert_media([src_book], fb_dest, mode="music", sample_rate=16000, pcm=True, overwrite=True)
            ph2 = fb_pcm[0][0].read_bytes()[:44]
            assert ph2[36:40] == b"data"
            assert struct.unpack_from("<HHIIHH", ph2, 20) == (1, 2, 16000, 16000 * 4, 4, 16)

            # Multi-chunk (> 16,160 frames) streaming conversion must match non-streaming reference bit-for-bit
            long_src = tmp / "LongMono.wav"
            long_samples = [int(7000 * math.sin(2 * math.pi * 330 * i / 16000)) for i in range(40000)]
            media_to_device.write_ima_adpcm_wav_from_pcm_samples(long_src, long_samples, 16000, 1, pcm=True)
            stream_dst_m = tmp / "stream_m.wav"
            stream_dst_s = tmp / "stream_s.wav"
            ref_dst_m = tmp / "ref_m.wav"
            ref_dst_s = tmp / "ref_s.wav"
            media_to_device._convert_pcm_wav_streaming(long_src, stream_dst_m, 22050, 1, pcm=False)
            media_to_device._convert_pcm_wav_streaming(long_src, stream_dst_s, 32000, 2, pcm=False)
            ref_m = media_to_device._resample_or_remix_pcm(long_samples, 16000, 1, 22050, 1)
            ref_s = media_to_device._resample_or_remix_pcm(long_samples, 16000, 1, 32000, 2)
            media_to_device.write_ima_adpcm_wav_from_pcm_samples(ref_dst_m, ref_m, 22050, 1, pcm=False)
            media_to_device.write_ima_adpcm_wav_from_pcm_samples(ref_dst_s, ref_s, 32000, 2, pcm=False)
            assert stream_dst_m.read_bytes() == ref_dst_m.read_bytes(), "Multi-chunk mono streaming mismatch"
            assert stream_dst_s.read_bytes() == ref_dst_s.read_bytes(), "Multi-chunk stereo streaming mismatch"

            # High-ratio / malformed src_sr WAV must keep every read bounded (<< 1 MiB)
            huge_sr_wav = tmp / "huge_sr.wav"
            huge_size = 1024 * 1024 * 1024
            huge_hdr = struct.pack(
                "<4sI4s4sIHHIIHH4sI", b"RIFF", huge_size + 36, b"WAVE", b"fmt ", 16, 1, 2, 134217728, 536870912, 4, 16, b"data", huge_size
            )
            with huge_sr_wav.open("wb") as hf:
                hf.write(huge_hdr)
                hf.truncate(44 + huge_size)
            max_read_seen = [0]
            orig_open = Path.open
            def _spy_open(self_p: Path, *args: Any, **kwargs: Any) -> Any:
                fobj = orig_open(self_p, *args, **kwargs)
                if self_p == huge_sr_wav and (not args or "r" in str(args[0])):
                    orig_read = fobj.read
                    def _spy_read(n: int = -1) -> bytes:
                        if n > max_read_seen[0]:
                            max_read_seen[0] = n
                        return orig_read(n)
                    fobj.read = _spy_read  # type: ignore[method-assign]
                return fobj
            Path.open = _spy_open  # type: ignore[method-assign]
            try:
                media_to_device._convert_pcm_wav_streaming(huge_sr_wav, tmp / "huge_out.wav", 8000, 1, pcm=False)
            finally:
                Path.open = orig_open  # type: ignore[method-assign]
            assert 0 < max_read_seen[0] <= 131072, f"Unbounded read size: {max_read_seen[0]}"
        finally:
            media_to_device.shutil.which = real_which

        # Loose tracks from different artist/album both tagged track 1 must preserve distinct albums
        loose_a1 = tmp / "loose_a1.flac"
        loose_b1 = tmp / "loose_b1.flac"
        loose_a2 = tmp / "loose_a2.flac"
        for lp in (loose_a1, loose_b1, loose_a2):
            lp.write_bytes(b"")
        loose_probes = {
            loose_a1: {"format": {"duration": "120.0", "tags": {"artist": "Artist A", "album": "Album X", "track": "1", "title": "Track A1"}}},
            loose_b1: {"format": {"duration": "120.0", "tags": {"artist": "Artist B", "album": "Album Y", "track": "1", "title": "Track B1"}}},
            loose_a2: {"format": {"duration": "120.0", "tags": {"artist": "Artist A", "album": "Album X", "track": "2", "title": "Track A2"}}},
        }
        l_mode, l_items = media_to_device.plan_sources([loose_a1, loose_b1, loose_a2], probe_fn=lambda p: loose_probes[p])
        assert l_mode == "music"
        assert [(it.person, it.work, it.index, it.title) for it in l_items] == [
            ("Artist A", "Album X", 1, "Track A1"),
            ("Artist A", "Album X", 2, "Track A2"),
            ("Artist B", "Album Y", 1, "Track B1"),
        ], l_items

        # Loose tracks whose raw album names collide only after sanitization ("Live: 2025", "Live\u20132025" vs "Live-2025")
        col_a = tmp / "col_a.flac"
        col_b = tmp / "col_b.flac"
        col_c = tmp / "col_c.flac"
        col_d = tmp / "col_d.flac"
        for cp in (col_a, col_b, col_c, col_d):
            cp.write_bytes(b"")
        col_probes = {
            col_a: {"format": {"duration": "120.0", "tags": {"artist": "A", "album": "Live: 2025", "track": "1", "title": "One"}}},
            col_b: {"format": {"duration": "120.0", "tags": {"artist": "A", "album": "Live- 2025", "track": "1", "title": "Two"}}},
            col_c: {"format": {"duration": "120.0", "tags": {"artist": "A", "album": "Live\u20132025", "track": "1", "title": "Three"}}},
            col_d: {"format": {"duration": "120.0", "tags": {"artist": "A", "album": "Live-2025", "track": "1", "title": "Four"}}},
        }
        orig_probe_col = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: col_probes[p]
        try:
            col_res = media_to_device.convert_media([col_a, col_b], sd_dest / "san_col", mode="music", dry_run=True)
            col_a_solo = media_to_device.convert_media([col_a], sd_dest / "san_col", mode="music", dry_run=True)
            col_b_solo = media_to_device.convert_media([col_b], sd_dest / "san_col", mode="music", dry_run=True)
            dash_res = media_to_device.convert_media([col_c, col_d], sd_dest / "san_col2", mode="music", dry_run=True)
            dash_c_solo = media_to_device.convert_media([col_c], sd_dest / "san_col2", mode="music", dry_run=True)
            dash_d_solo = media_to_device.convert_media([col_d], sd_dest / "san_col2", mode="music", dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_col
        assert len(col_res) == 2 and col_res[0][0].parent != col_res[1][0].parent, col_res
        assert col_a_solo[0][0] == col_res[0][0], (col_a_solo, col_res)
        assert col_b_solo[0][0] == col_res[1][0], (col_b_solo, col_res)
        assert len(dash_res) == 2 and dash_res[0][0].parent != dash_res[1][0].parent, dash_res
        assert dash_c_solo[0][0] == dash_res[0][0], (dash_c_solo, dash_res)
        assert dash_d_solo[0][0] == dash_res[1][0], (dash_d_solo, dash_res)

        # NBSP middle whitespace ("Book One" vs "Book\u00a0One") and 1,000 truncated long titles must stay collision-free & solo-invariant
        nbsp_a = tmp / "nbsp_a.flac"
        nbsp_b = tmp / "nbsp_b.flac"
        nbsp_a.write_bytes(b"")
        nbsp_b.write_bytes(b"")
        nbsp_probes = {
            nbsp_a: {"format": {"duration": "120.0", "tags": {"artist": "Author", "album": "Book One", "track": "1", "title": "Intro"}}},
            nbsp_b: {"format": {"duration": "120.0", "tags": {"artist": "Author", "album": "Book\u00a0One", "track": "1", "title": "Intro"}}},
        }
        orig_probe_nbsp = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: nbsp_probes[p]
        try:
            nbsp_res = media_to_device.convert_media([nbsp_a, nbsp_b], sd_dest / "nbsp_col", mode="books", flat=True, dry_run=True)
            nbsp_b_solo = media_to_device.convert_media([nbsp_b], sd_dest / "nbsp_col", mode="books", flat=True, dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_nbsp
        assert len(nbsp_res) == 2 and nbsp_res[0][0].parent != nbsp_res[1][0].parent, nbsp_res
        assert nbsp_b_solo[0][0] == nbsp_res[1][0], (nbsp_b_solo, nbsp_res)

        # Case variants requiring a sanitization suffix ("Live: 2025" vs "LIVE: 2025") must share directory across batch and solo
        case_a = tmp / "01.flac"
        case_b = tmp / "02.flac"
        case_a.write_bytes(b"")
        case_b.write_bytes(b"")
        case_probes = {
            case_a: {"format": {"duration": "20.0", "tags": {"artist": "Artist", "album": "Live: 2025", "track": "1", "title": "01"}}},
            case_b: {"format": {"duration": "20.0", "tags": {"artist": "Artist", "album": "LIVE: 2025", "track": "2", "title": "02"}}},
        }
        orig_probe_case = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: case_probes[p]
        try:
            case_batch = media_to_device.convert_media([case_a, case_b], sd_dest / "case_col", mode="music", dry_run=True)
            case_solo_b = media_to_device.convert_media([case_b], sd_dest / "case_col", mode="music", dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_case
        assert case_batch[0][0].parent == case_batch[1][0].parent, case_batch
        assert case_solo_b[0][0].parent.name.casefold() == case_batch[1][0].parent.name.casefold(), (case_solo_b, case_batch)
        assert case_solo_b[0][0].parent.name.split("_")[-1] == case_batch[1][0].parent.name.split("_")[-1], (case_solo_b, case_batch)

        # Boundary-byte-length Unicode casefold variant ("A"*59 + " - k" vs "A"*59 + " - \u212a") must stay stable solo vs both batch orders
        kelv_a = tmp / "kelv_a.flac"
        kelv_b = tmp / "kelv_b.flac"
        kelv_a.write_bytes(b"")
        kelv_b.write_bytes(b"")
        kelv_pref = ("A" * 59) + " - "
        kelv_probes = {
            kelv_a: {"format": {"duration": "20.0", "tags": {"artist": "Author", "album": kelv_pref + "k", "track": "1", "title": "One"}}},
            kelv_b: {"format": {"duration": "20.0", "tags": {"artist": "Author", "album": kelv_pref + "\u212a", "track": "1", "title": "Two"}}},
        }
        orig_probe_kelv = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: kelv_probes[p]
        try:
            k_ab = media_to_device.convert_media([kelv_a, kelv_b], sd_dest / "kelv", mode="books", flat=True, dry_run=True)
            k_ba = media_to_device.convert_media([kelv_b, kelv_a], sd_dest / "kelv", mode="books", flat=True, dry_run=True)
            k_solo_a = media_to_device.convert_media([kelv_a], sd_dest / "kelv", mode="books", flat=True, dry_run=True)
            k_solo_b = media_to_device.convert_media([kelv_b], sd_dest / "kelv", mode="books", flat=True, dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_kelv
        assert k_ab[0][0] == k_ba[1][0] == k_solo_a[0][0], (k_ab, k_ba, k_solo_a)
        assert k_ab[1][0] == k_ba[0][0] == k_solo_b[0][0], (k_ab, k_ba, k_solo_b)
        assert k_solo_a[0][0].parent != k_solo_b[0][0].parent

        # Short Kelvin ("k" vs "\u212a") and non-ASCII case ("Été" vs "été") with distinct WAV payloads stay distinct even under exFAT casefolding
        pcm_b = [int(9000 * math.sin(2 * math.pi * 880 * i / 16000)) for i in range(16000)]
        for label_pair, (tag_a, tag_b) in (("sk", ("k", "\u212a")), ("acc", ("\u00c9t\u00e9", "\u00e9t\u00e9"))):
            pa = tmp / f"{label_pair}_a.wav"
            pb = tmp / f"{label_pair}_b.wav"
            cassini_to_device.write_pcm_wav(pa, pcm_samples)
            cassini_to_device.write_pcm_wav(pb, pcm_b)
            p_map = {
                pa: {"format": {"duration": "1.0", "tags": {"artist": "Author", "album": tag_a, "track": "1", "title": "Intro"}}},
                pb: {"format": {"duration": "1.0", "tags": {"artist": "Author", "album": tag_b, "track": "1", "title": "Intro"}}},
            }
            orig_probe_pair = media_to_device._probe_with_ffprobe
            media_to_device._probe_with_ffprobe = lambda p, _m=p_map: _m[p]
            try:
                out_dir_pair = sd_dest / f"pair_{label_pair}"
                r_ab = media_to_device.convert_media([pa, pb], out_dir_pair, mode="books", flat=True)
                r_ba = media_to_device.convert_media([pb, pa], sd_dest / f"pair_{label_pair}_rev", mode="books", flat=True)
                r_sa = media_to_device.convert_media([pa], out_dir_pair, mode="books", flat=True, dry_run=True)
                r_sb = media_to_device.convert_media([pb], out_dir_pair, mode="books", flat=True, dry_run=True)
            finally:
                media_to_device._probe_with_ffprobe = orig_probe_pair
            assert r_ab[0][0].name == "01 Intro.wav" and r_ab[1][0].name == "01 Intro.wav"
            assert r_ab[0][0].parent.name == r_ba[1][0].parent.name == r_sa[0][0].parent.name
            assert r_ab[1][0].parent.name == r_ba[0][0].parent.name == r_sb[0][0].parent.name
            assert r_sa[0][0].parent.name.casefold() != r_sb[0][0].parent.name.casefold(), (r_sa, r_sb)
            assert r_ab[0][0].read_bytes() != r_ab[1][0].read_bytes()
            assert r_ab[0][0].read_bytes() == r_ba[1][0].read_bytes()
            assert r_ab[1][0].read_bytes() == r_ba[0][0].read_bytes()

        seen_1k_dirs: set[str] = set()
        for idx_k in range(1000):
            _, w_k, _ = media_to_device.build_safe_output_paths("audiobooks", "Author", ("A" * 70) + str(idx_k), [(1, "Intro")], flat=True)
            assert len(w_k.encode("utf-8")) <= 63
            assert w_k not in seen_1k_dirs, f"8-hex truncation collision at {idx_k}: {w_k}"
            seen_1k_dirs.add(w_k)

        # Literal _<8..16 hex> album name & 64-bit hash collision checks (68416 vs 82387)
        _, w_gen, _ = media_to_device.build_safe_output_paths("music", "Artist", "Live: 2025", [(1, "Intro")])
        _, w_lit, _ = media_to_device.build_safe_output_paths("music", "Artist", w_gen, [(1, "Intro")])
        assert w_gen != w_lit and len(w_lit.encode("utf-8")) <= 63, (w_gen, w_lit)
        _, w_h1, _ = media_to_device.build_safe_output_paths("audiobooks", "Author", ("A" * 70) + "68416", [(1, "Intro")], flat=True)
        _, w_h2, _ = media_to_device.build_safe_output_paths("audiobooks", "Author", ("A" * 70) + "82387", [(1, "Intro")], flat=True)
        assert w_h1 != w_h2 and len(w_h1.encode("utf-8")) <= 63 and len(w_h2.encode("utf-8")) <= 63, (w_h1, w_h2)

        sub_dir = tmp / "sub_case"
        sub_dir.mkdir()
        (sub_dir / "Été.wav").write_bytes(b"")
        (sub_dir / "été.wav").write_bytes(b"")
        (sub_dir / "Été.lrc").write_text("[00:00.10]Upper\n", encoding="utf-8")
        (sub_dir / "UniqueCase.WAV").write_bytes(b"")
        (sub_dir / "uniquecase.lrc").write_text("[00:00.10]Unique\n", encoding="utf-8")
        (sub_dir / "Ambig.WAV").write_bytes(b"")
        (sub_dir / "ambig.lrc").write_text("[00:00.10]A\n", encoding="utf-8")
        (sub_dir / "AMBIG.srt").write_text("1\n00:00:00,100 --> 00:00:01,000\nB\n", encoding="utf-8")
        assert media_to_device._find_sibling_subtitle(sub_dir / "Été.wav") == sub_dir / "Été.lrc"
        assert media_to_device._find_sibling_subtitle(sub_dir / "été.wav") is None
        (sub_dir / "été.lrc").write_text("[00:00.10]Lower\n", encoding="utf-8")
        assert media_to_device._find_sibling_subtitle(sub_dir / "été.wav") == sub_dir / "été.lrc"
        assert media_to_device._find_sibling_subtitle(sub_dir / "UniqueCase.WAV") == sub_dir / "uniquecase.lrc"
        assert media_to_device._find_sibling_subtitle(sub_dir / "Ambig.WAV") is None

        # 5. Mixed direct + CD1/CD2 subfolders + ignoring hidden dirs/files
        mix_dir = tmp / "Mixed Box"
        mix_dir.mkdir()
        (mix_dir / "00 Prologue.wav").write_bytes(src_wav.read_bytes())
        (mix_dir / "._appledouble.wav").write_bytes(b"junk")
        (mix_dir / ".hidden").mkdir()
        (mix_dir / ".hidden" / "ignore.wav").write_bytes(src_wav.read_bytes())
        (mix_dir / "CD1").mkdir()
        (mix_dir / "CD1" / "01 Part A.wav").write_bytes(src_wav.read_bytes())
        (mix_dir / "CD2").mkdir()
        (mix_dir / "CD2" / "02 Part B.wav").write_bytes(src_wav.read_bytes())
        collected = media_to_device._collect_audio_files_in_dir(mix_dir)
        assert [p.name for p in collected] == ["00 Prologue.wav", "01 Part A.wav", "02 Part B.wav"]

        # Multi-disc book (CD1/CD2 each tagged track=1..2 without disc tags) preserves CD1..CD2 output numbering
        cd_book = tmp / "MultiDiscBook"
        (cd_book / "CD1").mkdir(parents=True)
        (cd_book / "CD2").mkdir(parents=True)
        cd_files = [
            cd_book / "CD1" / "01.wav",
            cd_book / "CD1" / "02.wav",
            cd_book / "CD2" / "01.wav",
            cd_book / "CD2" / "02.wav",
        ]
        for cf in cd_files:
            cf.write_bytes(src_wav.read_bytes())
        cd_probes = {
            cd_files[0]: {"format": {"duration": "1.0", "tags": {"album_artist": "Auth", "album": "Multi", "track": "1", "title": "D1T1"}}},
            cd_files[1]: {"format": {"duration": "1.0", "tags": {"album_artist": "Auth", "album": "Multi", "track": "2", "title": "D1T2"}}},
            cd_files[2]: {"format": {"duration": "1.0", "tags": {"album_artist": "Auth", "album": "Multi", "track": "1", "title": "D2T1"}}},
            cd_files[3]: {"format": {"duration": "1.0", "tags": {"album_artist": "Auth", "album": "Multi", "track": "2", "title": "D2T2"}}},
        }
        orig_probe_cd = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: cd_probes[p]
        try:
            cd_res = media_to_device.convert_media([cd_book], sd_dest / "cd_ord", mode="books", dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_cd
        assert [p[0].name for p in cd_res] == ["01 D1T1.wav", "02 D1T2.wav", "03 D2T1.wav", "04 D2T2.wav"], cd_res

        # Root-level prologue (no disc tag) + CD1 (disc=1) + CD2 (no disc tag) must keep prologue first
        pro_book = tmp / "PrologueMulti"
        (pro_book / "CD1").mkdir(parents=True)
        (pro_book / "CD2").mkdir(parents=True)
        pro_f = [
            pro_book / "00 Prologue.wav",
            pro_book / "CD1" / "01.wav",
            pro_book / "CD2" / "01.wav",
        ]
        for pf in pro_f:
            pf.write_bytes(src_wav.read_bytes())
        pro_probes = {
            pro_f[0]: {"format": {"duration": "1.0", "tags": {"album_artist": "Auth", "album": "Pro", "title": "Prologue"}}},
            pro_f[1]: {"format": {"duration": "1.0", "tags": {"album_artist": "Auth", "album": "Pro", "disc": "1", "track": "1", "title": "Ch1"}}},
            pro_f[2]: {"format": {"duration": "1.0", "tags": {"album_artist": "Auth", "album": "Pro", "track": "1", "title": "Ch2"}}},
        }
        orig_probe_pro = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: pro_probes[p]
        try:
            pro_res = media_to_device.convert_media([pro_book], sd_dest / "pro_ord", mode="books", dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_pro
        assert [p[0].name for p in pro_res] == ["01 Prologue.wav", "02 Ch1.wav", "03 Ch2.wav"], pro_res

        # Partially tagged album (tracks 5, 6, missing) must number sequentially 01..03 cleanly
        part_dir = tmp / "PartialTracks"
        part_dir.mkdir()
        part_f = [part_dir / "05.flac", part_dir / "06.flac", part_dir / "07.flac"]
        for pf in part_f:
            pf.write_bytes(b"")
        part_probes = {
            part_f[0]: {"format": {"duration": "10.0", "tags": {"artist": "Art", "album": "Part", "track": "5", "title": "Five"}}},
            part_f[1]: {"format": {"duration": "10.0", "tags": {"artist": "Art", "album": "Part", "track": "6", "title": "Six"}}},
            part_f[2]: {"format": {"duration": "10.0", "tags": {"artist": "Art", "album": "Part", "title": "Seven"}}},
        }
        orig_probe_part = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: part_probes[p]
        try:
            part_res = media_to_device.convert_media([part_dir], sd_dest / "part_ord", mode="music", dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_part
        assert [p[0].name for p in part_res] == ["01 Five.wav", "02 Six.wav", "03 Seven.wav"], part_res

        # Skipped existing WAV or orphan .cwx without --overwrite must NOT mix audio & transcript
        skip_src_dir = tmp / "SkipTest"
        skip_src_dir.mkdir()
        (skip_src_dir / "01 Song.wav").write_bytes(src_wav.read_bytes())
        (skip_src_dir / "01 Song.lrc").write_text("[00:00.10]Mismatched lyrics\n", encoding="utf-8")
        skip_dest = sd_dest / "skip_cwx"
        pre_wav = skip_dest / "music" / "Unknown Artist" / "SkipTest" / "01 Song.wav"
        pre_wav.parent.mkdir(parents=True, exist_ok=True)
        pre_wav.write_bytes(b"EXISTING_WAV")
        skip_res = media_to_device.convert_media([skip_src_dir], skip_dest, mode="music", overwrite=False)
        assert skip_res[0][0] == pre_wav and pre_wav.read_bytes() == b"EXISTING_WAV"
        assert not pre_wav.with_suffix(".cwx").exists(), "Skipped WAV must not receive new .cwx without --overwrite"

        orphan_dest = sd_dest / "orphan_cwx"
        orphan_wav = orphan_dest / "music" / "Unknown Artist" / "SkipTest" / "01 Song.wav"
        orphan_cwx = orphan_wav.with_suffix(".cwx")
        orphan_cwx.parent.mkdir(parents=True, exist_ok=True)
        orphan_cwx.write_bytes(b"ORPHAN_CWX")
        orphan_res = media_to_device.convert_media([skip_src_dir], orphan_dest, mode="music", overwrite=False)
        assert not orphan_wav.exists() and orphan_cwx.read_bytes() == b"ORPHAN_CWX" and orphan_res[0][1] == orphan_cwx

        # Mixed relative + absolute loose inputs with --album work cleanly without ValueError
        old_cwd = Path.cwd()
        rel_dir = tmp / "rel_mix"
        abs_dir = tmp / "abs_mix"
        rel_dir.mkdir()
        abs_dir.mkdir()
        (rel_dir / "01 Rel.wav").write_bytes(src_wav.read_bytes())
        (abs_dir / "02 Abs.wav").write_bytes(src_wav.read_bytes())
        media_to_device.os.chdir(rel_dir)
        try:
            mix_mode, mix_items = media_to_device.plan_sources(
                [Path("01 Rel.wav"), (abs_dir / "02 Abs.wav").resolve()],
                work_override="Combined",
                probe_fn=lambda _p: None,
            )
            assert mix_mode == "music" and len(mix_items) == 2
        finally:
            media_to_device.os.chdir(old_cwd)

        # Forced failure during --overwrite (stage_cwx write error, WAV rename error with cues, and WAV rename error without cues)
        fail_cwx_dest = sd_dest / "fail_cwx"
        fail_wav = fail_cwx_dest / "music" / "Unknown Artist" / "SkipTest" / "01 Song.wav"
        fail_cwx = fail_wav.with_suffix(".cwx")
        fail_wav.parent.mkdir(parents=True, exist_ok=True)
        fail_wav.write_bytes(b"OLD_WAV_BYTES")
        fail_cwx.write_bytes(b"OLD_CWX_BYTES")

        # (a) OSError when publishing staged WAV with incoming cues
        orig_replace = Path.replace
        def _fail_wav_replace(self_p: Path, target_p: Any) -> Path:
            if Path(target_p) == fail_wav and ".stage." in self_p.name:
                raise OSError("simulated rename fail on WAV")
            return orig_replace(self_p, target_p)
        Path.replace = _fail_wav_replace  # type: ignore[method-assign]
        saw_err_with_cues = False
        try:
            media_to_device.convert_media([skip_src_dir], fail_cwx_dest, mode="music", overwrite=True)
        except OSError:
            saw_err_with_cues = True
        finally:
            Path.replace = orig_replace  # type: ignore[method-assign]
        assert saw_err_with_cues
        assert fail_wav.read_bytes() == b"OLD_WAV_BYTES" and fail_cwx.read_bytes() == b"OLD_CWX_BYTES"

        # (b) OSError when publishing staged CWX after WAV succeeded -> must roll back BOTH files
        def _fail_cwx_replace(self_p: Path, target_p: Any) -> Path:
            if Path(target_p) == fail_cwx and ".stage." in self_p.name:
                raise OSError("simulated rename fail on CWX")
            return orig_replace(self_p, target_p)
        Path.replace = _fail_cwx_replace  # type: ignore[method-assign]
        saw_err_cwx_rep = False
        try:
            media_to_device.convert_media([skip_src_dir], fail_cwx_dest, mode="music", overwrite=True)
        except OSError:
            saw_err_cwx_rep = True
        finally:
            Path.replace = orig_replace  # type: ignore[method-assign]
        assert saw_err_cwx_rep
        assert fail_wav.read_bytes() == b"OLD_WAV_BYTES" and fail_cwx.read_bytes() == b"OLD_CWX_BYTES"

        # (c) OSError when publishing staged WAV without incoming cues (must preserve prior .cwx too)
        (skip_src_dir / "01 Song.lrc").unlink()
        Path.replace = _fail_wav_replace  # type: ignore[method-assign]
        saw_err_no_cues = False
        try:
            media_to_device.convert_media([skip_src_dir], fail_cwx_dest, mode="music", overwrite=True)
        except OSError:
            saw_err_no_cues = True
        finally:
            Path.replace = orig_replace  # type: ignore[method-assign]
        assert saw_err_no_cues
        assert fail_wav.read_bytes() == b"OLD_WAV_BYTES" and fail_cwx.read_bytes() == b"OLD_CWX_BYTES"

        # (d) OSError during stale .cwx backup/unlink without cues -> must roll back WAV & preserve prior .cwx
        def _fail_stale_cwx_move(self_p: Path, target_p: Any) -> Path:
            if self_p == fail_cwx:
                raise OSError("simulated stale cwx backup fail")
            return orig_replace(self_p, target_p)
        Path.replace = _fail_stale_cwx_move  # type: ignore[method-assign]
        saw_err_stale = False
        try:
            media_to_device.convert_media([skip_src_dir], fail_cwx_dest, mode="music", overwrite=True)
        except OSError:
            saw_err_stale = True
        finally:
            Path.replace = orig_replace  # type: ignore[method-assign]
        assert saw_err_stale
        assert fail_wav.read_bytes() == b"OLD_WAV_BYTES" and fail_cwx.read_bytes() == b"OLD_CWX_BYTES"

        # (e) OSError when deleting bak_cwx AFTER both stage renames succeeded -> BOTH new files survive
        (skip_src_dir / "01 Song.lrc").write_text("[00:00.10]New lyrics\n", encoding="utf-8")
        orig_unlink = Path.unlink
        def _fail_bak_cwx_unlink(self_p: Path, missing_ok: bool = False) -> None:
            if ".cwx.bak." in self_p.name:
                raise OSError("simulated bak_cwx unlink fail")
            orig_unlink(self_p, missing_ok=missing_ok)
        Path.unlink = _fail_bak_cwx_unlink  # type: ignore[method-assign]
        try:
            media_to_device.convert_media([skip_src_dir], fail_cwx_dest, mode="music", overwrite=True)
        finally:
            Path.unlink = orig_unlink  # type: ignore[method-assign]
        assert fail_wav.read_bytes()[:4] == b"RIFF" and fail_cwx.read_bytes()[:4] == b"CWX1"

        # (f) Existing directory at dst_wav OR dst_cwx with --overwrite must raise IsADirectoryError cleanly
        dir_coll = sd_dest / "dir_coll"
        coll_wav_dir = dir_coll / "music" / "Unknown Artist" / "SkipTest" / "01 Song.wav"
        coll_wav_dir.mkdir(parents=True)
        (coll_wav_dir / "keep.txt").write_text("stay", encoding="utf-8")
        saw_isdir_wav = False
        try:
            media_to_device.convert_media([skip_src_dir], dir_coll, mode="music", overwrite=True)
        except IsADirectoryError:
            saw_isdir_wav = True
        assert saw_isdir_wav and coll_wav_dir.is_dir() and (coll_wav_dir / "keep.txt").read_text() == "stay"

        dir_coll_cwx = sd_dest / "dir_coll_cwx"
        coll_cwx_dir = dir_coll_cwx / "music" / "Unknown Artist" / "SkipTest" / "01 Song.cwx"
        coll_cwx_dir.mkdir(parents=True)
        (coll_cwx_dir / "keep.txt").write_text("stay_cwx", encoding="utf-8")
        saw_isdir_cwx = False
        try:
            media_to_device.convert_media([skip_src_dir], dir_coll_cwx, mode="music", overwrite=True)
        except IsADirectoryError:
            saw_isdir_cwx = True
        assert saw_isdir_cwx and coll_cwx_dir.is_dir() and (coll_cwx_dir / "keep.txt").read_text() == "stay_cwx"

        # (g) Concurrent race: Worker A acquires lock, publishes WAV, stalls AFTER WAV rename until Worker B
        #     enters _dst_publish_lock(), then CWX fails & rolls back; Worker B enters lock AFTER rollback & skips.
        import contextlib as _ctx
        import threading as _th
        race_dest = sd_dest / "race_dest"
        race_wav = race_dest / "music" / "Unknown Artist" / "SkipTest" / "01 Song.wav"
        race_cwx = race_wav.with_suffix(".cwx")
        race_wav.parent.mkdir(parents=True, exist_ok=True)
        race_wav.write_bytes(b"ORIG_RACE_WAV")
        race_cwx.write_bytes(b"ORIG_RACE_CWX")
        a_after_wav = _th.Event()
        b_at_lock = _th.Event()
        b_tid_box: list[int] = []
        err_a: list[BaseException] = []
        err_b: list[BaseException] = []
        orig_rep_race = Path.replace
        orig_lock_race = media_to_device._dst_publish_lock
        @_ctx.contextmanager
        def _race_lock(lock_p: Path):
            if b_tid_box and _th.get_ident() == b_tid_box[0]:
                b_at_lock.set()
            with orig_lock_race(lock_p):
                yield
        def _race_rep_wrap(self_p: Path, target_p: Any) -> Path:
            if Path(target_p) == race_cwx and ".stage." in self_p.name:
                raise OSError("simulated CWX rename fail while B waits on lock")
            ret = orig_rep_race(self_p, target_p)
            if Path(target_p) == race_wav and ".stage." in self_p.name:
                a_after_wav.set()
                assert b_at_lock.wait(timeout=5.0)
                media_to_device.time.sleep(0.02)
            return ret
        Path.replace = _race_rep_wrap  # type: ignore[method-assign]
        media_to_device._dst_publish_lock = _race_lock  # type: ignore[assignment]
        def _worker_a() -> None:
            try:
                media_to_device.convert_media([skip_src_dir], race_dest, mode="music", overwrite=True)
            except BaseException as exc:
                err_a.append(exc)
        def _worker_b() -> None:
            try:
                b_tid_box.append(_th.get_ident())
                assert a_after_wav.wait(timeout=5.0)
                media_to_device.convert_media([skip_src_dir], race_dest, mode="music", overwrite=False)
            except BaseException as exc:
                err_b.append(exc)
        ta = _th.Thread(target=_worker_a)
        tb = _th.Thread(target=_worker_b)
        try:
            ta.start()
            tb.start()
            ta.join(timeout=5.0)
            tb.join(timeout=5.0)
        finally:
            Path.replace = orig_rep_race  # type: ignore[method-assign]
            media_to_device._dst_publish_lock = orig_lock_race  # type: ignore[assignment]
        assert not ta.is_alive() and not tb.is_alive()
        assert len(err_a) == 1 and isinstance(err_a[0], OSError) and not err_b, (err_a, err_b)
        assert race_wav.read_bytes() == b"ORIG_RACE_WAV" and race_cwx.read_bytes() == b"ORIG_RACE_CWX"
        assert sorted(p.name for p in race_wav.parent.iterdir()) == ["01 Song.cwx", "01 Song.wav"]

        # (h) Empty-destination concurrent race: Worker A publishes WAV & pauses AFTER WAV rename;
        #     Worker B (overwrite=False) waits inside _dst_publish_lock precheck until A fails CWX & rolls back WAV;
        #     B must NOT falsely skip and must publish valid WAV + CWX.
        race_empty = sd_dest / "race_empty"
        empty_wav = race_empty / "music" / "Unknown Artist" / "SkipTest" / "01 Song.wav"
        empty_cwx = empty_wav.with_suffix(".cwx")
        a2_after_wav = _th.Event()
        b2_at_lock = _th.Event()
        a2_tid_box: list[int] = []
        b2_tid_box: list[int] = []
        err_a2: list[BaseException] = []
        err_b2: list[BaseException] = []
        b2_saw_empty_on_lock: list[bool] = []
        @_ctx.contextmanager
        def _race2_lock(lock_p: Path):
            is_b = bool(b2_tid_box and _th.get_ident() == b2_tid_box[0])
            if is_b:
                b2_at_lock.set()
            with orig_lock_race(lock_p):
                if is_b and not b2_saw_empty_on_lock:
                    b2_saw_empty_on_lock.append(not empty_wav.exists() and not empty_cwx.exists())
                yield
        def _race2_rep(self_p: Path, target_p: Any) -> Path:
            if a2_tid_box and _th.get_ident() == a2_tid_box[0] and Path(target_p) == empty_cwx and ".stage." in self_p.name:
                raise OSError("simulated CWX rename fail on empty dest")
            ret = orig_rep_race(self_p, target_p)
            if a2_tid_box and _th.get_ident() == a2_tid_box[0] and Path(target_p) == empty_wav and ".stage." in self_p.name:
                a2_after_wav.set()
                assert b2_at_lock.wait(timeout=5.0)
                media_to_device.time.sleep(0.02)
            return ret
        Path.replace = _race2_rep  # type: ignore[method-assign]
        media_to_device._dst_publish_lock = _race2_lock  # type: ignore[assignment]
        def _worker_a2() -> None:
            try:
                a2_tid_box.append(_th.get_ident())
                media_to_device.convert_media([skip_src_dir], race_empty, mode="music", overwrite=False)
            except BaseException as exc:
                err_a2.append(exc)
        def _worker_b2() -> None:
            try:
                b2_tid_box.append(_th.get_ident())
                assert a2_after_wav.wait(timeout=5.0)
                media_to_device.convert_media([skip_src_dir], race_empty, mode="music", overwrite=False)
            except BaseException as exc:
                err_b2.append(exc)
        ta2 = _th.Thread(target=_worker_a2)
        tb2 = _th.Thread(target=_worker_b2)
        try:
            ta2.start()
            tb2.start()
            ta2.join(timeout=5.0)
            tb2.join(timeout=5.0)
        finally:
            Path.replace = orig_rep_race  # type: ignore[method-assign]
            media_to_device._dst_publish_lock = orig_lock_race  # type: ignore[assignment]
        assert not ta2.is_alive() and not tb2.is_alive()
        assert len(err_a2) == 1 and isinstance(err_a2[0], OSError) and not err_b2, (err_a2, err_b2)
        assert b2_saw_empty_on_lock == [True], b2_saw_empty_on_lock
        assert empty_wav.read_bytes()[:4] == b"RIFF" and empty_cwx.read_bytes()[:4] == b"CWX1"
        assert sorted(p.name for p in empty_wav.parent.iterdir()) == ["01 Song.cwx", "01 Song.wav"]

        # (i) Fallback O_EXCL lockfile mode must fail cleanly with bounded TimeoutError if stale lock persists
        stale_lock = sd_dest / "stale_lock_test" / ".01 Song.wav.lock"
        stale_lock.parent.mkdir(parents=True, exist_ok=True)
        stale_lock.write_text("pid=999999\n", encoding="utf-8")
        orig_fcntl_mod = media_to_device.fcntl
        orig_msvcrt_mod = media_to_device.msvcrt
        orig_timeout_s = media_to_device._PUBLISH_LOCK_TIMEOUT_S
        media_to_device.fcntl = None
        media_to_device.msvcrt = None
        media_to_device._PUBLISH_LOCK_TIMEOUT_S = 0.05
        saw_lock_timeout = False
        try:
            with media_to_device._dst_publish_lock(stale_lock):
                pass
        except TimeoutError as exc:
            saw_lock_timeout = str(stale_lock) in str(exc)
        finally:
            media_to_device.fcntl = orig_fcntl_mod
            media_to_device.msvcrt = orig_msvcrt_mod
            media_to_device._PUBLISH_LOCK_TIMEOUT_S = orig_timeout_s
        assert saw_lock_timeout, "expected bounded TimeoutError naming stale lock path"

        # (j) Post-lock logging uses staged WAV size so moving dst_wav after lock release cannot raise FileNotFoundError
        race_log_dest = sd_dest / "race_log_dest"
        race_log_wav = race_log_dest / "music" / "Unknown Artist" / "SkipTest" / "01 Song.wav"
        orig_unlink_log = Path.unlink
        def _unlink_steal_wav(self_p: Path, missing_ok: bool = False) -> None:
            orig_unlink_log(self_p, missing_ok=missing_ok)
            if self_p.name == ".01 Song.wav.lock" and race_log_wav.exists():
                race_log_wav.replace(race_log_wav.with_suffix(".stolen"))
        Path.unlink = _unlink_steal_wav  # type: ignore[method-assign]
        try:
            res_log = media_to_device.convert_media([skip_src_dir], race_log_dest, mode="music", overwrite=True)
        finally:
            Path.unlink = orig_unlink_log  # type: ignore[method-assign]
        assert res_log and res_log[0][0] == race_log_wav and race_log_wav.with_suffix(".stolen").exists()

        # 6. Multi-.m4b & zero-duration chapter guards in plan_sources & convert_item_audio
        m4b_1 = tmp / "book1.m4b"
        m4b_2 = tmp / "book2.m4b"
        m4b_1.write_bytes(b"")
        m4b_2.write_bytes(b"")
        fake_probes = {
            m4b_1: {
                "format": {"duration": "4.0", "tags": {"album_artist": "Author One", "album": "Book One"}},
                "streams": [],
                "chapters": [
                    {"start_time": "0.0", "end_time": "0.0", "tags": {"title": "Bookmark"}},
                    {"start_time": "0.0", "end_time": "2.0", "tags": {"title": "First Real"}},
                    {"start_time": "2.0", "end_time": "4.0", "tags": {"title": "Second Real"}},
                ],
            },
            m4b_2: {
                "format": {"duration": "2.0", "tags": {"album_artist": "Author Two", "album": "Book Two"}},
                "streams": [],
                "chapters": [
                    {"start_time": "0.0", "end_time": "0.0", "tags": {"title": "Empty Only"}},
                ],
            },
        }
        pmode, pitems = media_to_device.plan_sources([m4b_1, m4b_2], probe_fn=lambda p: fake_probes[p])
        assert pmode == "books"
        assert len(pitems) == 3
        assert [(it.person, it.work, it.index, it.title, it.start_sec, it.end_sec) for it in pitems] == [
            ("Author One", "Book One", 1, "First Real", 0.0, 2.0),
            ("Author One", "Book One", 2, "Second Real", 2.0, 4.0),
            ("Author Two", "Book Two", 1, "book2", None, None),
        ]

        zero_err = False
        try:
            media_to_device.convert_item_audio(
                media_to_device.SourceItem(m4b_1, 1, "Bad", "A", "B", start_sec=1.5, end_sec=1.5),
                tmp / "bad.wav", 16000, 1,
            )
        except ValueError:
            zero_err = True
        assert zero_err

        # 7. Hi-res rates (88200..192000 Hz) & real chaptered .m4b fixture (no probe_fn mock)
        if media_to_device.shutil.which("ffmpeg") and media_to_device.shutil.which("ffprobe"):
            hr_dest = tmp / "hr_sd"
            for hr_sr in (88200, 96000, 176400, 192000):
                for use_pcm in (False, True):
                    res_hr = media_to_device.convert_media(
                        [src_book], hr_dest, mode="music", sample_rate=hr_sr, channels=2,
                        pcm=use_pcm, overwrite=True,
                    )
                    hdr_hr = res_hr[0][0].read_bytes()[:60]
                    if use_pcm:
                        assert hdr_hr[36:40] == b"data"
                        assert struct.unpack_from("<HHIIHH", hdr_hr, 20) == (1, 2, hr_sr, hr_sr * 4, 4, 16)
                    else:
                        assert hdr_hr[52:56] == b"data"
                        ft, ch, sr_o, _, ba_o, bits_o = struct.unpack_from("<HHIIHH", hdr_hr, 20)
                        assert ft == 0x0011 and ch == 2 and sr_o == hr_sr and bits_o == 4 and ba_o <= 4096

            # Real chaptered .m4b fixture with real ffprobe + .srt
            tone_m4b_wav = tmp / "m4b_tone.wav"
            tone_m4b_pcm = [int(10000 * math.sin(2 * math.pi * 330 * i / 16000)) for i in range(16000 * 4)]
            cassini_to_device.write_pcm_wav(tone_m4b_wav, tone_m4b_pcm)
            ffmeta = tmp / "real_ch.ffmeta"
            ffmeta.write_text(
                ";FFMETADATA1\n"
                "album_artist=Mary Shelley\n"
                "album=Frankenstein\n"
                "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=2000\ntitle=Letter One\n"
                "[CHAPTER]\nTIMEBASE=1/1000\nSTART=2000\nEND=4000\ntitle=Letter Two\n",
                encoding="utf-8",
            )
            real_m4b = tmp / "frankenstein.m4b"
            subprocess.run(
                [media_to_device.shutil.which("ffmpeg"), "-v", "error", "-y", "-i", str(tone_m4b_wav), "-i", str(ffmeta), "-map_metadata", "1", "-c:a", "aac", "-f", "ipod", str(real_m4b)],
                check=True,
            )
            (tmp / "frankenstein.srt").write_text(
                "1\n00:00:00,200 --> 00:00:01,200\nNorth pole\n\n"
                "2\n00:00:02,200 --> 00:00:03,200\nIce ship\n",
                encoding="utf-8",
            )
            m4b_out = tmp / "m4b_real_out"
            m4b_res = media_to_device.convert_media([real_m4b], m4b_out, mode="auto", provision_sd=True)
            assert len(m4b_res) == 2
            for idx_m, (mw_p, mc_p) in enumerate(m4b_res):
                assert mw_p.is_file() and mw_p.read_bytes()[52:56] == b"data"
                assert mc_p is not None and mc_p.is_file() and mc_p.read_bytes()[:4] == b"CWX1"
                _, _, _, _, wc_m, _, _, _, woff_m, _ = struct.unpack_from("<4sHHIIIIII32s", mc_p.read_bytes(), 0)
                assert wc_m == 2, f"Chapter {idx_m + 1} word_count={wc_m}"

        # 8. R5-7 cross-group "A/B" vs "A?B" with identical album "Hits" & track "01 One"
        ab_a = tmp / "ab_a.wav"
        ab_b = tmp / "ab_b.wav"
        cassini_to_device.write_pcm_wav(ab_a, pcm_samples)
        cassini_to_device.write_pcm_wav(ab_b, pcm_b)
        (tmp / "ab_a.lrc").write_text("[00:00.10]Slash artist\n", encoding="utf-8")
        ab_probes = {
            ab_a: {"format": {"duration": "1.0", "tags": {"artist": "A/B", "album": "Hits", "track": "1", "title": "One"}}},
            ab_b: {"format": {"duration": "1.0", "tags": {"artist": "A?B", "album": "Hits", "track": "1", "title": "One"}}},
        }
        orig_probe_ab = media_to_device._probe_with_ffprobe
        media_to_device._probe_with_ffprobe = lambda p: ab_probes[p]
        try:
            ab_dest = sd_dest / "cross_grp"
            ab_batch = media_to_device.convert_media([ab_a, ab_b], ab_dest, mode="music")
            ab_solo_a = media_to_device.convert_media([ab_a], ab_dest, mode="music", dry_run=True)
            ab_solo_b = media_to_device.convert_media([ab_b], ab_dest, mode="music", dry_run=True)
        finally:
            media_to_device._probe_with_ffprobe = orig_probe_ab
        assert ab_batch[0][0].parent != ab_batch[1][0].parent
        assert ab_batch[0][0] == ab_solo_a[0][0] and ab_batch[1][0] == ab_solo_b[0][0]
        assert ab_batch[0][0].read_bytes() != ab_batch[1][0].read_bytes()
        assert ab_batch[0][1] is not None and ab_batch[0][1].is_file()
        assert ab_batch[1][1] is None and not ab_batch[1][0].with_suffix(".cwx").exists()

        # 9. R5-10: --mount rejects missing dir without creating it; --dest creates dir offline
        missing_media_mnt = tmp / "missing_media_mnt"
        assert media_to_device.main([str(src_book), "--mount", str(missing_media_mnt), "--dry-run"]) != 0
        assert not missing_media_mnt.exists()
        offline_media_dest = tmp / "offline_media_dest"
        assert media_to_device.main([str(src_book), "--dest", str(offline_media_dest), "--mode", "books"]) == 0
        assert (offline_media_dest / "audiobooks" / "Unknown Author" / "Untagged Book" / "01 Opening.wav").is_file()

        # 10. R5-12: Bounded output WAV header read (<= 60 B) inside convert_item_audio()
        spy_out_wav = tmp / "spy_conv_out.wav"
        out_reads: list[int] = []
        orig_open_r12 = Path.open
        def _spy_open_out(self_p: Path, *a: Any, **kw: Any) -> Any:
            fobj = orig_open_r12(self_p, *a, **kw)
            if self_p == spy_out_wav and (not a or "r" in str(a[0])):
                orig_r = fobj.read
                def _rec_r(n: int = -1) -> bytes:
                    out_reads.append(n)
                    return orig_r(n)
                fobj.read = _rec_r  # type: ignore[method-assign]
            return fobj
        Path.open = _spy_open_out  # type: ignore[method-assign]
        try:
            dur_spy = media_to_device.convert_item_audio(
                media_to_device.SourceItem(src_wav, 1, "Spy", "A", "B", duration_ms=1000),
                spy_out_wav, 16000, 1,
            )
        finally:
            Path.open = orig_open_r12  # type: ignore[method-assign]
        assert 900 <= dur_spy <= 1100 and out_reads and all(0 < n <= 60 for n in out_reads), out_reads

        # 11. R5-13: normalize_ffmpeg_wav_to_dst rejects truncated data, incomplete blocks, bad fact, short copy EOF
        norm_dst = tmp / "norm_keep.wav"
        norm_dst.write_bytes(b"KEEP_PRIOR_WAV")
        ba_n, spb_n, sr_n = 256, 505, 16000
        blk_n = b"\x11" * ba_n
        fmt_n = struct.pack("<4sIHHIIHHHH", b"fmt ", 20, 0x0011, 1, sr_n, (sr_n * ba_n) // spb_n, ba_n, 4, 2, spb_n)

        bad_norm_cases = [
            # Truncated data chunk (declares 2 blocks, file has 1)
            (
                struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_n) + 12 + 8 + 2 * ba_n, b"WAVE")
                + fmt_n + struct.pack("<4sII", b"fact", 4, 2 * spb_n)
                + struct.pack("<4sI", b"data", 2 * ba_n) + blk_n
            ),
            # Incomplete trailing block (300 B not divisible by 256)
            (
                struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_n) + 12 + 8 + 300, b"WAVE")
                + fmt_n + struct.pack("<4sII", b"fact", 4, spb_n)
                + struct.pack("<4sI", b"data", 300) + (b"\x22" * 300)
            ),
            # Mismatched fact > full_blocks * spb
            (
                struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_n) + 12 + 8 + ba_n, b"WAVE")
                + fmt_n + struct.pack("<4sII", b"fact", 4, spb_n + 50)
                + struct.pack("<4sI", b"data", ba_n) + blk_n
            ),
            # Zero fact count
            (
                struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_n) + 12 + 8 + ba_n, b"WAVE")
                + fmt_n + struct.pack("<4sII", b"fact", 4, 0)
                + struct.pack("<4sI", b"data", ba_n) + blk_n
            ),
        ]
        for idx_bn, payload_bn in enumerate(bad_norm_cases):
            bad_src = tmp / f"bad_norm_{idx_bn}.wav"
            bad_src.write_bytes(payload_bn)
            saw_bn = False
            try:
                media_to_device.normalize_ffmpeg_wav_to_dst(bad_src, norm_dst, pcm=False)
            except ValueError:
                saw_bn = True
            assert saw_bn, f"Expected ValueError for bad_norm case {idx_bn}"
            assert norm_dst.read_bytes() == b"KEEP_PRIOR_WAV"

        # Short copy EOF during data copy loop (valid header + file size, but read returns short)
        valid_norm_src = tmp / "valid_norm_src.wav"
        valid_norm_src.write_bytes(
            struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_n) + 12 + 8 + ba_n, b"WAVE")
            + fmt_n + struct.pack("<4sII", b"fact", 4, spb_n)
            + struct.pack("<4sI", b"data", ba_n) + blk_n
        )
        orig_builtins_open = open
        import builtins as _builtins
        def _short_copy_open(file, mode="r", *a, **kw):
            fobj = orig_builtins_open(file, mode, *a, **kw)
            if Path(file) == valid_norm_src and "r" in str(mode):
                orig_rd = fobj.read
                def _short_rd(n: int = -1):
                    if n >= ba_n:
                        return b""
                    return orig_rd(n)
                fobj.read = _short_rd  # type: ignore[method-assign]
            return fobj
        _builtins.open = _short_copy_open  # type: ignore[assignment]
        saw_short_eof = False
        try:
            media_to_device.normalize_ffmpeg_wav_to_dst(valid_norm_src, norm_dst, pcm=False)
        except ValueError as exc:
            saw_short_eof = "Short read" in str(exc)
        finally:
            _builtins.open = orig_builtins_open  # type: ignore[assignment]
        assert saw_short_eof and norm_dst.read_bytes() == b"KEEP_PRIOR_WAV"

        orig_m2d_max = openfw_wav.MAX_WAV_FILE_BYTES
        openfw_wav.MAX_WAV_FILE_BYTES = 100
        saw_oversize_m2d = False
        try:
            media_to_device.normalize_ffmpeg_wav_to_dst(valid_norm_src, norm_dst, pcm=False)
        except ValueError:
            saw_oversize_m2d = True
        finally:
            openfw_wav.MAX_WAV_FILE_BYTES = orig_m2d_max
        assert saw_oversize_m2d and norm_dst.read_bytes() == b"KEEP_PRIOR_WAV"

        # 11b. _convert_pcm_wav_streaming rejects incomplete trailing PCM frames without touching dst_wav
        stream_keep = tmp / "stream_keep.wav"
        stream_keep.write_bytes(b"KEEP_STREAM_WAV")
        for bad_ch, bad_dsz in ((1, 3), (2, 6)):
            bad_pcm_stream = tmp / f"bad_stream_{bad_ch}_{bad_dsz}.wav"
            bad_pcm_hdr = bytearray(44)
            bad_pcm_hdr[0:4] = b"RIFF"
            struct.pack_into("<I", bad_pcm_hdr, 4, 36 + bad_dsz)
            bad_pcm_hdr[8:16] = b"WAVEfmt "
            struct.pack_into("<IHHIIHH", bad_pcm_hdr, 16, 16, 1, bad_ch, 16000, 16000 * bad_ch * 2, bad_ch * 2, 16)
            bad_pcm_hdr[36:40] = b"data"
            struct.pack_into("<I", bad_pcm_hdr, 40, bad_dsz)
            bad_pcm_stream.write_bytes(bytes(bad_pcm_hdr) + (b"\x01" * bad_dsz))
            saw_stream_err = False
            try:
                media_to_device._convert_pcm_wav_streaming(bad_pcm_stream, stream_keep, 16000, 1, pcm=False)
            except ValueError as exc:
                saw_stream_err = "Incomplete PCM sample frame" in str(exc)
            assert saw_stream_err and stream_keep.read_bytes() == b"KEEP_STREAM_WAV"

        # 11c. _truncate_component_stable keeps SHA-1 disambiguation & <= max_bytes on tight multi-byte UTF-8 budgets
        jp_a = media_to_device._truncate_component_stable("日本語_1", 8, "Book", raw="日本語/1")
        jp_b = media_to_device._truncate_component_stable("日本語_1", 8, "Book", raw="日本語?1")
        assert jp_a != jp_b and len(jp_a.encode("utf-8")) <= 8 and len(jp_b.encode("utf-8")) <= 8, (jp_a, jp_b)
        cz_a = media_to_device._truncate_component_stable("Čapek_1", 8, "Book", raw="Čapek/1")
        cz_b = media_to_device._truncate_component_stable("Čapek_1", 8, "Book", raw="Čapek?1")
        assert cz_a != cz_b and len(cz_a.encode("utf-8")) <= 8 and len(cz_b.encode("utf-8")) <= 8, (cz_a, cz_b)
        tiny_a = media_to_device._truncate_component_stable("日本語_1", 4, "Book", raw="日本語/1")
        tiny_b = media_to_device._truncate_component_stable("日本語_1", 4, "Book", raw="日本語?1")
        assert tiny_a != tiny_b and len(tiny_a.encode("utf-8")) <= 4 and len(tiny_b.encode("utf-8")) <= 4, (tiny_a, tiny_b)
        fb_clamped = media_to_device._truncate_component_stable("", 6, "FallbackLong", raw="")
        assert fb_clamped == "Fallba" and len(fb_clamped.encode("utf-8")) <= 6, fb_clamped
        fb_hash_clamped = media_to_device._truncate_component_stable("", 6, "FallbackLong", raw="/")
        assert len(fb_hash_clamped) == 6 and len(fb_hash_clamped.encode("utf-8")) <= 6, fb_hash_clamped

        # 12. E2E-16: Overlong inputs (200 B author/book/title/word) -> bounded <=63/<=159/<=31/<=19/<=47 B + explicit ValueError on impossible limits
        ov_p, ov_w, ov_fns = media_to_device.build_safe_output_paths(
            "audiobooks",
            "Author_" * 35,
            "Book_" * 45,
            [(1, "Chapter_" * 30)],
        )
        assert len(ov_p.encode("utf-8")) <= 63 and len(ov_w.encode("utf-8")) <= 63
        assert len(ov_fns[0].encode("utf-8")) <= 63
        assert len(f"/audiobooks/{ov_p}/{ov_w}/{ov_fns[0]}".encode("utf-8")) <= 159
        ov_cues = [media_to_device.TimedCue(0, 2000, "LongWord_" * 25)]
        ov_cwx = media_to_device.cues_to_cwx_bytes(ov_cues, title="T" * 200, speaker_label="L" * 200, duration_ms=2000)
        _, _, _, _, ov_wc, ov_spko, _, _, ov_wo, ov_traw = struct.unpack_from("<4sHHIIIIII32s", ov_cwx, 0)
        assert len(ov_traw.split(b"\x00", 1)[0]) <= 31
        assert len(ov_cwx[ov_spko : ov_spko + 24][4:24].split(b"\x00", 1)[0]) <= 19
        p_ov = ov_wo
        for _ in range(ov_wc):
            _, _, _, _, tl_ov = struct.unpack_from("<IIBBB", ov_cwx, p_ov)
            assert tl_ov <= 47
            p_ov += 11 + tl_ov

        orig_dir_cap = media_to_device.OPENFW_MAX_DIR_BYTES
        media_to_device.OPENFW_MAX_DIR_BYTES = 20
        saw_budget_err = False
        try:
            media_to_device.build_safe_output_paths("audiobooks", "A", "B", [(1, "C")])
        except ValueError:
            saw_budget_err = True
        finally:
            media_to_device.OPENFW_MAX_DIR_BYTES = orig_dir_cap
        assert saw_budget_err

        # Also test CLI returns non-zero cleanly when impossible limit triggers
        media_to_device.OPENFW_MAX_DIR_BYTES = 20
        try:
            rc_ov = media_to_device.main([str(src_book), "--dest", str(tmp / "ov_cli_out"), "--mode", "books", "--dry-run"])
            assert rc_ov != 0
        finally:
            media_to_device.OPENFW_MAX_DIR_BYTES = orig_dir_cap

        # 13. MP3 path planning, MPEG-1/MPEG-2 bitrate validation, and Xing/LAME gapless duration parser
        _, _, mp3_fns = media_to_device.build_safe_output_paths("music", "Artist", "Album", [(1, "Intro"), (1, "Intro")], ext=".mp3")
        assert mp3_fns == ["01 Intro.mp3", "01 Intro_2.mp3"]
        assert media_to_device._normalize_mp3_bitrate(None, resolved_mode="books", sample_rate=16000, channels=1) == "48k"
        assert media_to_device._normalize_mp3_bitrate(None, resolved_mode="music", sample_rate=44100, channels=2) == "128k"
        assert media_to_device._normalize_mp3_bitrate("64000", resolved_mode="books", sample_rate=16000, channels=1) == "64k"
        saw_bad_br = False
        try:
            media_to_device._normalize_mp3_bitrate("192k", resolved_mode="books", sample_rate=16000, channels=1)
        except ValueError:
            saw_bad_br = True
        assert saw_bad_br
        # Synthetic Frame 0 Xing + LAME gapless header (10 frames * 576 = 5760, enc_delay=576, enc_pad=1024 -> 5760 - 1600 = 4160 -> 260 ms @ 16 kHz)
        xing_lame = bytearray(288)
        xing_lame[0:4] = b"\xff\xf3\x58\xc4"
        xing_lame[13:17] = b"Xing"
        struct.pack_into(">II", xing_lame, 17, 0x01, 10)  # FRAMES flag + 10 frames
        xing_lame[25:29] = b"LAME"
        d_val = (576 << 12) | 1024
        xing_lame[25 + 21 : 25 + 24] = bytes([(d_val >> 16) & 0xFF, (d_val >> 8) & 0xFF, d_val & 0xFF])
        xl_path = tmp / "gapless_hdr.mp3"
        xl_path.write_bytes(bytes(xing_lame))
        assert media_to_device._mp3_duration_ms(xl_path, 16000) == 260

    print("[PASS] media_to_device.py tag fallback, padding, 63B/159B UTF-8, 0xFFFE, zero-ch guard, fallback, CWX1, & Books/Music output")


def test_qemu_tools_offline() -> None:
    openfw_tools = TOOLS_DIR.parent / "open_fw" / "tools"
    if str(openfw_tools) not in sys.path:
        sys.path.insert(0, str(openfw_tools))
    import capture_qemu_screenshots as cqs  # noqa: E402
    import run_qemu  # noqa: E402

    # 1. run_qemu.py QEMU candidate list, PATH vs explicit ./name resolution & OPENFW_BUILD_DIR override
    assert run_qemu.resolve_default_qemu() in run_qemu.QEMU_CANDIDATES
    assert cqs.resolve_qemu_bin("python3") is not None
    assert cqs.resolve_qemu_bin("definitely_nonexistent_qemu_bin_12345") is None
    with tempfile.TemporaryDirectory(prefix="test_qemu_rel_") as qrel_td:
        qrel_dir = Path(qrel_td)
        local_q = qrel_dir / "qemu-system-arm"
        local_q.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        path_dir = qrel_dir / "bin"
        path_dir.mkdir()
        (path_dir / "qemu-system-arm").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        old_cwd = Path.cwd()
        old_path = media_to_device.os.environ.get("PATH", "")
        media_to_device.os.chdir(qrel_dir)
        media_to_device.os.environ["PATH"] = str(path_dir)
        try:
            assert cqs.resolve_qemu_bin("./qemu-system-arm") == str(local_q.resolve())
            assert run_qemu.resolve_qemu_bin("./missing-qemu") is None
        finally:
            media_to_device.os.chdir(old_cwd)
            media_to_device.os.environ["PATH"] = old_path
    env_test = dict(media_to_device.os.environ)
    env_test["OPENFW_BUILD_DIR"] = "/tmp/custom_openfw_build_dir"
    out_bd = subprocess.check_output(
        [
            sys.executable,
            "-c",
            "import sys; sys.path.insert(0, sys.argv[1]); import run_qemu; print(run_qemu.BUILD_DIR)",
            str(openfw_tools),
        ],
        env=env_test,
        text=True,
    ).strip()
    assert out_bd == "/tmp/custom_openfw_build_dir", out_bd

    # A colourful QEMU welcome panel used to pass the non-black test even
    # when only the first two pixels of every firmware burst were written.
    class _ResetLCD:
        def read_mem(self, addr: int, size: int) -> bytes:
            assert (addr - run_qemu.FB_ADDR) % (run_qemu.LCD_STRIDE * 2) == run_qemu.LCD_X_OFF * 2
            return bytes(range(size))

    initial = run_qemu.sample_reset_lcd(_ResetLCD())  # type: ignore[arg-type]
    fb = bytearray(run_qemu.LCD_H * run_qemu.LCD_STRIDE * 2)
    for offset, row in initial.items():
        fb[offset:offset + len(row)] = row
        fb[offset:offset + 4] = b"\x00" * 4
    try:
        run_qemu.check_lcd_redrawn(bytes(fb), initial)
    except RuntimeError as err:
        assert "startup graphic" in str(err)
    else:
        raise AssertionError("accepted QEMU's placeholder as the recorder display")
    run_qemu.check_lcd_redrawn(b"\xe8\x10" * (len(fb) // 2), initial)

    # Check all four corners after the ST7735S landscape rotation.
    panel = bytearray(run_qemu.LCD_STRIDE * run_qemu.LCD_H * 2)
    draw = bytearray(160 * 80 * 2)
    for pixel, (x, y) in enumerate(((0, 0), (159, 0), (0, 79), (159, 79)), 1):
        draw[(y * 160 + x) * 2] = pixel
        panel[((159 - x) * 128 + 26 + y) * 2] = pixel
    cqs.check_panel_pixels(bytes(panel), bytes(draw))
    draw[-1] = 1
    try:
        cqs.check_panel_pixels(bytes(panel), bytes(draw))
    except RuntimeError as err:
        assert "(159, 79)" in str(err)
    else:
        raise AssertionError("a partially presented frame must not be captured")

    # 2. wait_for_boot & tap_key timeout enforcement + KEY_NONE cleanup
    class _StallGdb:
        def __init__(self, tick: int = 100) -> None:
            self.tick = tick
        def continue_for(self, _s: float) -> str:
            return "S02"
        def read_u32(self, _addr: int) -> int:
            return self.tick

    class _SpyQmp:
        def __init__(self) -> None:
            self.keys: list[int] = []
        def set_key(self, adc: int) -> None:
            self.keys.append(adc)

    stall_boot = False
    try:
        cqs.wait_for_boot(_StallGdb(100), 0x1000, target_ms=2600, max_iters=3, step_s=0.0)  # type: ignore[arg-type]
    except TimeoutError:
        stall_boot = True
    assert stall_boot

    spy_qmp_tmo = _SpyQmp()
    stall_key = False
    try:
        cqs.tap_key(spy_qmp_tmo, _StallGdb(100), 0x1000, cqs.KEY_RIGHT, hold_ms=80, max_iters=2, step_s=0.0)  # type: ignore[arg-type]
    except TimeoutError:
        stall_key = True
    assert stall_key and spy_qmp_tmo.keys[-1] == cqs.KEY_NONE, spy_qmp_tmo.keys

    # 3. Full BT=1 tour verification (5x LEFT reset, 12x RIGHT to About, 2x ENTER for Sync->List->BT)
    class _SimTour:
        def __init__(self, *, bt: bool = True, fail_about: bool = False) -> None:
            self.tick = 3000
            self.screen = cqs.UI_SCR_HOME
            self.home_focus = 1
            self.set_row = 0
            self.usb_active = 0
            self.vbus = False
            self.bt = bt
            self.fail_about = fail_about
            self.key_log: list[int] = []
            self.right_count_in_settings = 0

        def set_key(self, adc: int) -> None:
            self.key_log.append(adc)
            if adc == cqs.KEY_NONE:
                return
            if self.screen == cqs.UI_SCR_HOME:
                if adc == cqs.KEY_LEFT:
                    self.home_focus = max(0, self.home_focus - 1)
                elif adc == cqs.KEY_RIGHT:
                    self.home_focus = min(3, self.home_focus + 1)
                elif adc == cqs.KEY_ENTER:
                    if self.home_focus == 1:
                        self.screen = cqs.UI_SCR_FILES
                    elif self.home_focus == 2:
                        self.screen = cqs.UI_SCR_SETTINGS
                        self.set_row = 0
                        self.right_count_in_settings = 0
                    elif self.home_focus == 3:
                        self.screen = cqs.UI_SCR_LIST if self.bt else cqs.UI_SCR_HOME
            elif self.screen == cqs.UI_SCR_FILES:
                if adc == cqs.KEY_BACK:
                    self.screen = cqs.UI_SCR_HOME
            elif self.screen == cqs.UI_SCR_SETTINGS:
                if adc == cqs.KEY_RIGHT:
                    self.set_row += 1
                    self.right_count_in_settings += 1
                elif adc == cqs.KEY_BACK:
                    self.screen = cqs.UI_SCR_HOME
                elif adc == cqs.KEY_ENTER:
                    about_target = 12 if self.bt else 9
                    if self.set_row == 8 and self.vbus:
                        self.usb_active = 1
                        self.screen = cqs.UI_SCR_USB
                    elif self.set_row == about_target and not self.fail_about:
                        self.screen = cqs.UI_SCR_ABOUT
                    else:
                        self.screen = cqs.UI_SCR_SETTINGS
            elif self.screen == cqs.UI_SCR_ABOUT:
                if adc == cqs.KEY_BACK:
                    self.screen = cqs.UI_SCR_SETTINGS
            elif self.screen == cqs.UI_SCR_LIST:
                if adc == cqs.KEY_ENTER:
                    self.screen = cqs.UI_SCR_BT

        def continue_for(self, _s: float) -> str:
            self.tick += 200
            return "S02"

        def read_u32(self, addr: int) -> int:
            if addr == 0x1000:
                return self.tick
            if addr == 0x2000:
                return self.screen
            if addr == 0x3000:
                return self.usb_active
            raise KeyError(addr)

    syms_bt1 = {"g_systick_ms": (0x1000, 4), "g_ui_screen": (0x2000, 4), "g_usb_active": (0x3000, 4), "ui_tr_bt": (0x4000, 4)}
    with tempfile.TemporaryDirectory(prefix="test_qemu_tour_") as qtd:
        qdir = Path(qtd)
        captured: list[str] = []
        sim = _SimTour(bt=True)
        cqs.run_pass1_tour(
            sim, sim, syms_bt1, qdir, 1,  # type: ignore[arg-type]
            capture_fn=lambda _g, out_p, _sc: (captured.append(out_p.name), out_p.write_bytes(b"PNG")),
        )
        assert captured == [
            "openfw_qemu_home.png",
            "openfw_qemu_files.png",
            "openfw_qemu_settings.png",
            "openfw_qemu_about.png",
            "openfw_qemu_bt.png",
        ]
        assert sim.right_count_in_settings == 12

        # Screen mismatch must raise RuntimeError BEFORE writing PNG
        bad_dir = qdir / "bad_about"
        bad_dir.mkdir()
        bad_sim = _SimTour(bt=True, fail_about=True)
        saw_scr_err = False
        try:
            cqs.run_pass1_tour(
                bad_sim, bad_sim, syms_bt1, bad_dir, 1,  # type: ignore[arg-type]
                capture_fn=lambda _g, out_p, _sc: out_p.write_bytes(b"PNG"),
            )
        except RuntimeError as exc:
            saw_scr_err = "About" in str(exc)
        assert saw_scr_err and not (bad_dir / "openfw_qemu_about.png").exists()

        # Pass 2 USB check: aborts if g_usb_active != 1 or screen != UI_SCR_USB
        usb_bad = _SimTour(bt=True)
        usb_bad.usb_active = 0
        saw_usb_err = False
        try:
            cqs.run_pass2_usb(
                usb_bad, usb_bad, syms_bt1, bad_dir, 1,  # type: ignore[arg-type]
                capture_fn=lambda _g, out_p, _sc: out_p.write_bytes(b"PNG"),
            )
        except RuntimeError as exc:
            saw_usb_err = "g_usb_active=1" in str(exc)
        assert saw_usb_err and not (bad_dir / "openfw_qemu_usb.png").exists()

        usb_ok = _SimTour(bt=True)
        usb_ok.usb_active = 1
        usb_ok.screen = cqs.UI_SCR_USB
        usb_caps: list[str] = []
        cqs.run_pass2_usb(
            usb_ok, usb_ok, syms_bt1, qdir, 1,  # type: ignore[arg-type]
            capture_fn=lambda _g, out_p, _sc: (usb_caps.append(out_p.name), out_p.write_bytes(b"PNG")),
        )
        assert usb_caps == ["openfw_qemu_usb.png"]

        assert not usb_ok.key_log
        usb_menu = _SimTour(bt=True)
        usb_menu.vbus = True
        usb_caps.clear()
        cqs.run_pass2_usb(
            usb_menu, usb_menu, syms_bt1, qdir, 1,  # type: ignore[arg-type]
            capture_fn=lambda _g, out_p, _sc: usb_caps.append(out_p.name),
        )
        assert usb_menu.right_count_in_settings == 8 and usb_menu.usb_active == 1
        assert usb_caps == ["openfw_qemu_usb.png"]

    print("[PASS] capture_qemu_screenshots.py & run_qemu.py offline QMP/GDB tour & assertion tests")


def test_openfw_usb_error_mapping() -> None:
    import ctypes
    import errno
    import types

    class _FakeFn:
        def __init__(self, fn) -> None:
            self._fn = fn
            self.argtypes: list[Any] = []
            self.restype: Any = None

        def __call__(self, *a: Any) -> Any:
            return self._fn(*a)

    class _FakeLib:
        def __init__(self, *, open_rc: int = 0, active_rc: int = 0) -> None:
            self.events: list[Any] = []
            self._dev_arr = (ctypes.c_void_p * 1)(0x1111)
            self.libusb_init = _FakeFn(self._init)
            self.libusb_exit = _FakeFn(lambda ctx: self.events.append(("exit", ctx)))
            self.libusb_open_device_with_vid_pid = _FakeFn(lambda *a: 0)
            self.libusb_get_device_list = _FakeFn(self._get_device_list)
            self.libusb_free_device_list = _FakeFn(lambda *a: self.events.append("free_device_list"))
            self.libusb_get_device_descriptor = _FakeFn(self._get_desc)
            self.libusb_open = _FakeFn(lambda dev, hp: self._open(hp, open_rc))
            self.libusb_kernel_driver_active = _FakeFn(lambda h, i: (self.events.append(("kernel_driver_active", active_rc)), active_rc)[1])
            self.libusb_detach_kernel_driver = _FakeFn(lambda *a: 0)
            self.libusb_attach_kernel_driver = _FakeFn(lambda *a: 0)
            self.libusb_claim_interface = _FakeFn(lambda h, i: (self.events.append("claim_interface"), 0)[1])
            self.libusb_release_interface = _FakeFn(lambda h, i: (self.events.append("release_interface"), 0)[1])
            self.libusb_bulk_transfer = _FakeFn(lambda *a: -1)
            self.libusb_close = _FakeFn(lambda h: self.events.append(("close", h)))
            self.libusb_get_device = _FakeFn(lambda h: 0x1111)
            self.libusb_control_transfer = _FakeFn(lambda *a: -1)

        def _init(self, ctx_pp: Any) -> int:
            ctypes.cast(ctx_pp, ctypes.POINTER(ctypes.c_void_p))[0] = 0x9999
            self.events.append("init")
            return 0

        def _get_device_list(self, _ctx: Any, out_pp: Any) -> int:
            ctypes.cast(out_pp, ctypes.POINTER(ctypes.c_void_p))[0] = ctypes.cast(self._dev_arr, ctypes.c_void_p).value
            self.events.append("get_device_list")
            return 1

        def _get_desc(self, _dev: Any, buf_ptr: Any) -> int:
            addr = buf_ptr.value if hasattr(buf_ptr, "value") else buf_ptr
            arr = (ctypes.c_ubyte * 18).from_address(addr)
            arr[8], arr[9] = 0x09, 0x12
            arr[10], arr[11] = 0x01, 0x00
            return 0

        def _open(self, hp: Any, rc: int) -> int:
            self.events.append(("open", rc))
            if rc == 0:
                ctypes.cast(hp, ctypes.POINTER(ctypes.c_void_p))[0] = 0x2222
            return rc

    orig_cdll = openfw_usb.ctypes.CDLL
    orig_find_sg = openfw_usb.find_sg_device
    orig_libusb_cls = openfw_usb.LibUsbCtypesBulkTransport
    orig_pyusb_mods = {k: sys.modules.get(k) for k in ("usb", "usb.core", "usb.util")}

    # Ensure pyusb is absent when testing libusb fallback to DeviceNotFoundError
    fake_missing_usb = types.ModuleType("usb")
    try:
        openfw_usb.find_sg_device = lambda *a, **k: None  # type: ignore[assignment]
        sys.modules["usb"] = fake_missing_usb
        sys.modules.pop("usb.core", None)
        sys.modules.pop("usb.util", None)

        # 1. libusb_kernel_driver_active returning -3, -6, -99, and -12
        for rc_active, direct_exc, live_exc in (
            (-3, PermissionError, openfw_usb.DevicePermissionError),
            (-6, OSError, OSError),
            (-99, RuntimeError, openfw_usb.DeviceNotFoundError),
        ):
            lib_direct = _FakeLib(active_rc=rc_active)
            openfw_usb.ctypes.CDLL = lambda _n, _lib=lib_direct: _lib  # type: ignore[assignment]
            got_direct: BaseException | None = None
            try:
                openfw_usb.LibUsbCtypesBulkTransport()
            except BaseException as exc:
                got_direct = exc
            assert type(got_direct) is direct_exc, f"active={rc_active} direct got {got_direct!r}"
            if rc_active == -6:
                assert getattr(got_direct, "errno", None) == errno.EBUSY
            assert any(isinstance(e, tuple) and e[0] == "close" for e in lib_direct.events)
            assert any(isinstance(e, tuple) and e[0] == "exit" for e in lib_direct.events)
            assert "claim_interface" not in lib_direct.events

            lib_live = _FakeLib(active_rc=rc_active)
            openfw_usb.ctypes.CDLL = lambda _n, _lib=lib_live: _lib  # type: ignore[assignment]
            got_live: BaseException | None = None
            try:
                openfw_usb.open_live_transport()
            except BaseException as exc:
                got_live = exc
            assert type(got_live) is live_exc, f"active={rc_active} live got {got_live!r}"
            if rc_active == -6:
                assert getattr(got_live, "errno", None) == errno.EBUSY
            assert "claim_interface" not in lib_live.events

        # -12 (LIBUSB_ERROR_NOT_SUPPORTED) must remain non-fatal
        lib_notsup = _FakeLib(active_rc=-12)
        openfw_usb.ctypes.CDLL = lambda _n, _lib=lib_notsup: _lib  # type: ignore[assignment]
        tr_notsup = openfw_usb.open_live_transport()
        assert isinstance(tr_notsup, openfw_usb.LibUsbCtypesBulkTransport)
        assert tr_notsup._reattach is False
        assert "claim_interface" in lib_notsup.events
        tr_notsup.close()

        # 2. libusb_open returning -6 and -99
        for rc_open, direct_exc, live_exc in (
            (-6, OSError, OSError),
            (-99, RuntimeError, openfw_usb.DeviceNotFoundError),
        ):
            lib_direct = _FakeLib(open_rc=rc_open)
            openfw_usb.ctypes.CDLL = lambda _n, _lib=lib_direct: _lib  # type: ignore[assignment]
            got_direct = None
            try:
                openfw_usb.LibUsbCtypesBulkTransport()
            except BaseException as exc:
                got_direct = exc
            assert type(got_direct) is direct_exc, f"open={rc_open} direct got {got_direct!r}"
            if rc_open == -6:
                assert getattr(got_direct, "errno", None) == errno.EBUSY
            assert "free_device_list" in lib_direct.events
            assert any(isinstance(e, tuple) and e[0] == "exit" for e in lib_direct.events)

            lib_live = _FakeLib(open_rc=rc_open)
            openfw_usb.ctypes.CDLL = lambda _n, _lib=lib_live: _lib  # type: ignore[assignment]
            got_live = None
            try:
                openfw_usb.open_live_transport()
            except BaseException as exc:
                got_live = exc
            assert type(got_live) is live_exc, f"open={rc_open} live got {got_live!r}"
            if rc_open == -6:
                assert getattr(got_live, "errno", None) == errno.EBUSY

        # 3. PyUsbBulkTransport missing (0, 0) in get_active_configuration() -> RuntimeError + cleanup -> DeviceNotFoundError
        class _MissingLibUsb:
            def __init__(self, *a: Any, **k: Any) -> None:
                raise FileNotFoundError("no libusb")

        fake_usb = types.ModuleType("usb")
        fake_usb_core = types.ModuleType("usb.core")
        fake_usb_util = types.ModuleType("usb.util")

        class _FakeUsbDev:
            def __init__(self, cfg_obj: Any, kernel_active: bool) -> None:
                self._cfg_obj = cfg_obj
                self._kernel_active = kernel_active
                self.events: list[str] = []

            def is_kernel_driver_active(self, _intf: int) -> bool:
                return self._kernel_active

            def detach_kernel_driver(self, _intf: int) -> None:
                self.events.append("detach")

            def attach_kernel_driver(self, _intf: int) -> None:
                self.events.append("attach")

            def get_active_configuration(self) -> Any:
                return self._cfg_obj

        fake_usb_core.USBError = OSError  # type: ignore[attr-defined]
        fake_usb_core.NoBackendError = RuntimeError  # type: ignore[attr-defined]
        fake_usb_util.claim_interface = lambda dev, _i: dev.events.append("claim")  # type: ignore[attr-defined]
        fake_usb_util.release_interface = lambda dev, _i: dev.events.append("release")  # type: ignore[attr-defined]
        fake_usb.core = fake_usb_core  # type: ignore[attr-defined]
        fake_usb.util = fake_usb_util  # type: ignore[attr-defined]

        openfw_usb.LibUsbCtypesBulkTransport = _MissingLibUsb  # type: ignore[assignment,misc]
        sys.modules["usb"] = fake_usb
        sys.modules["usb.core"] = fake_usb_core
        sys.modules["usb.util"] = fake_usb_util

        class _MissingIndexCfg:
            def __getitem__(self, _key: Any) -> Any:
                raise IndexError("interface index out of range")

        for cfg_obj, active in (({}, True), (_MissingIndexCfg(), False)):
            dev_direct = _FakeUsbDev(cfg_obj, active)
            fake_usb_core.find = lambda idVendor=0, idProduct=0, _d=dev_direct: _d  # type: ignore[attr-defined]
            got_py_direct: BaseException | None = None
            try:
                openfw_usb.PyUsbBulkTransport()
            except BaseException as exc:
                got_py_direct = exc
            assert type(got_py_direct) is RuntimeError, f"cfg={cfg_obj!r} direct got {got_py_direct!r}"
            assert "release" in dev_direct.events
            if active:
                assert "attach" in dev_direct.events

            dev_live = _FakeUsbDev(cfg_obj, active)
            fake_usb_core.find = lambda idVendor=0, idProduct=0, _d=dev_live: _d  # type: ignore[attr-defined]
            got_py_live: BaseException | None = None
            try:
                openfw_usb.open_live_transport()
            except BaseException as exc:
                got_py_live = exc
            assert type(got_py_live) is openfw_usb.DeviceNotFoundError, f"cfg={cfg_obj!r} live got {got_py_live!r}"
            assert "release" in dev_live.events
            if active:
                assert "attach" in dev_live.events
    finally:
        openfw_usb.ctypes.CDLL = orig_cdll  # type: ignore[assignment]
        openfw_usb.find_sg_device = orig_find_sg  # type: ignore[assignment]
        openfw_usb.LibUsbCtypesBulkTransport = orig_libusb_cls  # type: ignore[assignment,misc]
        for k, v in orig_pyusb_mods.items():
            if v is None:
                sys.modules.pop(k, None)
            else:
                sys.modules[k] = v

    print("[PASS] openfw_usb.py libusb_open/kernel_driver_active & PyUSB cfg[(0,0)] error mapping")


def _build_full_stock_2m_image(
    payload_marker: bytes = b"yp3_mp_stock_test\x00" + (b"\x22\x33\x44\x55" * 1024),
    extra_res_part: bool = False,
) -> bytes:
    partial = _build_valid_test_2m_image(payload_marker)
    full = bytearray(b"\xff" * dev_cycle.FLASH_TOTAL_SIZE)
    full[: len(partial)] = partial
    hlkj_code = b"\xa5\x5a\x3c\xc3" * 256
    full[0x00:0x04] = b"HLKJ"
    full[0x60 : 0x60 + len(hlkj_code)] = hlkj_code
    struct.pack_into(
        "<IIIII",
        full,
        0x04,
        0x0081FBC0,
        0x00820001,
        0x60,
        len(hlkj_code),
        flash_ranges.crc16_ccitt_false(hlkj_code),
    )
    struct.pack_into("<I", full, 0x20, dev_cycle.PARTITION_TABLE_OFF)
    if extra_res_part:
        res_off = 0x030000
        res_data = b"STOCK_RES_ASSETS" * 64
        full[res_off : res_off + len(res_data)] = res_data
        struct.pack_into("<III", full, dev_cycle.PARTITION_TABLE_OFF, 3, 0, 0)
        struct.pack_into(
            "<4sIIH",
            full,
            dev_cycle.PARTITION_TABLE_OFF + 0x20,
            b"RES ",
            res_off,
            len(res_data),
            flash_ranges.crc16_ccitt_false(res_data),
        )
        struct.pack_into(
            "<4sIIH",
            full,
            dev_cycle.PARTITION_TABLE_OFF + 0x30,
            b"PSMP",
            dev_cycle.PSMP_NVRAM_OFF,
            0x4000,
            0,
        )
    else:
        struct.pack_into(
            "<4sIIH",
            full,
            dev_cycle.PARTITION_TABLE_OFF + 0x20,
            b"PSMP",
            dev_cycle.PSMP_NVRAM_OFF,
            0x4000,
            0,
        )
    return bytes(full)


def test_dev_cycle_backup_restore_and_provision_sd() -> None:
    with tempfile.TemporaryDirectory(prefix="test_onboarding_flows_") as td:
        root = Path(td)
        stock_2m = _build_full_stock_2m_image()
        stock_multi_2m = _build_full_stock_2m_image(extra_res_part=True)
        openfw_logs0_2m = _build_full_stock_2m_image(b"/cassini/settings.bin\x00" + (b"\x11\x22\x33\x44" * 1024))
        openfw_logs1_2m = _build_full_stock_2m_image(b"=== Zirmeto OpenFW\x00" + (b"\x11\x22\x33\x44" * 1024))

        # Multi-partition stock range covers FIRM + RES and still preserves HLKJ & PSMP
        s_off, s_len = dev_cycle.validate_full_2m_image(stock_multi_2m)
        assert s_off == dev_cycle.PARTITION_TABLE_OFF
        assert s_off + s_len == 0x031000 < dev_cycle.PSMP_NVRAM_OFF

        orig_require_mode = dev_cycle.require_unique_usb_mode
        orig_detect_dev = dev_cycle.detect_usb_device
        orig_open_br = dev_cycle.flash_ranges.open_bootrom_client
        orig_open_retry = dev_cycle.open_openfw_with_retry
        orig_wait_mode = dev_cycle.wait_for_usb_mode
        orig_find_mp = dev_cycle.usb_sync.find_recorder_mountpoint
        orig_img_2m = dev_cycle.IMAGE_2M
        orig_firm_bin = dev_cycle.FIRM_BIN
        orig_stock_2m = dev_cycle.STOCK_BACKUP_2M
        orig_sleep = dev_cycle.time.sleep

        br_opens = [0]
        active_mock_br: list[flash_ranges._MockBootromClient] = []

        def _open_mock_br(*a, **kw):
            br_opens[0] += 1
            return active_mock_br[0]

        dev_cycle.time.sleep = lambda _s: None  # type: ignore[assignment]
        dev_cycle.flash_ranges.open_bootrom_client = _open_mock_br  # type: ignore[assignment]
        try:
            # 1. cmd_backup overwrite protection + STOCK (301a:2801) & OPENFW mode guards (0 BootROM opens)
            existing_out = root / "existing_backup.bin"
            existing_out.write_bytes(b"ORIGINAL_FACTORY_DUMP")
            dev_cycle.require_unique_usb_mode = lambda *a, **kw: "DFU"  # type: ignore[assignment]
            saw_overwrite_refusal = False
            try:
                dev_cycle.cmd_backup(argparse.Namespace(out=existing_out, force=False, allow_openfw=False, reboot=False))
            except SystemExit as exc:
                saw_overwrite_refusal = "Refusing to overwrite" in str(exc)
            assert saw_overwrite_refusal and br_opens[0] == 0
            assert existing_out.read_bytes() == b"ORIGINAL_FACTORY_DUMP"

            fresh_out = root / "dumps" / "firmware_2M.bin"
            for bad_mode, expect_substr in (
                ("STOCK", "301a:2801"),
                ("OPENFW", "1209:0001"),
                (None, "301a:2800"),
            ):
                dev_cycle.require_unique_usb_mode = lambda *a, _m=bad_mode, **kw: _m  # type: ignore[assignment]
                got_msg = ""
                try:
                    dev_cycle.cmd_backup(argparse.Namespace(out=fresh_out, force=False, allow_openfw=False, reboot=False))
                except SystemExit as exc:
                    got_msg = str(exc)
                assert expect_substr in got_msg, f"mode={bad_mode} got {got_msg!r}"
                assert br_opens[0] == 0 and not fresh_out.exists()

            # 2. cmd_backup refuses saving if SPI NOR already holds OpenFW (unless --allow-openfw)
            dev_cycle.require_unique_usb_mode = lambda *a, **kw: "DFU"  # type: ignore[assignment]
            active_mock_br[:] = [flash_ranges._MockBootromClient(openfw_logs0_2m)]
            saw_ofw_flash_refusal = False
            try:
                dev_cycle.cmd_backup(argparse.Namespace(out=fresh_out, force=False, allow_openfw=False, reboot=False))
            except SystemExit as exc:
                saw_ofw_flash_refusal = "already contains Zirmeto OpenFW" in str(exc)
            assert saw_ofw_flash_refusal and not fresh_out.exists()

            # 3. cmd_backup rejects hardware CRC mismatch without writing output file
            class _BadCrcBootrom(flash_ranges._MockBootromClient):
                def crc_flash(self, offset: int, length: int) -> int:
                    return super().crc_flash(offset, length) ^ 0x0001

            active_mock_br[:] = [_BadCrcBootrom(stock_2m)]
            saw_crc_mismatch = False
            try:
                dev_cycle.cmd_backup(argparse.Namespace(out=fresh_out, force=False, allow_openfw=False, reboot=False))
            except RuntimeError as exc:
                saw_crc_mismatch = "Hardware CRC-16 mismatch" in str(exc)
            assert saw_crc_mismatch and not fresh_out.exists()

            # 4. cmd_backup succeeds on valid stock 2 MiB SPI NOR and triggers optional reboot
            ok_br = flash_ranges._MockBootromClient(stock_2m)
            active_mock_br[:] = [ok_br]
            rc_bak = dev_cycle.cmd_backup(argparse.Namespace(out=fresh_out, force=False, allow_openfw=False, reboot=True))
            assert rc_bak == 0 and fresh_out.read_bytes() == stock_2m and ok_br.rebooted == 1

            # 5. cmd_flash build preflight refuses cleanly when STOCK_BACKUP_2M is missing
            dev_cycle.STOCK_BACKUP_2M = root / "missing_stock_2m.bin"
            dev_cycle.IMAGE_2M = root / "missing_openfw_2m.bin"
            saw_missing_backup = False
            try:
                dev_cycle.cmd_flash(argparse.Namespace(build=True, no_verify=False, no_reboot=True, provision_sd=False))
            except SystemExit as exc:
                saw_missing_backup = "python3 tools/dev_cycle.py backup" in str(exc)
            assert saw_missing_backup

            # 6. cmd_restore_stock refuses OpenFW images (LOGS=0 and LOGS=1) and STOCK 301a:2801 mode
            br_opens[0] = 0
            for idx, ofw_img in enumerate((openfw_logs0_2m, openfw_logs1_2m)):
                p_ofw = root / f"ofw_{idx}.bin"
                p_ofw.write_bytes(ofw_img)
                saw_refuse_ofw = False
                try:
                    dev_cycle.cmd_restore_stock(argparse.Namespace(image=p_ofw, dry_run=False, no_verify=False, no_reboot=True))
                except SystemExit as exc:
                    saw_refuse_ofw = "contains Zirmeto OpenFW" in str(exc)
                assert saw_refuse_ofw and br_opens[0] == 0

            dev_cycle.require_unique_usb_mode = lambda *a, **kw: "STOCK"  # type: ignore[assignment]
            saw_stock_mode_refuse = False
            try:
                dev_cycle.cmd_restore_stock(argparse.Namespace(image=fresh_out, dry_run=False, no_verify=False, no_reboot=True))
            except SystemExit as exc:
                saw_stock_mode_refuse = "301a:2801" in str(exc)
            assert saw_stock_mode_refuse and br_opens[0] == 0

            # 7. cmd_restore_stock flashes header-last (0x00D000 erased first, written last) while preserving live HLKJ & PSMP
            class _OrderTrackingBootrom(flash_ranges._MockBootromClient):
                def __init__(self, initial: bytes) -> None:
                    super().__init__(initial)
                    self.erase_order: list[int] = []
                    self.write_order: list[int] = []

                def erase_4k(self, offset: int) -> None:
                    self.erase_order.append(offset)
                    super().erase_4k(offset)

                def write_page(self, offset: int, data: bytes) -> None:
                    self.write_order.append(offset)
                    super().write_page(offset, data)

            live_flash = bytearray(openfw_logs1_2m)
            live_hlkj_sentinel = b"LIVE_DEVICE_HLKJ" * (dev_cycle.PARTITION_TABLE_OFF // 16)
            live_psmp_sentinel = b"LIVE_DEVICE_PSMP" * (0x4000 // 16)
            live_flash[: dev_cycle.PARTITION_TABLE_OFF] = live_hlkj_sentinel
            live_flash[dev_cycle.PSMP_NVRAM_OFF :] = live_psmp_sentinel

            restore_br = _OrderTrackingBootrom(bytes(live_flash))
            active_mock_br[:] = [restore_br]
            dev_cycle.require_unique_usb_mode = lambda *a, **kw: "DFU"  # type: ignore[assignment]
            rc_rest = dev_cycle.cmd_restore_stock(
                argparse.Namespace(image=fresh_out, dry_run=False, no_verify=False, no_reboot=False)
            )
            assert rc_rest == 0 and restore_br.rebooted == 1
            assert restore_br.erase_order[0] == dev_cycle.PARTITION_TABLE_OFF
            assert restore_br.write_order[-1] == dev_cycle.PARTITION_TABLE_OFF
            assert all(dev_cycle.PARTITION_TABLE_OFF <= off < dev_cycle.PSMP_NVRAM_OFF for off in restore_br.erase_order)
            assert bytes(restore_br.mem[: dev_cycle.PARTITION_TABLE_OFF]) == live_hlkj_sentinel
            assert bytes(restore_br.mem[dev_cycle.PSMP_NVRAM_OFF :]) == live_psmp_sentinel
            rs_off, rs_len = dev_cycle.validate_full_2m_image(stock_2m)
            assert bytes(restore_br.mem[rs_off : rs_off + rs_len]) == stock_2m[rs_off : rs_off + rs_len]

            # 8. cmd_flash --provision-sd closes OpenFW transport BEFORE mounting & provisioning microSD
            ofw_img_path = root / "fw_openfw_2m.bin"
            ofw_img_path.write_bytes(openfw_logs1_2m)
            firm_path = root / "open_fw_firm.bin"
            firm_path.write_bytes(b"X" * 128)
            sd_mnt = root / "mounted_sd"
            sd_mnt.mkdir()

            dev_cycle.IMAGE_2M = ofw_img_path
            dev_cycle.FIRM_BIN = firm_path
            dev_cycle.STOCK_BACKUP_2M = fresh_out
            flash_br = flash_ranges._MockBootromClient(bytes(live_flash))
            active_mock_br[:] = [flash_br]
            dev_cycle.require_unique_usb_mode = lambda *a, **kw: "DFU"  # type: ignore[assignment]
            dev_cycle.wait_for_usb_mode = lambda *a, **kw: "OPENFW"  # type: ignore[assignment]

            transport_open = [False]

            class _TrackingClient(openfw_usb.OpenFwUsbClient):
                def close(self) -> None:
                    transport_open[0] = False
                    super().close()

            def _open_tracking_ofw(*a, **kw):
                transport_open[0] = True
                return _TrackingClient(openfw_usb._MockOpenFwTransport())

            mp_polls = [0]

            def _poll_mountpoint(explicit_mount=None, require_record=True, **kw):
                assert not transport_open[0], "OpenFwUsbClient must be closed before probing usb-storage mountpoint"
                mp_polls[0] += 1
                return None if mp_polls[0] < 2 else sd_mnt

            dev_cycle.open_openfw_with_retry = _open_tracking_ofw  # type: ignore[assignment]
            dev_cycle.usb_sync.find_recorder_mountpoint = _poll_mountpoint  # type: ignore[assignment]
            rc_fl = dev_cycle.cmd_flash(
                argparse.Namespace(build=False, no_verify=False, no_reboot=False, provision_sd=True)
            )
            assert rc_fl == 0 and mp_polls[0] == 2
            for d in sd_provision.SD_DIRS:
                assert (sd_mnt / d).is_dir()
            for rel in sd_provision.SD_README_REL_PATHS:
                assert (sd_mnt / rel).is_file()

            # 9. cmd_provision_sd in DFU mode prints actionable message and exits non-zero cleanly
            dev_cycle.usb_sync.find_recorder_mountpoint = lambda *a, **kw: None  # type: ignore[assignment]
            dev_cycle.detect_usb_device = lambda *a, **kw: "DFU"  # type: ignore[assignment]
            rc_prov_dfu = dev_cycle.cmd_provision_sd(argparse.Namespace(mount=None, overwrite=False, wait=0.0))
            assert rc_prov_dfu == 1
        finally:
            dev_cycle.require_unique_usb_mode = orig_require_mode
            dev_cycle.detect_usb_device = orig_detect_dev
            dev_cycle.flash_ranges.open_bootrom_client = orig_open_br
            dev_cycle.open_openfw_with_retry = orig_open_retry
            dev_cycle.wait_for_usb_mode = orig_wait_mode
            dev_cycle.usb_sync.find_recorder_mountpoint = orig_find_mp
            dev_cycle.IMAGE_2M = orig_img_2m
            dev_cycle.FIRM_BIN = orig_firm_bin
            dev_cycle.STOCK_BACKUP_2M = orig_stock_2m
            dev_cycle.time.sleep = orig_sleep

    print("[PASS] dev_cycle.py backup, restore-stock (header-last + HLKJ/PSMP preserved), & flash --provision-sd")


def main() -> int:
    test_bt_sync_path_traversal()
    test_bt_sync_transport_detection()
    test_bt_sync_split_error_and_keyfile_perms()
    test_usb_sync_collisions()
    test_usb_sync_volume_autodetect()
    test_fix_exfat_boundary()
    test_rf_audio_check()
    test_dev_cycle_preflight_unmount_retry_and_pid_guard()
    test_dev_cycle_backup_restore_and_provision_sd()
    test_openfw_usb_error_mapping()
    test_bootrom_pid_guard_and_selftests()
    test_sdcard_skeleton_and_provisioning()
    test_cassini_to_device_mount_record_ns()
    test_zirmeto_speaker_colours()
    test_converter_format_parity()
    test_media_to_device()
    test_qemu_tools_offline()
    print("ALL HOST TOOL SAFETY TESTS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
