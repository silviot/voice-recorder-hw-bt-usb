#!/usr/bin/env python3
"""
Capture a multi-screen tour of real Zirmeto OpenFW UI screens from the
SL6801 QEMU emulator via QMP button injection (`kadc-raw-ch1`).

Generates 2x-scaled 160x80 landscape PNGs (320x160) directly from the emulated
ST7735S RGB565 framebuffer into docs/assets/:
  - openfw_qemu_home.png      (Home 4/5/6-tile launcher)
  - openfw_qemu_files.png     (Files browser with sample recordings)
  - openfw_qemu_settings.png  (Settings menu with Sound / Microphones)
  - openfw_qemu_about.png     (About screen with storage, battery, DFU hint)
  - openfw_qemu_bt.png        (Bluetooth sync screen, BT=1 builds)
  - openfw_qemu_usb.png       (USB disk mode with live TX/RX byte counters)

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from functools import partial
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run_qemu  # noqa: E402


REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
import sd_provision  # noqa: E402
ASSETS_DIR = REPO_ROOT / "docs" / "assets"

# ADC values matching open_fw/src/keys.c resistor ladder
KEY_LEFT = 100
KEY_RIGHT = 550
KEY_VOL_UP = 1050
KEY_VOL_DOWN = 1600
KEY_BACK = 2200
KEY_ENTER = 2850
KEY_NONE = 4095

# Screen IDs matching open_fw/include/openfw_ui.h
UI_SCR_HOME = 0
UI_SCR_FILES = 3
UI_SCR_SETTINGS = 6
UI_SCR_ABOUT = 7
UI_SCR_USB = 8
UI_SCR_BT = 9
UI_SCR_LIST = 14


class QmpClient:
    def __init__(self, sock_path: str, timeout: float = 5.0) -> None:
        deadline = time.time() + timeout
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(2.0)
        while True:
            try:
                self.sock.connect(sock_path)
                break
            except OSError:
                if time.time() >= deadline:
                    raise
                time.sleep(0.05)
        self._buf = b""
        self._readline()  # greeting
        self.cmd("qmp_capabilities")

    def _readline(self) -> dict:
        while b"\n" not in self._buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("QMP closed")
            self._buf += chunk
        line, self._buf = self._buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def cmd(self, execute: str, arguments: dict | None = None) -> dict:
        req: dict = {"execute": execute}
        if arguments is not None:
            req["arguments"] = arguments
        self.sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
        while True:
            msg = self._readline()
            if "event" in msg:
                continue
            return msg

    def set_key(self, adc_val: int) -> None:
        res = self.cmd(
            "qom-set",
            {"path": "/machine", "property": "kadc-raw-ch1", "value": int(adc_val)},
        )
        if "error" in res:
            raise RuntimeError(f"QMP qom-set failed: {res}")

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def build_sample_exfat_sd(sd_path: Path, *, cc: str | None = None) -> None:
    """Create a 4 MiB exFAT image with sample recordings using checkout-matched test_core."""
    compiler = (
        cc
        or os.environ.get("HOST_CC")
        or shutil.which("cc")
        or shutil.which("gcc")
        or shutil.which("clang")
    )
    if not compiler:
        raise RuntimeError("No host C compiler (cc/gcc/clang) found to compile test_core")

    openfw_dir = REPO_ROOT / "open_fw"
    with tempfile.TemporaryDirectory(prefix="openfw_test_core_") as tc_td:
        test_core = Path(tc_td) / "test_core"
        subprocess.run(
            ["make", "-C", str(openfw_dir), "build-test-core", f"BUILD_DIR={tc_td}", f"HOST_CC={compiler}"],
            check=True,
        )
        subprocess.run(
            ["dd", "if=/dev/zero", f"of={sd_path}", "bs=512", "count=8192", "status=none"],
            check=True,
        )
        mkfs = shutil.which("mkfs.exfat") or "/usr/sbin/mkfs.exfat"
        subprocess.run([mkfs, "-q", "-b", "4096", "-c", "4096", str(sd_path)], check=True)
        # Use checkout-matched test_core --exfat-img to create /record/REC_0001.wav + /cassini/settings.bin
        subprocess.run([str(test_core), "--exfat-img", str(sd_path)], check=True)
    # Add OpenFW SD skeleton dirs (/record-ns, /audiobooks, /music) and README.html files (no .wav in libraries)
    sd_provision.provision_exfat_image(sd_path, sdcard_dir=REPO_ROOT / "sdcard")


def start_qemu(
    qemu_bin: str,
    rom_path: Path,
    stub_path: Path,
    flash_path: Path,
    sd_path: Path,
    vbus_off: bool,
    qmp_sock: str,
    gdb_port: int,
) -> subprocess.Popen:
    machine = run_qemu.build_machine_arg(
        rom_path, stub_path, flash_path, sd_path, kadc_ch1=KEY_NONE, vbus_off=vbus_off
    )
    cmd = [
        qemu_bin,
        "-M", machine,
        "-S",
        "-nographic",
        "-monitor", "none",
        "-serial", "none",
        "-qmp", f"unix:{qmp_sock},server,nowait",
        "-gdb", f"tcp:127.0.0.1:{gdb_port}",
    ]
    return subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def wait_for_panel(gdb: run_qemu.GdbRspClient, syms: dict[str, tuple[int, int]]) -> None:
    # g_ui_screen changes before LVGL starts the slide. On single-core
    # QEMU, radio startup can also pause the slide on its first column.
    flags = [syms[name] for name in ("s_tr_pending", "s_tr_active") if name in syms]
    for _ in range(60):
        if not any(any(gdb.read_mem(addr, size)) for addr, size in flags):
            return
        gdb.continue_for(0.25)
    raise TimeoutError("LCD transition did not finish")


def check_panel_pixels(fb_raw: bytes, draw_buf: bytes) -> None:
    """Compare the rotated GRAM window to LVGL's landscape RGB565 buffer."""
    panel, drawn = memoryview(fb_raw).cast("H"), memoryview(draw_buf).cast("H")
    for y in range(run_qemu.LCD_W):
        for x in range(run_qemu.LCD_H):
            offset = (run_qemu.LCD_H - 1 - x) * run_qemu.LCD_STRIDE + run_qemu.LCD_X_OFF + y
            if panel[offset] != drawn[y * run_qemu.LCD_H + x]:
                raise RuntimeError(f"LCD differs from the LVGL buffer at ({x}, {y})")


def capture_screen(gdb: run_qemu.GdbRspClient, out_png: Path, scale: int, *,
                   syms: dict[str, tuple[int, int]], initial_lcd: dict[int, bytes]) -> None:
    expected = gdb.read_u32(syms["g_ui_screen"][0])
    wait_for_panel(gdb, syms)
    assert_screen(gdb, syms["g_ui_screen"][0], expected, out_png.stem)
    fb_raw = gdb.read_mem(run_qemu.FB_ADDR, run_qemu.LCD_H * run_qemu.LCD_STRIDE * 2)
    run_qemu.check_lcd_redrawn(fb_raw, initial_lcd)
    buf, size = syms.get("s_draw_buf", (0, 0))
    if size == run_qemu.LCD_H * run_qemu.LCD_W * 2:
        check_panel_pixels(fb_raw, gdb.read_mem(buf, size))
    w, h, rgb, nonblack, ncolors = run_qemu.decode_fb_to_rgb24(
        fb_raw, landscape=True, scale=scale
    )
    run_qemu.write_png_rgb(out_png, w, h, rgb)
    print(f"  Captured {out_png.name} ({w}x{h}, nonblack={nonblack}, colors={ncolors})")


def wait_for_boot(
    gdb: run_qemu.GdbRspClient,
    tick_addr: int,
    target_ms: int = 2600,
    *,
    max_iters: int = 40,
    step_s: float = 0.4,
) -> int:
    for _ in range(max_iters):
        gdb.continue_for(step_s)
        ms = gdb.read_u32(tick_addr)
        if ms >= target_ms:
            return ms
    ms = gdb.read_u32(tick_addr)
    if ms >= target_ms:
        return ms
    raise TimeoutError(f"QEMU boot timed out at g_systick_ms={ms} (wanted >= {target_ms})")


def tap_key(
    qmp: QmpClient,
    gdb: run_qemu.GdbRspClient,
    tick_addr: int,
    key_adc: int,
    hold_ms: int = 80,
    settle_ms: int = 120,
    *,
    max_iters: int = 15,
    step_s: float = 0.15,
) -> None:
    t0 = gdb.read_u32(tick_addr)
    qmp.set_key(key_adc)
    try:
        held = False
        for _ in range(max_iters):
            gdb.continue_for(step_s)
            if ((gdb.read_u32(tick_addr) - t0) & 0xFFFFFFFF) >= hold_ms:
                held = True
                break
        if not held:
            raise TimeoutError(
                f"QEMU tap_key hold timed out waiting {hold_ms} ms for key_adc={key_adc}"
            )
    finally:
        qmp.set_key(KEY_NONE)

    t1 = gdb.read_u32(tick_addr)
    settled = False
    for _ in range(max_iters):
        gdb.continue_for(step_s)
        if ((gdb.read_u32(tick_addr) - t1) & 0xFFFFFFFF) >= settle_ms:
            settled = True
            break
    if not settled:
        raise TimeoutError(
            f"QEMU tap_key settle timed out waiting {settle_ms} ms after releasing key_adc={key_adc}"
        )


def assert_screen(gdb: run_qemu.GdbRspClient, scr_addr: int, expected_scr: int, label: str) -> int:
    got = gdb.read_u32(scr_addr)
    if got != expected_scr:
        raise RuntimeError(f"{label}: expected g_ui_screen={expected_scr}, got {got}")
    return got


def select_home_tile(qmp: QmpClient, gdb: run_qemu.GdbRspClient, tick_addr: int, tile: int) -> None:
    # Home has four to six tiles and stops at either end.
    for _ in range(5):
        tap_key(qmp, gdb, tick_addr, KEY_LEFT, hold_ms=50, settle_ms=70)
    for _ in range(tile):
        tap_key(qmp, gdb, tick_addr, KEY_RIGHT)


def run_pass1_tour(
    qmp: QmpClient,
    gdb: run_qemu.GdbRspClient,
    syms: dict[str, tuple[int, int]],
    out_dir: Path,
    scale: int,
    capture_fn=None,
) -> None:
    if capture_fn is None:
        capture_fn = partial(capture_screen, syms=syms, initial_lcd=run_qemu.sample_reset_lcd(gdb))
    tick_addr = syms["g_systick_ms"][0]
    scr_addr = syms["g_ui_screen"][0]
    is_bt = "ui_tr_bt" in syms
    about_row = 12 if is_bt else 9

    print("Pass 1 (VBUS OFF): waiting for boot animation to finish...")
    ms = wait_for_boot(gdb, tick_addr, 2600)
    scr = assert_screen(gdb, scr_addr, UI_SCR_HOME, "Boot Home")
    print(f"  Booted: g_systick_ms={ms}, g_ui_screen={scr}, is_bt={is_bt}")

    # 1. Home
    capture_fn(gdb, out_dir / "openfw_qemu_home.png", scale)

    # 2. Files (tile 1)
    select_home_tile(qmp, gdb, tick_addr, 1)
    tap_key(qmp, gdb, tick_addr, KEY_ENTER, settle_ms=200)
    scr = assert_screen(gdb, scr_addr, UI_SCR_FILES, "Files")
    print(f"  Files: g_ui_screen={scr}")
    capture_fn(gdb, out_dir / "openfw_qemu_files.png", scale)

    # 3. Settings (BACK to Home -> RIGHT to tile 2 Setup -> ENTER)
    tap_key(qmp, gdb, tick_addr, KEY_BACK)
    assert_screen(gdb, scr_addr, UI_SCR_HOME, "Home (after Files)")
    tap_key(qmp, gdb, tick_addr, KEY_RIGHT)
    tap_key(qmp, gdb, tick_addr, KEY_ENTER, settle_ms=200)
    scr = assert_screen(gdb, scr_addr, UI_SCR_SETTINGS, "Settings")
    print(f"  Settings: g_ui_screen={scr}")
    capture_fn(gdb, out_dir / "openfw_qemu_settings.png", scale)

    # 4. About (UI_SET_ROW_ABOUT = 12 in BT=1, 9 in BT=0)
    for _ in range(about_row):
        tap_key(qmp, gdb, tick_addr, KEY_RIGHT, hold_ms=50, settle_ms=70)
    tap_key(qmp, gdb, tick_addr, KEY_ENTER, settle_ms=200)
    scr = assert_screen(gdb, scr_addr, UI_SCR_ABOUT, "About")
    print(f"  About: g_ui_screen={scr}")
    capture_fn(gdb, out_dir / "openfw_qemu_about.png", scale)

    # 5. Bluetooth sync (BACK -> Settings, BACK -> Home, RIGHT -> tile 3 Sync -> ENTER)
    tap_key(qmp, gdb, tick_addr, KEY_BACK)
    assert_screen(gdb, scr_addr, UI_SCR_SETTINGS, "Settings (after About)")
    tap_key(qmp, gdb, tick_addr, KEY_BACK)
    assert_screen(gdb, scr_addr, UI_SCR_HOME, "Home (after Settings)")
    tap_key(qmp, gdb, tick_addr, KEY_RIGHT)
    tap_key(qmp, gdb, tick_addr, KEY_ENTER, settle_ms=300)
    if is_bt:
        assert_screen(gdb, scr_addr, UI_SCR_LIST, "Bluetooth mode choice")
        tap_key(qmp, gdb, tick_addr, KEY_ENTER, settle_ms=300)
        scr = assert_screen(gdb, scr_addr, UI_SCR_BT, "Bluetooth")
        print(f"  Bluetooth: g_ui_screen={scr}")
        capture_fn(gdb, out_dir / "openfw_qemu_bt.png", scale)


def run_pass2_usb(
    qmp: QmpClient,
    gdb: run_qemu.GdbRspClient,
    syms: dict[str, tuple[int, int]],
    out_dir: Path,
    scale: int,
    capture_fn=None,
) -> None:
    if capture_fn is None:
        capture_fn = partial(capture_screen, syms=syms, initial_lcd=run_qemu.sample_reset_lcd(gdb))
    tick_addr = syms["g_systick_ms"][0]
    scr_addr = syms["g_ui_screen"][0]
    usb_addr = syms["g_usb_active"][0]

    print("Pass 2 (VBUS ON): waiting for boot, then entering USB Disk...")
    ms2 = wait_for_boot(gdb, tick_addr, 2600)
    if gdb.read_u32(usb_addr) == 0:
        # QEMU models VBUS without a USB host handshake. Use the same
        # Settings > USB disk action as a user on a charge-only cable.
        assert_screen(gdb, scr_addr, UI_SCR_HOME, "Home before USB Disk")
        select_home_tile(qmp, gdb, tick_addr, 2)
        tap_key(qmp, gdb, tick_addr, KEY_ENTER, settle_ms=200)
        assert_screen(gdb, scr_addr, UI_SCR_SETTINGS, "Settings before USB Disk")
        for _ in range(8):  # USB disk is row 8 in both BT builds.
            tap_key(qmp, gdb, tick_addr, KEY_RIGHT, hold_ms=50, settle_ms=70)
        tap_key(qmp, gdb, tick_addr, KEY_ENTER, settle_ms=250)
        for _ in range(8):
            if gdb.read_u32(usb_addr) == 1 and gdb.read_u32(scr_addr) == UI_SCR_USB:
                break
            gdb.continue_for(0.25)

    usb_active = gdb.read_u32(usb_addr)
    if usb_active != 1:
        raise RuntimeError(f"USB Disk: expected g_usb_active=1, got {usb_active}")
    scr = assert_screen(gdb, scr_addr, UI_SCR_USB, "USB Disk")
    print(f"  USB: g_systick_ms={ms2}, g_usb_active={usb_active}, g_ui_screen={scr}")
    capture_fn(gdb, out_dir / "openfw_qemu_usb.png", scale)


def resolve_qemu_bin(qemu_arg: str) -> str | None:
    return run_qemu.resolve_qemu_bin(qemu_arg)


def main() -> int:
    ap = argparse.ArgumentParser(description="Capture real open_fw QEMU UI tour screenshots")
    ap.add_argument("--qemu", default=os.environ.get("QEMU_SL6801", run_qemu.DEFAULT_QEMU))
    ap.add_argument("--stub", type=Path, default=run_qemu.BUILD_DIR / "qemu_boot_stub.bin")
    ap.add_argument("--elf", type=Path, default=run_qemu.BUILD_DIR / "open_fw.elf")
    ap.add_argument("--flash", type=Path, default=REPO_ROOT / "dumps" / "firmware_2M_openfw.bin")
    ap.add_argument("--rom", type=Path, default=REPO_ROOT / "dumps" / "bootrom_384K.bin")
    ap.add_argument("--out-dir", type=Path, default=ASSETS_DIR)
    ap.add_argument("--scale", type=int, default=2)
    args = ap.parse_args()

    qemu_bin = resolve_qemu_bin(args.qemu)
    if qemu_bin is None:
        print(f"ERROR: Required QEMU binary missing: {args.qemu}", file=sys.stderr)
        return 1
    if not args.stub.exists():
        subprocess.run(["make", "-C", str(REPO_ROOT / "open_fw"), "qemu-stub"], check=True)
    for req_label, req_path in (
        ("ELF", args.elf),
        ("QEMU boot stub", args.stub),
        ("Flash image", args.flash),
        ("BootROM image", args.rom),
    ):
        if not req_path.is_file():
            print(f"ERROR: Required {req_label} missing: {req_path}", file=sys.stderr)
            return 1

    syms = run_qemu.read_elf32_symbols(args.elf)
    args.out_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="openfw_tour_") as td:
        td_path = Path(td)
        padded_rom = td_path / "rom_368k.bin"
        rom_bytes = args.rom.read_bytes()
        padded_rom.write_bytes(rom_bytes[: run_qemu.SL6801_ROM_SIZE].ljust(run_qemu.SL6801_ROM_SIZE, b"\xff"))

        sd_img = td_path / "sd.img"
        build_sample_exfat_sd(sd_img)

        # Pass 1: VBUS OFF -> Home, Files, Settings, About, Bluetooth Sync
        qmp_sock1 = str(td_path / "qmp1.sock")
        gdb_port1 = run_qemu.free_tcp_port()
        proc1 = start_qemu(qemu_bin, padded_rom, args.stub, args.flash, sd_img, True, qmp_sock1, gdb_port1)
        try:
            qmp = QmpClient(qmp_sock1)
            gdb = run_qemu.GdbRspClient("127.0.0.1", gdb_port1)
            try:
                run_pass1_tour(qmp, gdb, syms, args.out_dir, args.scale)
            finally:
                qmp.close()
                gdb.close()
        finally:
            proc1.terminate()
            try:
                proc1.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc1.kill()

        # Pass 2: VBUS ON, Settings > USB disk
        qmp_sock2 = str(td_path / "qmp2.sock")
        gdb_port2 = run_qemu.free_tcp_port()
        proc2 = start_qemu(qemu_bin, padded_rom, args.stub, args.flash, sd_img, False, qmp_sock2, gdb_port2)
        try:
            qmp2 = QmpClient(qmp_sock2)
            gdb2 = run_qemu.GdbRspClient("127.0.0.1", gdb_port2)
            try:
                run_pass2_usb(qmp2, gdb2, syms, args.out_dir, args.scale)
            finally:
                qmp2.close()
                gdb2.close()
        finally:
            proc2.terminate()
            try:
                proc2.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc2.kill()

    print("Done! All real QEMU screenshots saved to", args.out_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
