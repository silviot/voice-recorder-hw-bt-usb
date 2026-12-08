# Open-source firmware for the SL6801 voice recorder

`open_fw` replaces the factory application on the Smartlink SL6801 clip-on voice recorder (tested on **HW_76 / HW-A1**, [example device](https://de.aliexpress.com/item/1005013194457743.html)). Slide the record switch to capture audio from the two microphones; copy recordings over USB-C or sync them with a paired phone over Classic Bluetooth. The stock bootloader and per-device calibration data stay in place.

**Start here:** [Try it without hardware](#quick-start) · [Device controls](#physical-controls--hardware-layout) · [Build and test](open_fw/README.md#build--test-commands) · [Documentation index](docs/README.md)

## Project status

| On the HW_76 | What the firmware does |
| --- | --- |
| Recording | Boot straight into recording when the slide switch is active. Capture mono or stereo WAV to exFAT, with automatic gain protection, selectable DSP, optional voice activation, periodic WAV checkpoints and a 2 GiB auto-split. |
| Playback | Browse Recordings, Books and Music. Play PCM/IMA-ADPCM WAV, MP3 and AAC-LC M4A/M4B, including embedded chapters and optional `.cwx` timed captions. [Resume behavior differs by library.](open_fw/README.md#playback-and-resume) |
| USB | OpenFW disk mode (`1209:0001`) exposes the card as mass storage. Host tools can also read diagnostics and set the clock without a UART cable. |
| Bluetooth | The default build includes two distinct Classic modes: MITM-protected pairing for [+XREC v5 phone sync](docs/XREC_PROTOCOL.md), including transfers during recording, and A2DP/AVRCP headphone playback. See the [HW_76 session results](docs/BT_HW_RESULTS.md) for measurements and outstanding observations. |
| Display | LVGL v9.2.2 renders a 160 × 80 landscape UI on CPU1. CPU0 owns storage and publishes snapshots; the renderer never opens files. |

## Quick Start

Run commands from the **repository root** on Linux. Only packaging, ARM QEMU and physical-device workflows need local factory dumps.

### Try the firmware in a browser

```bash
python3 web_emu/serve.py --open
```

This serves the checked-in WebAssembly image at `http://127.0.0.1:8080/`. Try the slide switch, play a sample, or import your own audio onto the virtual card. The browser build has no Bluetooth radio. To rebuild after changing C code, fetch LVGL and run `make -C open_fw wasm` (requires Clang and `wasm-ld`). See the [emulator guide](docs/EMULATOR_GUIDE.md) for the native simulator, UI renderer and ARM QEMU alternatives.

### Build and test without a device

On Debian/Ubuntu, install the build and host-test dependencies. The first build needs network access for LVGL and the Bluetooth image’s picolibc toolchain libraries.

```bash
sudo apt-get install build-essential git clang lld llvm exfatprogs python3 python3-pil python3-numpy meson ninja-build
make -C open_fw fetch-lvgl
make -C open_fw all
make -C open_fw test-host test-browser
```

`all` writes the standalone FIRM partition to `/tmp/sl6801_openfw/open_fw_firm.bin`. **`BT=1 LOGS=1` is the default**; use `make -C open_fw BT=0 all` if you do not need Bluetooth (no Meson, Ninja or picolibc needed for that build). For sanitizer, Bluetooth and Python tests, follow the [pre-flash verification guide](docs/DEVELOPMENT_WORKFLOW.md).

### Flash a developer device

> [!CAUTION]
> First back up your recorder’s **own 2 MiB SPI NOR** and keep a separate copy. Packaging requires `dumps/firmware_2M.bin`; this is not the microSD volume or the mask ROM. **Never send BootROM commands to `301a:2801`** (stock card-reader mode). Enter [BootROM DFU](docs/SL6801_HW76_HARDWARE.md#61-entering--exiting-usb-dfu-301a2800) for a stock device and confirm `301a:2800` before proceeding.

```bash
# One-time Linux USB permissions; reconnect after reloading the rules.
sudo cp 50-smartlink-sl6801.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
python3 tools/dev_cycle.py status

# After running the verification guide, build and pack the intended image.
make -C open_fw LOGS=1 all update-up
sudo python3 tools/dev_cycle.py flash
```

`flash` uses **`dumps/firmware_2M_openfw.bin`**, not a raw write of the entire chip. It can reboot an existing OpenFW device from USB disk mode into DFU. It invalidates `0x00D000` first, programs and verifies the FIRM payload from `0x00E000`, then writes the header sector **last**. Stage-1 `HLKJ` and `PSMP` NVRAM are outside the write range. Keep logging enabled on developer hardware.

### Copy recordings or load media

Enter USB disk mode and run `python3 tools/usb_sync.py --dest ~/Recordings/HW_76` to copy `/record/` and matching transcripts with SHA-256 verification. The default leaves originals on the card. To go the other direction, use the [audiobook, music and meeting importers](tools/README.md#importing-media-for-playback). Unmount the volume on the host before leaving USB disk mode.

## The Hardware & UI

| The Device (`HW_76` / `HW-A1`) | Original Factory Software (QEMU) | `open_fw` Home Screen (QEMU) |
| :---: | :---: | :---: |
| <img src="docs/assets/device_photo.png" alt="Clip-on SL6801 voice recorder product photo" width="175"/><br/>*Front & side hardware profile* | <img src="docs/assets/stock_firmware_screen.png" alt="Original stock firmware UI captured in QEMU" width="320"/><br/>*Stock `pen133_2.0.65` UI (captured in QEMU)* | <img src="docs/assets/openfw_qemu_home.png" alt="open_fw Home screen captured in QEMU" width="300"/><br/>*`open_fw` LVGL v9.2.2 landscape UI (captured in QEMU)* |

### Full `open_fw` UI Showcase

Every screen below is rendered directly by the real compiled `open_fw` C firmware (LVGL v9.2.2 + EEZ Studio + ST7735S LCDC driver, captured via `make -C open_fw test-host`):

<p align="center">
  <img src="docs/assets/openfw_ui_showcase.png" alt="Cassini OpenFW 12-screen UI showcase rendered from real firmware code" width="900"/>
</p>

### Physical Controls & Hardware Layout

<p align="center">
  <img src="docs/assets/device_manual_buttons.png" alt="Voice recorder manual diagram showing all buttons and ports" width="760"/>
</p>

| Control | Input | Behavior in `open_fw` |
| :--- | :--- | :--- |
| **Record Slide Switch** | `PB6` (active-low) | **Slide UP:** start mono/stereo WAV capture (subject to battery and storage checks). **Slide DOWN:** stop, finalize WAV, and show Saved screen. |
| **OK / Play** | `PD0` KADC ladder | Open/confirm, play/pause, drop a cyan spectrogram marker while recording, or hold in Files to delete. |
| **Back** | `PD0` KADC ladder | Navigate back, exit sync, or hold in USB mode to safely eject. |
| **Prev / Next** | `PD0` KADC ladder | Navigate tiles/lists; during playback: a tap jumps 10 s back / forward, a hold (350 ms) enters the speed dial `−64× … −1×, 1× … 64×`, where each press steps the speed (OK returns to `1×`); in Music and with the *Skip: Track* setting a tap changes file and a hold scrubs instead. |
| **VOL+ / VOL−** | `PD0` KADC ladder | Adjust speaker/headphone volume in 10 steps (`0–100%`, shown for 1.5 s) or Settings values. |
| **Power (ON/OFF)** | `PMU reg 0x31` | Short press: wake/blank display; hold `2 s`: clean power-off (or charging standby on USB). Hold `8 s`: hardware PMU rescue reset. |

For the complete transcribed factory manual and hardware variants, see **[docs/DEVICE_MANUAL.md](docs/DEVICE_MANUAL.md)**.

---

## How It Works

The mask ROM and stock Stage-1 loader start a small SRAM bootstrap. Most application code executes from SPI NOR; CPU1’s hot UI paths and time-sensitive audio/Bluetooth loops run from SRAM to avoid contention on uncached flash. CPU0 handles storage, recorder/player state, USB and the Bluetooth host; CPU1 consumes the UI model and sleeps between updates. For region boundaries and source files, see the [firmware source map](open_fw/README.md#directory-structure) and [memory layout](open_fw/README.md#memory-layout-sl6801_firmld).

## Repository Map & Documentation

| Where | Start here for… |
| --- | --- |
| [`open_fw/`](open_fw/README.md) | Firmware sources, build targets, card layout and bookmark rules |
| [`tools/`](tools/README.md) | Linux utilities for device management, media import, sync and diagnostics |
| [`web_emu/`](web_emu/) | Browser UI and compiled WASM; see the [emulator guide](docs/EMULATOR_GUIDE.md) |
| [`sdcard/`](sdcard/) | Card skeleton with offline HTML guides for each library |
| [`docs/`](docs/README.md) | **Documentation index:** workflows, architecture, protocols, hardware evidence and historical plans |
| [`fw_mod/`](fw_mod/README.md) | Optional patches for the **stock** firmware, not the OpenFW build |
| [`AGENTS.md`](AGENTS.md) | Engineering rules for flash safety, storage ownership, IRQs, privacy and logging |

## Optional: Keeping the Stock Firmware? (Linux USB Bug Fix)

If you want to keep the original factory software and only fix its 15-second Linux USB disconnect loop (caused by Linux probing the final 4 KiB sectors of the 64 GB partition), install the udev rule and shrink the exFAT partition boundary by 1 cluster (`128 KiB`). Back up the card, unmount its partitions, and verify that `/dev/sdX` is the recorder’s **whole disk** before running the dry run. Do not apply this stock-only workaround to OpenFW:

```bash
sudo cp 50-smartlink-sl6801.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules

sudo python3 tools/fix_exfat_boundary.py --dry-run /dev/sdX
sudo python3 tools/fix_exfat_boundary.py /dev/sdX
```

For optional XIP patches to the stock firmware (encrypted BT file sync, WAV `blockAlign` fix, Linux USB patch), see **[fw_mod/README.md](fw_mod/README.md)**.

---

## Porting to Other SL6801 Devices & Community Projects

We are not looking for general feature or UI PRs, **with one exception**: if you own a different SL6801-based voice recorder and want to figure out how to flash or port `open_fw` to your hardware, hardware notes and porting PRs are very welcome!

- **Board Profile:** [`open_fw/include/board_config.h`](open_fw/include/board_config.h) & **[docs/LVGL_ARCHITECTURE.md](docs/LVGL_ARCHITECTURE.md#2-adapting-to-another-voice-recorder)**.
- **Related Community Projects:** Builds on [`ilyakurdyukov/smartlink_flash`](https://github.com/ilyakurdyukov/smartlink_flash), [`anton-veretenenko/smartlink-sl6801-emulator`](https://github.com/anton-veretenenko/smartlink-sl6801-emulator), and [`dbrant/SL6801_player`](https://github.com/dbrant/SL6801_player) (see [docs/SL6801_HW76_HARDWARE.md](docs/SL6801_HW76_HARDWARE.md#8-related-open-source-projects--online-documentation) for the full list).

---

## License

Original OpenFW code and documentation are [MIT licensed](LICENSE). Third-party components retain their own licenses (including [Bluedroid](open_fw/third_party/bluedroid/LICENSE) and [FreeRTOS](open_fw/third_party/freertos/LICENSE.md)). Factory firmware and mask ROM dumps are not distributed here.
