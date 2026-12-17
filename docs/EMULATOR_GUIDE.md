# Using the SL6801 Emulator for Firmware & UI Development

You can build, test, and visually inspect **Zirmeto OpenFW (`open_fw`)** — and even run the **original stock firmware** — on your PC without touching real hardware or wearing out Flash memory.

---

## 1. Choose a workflow

| What you want to test | Use | Local factory dumps? |
| --- | --- | --- |
| Try controls, playback and mic capture interactively | Browser WebAssembly emulator (`BT=0`); the compiled image is checked in | No |
| Verify navigation and bookmarks through the real app state machine | Native app simulator with synthetic exFAT cards | No |
| Inspect pixels or text fit across languages | Host LVGL renderer and UI gallery | No |
| Exercise startup and XIP of an ARM firmware image | Patched SL6801 QEMU (headless harness or interactive GUI) | Yes: mask ROM and stock flash base |

None of these substitutes for silicon tests of radio behavior, DMA timing or USB throughput.

### Native application scenarios

```bash
make -C open_fw fetch-lvgl
make -C open_fw test-browser test-resume
python3 open_fw/tests/e2e/run_e2e.py --list
```

Despite the name, `test-browser` tests the recorder’s **file browser**, not JavaScript: it navigates Books and Music on disposable card images. `test-resume` checks checkpoint decisions and how the app handles track completion, failed playback and a USB remount. Use `--case ID --verbose` on the [runner](../open_fw/tests/e2e/run_e2e.py) to repeat one scenario.

### Browser WebAssembly emulator

```bash
# Serve the checked-in image (COOP/COEP headers enable SharedArrayBuffer).
python3 web_emu/serve.py --open
```

Open `http://127.0.0.1:8080/`. After C or UI changes, rebuild with `make -C open_fw fetch-lvgl` followed by `make -C open_fw wasm` (Clang + `wasm-ld`). This runs the no-Bluetooth application in a Web Worker, not an emulated ARM CPU.

Features included in the browser emulator:
- Real `160×80` ST7735S RGB565 display + PWM3 backlight dimming + clickable/keyboard-mapped physical buttons (`R` Record / Stop, `←`/`→` Prev/Next, `↑`/`↓` Volume, `Enter`/`O` OK, `B`/`Delete`/`Esc` Back, `P`/`Space` Power).
- Real 16 kHz stereo Web Audio API playback over a zero-allocation `SharedArrayBuffer` ring buffer (including the pitch-preserving `2×`/`4×`/reverse speed dial and `PB30` speaker PA / `PB11` headphone jack toggles).
- Live browser microphone recording (or built-in synthetic voice/formant generator) into a real in-memory **32 MiB exFAT** microSD card preloaded with the Cassini mission's final moments (`cassini-final-moments.wav` + 4-speaker synced `.cwx` transcript) and 1-click `.wav` download.
- Import WAV, MP3, AAC-LC M4A/M4B and `.cwx` sidecars into Recordings, Recordings (no sync), Music or Audiobooks. Imports wait for playback or recording to end. If a filename already exists, you can replace it or keep the original.
- Works on static HTTPS hosts (such as GitHub Pages) via `web_emu/coi-serviceworker.js`.

Press **OK** twice to play the sample. **Record** requests access to the browser microphone and **Stop** releases it. If access is denied, recording stays off. Choose **Simulated voice** to record test audio without a microphone. The file list updates after capture ends. Download recordings before reloading the page or resetting the card. **Reboot** keeps the files.

The browser controls, keyboard focus, microphone lifecycle and file transfers have an optional [Playwright test](../open_fw/tests/test_web_emu.cjs). It starts an isolated loopback server and uses a fake audio device. With Node.js, Playwright and its Chromium browser installed, run `node open_fw/tests/test_web_emu.cjs`. Set `CHROME_BIN` to use an installed Chromium or Chrome executable.

---

## 2. One-Time QEMU Emulator Setup

The emulator is based on [`anton-veretenenko/smartlink-sl6801-emulator`](https://github.com/anton-veretenenko/smartlink-sl6801-emulator) with our patch ([`open_fw/tools/sl6801_qemu_openfw.patch`](../open_fw/tools/sl6801_qemu_openfw.patch)) that adds `UART0` logging, 32-bit LCDC bursts, and ST7735S `MADCTL (0x36)` `MV=1` `160×80` landscape support.

```bash
# Clones QEMU 8.2.2 + smartlink-sl6801-emulator, applies our OpenFW patch, and builds qemu-system-arm
bash open_fw/tools/setup_qemu.sh
```

Run setup again if your emulator still shows the blue SL6801 welcome graphic after boot. The LCD controller must latch the length once per burst and send each word on `XFER_CTRL`. Setup upgrades the previous OpenFW model when it matches the original patched file. It leaves local edits intact.

The setup script prints the binary path (normally under `/var/tmp/sl6801-emu` with a `/tmp/sl6801-emu` alias, or under `/tmp` directly). Set `QEMU_SL6801=/path/to/qemu-system-arm` to override auto-detection by the headless harness.

> **Note:** Running QEMU requires a local copy of the 384 KB Boot ROM (`dumps/bootrom_384K.bin`) and 2 MB flash base (`dumps/firmware_2M.bin`) dumped from your own device.

---

## 3. Fast UI Iteration: Host Visual Renderer (`< 0.5 s`)

Every time you edit fonts, styles, or screen layouts in `open_fw/zirmeto.eez-project` / `open_fw/src/ui/`, run:

```bash
make -C open_fw test-host
```

`test-host` includes the renderer; its contact sheets are `ui_all_screens.ppm` and `ui_all_screens_bt.ppm` under `/tmp/sl6801_openfw/` (or your `BUILD_DIR`). For a gallery of individual screens and a text-fit audit, use `make -C open_fw ui-gallery`; see [output files and language options](LVGL_ARCHITECTURE.md#5-ui-gallery--text-fit-audit).

Convert to PNG if you want to share it:

```bash
python3 -c 'from PIL import Image; Image.open("/tmp/sl6801_openfw/ui_all_screens.ppm").save("/tmp/sl6801_openfw/ui_all_screens.png")'
```

---

## 4. Running `open_fw` in ARM QEMU (Headless & Screenshots)

Build the firmware image and run the automated QEMU verification harness:

```bash
# 1. Build open_fw and pack the 2 MB flash image
make -C open_fw fetch-lvgl
make -C open_fw LOGS=1 all update-up qemu-stub

# 2. Boot in QEMU, verify SysTick, SRAM log, SDIO/exFAT mount, and save a 3x landscape PNG
python3 open_fw/tools/run_qemu.py --boot-seconds 3.5 --png-out /tmp/sl6801_openfw/qemu_home.png

# 3. Exercise the keys and capture the actual ARM screens at 2x
python3 open_fw/tools/capture_qemu_screenshots.py --out-dir /tmp/sl6801_openfw/tour
```

Both tools sample the panel before the CPU starts and reject captures that still show the emulator's welcome graphic. The tour waits for each transition to finish and compares every LCD pixel with the LVGL draw buffer. The test card contains one recording and Italian language settings.

| Library | Device | Connections |
| --- | --- | --- |
| ![Home showing one recording](assets/openfw_qemu_home.png) | ![Sound settings](assets/openfw_qemu_settings.png) | ![Bluetooth sync waiting for a phone](assets/openfw_qemu_bt.png) |
| ![Recordings with a file selected](assets/openfw_qemu_files.png) | ![About with the Pinecone and firmware version](assets/openfw_qemu_about.png) | ![USB disk mode](assets/openfw_qemu_usb.png) |

The second boot uses VBUS and selects **Settings → USB disk** if the firmware has not detected a host. This checks the controls and display. USB transfers and radio behaviour still need hardware tests.

Useful flags for `open_fw/tools/run_qemu.py`:
- `--boot-seconds 3.5` — allow time for the roughly 0.6 s Zirmeto splash and startup before capturing Home.
- `--landscape` (default) / `--portrait` — choose `160×80` landscape or raw `80×160` portrait output.
- `--scale 3` — integer nearest-neighbor zoom factor (default `3` → `480×240`).
- `--skip-keys` — skip the second pass that injects `KEY_ENTER` (`kadc-raw-ch1=2850`) to verify USB/key handling.

---

## 5. Interacting With `open_fw` as a User (Live GUI)

You can launch the emulator's interactive web GUI with `open_fw` loaded so you can click the recorder's physical buttons and watch the `160×80` screen respond live in your browser:

```bash
# Point the emulator GUI at your open_fw flash image and open the browser UI
QEMU=/tmp/sl6801-emu/work/build/qemu-system-arm \
SL6801_FLASH="$PWD/dumps/firmware_2M_openfw.bin" \
SL6801_ROM="$PWD/dumps/bootrom_384K.bin" \
SL6801_MACHINE_EXTRA="rom-stub=/tmp/sl6801_openfw/qemu_boot_stub.bin,viewtask-local=off,high-rom-hle=off" \
/tmp/sl6801-emu/repo/gui
```

From the browser UI you can press **PREV**, **NEXT**, **VOL+**, **VOL-**, **OK / PLAY**, **MENU / BACK**, and **POWER** (via mouse clicks or keyboard shortcuts) to test navigation, file browsing, settings, and USB/BT screens before flashing real hardware.

---

## 6. Running the Original Stock Firmware (`pen133_2.0.65`) in QEMU

To inspect or screenshot the **original factory firmware** (`dumps/firmware_2M.bin`), use [`tools/run_stock_qemu.py`](../tools/run_stock_qemu.py), which applies our ported `pen133_2.0.65` ViewTask local-task patches over GDB RSP:

```bash
python3 tools/run_stock_qemu.py --wait-sec 2.5 --out /tmp/stock_ui.png
```

### Reproducing the README galleries

The [stock tour](assets/stock_firmware_screen.png) captures eight menu states from a running QEMU session. With the stock emulator inputs prepared (`rom.bin`, `rom_stub.bin` and a disposable `sd.img` under `/tmp/sl6801_stock_emu/`), run:

```bash
python3 tools/run_stock_qemu.py --tour --scale 2 --out docs/assets/stock_firmware_screen.png
```

The [recording frame](assets/openfw_cassini_recording.png) is the emulator’s **native 160 × 80 LCD canvas**, not a plot drawn from the audio file. To retake it without a physical microphone, decode the bundled clip to PCM, start the web emulator, and launch a fresh Chromium session with that WAV as its microphone:

```bash
ffmpeg -y -i web_emu/samples/cassini-final-moments.wav -ac 1 -ar 48000 -c:a pcm_s16le /tmp/cassini-mic.wav
python3 web_emu/serve.py
# In another terminal (use your Chromium executable):
chromium --user-data-dir="$(mktemp -d)" --use-fake-device-for-media-stream \
  --use-fake-ui-for-media-stream --use-file-for-fake-audio-capture=/tmp/cassini-mic.wav \
  http://127.0.0.1:8080/
```

Leave **Recording input** on **Browser microphone**. Press **Record** and confirm the page says **Recording from the browser microphone**. After a few seconds of speech, press **OK** to drop a marker. Save the LCD at its native resolution from the page’s developer console.

```js
const a = document.createElement('a');
a.download = 'openfw_cassini_recording.png';
a.href = document.querySelector('#lcd').toDataURL();
a.click();
```

Put the result in `docs/assets/`. To rebuild the comparison and showcase from the checked-in captures, only the native UI test sheet is needed (no stock dumps, QEMU or microphone). The compositor uses Pillow and the DejaVu Sans font:

```bash
make -C open_fw fetch-lvgl
make -C open_fw test-host
python3 open_fw/tools/build_doc_gallery.py /tmp/sl6801_openfw/ui_all_screens_bt.ppm
```

---

## 7. Zero-Flash Live Hardware Preview (SRAM Experiments)

This last workflow needs **real hardware already running a `DEV_EXP=1 LOGS=1` image**; the normal image does not accept probe uploads. Follow the [development workflow](DEVELOPMENT_WORKFLOW.md) for setup and restoring the normal developer build. Each subsequent probe runs in SRAM without another NOR write:

```bash
python3 tools/run_exp.py --build-only --save-bin /tmp/exp.bin open_fw/exp/exp_lcd_land.c
sudo python3 tools/openfw_usb.py --exp-upload /tmp/exp.bin --exp-run --log
```
