# Zirmeto OpenFW for the SL6801 voice recorder

![Zirmeto pinecone and wordmark](assets/zirmeto_welcome_112x44.png)

Slide a switch to record, then copy the WAV file to your computer over USB or sync it to a paired phone over Bluetooth. `open_fw` is the **firmware** — the program running inside the recorder — that makes those steps work. It replaces the factory application on the Smartlink SL6801 clip-on recorder (tested on **HW_76 / HW-A1**, [example device](https://de.aliexpress.com/item/1005013194457743.html)).

**Just bought the recorder? [Follow the first-time install & microSD setup guide](docs/INSTALL.md)** to back up factory flash, replace stock firmware, and set up the memory card folders.

**New to firmware? [Make your first recording in a browser](docs/FIRST_RECORDING.md).** No hardware or C toolchain needed. You’ll make a WAV file, see which parts of the demo are JavaScript and which run on the real device, and find the code behind the record switch.

**Already know your way around?** [Install & microSD setup](docs/INSTALL.md) · [Quick start](#quick-start) · [Device controls](#physical-controls--hardware-layout) · [Build and test](open_fw/README.md#build--test-commands) · [Documentation index](docs/README.md)

## Project status

| On the HW_76 | What the firmware does |
| --- | --- |
| Recording | Start recording at power-on if the switch is already on. Save mono or stereo WAV to the memory card. The recorder can adjust the microphone gain, filter the sound, or record only when it hears a voice. It periodically saves progress and starts a new file at 2 GiB. |
| Playback | Browse Recordings, Books and Music. Play WAV, MP3 and AAC-LC M4A/M4B files, including audiobook chapters and optional word-timed captions. [How each library remembers your place](open_fw/README.md#playback-and-resume) |
| USB | In disk mode, the recorder shows up on a computer like a USB drive. [Host tools](tools/README.md) can also read diagnostic logs and set its clock over the same cable. |
| Bluetooth | Pair with a phone to [sync files](docs/XREC_PROTOCOL.md), even during recording, or switch modes to play audio through wireless headphones. See the [hardware test results](docs/BT_HW_RESULTS.md) for what’s been measured. |
| Display | The chip has two processor cores. One handles sound and storage; the other draws the menus and live sound display on the 160 × 80 screen. |

## Quick Start

Run commands from the **repository root** (the folder containing this README). The build instructions below target Linux. Trying the browser demo or compiling the application does not require a backup of the factory firmware.

### Try the firmware in a browser

```bash
python3 web_emu/serve.py --open
```

This serves the checked-in WebAssembly image at `http://127.0.0.1:8080/`. Press **OK** twice to play the captioned sample, choose **Record** to capture audio, or import files onto the virtual card. The browser build has no Bluetooth radio. To rebuild after changing C code, fetch LVGL and run `make -C open_fw wasm` (requires Clang and `wasm-ld`). See the [emulator guide](docs/EMULATOR_GUIDE.md) for the native simulator, UI renderer and ARM QEMU alternatives.

### Build and test without a device

On Debian/Ubuntu, install the build and host-test dependencies. The first build needs network access for LVGL and the Bluetooth image’s picolibc toolchain libraries.

```bash
sudo apt-get install build-essential git clang lld llvm exfatprogs python3 python3-pil python3-numpy meson ninja-build
make -C open_fw fetch-lvgl
make -C open_fw all
make -C open_fw test-host test-browser test-resume
```

`all` writes the standalone FIRM partition to `/tmp/sl6801_openfw/open_fw_firm.bin`. **`BT=1 LOGS=1` is the default**; use `make -C open_fw BT=0 all` if you do not need Bluetooth (no Meson, Ninja or picolibc needed for that build). For sanitizer, Bluetooth and Python tests, follow the [pre-flash verification guide](docs/DEVELOPMENT_WORKFLOW.md).

<a id="flash-a-developer-device"></a>
### Install on a new recorder (or update a developer device)

> [!CAUTION]
> Always back up your recorder’s **own 2 MiB SPI NOR** (`dumps/firmware_2M.bin`) before your first flash and keep a second copy outside this folder. **Never send BootROM commands to `301a:2801`** (stock card-reader mode) — BootROM backup and flashing strictly require **`301a:2800`**. See **[docs/INSTALL.md](docs/INSTALL.md)** for the full step-by-step walkthrough, troubleshooting, and `restore-stock` instructions.

1. **Install Linux USB rules once** (grants non-root USB access and prevents the stock firmware’s 15 s Linux USB reset loop):
   ```bash
   sudo cp 50-smartlink-sl6801.rules /etc/udev/rules.d/
   sudo udevadm control --reload-rules && sudo udevadm trigger
   ```
2. **Enter BootROM DFU (`301a:2800`) on the stock recorder and back up factory flash:**
   - **Menu method:** unplug USB → on the stock screen open **Settings → Update Options → `PC Upgrade`** → confirm → plug in USB.
   - **Button fallback:** power off → hold **`Prev`** (or **`Next`** on some revisions) while plugging in USB.
   ```bash
   python3 tools/dev_cycle.py status   # must show: USB mode: DFU
   python3 tools/dev_cycle.py backup   # saves & hardware-CRC-verifies dumps/firmware_2M.bin
   ```
3. **Build, flash `open_fw`, set up the microSD folders, and sync the clock:**
   ```bash
   make -C open_fw fetch-lvgl
   make -C open_fw LOGS=1 all update-up
   python3 tools/dev_cycle.py flash --provision-sd
   python3 tools/openfw_usb.py --rtc-sync
   ```
   *(Already running `open_fw`? `python3 tools/dev_cycle.py flash` transitions `1209:0001` → `301a:2800` automatically. Want to return to factory firmware later? Run `python3 tools/dev_cycle.py restore-stock`.)*

`flash` writes **`dumps/firmware_2M_openfw.bin`** partially (`0x00D000..end` only), never touching the Stage-1 `HLKJ` bootloader (`0x000000..0x00CFFF`) or per-device `PSMP` NVRAM (`0x1FC000..0x1FFFFF`). It invalidates `0x00D000` **first**, programs and hardware-CRC + readback verifies the `FIRM` payload from `0x00E000`, then writes the `0x00D000` header sector **last**. Keep `LOGS=1` enabled on developer hardware.

![Flash update in three steps: erase the boot header, write and verify the application while the header stays invalid, then write and verify the header.](docs/assets/header-last.svg)

Think of the header as the bootloader’s directions for finding the application. While those directions are missing, a reset takes the recorder back to USB recovery mode (`301a:2800`) instead of starting a half-written program. Flashing updates internal SPI NOR flash only — it never formats or erases the microSD card.

### Set up the microSD card & load media

Keep the 64 GB microSD card formatted as **exFAT** (no reformat needed; leftover stock folders such as `DBROOT/` are ignored). If you didn’t pass `--provision-sd` during `flash` — or if the card is mounted in a card reader — create the standard directory structure and offline HTML guides with:

```bash
python3 tools/dev_cycle.py provision-sd
# or for an external card reader:
python3 tools/dev_cycle.py provision-sd --mount /media/$USER/YOUR_CARD
```

| microSD folder | What goes inside |
| :--- | :--- |
| **`/record/`** | Microphone recordings made on the device (`REC_0001.wav`) + optional `.cwx` timed transcripts. Synced over USB (`tools/usb_sync.py`) and Bluetooth (`+XREC`). |
| **`/record-ns/`** | Imported or pre-transcribed recordings (`.wav` / `.mp3` + `.cwx`) shown in **Recordings** without syncing back to your phone. |
| **`/audiobooks/`** | `<Author>/<Book>/` chapters (`.m4b`, `.m4a`, `.mp3`, `.wav`). The **Books** Home tile appears automatically once audio is added and remembers your exact spot per book. |
| **`/music/`** | `<Artist>/<Album>/` tracks (`.mp3`, `.m4a`, `.wav`). The **Music** Home tile appears automatically once audio is added, with continuous album play and zero-repeat shuffle. |
| **`/book-art/`** | Optional [book covers](open_fw/README.md#optional-book-covers). Mirror the folders under `/audiobooks/` and put an 80 × 80 RGB565 `cover.rgb` in each book folder. |
| **`/art/`** | Optional [album covers](open_fw/README.md#optional-album-covers). Mirror the folders under `/music/` and put an 80 × 80 RGB565 `cover.rgb` in each album folder. Covers appear while browsing. Playback keeps the full width for titles and lyrics. |
| **`/cassini/`** | Reserved for `open_fw` settings, resume cursors, and crash diagnostics — **do not place audio files here**. |

To archive recordings onto your computer, enter USB disk mode and run `python3 tools/usb_sync.py --dest ~/Recordings/HW_76` (copies `/record/` and matching `.cwx` transcripts with SHA-256 verification, leaving originals on the card by default). To load audiobooks, music, or meetings with safe filenames and optional word-timed captions, use [`tools/media_to_device.py`](tools/README.md#importing-media-for-playback). Always unmount/eject the volume on the host before unplugging USB.

## The Hardware & UI

One LCD, two orientations. On the left are eight stock firmware screens captured in QEMU; on the right are OpenFW’s Home, Recording, Recordings and USB screens. Each stock panel is **160 × 320** pixels in the image; each OpenFW panel is **320 × 160**. They share one image so they stay at the same magnification when the page resizes.

![Eight portrait stock menu screens beside four landscape OpenFW screens at the same zoom](docs/assets/firmware_comparison.png)

### Full `open_fw` UI Showcase

The recording screen shows the spectrogram the firmware drew while recording the [Cassini mission-end clip](web_emu/samples/cassini-final-moments.wav) in the browser emulator. The other OpenFW screens were rendered by the native UI tests. See [how to reproduce the captures](docs/EMULATOR_GUIDE.md#reproducing-the-readme-galleries).

![Twelve OpenFW screens, including the live Cassini recording, player, transcript, settings and USB disk](docs/assets/openfw_ui_showcase.png)

### Physical Controls & Hardware Layout

<p align="center">
  <img src="docs/assets/device_photo.png" alt="Front and side of the clip-on recorder" width="155"/>
  <img src="docs/assets/device_manual_buttons.png" alt="Voice recorder manual diagram showing all buttons and ports" width="760"/>
</p>

| Control | Input | Behavior in `open_fw` |
| :--- | :--- | :--- |
| **Record Slide Switch** | `PB6` (active-low) | **Slide UP:** start mono/stereo WAV capture (subject to battery and storage checks). **Slide DOWN:** stop, finalize WAV, and show Saved screen. |
| **OK / Play** | `PD0` KADC ladder | Open/confirm, play/pause, drop a spectrogram marker while recording, or hold in Files to delete. |
| **Back** | `PD0` KADC ladder | Navigate back, exit sync, or hold in USB mode to safely eject. |
| **Prev / Next** | `PD0` KADC ladder | Navigate tiles/lists; a tap skips tracks in Music and jumps 10 s back / forward in Books and Recordings. A hold (350 ms) enters the speed dial `−64× … −1×, 1× … 64×`, where each press steps the speed (OK returns to `1×`); with the *Skip: Track* setting a tap changes file and a hold scrubs instead. |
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
