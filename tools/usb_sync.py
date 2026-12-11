#!/usr/bin/env python3
"""
USB Auto-Sync & Recording Importer for Smartlink SL6801 (HW_76) Voice Recorders.

Automatically detects when the voice recorder's exFAT volume is mounted (or
watches for udev block/mount events with `--watch`), copies any new `.wav` /
`.mp3` recordings from `record/` into a local destination directory, verifies
SHA-256 integrity, and skips files that already exist locally with the same
filename and byte size (stateless, rsync-style).

SPDX-License-Identifier: MIT
"""
import argparse
import contextlib
try:
    import fcntl
except ImportError:  # pragma: no cover
    fcntl = None  # type: ignore[assignment]
import hashlib
import itertools
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, Iterator, List, Optional, Tuple


USB_VENDOR_ID = "301a"
USB_PRODUCT_ID = "2801"
ALLOWED_RECORDER_USB_IDS = {
    ("301a", "2801"),
    ("1209", "0001"),
}

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import sd_provision  # noqa: E402

_ARCHIVE_LOCKS_MUTEX = threading.Lock()
_ARCHIVE_LOCAL_LOCKS: Dict[str, threading.Lock] = {}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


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
    dir_fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(dir_fd)
    finally:
        os.close(dir_fd)


@contextlib.contextmanager
def _archive_lock(dest_dir: Path) -> Iterator[None]:
    """Serialize archive stem allocation & publication per dest_dir across threads and processes."""
    resolved = str(dest_dir.resolve())
    with _ARCHIVE_LOCKS_MUTEX:
        tlock = _ARCHIVE_LOCAL_LOCKS.get(resolved)
        if tlock is None:
            tlock = threading.Lock()
            _ARCHIVE_LOCAL_LOCKS[resolved] = tlock
    with tlock:
        if fcntl is None:  # pragma: no cover
            if os.name == "nt":
                import msvcrt  # type: ignore[import-not-found]
                lock_file = dest_dir / ".openfw_usb_sync.lock"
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

        # Lock the destination directory inode itself on POSIX: immune to TMPDIR and leaves zero dotfiles.
        dir_fd = os.open(str(dest_dir), os.O_RDONLY)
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


def usb_vid_pid_for_block_dev(
    dev_name: str,
    sys_block_root: Path = Path("/sys/class/block"),
) -> Optional[Tuple[str, str]]:
    """Resolve USB (vid, pid) lowercase hex pair from sysfs ancestry of a block device."""
    if not dev_name:
        return None
    blk_dir = sys_block_root / dev_name
    candidates: List[Path] = []
    dev_link = blk_dir / "device"
    if dev_link.exists():
        try:
            candidates.append(dev_link.resolve())
        except OSError:
            pass
    if blk_dir.exists():
        try:
            candidates.append(blk_dir.resolve())
        except OSError:
            pass

    for start in candidates:
        cur = start
        while True:
            vf = cur / "idVendor"
            pf = cur / "idProduct"
            if vf.is_file() and pf.is_file():
                try:
                    vid = vf.read_text(encoding="ascii").strip().lower()
                    pid = pf.read_text(encoding="ascii").strip().lower()
                    if vid and pid:
                        return vid, pid
                except OSError:
                    return None
                break
            if cur == cur.parent:
                break
            cur = cur.parent
    return None


def _lsblk_devices() -> List[dict]:
    try:
        out = subprocess.check_output(
            ["lsblk", "-J", "-o", "NAME,KNAME,VENDOR,MODEL,SERIAL,FSTYPE,MOUNTPOINT"],
            text=True,
        )
        data = json.loads(out)
        devs = data.get("blockdevices", [])
        return devs if isinstance(devs, list) else []
    except Exception:
        return []


def _node_mountpoints(node: dict) -> List[Path]:
    mps: List[str] = []
    mp_list = node.get("mountpoints")
    if isinstance(mp_list, list):
        for item in mp_list:
            if isinstance(item, str) and item:
                mps.append(item)
    mp_single = node.get("mountpoint")
    if isinstance(mp_single, str) and mp_single and mp_single not in mps:
        mps.append(mp_single)
    return [Path(m) for m in mps if Path(m).is_dir()]


def _collect_recorder_exfat_nodes(
    devices: List[dict],
    sys_block_root: Path,
) -> List[Tuple[str, List[Path]]]:
    """Return [(kname, [existing_mountpoints])] for exFAT block nodes with recorder USB VID/PID."""
    found: List[Tuple[str, List[Path]]] = []

    def _walk(node: dict, parent_vid_pid: Optional[Tuple[str, str]]) -> None:
        kname = (node.get("kname") or node.get("name") or "").strip()
        vid_pid: Optional[Tuple[str, str]] = None
        if kname and (sys_block_root / kname).exists():
            vid_pid = usb_vid_pid_for_block_dev(kname, sys_block_root=sys_block_root)
        if vid_pid is None:
            vid_pid = parent_vid_pid

        fstype = (node.get("fstype") or "").strip().lower()
        if vid_pid in ALLOWED_RECORDER_USB_IDS and fstype == "exfat" and kname:
            found.append((kname, _node_mountpoints(node)))

        for child in node.get("children") or []:
            if isinstance(child, dict):
                _walk(child, vid_pid)

    for dev in devices:
        if isinstance(dev, dict):
            _walk(dev, None)
    return found


def find_recorder_mountpoint(
    explicit_mount: Optional[Path] = None,
    require_record: bool = True,
    *,
    sys_block_root: Path = Path("/sys/class/block"),
) -> Optional[Path]:
    """Locate the mounted exFAT partition belonging to the SL6801/OpenFW voice recorder."""
    if explicit_mount is not None:
        if not explicit_mount.is_dir():
            return None
        if require_record:
            return explicit_mount if (explicit_mount / "record").is_dir() else None
        return explicit_mount

    matches = _collect_recorder_exfat_nodes(_lsblk_devices(), sys_block_root)
    if len(matches) > 1:
        names = ", ".join(k for k, _ in matches)
        raise RuntimeError(
            f"Multiple SL6801/OpenFW USB exFAT volumes detected ({names}); disconnect extra devices or pass --mount."
        )
    if not matches:
        return None

    kname, mps = matches[0]
    if not mps:
        try:
            mount_cmd = ["udisksctl", "mount", "-b", f"/dev/{kname}"]
            sudo_uid = os.environ.get("SUDO_UID")
            if hasattr(os, "geteuid") and os.geteuid() == 0 and sudo_uid:
                res = subprocess.run(
                    ["sudo", "-u", f"#{sudo_uid}", *mount_cmd],
                    check=False,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.DEVNULL,
                    text=True,
                )
            else:
                res = None
            if res is None or res.returncode != 0:
                res = subprocess.run(
                    mount_cmd,
                    check=False,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.DEVNULL,
                    text=True,
                )
        except Exception:
            res = None
        if res is not None and res.returncode == 0:
            matches2 = _collect_recorder_exfat_nodes(_lsblk_devices(), sys_block_root)
            if len(matches2) > 1:
                names = ", ".join(k for k, _ in matches2)
                raise RuntimeError(
                    f"Multiple SL6801/OpenFW USB exFAT volumes detected ({names}); disconnect extra devices or pass --mount."
                )
            if not matches2:
                return None
            _, mps = matches2[0]

    valid: List[Path] = []
    for mp in mps:
        if not mp.is_dir():
            continue
        if require_record and not (mp / "record").is_dir():
            continue
        valid.append(mp)
    if len(valid) > 1:
        raise RuntimeError(
            f"Multiple mountpoints detected for SL6801/OpenFW volume ({valid}); pass --mount."
        )
    return valid[0] if valid else None


def _stage_copy_verified(
    src: Path,
    dest_dir: Path,
    expected_sha: str,
    label: str,
) -> Path:
    """Copy src into an exclusive temp file in dest_dir, fsync, and verify SHA-256."""
    tf = tempfile.NamedTemporaryFile(
        dir=dest_dir,
        prefix=f".{label}.",
        suffix=".part",
        delete=False,
    )
    tmp_path = Path(tf.name)
    try:
        try:
            with open(src, "rb") as sf:
                while True:
                    chunk = sf.read(1024 * 1024)
                    if not chunk:
                        break
                    tf.write(chunk)
            tf.flush()
            os.fsync(tf.fileno())
        finally:
            tf.close()
        shutil.copystat(src, tmp_path)
        got_sha = sha256_file(tmp_path)
        if got_sha != expected_sha:
            raise RuntimeError(f"Checksum mismatch while copying {src.name}")
        return tmp_path
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def _find_cwx_in_dir(directory: Path, stem: str) -> List[Path]:
    """Return entries in directory whose stem and .cwx suffix match case-insensitively."""
    want = stem.lower()
    return [
        entry for entry in sorted(directory.iterdir())
        if entry.suffix.lower() == ".cwx" and entry.stem.lower() == want
    ]


def sync_recordings(
    mount_point: Path,
    dest_dir: Path,
    delete_after_sync: bool = False,
) -> List[Path]:
    record_dir = mount_point / "record"
    if not record_dir.is_dir():
        print(f"No 'record/' directory found at {mount_point}")
        return []

    dest_dir.mkdir(parents=True, exist_ok=True)
    if os.path.samefile(record_dir, dest_dir):
        raise ValueError(
            f"Destination directory {dest_dir} resolves to the device record directory {record_dir}; refusing to sync in-place."
        )
    synced_files: List[Path] = []
    audio_files = sorted(
        p for p in record_dir.iterdir()
        if p.is_file() and p.suffix.lower() in (".wav", ".mp3", ".flac")
    )

    for src in audio_files:
        stat = src.stat()
        src_hash = sha256_file(src)

        def _find_cwx(stem: str) -> Optional[Path]:
            for cand_cwx in sorted(record_dir.iterdir()):
                if cand_cwx.is_file() and cand_cwx.suffix.lower() == ".cwx" and cand_cwx.stem.lower() == stem.lower():
                    return cand_cwx
            return None

        src_cwx = _find_cwx(src.stem)
        cwx_stat = src_cwx.stat() if src_cwx is not None else None
        cwx_hash = sha256_file(src_cwx) if src_cwx is not None else None

        def _unlink_src_and_cwx() -> None:
            src.unlink()
            if src_cwx is not None and src_cwx.is_file():
                has_sibling_audio = any(
                    p != src
                    and p.is_file()
                    and p.suffix.lower() in (".wav", ".mp3", ".flac")
                    and p.stem.lower() == src.stem.lower()
                    for p in record_dir.iterdir()
                )
                if not has_sibling_audio:
                    src_cwx.unlink()

        with _archive_lock(dest_dir):
            # Reserve (audio, .cwx) stem as an atomic pair:
            # - skip any stem where audio or orphan .cwx exists without matching pair
            # - if identical audio exists with a DIFFERENT .cwx, allocate next free stem pair
            dst: Optional[Path] = None
            already_archived: Optional[Path] = None
            for idx in itertools.count(1):
                cand_name = src.name if idx == 1 else f"{src.stem}_{idx}{src.suffix}"
                cand = dest_dir / cand_name
                dest_cwxs = _find_cwx_in_dir(dest_dir, cand.stem)

                if cand.is_file() and cand.stat().st_size == stat.st_size and sha256_file(cand) == src_hash:
                    if src_cwx is None:
                        already_archived = cand
                        break
                    if not dest_cwxs:
                        already_archived = cand
                        break
                    if (
                        len(dest_cwxs) == 1
                        and dest_cwxs[0].is_file()
                        and cwx_stat is not None
                        and dest_cwxs[0].stat().st_size == cwx_stat.st_size
                        and sha256_file(dest_cwxs[0]) == cwx_hash
                    ):
                        already_archived = cand
                        break
                    continue

                if not cand.exists() and not dest_cwxs:
                    dst = cand
                    break

            if already_archived is not None:
                if src_cwx is not None and cwx_hash is not None:
                    if not _find_cwx_in_dir(dest_dir, already_archived.stem):
                        dst_cwx = already_archived.with_suffix(".cwx")
                        tmp_cwx = _stage_copy_verified(src_cwx, dest_dir, cwx_hash, dst_cwx.name)
                        try:
                            tmp_cwx.replace(dst_cwx)
                        except Exception:
                            tmp_cwx.unlink(missing_ok=True)
                            raise
                        _fsync_dir(dest_dir)
                if delete_after_sync:
                    if os.path.samefile(src, already_archived):
                        raise ValueError(f"Refusing to delete {src}: archive match {already_archived} is the same file")
                    _unlink_src_and_cwx()
                    print(f"  -> Already archived at {already_archived.name}; removed {src.name} from device")
                continue

            assert dst is not None
            print(f"Syncing {src.name} -> {dst.name} ({stat.st_size:,} bytes)...")
            tmp_dst = _stage_copy_verified(src, dest_dir, src_hash, dst.name)
            tmp_cwx: Optional[Path] = None
            dst_cwx: Optional[Path] = None
            if src_cwx is not None and cwx_hash is not None:
                dst_cwx = dst.with_suffix(".cwx")
                try:
                    tmp_cwx = _stage_copy_verified(src_cwx, dest_dir, cwx_hash, dst_cwx.name)
                except Exception:
                    tmp_dst.unlink(missing_ok=True)
                    raise

            try:
                tmp_dst.replace(dst)
            except Exception:
                tmp_dst.unlink(missing_ok=True)
                if tmp_cwx is not None:
                    tmp_cwx.unlink(missing_ok=True)
                raise

            if tmp_cwx is not None and dst_cwx is not None:
                try:
                    tmp_cwx.replace(dst_cwx)
                except Exception:
                    tmp_cwx.unlink(missing_ok=True)
                    dst.unlink(missing_ok=True)
                    raise

            _fsync_dir(dest_dir)
            synced_files.append(dst)
            print(f"  -> Saved to {dst} (SHA-256: {src_hash[:16]}...)")

            if delete_after_sync:
                _unlink_src_and_cwx()
                print(f"  -> Removed {src.name} from device")

    return synced_files


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Auto-sync voice recordings from Smartlink SL6801 (HW_76) over USB."
    )
    parser.add_argument(
        "-d", "--dest",
        type=Path,
        default=Path.home() / "Recordings" / "HW_76",
        help="Destination folder for synced recordings (default: ~/Recordings/HW_76)",
    )
    parser.add_argument(
        "-m", "--mount",
        type=Path,
        default=None,
        help="Explicit mountpoint of the recorder (auto-detected if omitted)",
    )
    parser.add_argument(
        "--watch",
        action="store_true",
        help="Continuously watch for the voice recorder being plugged in over USB",
    )
    parser.add_argument(
        "--delete-after-sync",
        action="store_true",
        help="Delete recordings from the device SD card after verified SHA-256 copy",
    )
    parser.add_argument(
        "--provision-sd",
        action="store_true",
        help="Ensure OpenFW SD directories (/record, /record-ns, /audiobooks, /music, /cassini) and README.html files exist on the device",
    )
    parser.add_argument(
        "--provision-only",
        action="store_true",
        help="Provision SD directories and README.html files, then exit without syncing recordings",
    )
    parser.add_argument(
        "--overwrite-readme",
        action="store_true",
        help="Overwrite existing README.html files when provisioning the SD card",
    )
    args = parser.parse_args()

    want_provision = args.provision_sd or args.provision_only

    if not args.watch:
        try:
            mp = find_recorder_mountpoint(args.mount, require_record=not want_provision)
        except RuntimeError as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            sys.exit(1)
        if not mp:
            print("HW_76 (301a:2801) USB volume not currently mounted.")
            sys.exit(1)
        print(f"Found HW_76 volume at: {mp}")
        if want_provision:
            res = sd_provision.provision_sd_dir(mp, overwrite=args.overwrite_readme, create_root=False)
            if hasattr(os, "sync"):
                os.sync()
            print(
                f"SD provisioning complete ({len(res['dirs_created'])} dir(s) created, "
                f"{len(res['copied'])} README.html copied, {len(res['skipped'])} skipped)."
            )
            if args.provision_only:
                return
        newly_synced = sync_recordings(mp, args.dest, args.delete_after_sync)
        print(f"Sync complete ({len(newly_synced)} new recording(s) imported to {args.dest}).")
        return

    print(f"Watching for HW_76 USB connection -> syncing to {args.dest} ...")
    last_seen = False
    while True:
        try:
            mp = find_recorder_mountpoint(args.mount, require_record=not want_provision)
        except RuntimeError as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            mp = None
        if mp:
            if not last_seen:
                print(f"[{datetime.now().strftime('%H:%M:%S')}] Detected HW_76 at {mp}")
                if want_provision:
                    sd_provision.provision_sd_dir(mp, overwrite=args.overwrite_readme, create_root=False)
                    if hasattr(os, "sync"):
                        os.sync()
                if not args.provision_only:
                    newly_synced = sync_recordings(mp, args.dest, args.delete_after_sync)
                    print(f"[{datetime.now().strftime('%H:%M:%S')}] Imported {len(newly_synced)} new file(s).")
                last_seen = True
        else:
            last_seen = False
        time.sleep(2.0)


if __name__ == "__main__":
    main()
