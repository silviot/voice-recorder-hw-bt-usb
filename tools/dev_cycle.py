#!/usr/bin/env python3
"""
Rapid unattended development, flashing & experiment turnaround tool for SL6801 OpenFW.

Automates the hands-free workflow across OpenFW (1209:0001) and BootROM DFU (301a:2800):
  - status        : inspect current USB mode, device info/log or NOR ID
  - dfu           : switch 1209:0001 -> 301a:2800 DFU via 0xE0 REBOOT
  - boot          : reboot 301a:2800 DFU -> 1209:0001 OpenFW via BootROM RUNRAM
  - flash         : (optional build) switch to DFU, flash 0x00D000..end_off, reboot & verify
  - provision-sd  : create OpenFW SD folders & copy sdcard/**/README.html to mounted SD
  - exp <src.c>   : compile, upload, run SRAM experiment, print result + log (auto-recovers on crash)
  - log [--reset] : read or reset g_openfw_log
  - --self-test   : offline verification of safe flash range bounds & USB sysfs detection

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
OPENFW_DIR = REPO_ROOT / "open_fw"
FIRM_BIN = Path(os.environ.get("OPENFW_FIRM_BIN", "/tmp/sl6801_openfw/open_fw_firm.bin"))
IMAGE_2M = REPO_ROOT / "dumps" / "firmware_2M_openfw.bin"

PARTITION_TABLE_OFF = 0x00D000
FIRM_PART_OFF = 0x00E000
FIRM_HEADER_SIZE = 0x30
FIRM_PAD_SIZE = 0x400
FIRM_MIN_LEN = FIRM_HEADER_SIZE + FIRM_PAD_SIZE
FIRM_RAM_LOAD = 0x00804C00
FIRM_MAX_RAM = 0x00028000
PSMP_NVRAM_OFF = 0x1FC000
SECTOR_SIZE = 4096

sys.path.insert(0, str(TOOLS_DIR))
import flash_ranges  # noqa: E402
import openfw_usb  # noqa: E402
import run_exp  # noqa: E402
import sd_provision  # noqa: E402
import usb_sync  # noqa: E402


USB_MODE_MAP: dict[tuple[int, int], str] = {
    (openfw_usb.VID, openfw_usb.PID): "OPENFW",
    (flash_ranges.VID, flash_ranges.PID_BOOTLOADER): "DFU",
    (flash_ranges.VID, 0x2801): "STOCK",
}


def detect_usb_devices(
    sys_usb_root: Path = Path("/sys/bus/usb/devices"),
) -> list[tuple[str, str, int, int]]:
    """Return [(sysfs_name, mode, vid, pid)] for all matching SL6801/OpenFW USB devices."""
    if not sys_usb_root.is_dir():
        return []
    devices: list[tuple[str, str, int, int]] = []
    for dev_dir in sorted(sys_usb_root.iterdir()):
        vf = dev_dir / "idVendor"
        pf = dev_dir / "idProduct"
        if not (vf.is_file() and pf.is_file()):
            continue
        try:
            vid = int(vf.read_text(encoding="ascii").strip(), 16)
            pid = int(pf.read_text(encoding="ascii").strip(), 16)
        except (OSError, ValueError):
            continue
        mode = USB_MODE_MAP.get((vid, pid))
        if mode is not None:
            devices.append((dev_dir.name, mode, vid, pid))
    return devices


def detect_usb_device(sys_usb_root: Path = Path("/sys/bus/usb/devices")) -> str | None:
    """Scan Linux sysfs USB devices directory and return 'DFU', 'OPENFW', 'STOCK', or None."""
    found = {mode for _, mode, _, _ in detect_usb_devices(sys_usb_root)}
    for pref in ("DFU", "OPENFW", "STOCK"):
        if pref in found:
            return pref
    return None


def require_unique_usb_mode(sys_usb_root: Path = Path("/sys/bus/usb/devices")) -> str | None:
    """Return the unique SL6801/OpenFW USB mode, or raise SystemExit if multiple devices are attached."""
    devices = detect_usb_devices(sys_usb_root)
    if len(devices) > 1:
        desc = ", ".join(f"{name}:{mode}({vid:04x}:{pid:04x})" for name, mode, vid, pid in devices)
        raise SystemExit(
            f"Ambiguous multiple SL6801/OpenFW USB devices detected ({desc}); disconnect extra devices."
        )
    return devices[0][1] if devices else None


def wait_for_usb_mode(
    target_mode: str,
    timeout_s: float = 15.0,
    sys_usb_root: Path = Path("/sys/bus/usb/devices"),
) -> str:
    """Poll sysfs until target_mode is the sole SL6801/OpenFW USB device."""
    deadline = time.monotonic() + timeout_s
    last: str | None = None
    while True:
        devs = detect_usb_devices(sys_usb_root)
        if len(devs) == 1 and devs[0][1] == target_mode:
            return target_mode
        last = ", ".join(f"{m}({v:04x}:{p:04x})" for _, m, v, p in devs) if devs else None
        if time.monotonic() >= deadline:
            break
        time.sleep(0.15)
    raise TimeoutError(f"Timed out waiting for USB mode '{target_mode}' (last seen: {last})")


def open_openfw_with_retry(timeout_s: float = 8.0, io_timeout_ms: int = 20000) -> openfw_usb.OpenFwUsbClient:
    """Open 1209:0001 transport, retrying transient not-found states while failing fast on permissions."""
    deadline = time.monotonic() + timeout_s
    last_exc: Exception | None = None
    while True:
        try:
            tr = openfw_usb.open_live_transport(
                vid=openfw_usb.VID, pid=openfw_usb.PID, timeout_ms=io_timeout_ms
            )
            return openfw_usb.OpenFwUsbClient(tr, default_timeout_ms=io_timeout_ms)
        except (openfw_usb.DevicePermissionError, PermissionError):
            raise
        except (openfw_usb.DeviceNotFoundError, OSError, RuntimeError) as exc:
            last_exc = exc
            if time.monotonic() >= deadline:
                break
            time.sleep(0.25)
    raise openfw_usb.DeviceNotFoundError(
        f"Failed opening OpenFW 1209:0001 within {timeout_s:.1f}s: {last_exc}"
    )


def _default_lsblk_blockdevices() -> list[dict]:
    try:
        out = subprocess.check_output(
            ["lsblk", "-J", "-o", "NAME,KNAME,TYPE,MOUNTPOINT,MOUNTPOINTS"],
            text=True,
        )
    except subprocess.CalledProcessError:
        out = subprocess.check_output(
            ["lsblk", "-J", "-o", "NAME,KNAME,TYPE,MOUNTPOINT"],
            text=True,
        )
    data = json.loads(out)
    if not isinstance(data, dict) or not isinstance(data.get("blockdevices"), list):
        raise ValueError(f"Unexpected lsblk JSON payload: {data!r}")
    return data["blockdevices"]


def find_mounted_usb_partitions(
    vid: int,
    pid: int,
    *,
    sys_block_root: Path = Path("/sys/class/block"),
    lsblk_runner: Callable[[], list[dict]] | None = None,
) -> list[tuple[str, Path]]:
    """Return [(dev_node, mount_path)] for all mounted block nodes under USB vid:pid, deepest first."""
    want = (f"{vid:04x}", f"{pid:04x}")
    runner = lsblk_runner or _default_lsblk_blockdevices
    devices = runner()
    if not isinstance(devices, list):
        raise ValueError(f"Expected lsblk blockdevices list, got {type(devices).__name__}")

    mounted: list[tuple[str, Path]] = []

    def _walk(node: dict, parent_vp: tuple[str, str] | None) -> None:
        kname = (node.get("kname") or node.get("name") or "").strip()
        vp: tuple[str, str] | None = None
        if kname and (sys_block_root / kname).exists():
            vp = usb_sync.usb_vid_pid_for_block_dev(kname, sys_block_root=sys_block_root)
        if vp is None:
            vp = parent_vp

        if vp == want and kname:
            mps: list[str] = []
            mp_list = node.get("mountpoints")
            if isinstance(mp_list, list):
                for m in mp_list:
                    if isinstance(m, str) and m:
                        mps.append(m)
            mp_single = node.get("mountpoint")
            if isinstance(mp_single, str) and mp_single and mp_single not in mps:
                mps.append(mp_single)
            for m in mps:
                mounted.append((f"/dev/{kname}", Path(m)))

        for child in node.get("children") or []:
            if isinstance(child, dict):
                _walk(child, vp)

    for dev in devices:
        if isinstance(dev, dict):
            _walk(dev, None)

    mounted.sort(key=lambda item: (-len(item[1].parts), str(item[1]), item[0]))
    return mounted


def unmount_recorder_filesystems(
    vid: int = openfw_usb.VID,
    pid: int = openfw_usb.PID,
    *,
    sys_block_root: Path = Path("/sys/class/block"),
    lsblk_runner: Callable[[], list[dict]] | None = None,
    run_cmd: Callable[..., subprocess.CompletedProcess] = subprocess.run,
    has_udisksctl: bool | None = None,
) -> list[Path]:
    """Flush and cleanly unmount all mounted host filesystems belonging to USB vid:pid."""
    try:
        mounts = find_mounted_usb_partitions(
            vid, pid, sys_block_root=sys_block_root, lsblk_runner=lsblk_runner
        )
    except Exception as exc:
        raise RuntimeError(
            f"Refusing DFU transition: failed to inspect mounted recorder filesystems: {exc}"
        ) from exc
    if not mounts:
        return []

    if hasattr(os, "sync"):
        os.sync()

    use_udisks = (os.geteuid() != 0) and (
        (shutil.which("udisksctl") is not None) if has_udisksctl is None else has_udisksctl
    )
    unmounted: list[Path] = []
    seen_devs: set[str] = set()
    for dev_node, mp in mounts:
        if use_udisks and dev_node in seen_devs:
            continue
        cmd = ["udisksctl", "unmount", "-b", dev_node] if use_udisks else ["umount", str(mp)]
        res = run_cmd(cmd, check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if res.returncode != 0:
            err = (res.stderr or res.stdout or f"exit {res.returncode}").strip()
            raise RuntimeError(
                f"Refusing DFU transition: recorder filesystem {mp} ({dev_node}) is busy or failed to unmount: {err}"
            )
        seen_devs.add(dev_node)
        unmounted.append(mp)

    try:
        remaining = find_mounted_usb_partitions(
            vid, pid, sys_block_root=sys_block_root, lsblk_runner=lsblk_runner
        )
    except Exception as exc:
        raise RuntimeError(
            f"Refusing DFU transition: failed to verify unmount of recorder filesystems: {exc}"
        ) from exc
    if remaining:
        dev_node, mp = remaining[0]
        raise RuntimeError(
            f"Refusing DFU transition: recorder filesystem {mp} ({dev_node}) is still mounted after unmount"
        )
    return unmounted


def validate_openfw_flash_image(image_bytes: bytes) -> tuple[int, int]:
    """Validate partition table entry, image length, and FIRM header/payload CRCs before any device ops."""
    if len(image_bytes) < PARTITION_TABLE_OFF + 0x20:
        raise ValueError(
            f"Flash image too small ({len(image_bytes)} B < 0x{PARTITION_TABLE_OFF + 0x20:06X})"
        )
    pt_count, _pt_rsv, pt_version = struct.unpack_from("<III", image_bytes, PARTITION_TABLE_OFF)
    max_pt_entries = (SECTOR_SIZE - 16) // 16
    if pt_count == 0 or pt_count > max_pt_entries:
        raise ValueError(
            f"Invalid partition table entry count {pt_count} at 0x{PARTITION_TABLE_OFF:06X}"
        )
    if pt_version >= 0x100:
        raise ValueError(
            f"Unsupported partition table version 0x{pt_version:X} at 0x{PARTITION_TABLE_OFF:06X}"
        )
    pt_magic, pt_off, pt_len = struct.unpack_from(
        "<4sII", image_bytes, PARTITION_TABLE_OFF + 0x10
    )
    crc_field_off = PARTITION_TABLE_OFF + 0x10 + (14 if pt_version >= 0x30 else 12)
    pt_crc = struct.unpack_from("<H", image_bytes, crc_field_off)[0]
    if pt_magic != b"FIRM":
        raise ValueError(f"Invalid FIRM partition magic at 0x{PARTITION_TABLE_OFF + 0x10:06X}: {pt_magic!r}")
    if pt_off != FIRM_PART_OFF:
        raise ValueError(f"Unexpected FIRM partition offset 0x{pt_off:06X} (expected 0x{FIRM_PART_OFF:06X})")
    if pt_len < FIRM_MIN_LEN:
        raise ValueError(f"Invalid FIRM partition length {pt_len} B (< 0x{FIRM_MIN_LEN:X})")

    start_off, length = compute_openfw_flash_range(pt_len)
    if len(image_bytes) < pt_off + pt_len:
        raise ValueError(
            f"Truncated flash image: FIRM partition requires 0x{pt_off + pt_len:06X} B, got 0x{len(image_bytes):06X} B"
        )
    if len(image_bytes) < start_off + length:
        raise ValueError(
            f"Truncated flash image: aligned flash range requires 0x{start_off + length:06X} B, got 0x{len(image_bytes):06X} B"
        )

    firm = image_bytes[pt_off : pt_off + pt_len]
    calc_pt_crc = flash_ranges.crc16_ccitt_false(firm)
    if calc_pt_crc != pt_crc:
        raise ValueError(
            f"FIRM partition CRC-16 mismatch: header=0x{pt_crc:04X}, computed=0x{calc_pt_crc:04X}"
        )

    hdr_size, _ts, _r8, _rc, ram_load, entry_addr, load_len, ram_crc = struct.unpack_from(
        "<8I", firm, 0
    )
    if hdr_size != FIRM_HEADER_SIZE:
        raise ValueError(f"Invalid FIRM header size 0x{hdr_size:X} (expected 0x{FIRM_HEADER_SIZE:X})")
    if ram_load != FIRM_RAM_LOAD:
        raise ValueError(f"Invalid FIRM ram_load 0x{ram_load:08X} (expected 0x{FIRM_RAM_LOAD:08X})")
    if load_len == 0 or load_len > FIRM_MAX_RAM or hdr_size + load_len > pt_len:
        raise ValueError(
            f"Invalid FIRM load_len 0x{load_len:X} (max 0x{FIRM_MAX_RAM:X}, pt_len 0x{pt_len:X})"
        )
    entry_pc = entry_addr & ~1
    if (entry_addr & 1) == 0 or not (ram_load <= entry_pc < ram_load + load_len):
        raise ValueError(
            f"Invalid FIRM entry_addr 0x{entry_addr:08X} (expected Thumb address in 0x{ram_load:08X}..0x{ram_load + load_len:08X})"
        )
    if (ram_crc >> 16) != 0:
        raise ValueError(f"Invalid FIRM ram_crc 0x{ram_crc:08X}")
    calc_ram_crc = flash_ranges.crc16_ccitt_false(firm[hdr_size : hdr_size + load_len])
    if calc_ram_crc != ram_crc:
        raise ValueError(
            f"FIRM RAM payload CRC-16 mismatch: header=0x{ram_crc:04X}, computed=0x{calc_ram_crc:04X}"
        )

    return start_off, length


def compute_openfw_flash_range(firm_len: int) -> tuple[int, int]:
    """Compute minimal 4 KiB-aligned (offset, length) covering 0x00D000 + FIRM payload."""
    if firm_len <= 0:
        raise ValueError(f"Invalid FIRM payload length: {firm_len}")
    end_off = ((FIRM_PART_OFF + firm_len + SECTOR_SIZE - 1) // SECTOR_SIZE) * SECTOR_SIZE
    if end_off > PSMP_NVRAM_OFF:
        raise ValueError(
            f"FIRM payload ({firm_len} B, end=0x{end_off:06X}) would overlap PSMP NVRAM at 0x{PSMP_NVRAM_OFF:06X}"
        )
    start_off = PARTITION_TABLE_OFF
    length = end_off - start_off
    if start_off < PARTITION_TABLE_OFF or (start_off + length) > PSMP_NVRAM_OFF:
        raise AssertionError(f"Unsafe flash range 0x{start_off:06X}+0x{length:X}")
    return start_off, length


def print_openfw_snapshot(client: openfw_usb.OpenFwUsbClient, include_exp: bool = True) -> openfw_usb.OpenFwInfo:
    info = client.get_info()
    print(openfw_usb.format_info(info))
    if include_exp:
        try:
            res = client.exp_status()
            if res.run_count > 0 or res.out_len > 0 or res.arena_loaded > 0:
                print(openfw_usb.format_exp_result(res))
        except Exception:
            pass
    raw_log = client.read_log(info)
    text = raw_log.rstrip(b"\x00").decode("utf-8", errors="replace")
    if text:
        print("=== SRAM LOG ===")
        print(text, end="" if text.endswith("\n") else "\n")
    return info


def cmd_status(_args: argparse.Namespace) -> int:
    devices = detect_usb_devices()
    mode = detect_usb_device()
    print(f"USB mode: {mode or 'DISCONNECTED'}")
    if len(devices) > 1:
        print(f"WARN: Multiple SL6801/OpenFW USB devices detected: {devices}", file=sys.stderr)
    if mode == "OPENFW":
        client = open_openfw_with_retry(timeout_s=4.0)
        try:
            print_openfw_snapshot(client, include_exp=True)
        finally:
            client.close()
    elif mode == "DFU":
        client = flash_ranges.open_bootrom_client(vid=flash_ranges.VID, pid=flash_ranges.PID_BOOTLOADER)
        try:
            client.init_nor()
            flash_id = client.read_id()
            print(f"BootROM SPI NOR ID: 0x{flash_id:08X}")
        finally:
            client.close()
    elif mode == "STOCK":
        print("Stock SL6801 Card Reader (301a:2801) detected.")
    return 0


def cmd_dfu(args: argparse.Namespace) -> int:
    mode = require_unique_usb_mode()
    if mode == "DFU":
        print("Already in BootROM DFU (301a:2800).")
        return 0
    if mode != "OPENFW":
        raise SystemExit(f"Cannot enter DFU automatically from USB mode '{mode or 'NONE'}'")
    unmounted = unmount_recorder_filesystems(vid=openfw_usb.VID, pid=openfw_usb.PID)
    for mp in unmounted:
        print(f"Unmounted recorder volume {mp} before DFU transition.")
    client = open_openfw_with_retry(timeout_s=5.0)
    try:
        client.reboot(openfw_usb.REBOOT_MODES["dfu"])
    finally:
        client.close()
    print("Sent REBOOT->DFU to 1209:0001; waiting for 301a:2800...")
    wait_for_usb_mode("DFU", timeout_s=args.timeout)
    time.sleep(0.3)
    print("BootROM DFU (301a:2800) ready.")
    return 0


def cmd_boot(args: argparse.Namespace) -> int:
    mode = require_unique_usb_mode()
    if mode == "OPENFW":
        print("Already in OpenFW (1209:0001).")
    elif mode == "DFU":
        client = flash_ranges.open_bootrom_client(vid=flash_ranges.VID, pid=flash_ranges.PID_BOOTLOADER)
        try:
            client.reboot_chip()
        finally:
            client.close()
        print("Triggered BootROM reboot -> OpenFW; waiting for 1209:0001...")
        wait_for_usb_mode("OPENFW", timeout_s=args.timeout)
        time.sleep(0.4)
    else:
        raise SystemExit(f"Cannot boot OpenFW from USB mode '{mode or 'NONE'}'")

    client = open_openfw_with_retry(timeout_s=args.timeout)
    try:
        info = print_openfw_snapshot(client, include_exp=False)
        return 1 if info.reserved != 0 else 0
    finally:
        client.close()


def image_has_openfw_logs(image_bytes: bytes, start_off: int, length: int) -> bool:
    """Return True if the FIRM partition contains the LOGS=1 Cassini OpenFW boot banner."""
    return b"=== Cassini OpenFW" in image_bytes[start_off : start_off + length]


def cmd_flash(args: argparse.Namespace) -> int:
    if args.build or not FIRM_BIN.is_file() or not IMAGE_2M.is_file():
        print("Building open_fw + 2M image...")
        make_cmd = ["make", "-C", str(OPENFW_DIR), "LOGS=1", "all", "update-up"]
        sudo_uid = os.environ.get("SUDO_UID")
        if os.geteuid() == 0 and sudo_uid:
            make_cmd = ["sudo", "-u", f"#{sudo_uid}", *make_cmd]
        subprocess.run(make_cmd, check=True)

    image_bytes = IMAGE_2M.read_bytes()
    start_off, length = validate_openfw_flash_image(image_bytes)
    if not getattr(args, "allow_no_logs", False) and not image_has_openfw_logs(image_bytes, start_off, length):
        raise SystemExit(
            f"Refusing to flash LOGS=0 image ({IMAGE_2M}) onto dev device! "
            "Rebuild with 'make -C open_fw LOGS=1 all update-up' (or 'dev_cycle.py flash --build'), "
            "or pass --allow-no-logs for final production units."
        )
    print(
        f"Safe partial flash range: 0x{start_off:06X}..0x{start_off + length:06X} "
        f"({length:,} B, preserving HLKJ & PSMP)"
    )

    mode = require_unique_usb_mode()
    if mode == "OPENFW":
        cmd_dfu(argparse.Namespace(timeout=12.0))
    elif mode != "DFU":
        wait_for_usb_mode("DFU", timeout_s=5.0)
        time.sleep(0.3)

    br = flash_ranges.open_bootrom_client(vid=flash_ranges.VID, pid=flash_ranges.PID_BOOTLOADER)
    try:
        flash_ranges.execute_flash_plan(
            br,
            image_bytes,
            [(start_off, length)],
            chunk=flash_ranges.MAX_CHUNK,
            retries=3,
            verify=not args.no_verify,
            dry_run=False,
        )
        if not args.no_reboot:
            br.reboot_chip()
    finally:
        br.close()

    if args.no_reboot:
        return 0

    print("Waiting for new OpenFW (1209:0001)...")
    wait_for_usb_mode("OPENFW", timeout_s=15.0)
    time.sleep(0.4)
    client = open_openfw_with_retry(timeout_s=10.0)
    try:
        info = print_openfw_snapshot(client, include_exp=False)
        if not getattr(args, "allow_no_logs", False) and info.log_size == 0:
            print("ERROR: Flashed target reported log_size=0 (LOGS=0) on dev device!", file=sys.stderr)
            return 1
        if info.reserved != 0:
            print(f"ERROR: Target reported previous fault 0x{info.reserved:08X}!", file=sys.stderr)
            return 1
        if args.provision_sd:
            try:
                mp = usb_sync.find_recorder_mountpoint(require_record=False)
            except RuntimeError as exc:
                print(f"WARN: {exc}", file=sys.stderr)
                mp = None
            if mp is not None:
                res = sd_provision.provision_sd_dir(mp, create_root=False)
                if hasattr(os, "sync"):
                    os.sync()
                print(
                    f"SD provisioned at {mp} ({len(res['dirs_created'])} dir(s) created, "
                    f"{len(res['copied'])} README.html copied)"
                )
            else:
                print("Note: SD volume not mounted; run 'python3 tools/dev_cycle.py provision-sd' after entering USB Disk mode.")
        return 0
    finally:
        client.close()


def cmd_provision_sd(args: argparse.Namespace) -> int:
    try:
        mp = usb_sync.find_recorder_mountpoint(args.mount, require_record=False)
    except RuntimeError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    if mp is None:
        print("ERROR: No mounted SL6801/OpenFW SD volume detected (pass --mount <dir> or enter USB Disk mode).", file=sys.stderr)
        return 1
    res = sd_provision.provision_sd_dir(mp, overwrite=args.overwrite, create_root=False)
    if hasattr(os, "sync"):
        os.sync()
    print(
        f"Provisioned SD at {mp}: {len(res['dirs_created'])} dir(s) created, "
        f"{len(res['copied'])} README.html copied, {len(res['skipped'])} skipped"
    )
    return 0


def cmd_exp(args: argparse.Namespace) -> int:
    payload = run_exp.build_experiment(args.source)
    print(
        f"Built {args.source.name}: {len(payload)} / {run_exp.EXP_ARENA_SIZE} B "
        f"(entry=0x{run_exp.EXP_ARENA_ADDR:08X}, 0 undef)"
    )

    exp_mode = require_unique_usb_mode()
    if exp_mode == "DFU":
        cmd_boot(argparse.Namespace(timeout=15.0))
    elif exp_mode != "OPENFW":
        wait_for_usb_mode("OPENFW", timeout_s=10.0)

    tmo = max(args.timeout_ms, (args.arg + 6) * 1000 if 0 < args.arg <= 120 else args.timeout_ms)
    client = open_openfw_with_retry(timeout_s=8.0, io_timeout_ms=tmo)
    try:
        if not args.keep_log:
            client.log_reset()
        client.exp_write(payload, base_offset=0)
        try:
            res = client.exp_run(entry_off=args.entry, arg=args.arg, timeout_ms=tmo)
        except (IOError, OSError, RuntimeError) as exc:
            print(f"WARN: Experiment connection dropped ({exc}); waiting for auto-recovery...", file=sys.stderr)
            client.close()
            wait_for_usb_mode("OPENFW", timeout_s=20.0)
            time.sleep(0.4)
            rec = open_openfw_with_retry(timeout_s=10.0)
            try:
                print("=== AUTO-RECOVERY SNAPSHOT ===")
                print_openfw_snapshot(rec, include_exp=False)
            finally:
                rec.close()
            return 1

        print(openfw_usb.format_exp_result(res))
        raw_log = client.read_log()
        text = raw_log.rstrip(b"\x00").decode("utf-8", errors="replace")
        if text:
            print("=== EXP LOG ===")
            print(text, end="" if text.endswith("\n") else "\n")

        if res.out_len > 0 and (args.dump_out or args.dump_wav):
            out_addr = (res.arena_base + 0x8000) if res.arena_base else run_exp.EXP_OUT_ADDR
            out_data = client.mem_read(out_addr, res.out_len)
            if args.dump_out:
                args.dump_out.parent.mkdir(parents=True, exist_ok=True)
                args.dump_out.write_bytes(out_data)
                print(f"Dumped {len(out_data)} B -> {args.dump_out}")
            if args.dump_wav:
                import wave

                args.dump_wav.parent.mkdir(parents=True, exist_ok=True)
                with wave.open(str(args.dump_wav), "wb") as wf:
                    wf.setnchannels(1)
                    wf.setsampwidth(2)
                    wf.setframerate(16000)
                    wf.writeframes(out_data)
                print(f"Saved WAV ({len(out_data) // 2} samples @ 16kHz mono) -> {args.dump_wav}")
        return 0
    finally:
        client.close()


def cmd_log(args: argparse.Namespace) -> int:
    client = open_openfw_with_retry(timeout_s=6.0)
    try:
        if args.reset:
            client.log_reset()
            print("SRAM log cleared.")
            return 0
        raw_log = client.read_log()
        text = raw_log.rstrip(b"\x00").decode("utf-8", errors="replace")
        if text:
            print(text, end="" if text.endswith("\n") else "\n")
        return 0
    finally:
        client.close()


def run_self_test() -> int:
    """Offline test for safe flash range math, bounds checks, and USB sysfs scanning."""
    start, length = compute_openfw_flash_range(82000)
    assert start == 0x00D000
    assert (start + length) % SECTOR_SIZE == 0
    assert 0x00D000 + 82000 < start + length <= PSMP_NVRAM_OFF
    assert start + length == 0x023000

    overflow_err = False
    try:
        compute_openfw_flash_range(PSMP_NVRAM_OFF - FIRM_PART_OFF + 1)
    except ValueError:
        overflow_err = True
    assert overflow_err, "Expected PSMP overlap check to fail"

    with tempfile.TemporaryDirectory(prefix="dev_cycle_test_") as tmp:
        root = Path(tmp)
        assert detect_usb_device(root) is None
        d1 = root / "1-1"
        d1.mkdir()
        (d1 / "idVendor").write_text("1209\n", encoding="ascii")
        (d1 / "idProduct").write_text("0001\n", encoding="ascii")
        assert detect_usb_device(root) == "OPENFW"

        d2 = root / "1-2"
        d2.mkdir()
        (d2 / "idVendor").write_text("301a\n", encoding="ascii")
        (d2 / "idProduct").write_text("2800\n", encoding="ascii")
        assert detect_usb_device(root) == "DFU"
        ambig = False
        try:
            require_unique_usb_mode(root)
        except SystemExit:
            ambig = True
        assert ambig, "require_unique_usb_mode must reject simultaneous devices"

    # Synthetic FIRM image validation (valid vs invalid magic/CRC/truncation)
    firm_hdr = bytearray(FIRM_HEADER_SIZE)
    ram_body = (b"\x00" * FIRM_PAD_SIZE) + (b"\x11\x22\x33\x44" * 1024)
    load_len = 0x1000
    ram_crc = flash_ranges.crc16_ccitt_false(ram_body[:load_len])
    struct.pack_into("<8I", firm_hdr, 0, FIRM_HEADER_SIZE, 0, 0, 0, FIRM_RAM_LOAD, FIRM_RAM_LOAD | 1, load_len, ram_crc)
    firm = bytes(firm_hdr) + ram_body
    img = bytearray(b"\xff" * 0x20000)
    img[FIRM_PART_OFF : FIRM_PART_OFF + len(firm)] = firm
    pt_crc = flash_ranges.crc16_ccitt_false(firm)
    struct.pack_into("<III", img, PARTITION_TABLE_OFF, 2, 0, 0)
    struct.pack_into("<4sIIH", img, PARTITION_TABLE_OFF + 0x10, b"FIRM", FIRM_PART_OFF, len(firm), pt_crc)
    s_off, s_len = validate_openfw_flash_image(bytes(img))
    assert s_off == PARTITION_TABLE_OFF and s_len >= SECTOR_SIZE
    assert not image_has_openfw_logs(bytes(img), s_off, s_len)
    img_with_logs = bytearray(img)
    banner = b"=== Cassini OpenFW"
    img_with_logs[FIRM_PART_OFF + FIRM_MIN_LEN : FIRM_PART_OFF + FIRM_MIN_LEN + len(banner)] = banner
    assert image_has_openfw_logs(bytes(img_with_logs), s_off, s_len)
    bad_crc_img = bytearray(img)
    bad_crc_img[FIRM_PART_OFF + 0x500] ^= 0x01
    saw_bad_crc = False
    try:
        validate_openfw_flash_image(bytes(bad_crc_img))
    except ValueError:
        saw_bad_crc = True
    assert saw_bad_crc

    print("dev_cycle.py self-test PASSED (safe range math, PSMP guard, image validation, USB sysfs detection)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Rapid OpenFW dev cycle tool")
    ap.add_argument("--self-test", action="store_true", help="Run offline unit self-test")
    sub = ap.add_subparsers(dest="cmd")

    sub.add_parser("status", help="Show USB mode & device status/log")

    p_dfu = sub.add_parser("dfu", help="Switch 1209:0001 -> 301a:2800 DFU")
    p_dfu.add_argument("--timeout", type=float, default=12.0)

    p_boot = sub.add_parser("boot", help="Reboot 301a:2800 DFU -> 1209:0001 OpenFW")
    p_boot.add_argument("--timeout", type=float, default=15.0)

    p_flash = sub.add_parser("flash", help="Flash OpenFW safely (0x00D000..end) & reboot")
    p_flash.add_argument("--build", action="store_true", help="Rebuild before flashing")
    p_flash.add_argument("--no-verify", action="store_true", help="Skip CRC/readback verify")
    p_flash.add_argument("--no-reboot", action="store_true", help="Stay in 301a:2800 after flashing")
    p_flash.add_argument("--provision-sd", action="store_true", help="Provision SD dirs/README.html if mounted after reboot")
    p_flash.add_argument("--allow-no-logs", action="store_true", help="Allow flashing a LOGS=0 production image")

    p_prov = sub.add_parser("provision-sd", help="Create SD directories & copy README.html files to mounted device")
    p_prov.add_argument("--mount", type=Path, default=None, help="Explicit mounted SD root (auto-detected if omitted)")
    p_prov.add_argument("--overwrite", action="store_true", help="Overwrite existing README.html files")

    p_exp = sub.add_parser("exp", help="Build, upload, run SRAM experiment")
    p_exp.add_argument("source", type=Path)
    p_exp.add_argument("--arg", type=lambda s: int(s, 0), default=0)
    p_exp.add_argument("--entry", type=lambda s: int(s, 0), default=0)
    p_exp.add_argument("--dump-out", type=Path)
    p_exp.add_argument("--dump-wav", type=Path)
    p_exp.add_argument("--keep-log", action="store_true")
    p_exp.add_argument("--timeout-ms", type=int, default=20000)

    p_log = sub.add_parser("log", help="Read or clear g_openfw_log")
    p_log.add_argument("--reset", action="store_true")

    args = ap.parse_args()
    if args.self_test:
        return run_self_test()

    dispatch = {
        "status": cmd_status,
        "dfu": cmd_dfu,
        "boot": cmd_boot,
        "flash": cmd_flash,
        "provision-sd": cmd_provision_sd,
        "exp": cmd_exp,
        "log": cmd_log,
    }
    fn = dispatch.get(args.cmd)
    if fn is None:
        ap.print_help()
        return 2
    return fn(args)


if __name__ == "__main__":
    raise SystemExit(main())
