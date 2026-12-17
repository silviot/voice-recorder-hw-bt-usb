# `tools/` — Host Utilities & Development Scripts

Python host utilities for building, flashing, debugging, syncing, and testing the SL6801 voice recorder.

Run examples from the repository root. Flashing is separate from SD card sync: BootROM tools require `301a:2800`, stock `301a:2801` is mass storage only, and OpenFW telemetry uses `1209:0001`. New device owners should start with the **[first-time install & microSD setup guide](../docs/INSTALL.md)** (or the [flashing summary](../README.md#flash-a-developer-device)) before writing an image.

## Active `open_fw` Tools

| Script | Purpose | Self-Test / Example |
| :--- | :--- | :--- |
| **[`dev_cycle.py`](dev_cycle.py)** | Onboarding & unattended dev loop: `status`, verified 2 MiB factory `backup`, safe header-last `flash` (`--provision-sd`), `provision-sd`, `restore-stock` (preserving `HLKJ` & `PSMP`), `dfu`, `boot`, `log`, and SRAM `exp` runner | `python3 tools/dev_cycle.py --self-test` |
| **[`openfw_usb.py`](openfw_usb.py)** | Zero-dependency USB SCSI `0xE0` client for `open_fw` (`1209:0001`): device info, SRAM log, RTC get/set, memory read, SRAM experiment upload/run, reboot | `python3 tools/openfw_usb.py --self-test` |
| **[`flash_ranges.py`](flash_ranges.py)** | Clean-room chunked SPI NOR partial flasher & hardware CRC-16 + readback verifier targeting BootROM DFU (`301a:2800`) only (defaults to `--dry-run`) | `python3 tools/flash_ranges.py --self-test` |
| **[`usb_sync.py`](usb_sync.py)** | Auto-detect & rsync-style USB recording importer with SHA-256 verification, `.cwx` transcript sidecars, and content-hashed collision safety (`--watch` supported) | `python3 tools/usb_sync.py --dest ~/Recordings` |
| **[`usb_rtc_sync.py`](usb_rtc_sync.py)** | USB RTC reader/setter for OpenFW (`1209:0001` via SCSI `0xE0`); refuses BootROM `0xC0` transfers on stock `301a:2801` | `python3 tools/usb_rtc_sync.py --dry-run` |
| **[`run_exp.py`](run_exp.py)** | Compile, upload, run, and dump output/WAV from standalone C probes in `open_fw/exp/` (`DEV_EXP=1` builds) | `python3 tools/run_exp.py --build-only open_fw/exp/exp_probe.c` |
| **[`asr_prep.py`](asr_prep.py)** | Downstream ASR preprocessing for NVIDIA Parakeet (`--target parakeet`) and Cactus Whistle (`--target whistle`) | `python3 tools/asr_prep.py --self-test` |
| **[`sd_provision.py`](sd_provision.py)** | Create the library directories and install the [offline HTML guides](../sdcard/) on a mounted card or exFAT image | `python3 tools/sd_provision.py --self-test` |
| **[`profile_recording.py`](profile_recording.py)** | Convert CPU0 recording profile windows from a bench log to CSV | `python3 tools/profile_recording.py BTBENCH.LOG > recording.csv` |
| **[`inspect_fw.py`](inspect_fw.py)** | Validate `HLKJ` bootloader header, partition directory, and CRC-16/CCITT-FALSE checksums on 2 MiB SL6801 images | `python3 tools/inspect_fw.py dumps/firmware_2M_openfw.bin` |
| **[`bt_probe_report.py`](bt_probe_report.py)** | Markdown/JSON report of the Bluetooth Exp 1 stage A HCI probe (`HCIP` lines from `dev_cycle.py log`; image `make -C open_fw BT=1 HCI_PROBE=1`, see `docs/BT_HW_RESULTS.md`) | `python3 tools/bt_probe_report.py --self-test` |
| **[`bt_entropy_unpack.py`](bt_entropy_unpack.py)** | Unpack raw 16 KiB `.exp_out` entropy probe dumps into per-source CSV/summary files (`exp/exp_entropy_dump.c`) | `python3 tools/bt_entropy_unpack.py --self-test` |
| **[`rf_audio_check.py`](rf_audio_check.py)** | "Does the radio change the recording?": WAV captures vs a radio-off baseline (noise floor, 1 Hz Welch spurs at the BT rhythms, envelope modulation, tone SNR / THD+N, continuity, device counters from `BENCH rec` / `+XREC:DBG`), Markdown + JSON pass/fail (`docs/BT_HW_RESULTS.md` "Sync during recording: M2/M3 measurement recipe"; numpy) | `python3 tools/rf_audio_check.py --self-test` |
| **[`test_tools.py`](test_tools.py)** | Offline regression suite for `bt_sync.py`, `usb_sync.py`, `fix_exfat_boundary.py`, `rf_audio_check.py`, BootROM PID guards, and all tool `--self-test` runners | `python3 tools/test_tools.py` |

## Importing media for playback

| Source | Entry point | Device destination |
| :--- | :--- | :--- |
| Audiobook, album, or audio folder with optional LRC/SRT/VTT subtitles | [`media_to_device.py`](media_to_device.py) (`--mode books` or `--mode music`) | `/audiobooks/` or `/music/` |
| Zirmeto portable meeting with speaker turns | [`zirmeto_to_device.py`](zirmeto_to_device.py) | `/record-ns/` when exporting to a mounted card |

The meeting converter reads `ZIRMETO_*` and legacy `CASSINI_*` metadata. It prefers a valid Zirmeto set and retries with the legacy set if validation fails. It never combines the two. The original `cassini_to_device.py` command still works.

Install `ffmpeg` (including `ffprobe`) for compressed inputs, transcoding and chapter splitting. To preview a book import without writing to the card, specify a local output root. For a real export, replace `--dest` with `--mount` and the recorder’s mounted volume; unmount it before leaving USB disk mode.

```bash
python3 tools/media_to_device.py ./Book --mode books --author "Example Author" --book "Example Book" --dest ./staging --dry-run
```

The entry points handle source-specific decisions: for example, the media importer
splits subtitle cues at chapter boundaries, while the meeting importer preserves
speaker-turn order. For changes to the **output bytes**, start with these pairs:

| Format | Host writer | Firmware reader |
| :--- | :--- | :--- |
| PCM / IMA-ADPCM WAV headers and encoded blocks | [`openfw_wav.py`](openfw_wav.py) | [`wav.c`](../open_fw/src/wav.c) |
| CWX1 words, speaker records, and 1 Hz seek table | [`openfw_cwx.py`](openfw_cwx.py) | [`cwx.c`](../open_fw/src/cwx.c) |

Run `python3 tools/test_tools.py` from the repository root to exercise both import
paths, including byte-for-byte WAV and CWX regression fixtures. Each importer
also accepts `--self-test` for a narrower check.

## Bluetooth Sync Tools

| Script | Purpose |
| :--- | :--- |
| **[`bt_sync.py`](bt_sync.py)** | Classic BT RFCOMM `+XREC v5` pairing, live recording-aware file sync (`+XREC:LS,T` timestamps & collision suffixing), `.cwx` upload, RTC sync, and OTA client for `open_fw` (`Zirmeto_XX`) and legacy `fw_mod` (`--transport auto`) |
| **[`bt_companion.py`](bt_companion.py)** | Classic Bluetooth companion & HFP/A2DP audio capture helper for the stock firmware |

## Stock Firmware & Reverse-Engineering Tools (Optional / Legacy)

| Script / Folder | Purpose |
| :--- | :--- |
| **[`fix_exfat_boundary.py`](fix_exfat_boundary.py)** | Safe in-place MBR + exFAT VBR `-1 cluster` shrink to fix the factory firmware's 15-second Linux USB disconnect loop (always run `--dry-run` first) |
| **[`patch_firmware.py`](patch_firmware.py)** | Stock `pen133_2.0.65` verifier, binary patcher (`sdio-end-of-disk`, `wav-blockalign`, BT patches), XIP payload injector, and `0:\update.up` packager |
| **[`assets.py`](assets.py)** | LVGL v8.3 artwork extractor & patcher for stock `pen133_2.0.65` firmware dumps |
| **[`run_stock_qemu.py`](run_stock_qemu.py)** | Boot stock `pen133_2.0.65` firmware in SL6801 QEMU with ViewTask patches and capture a screenshot |
| **[`fw_analysis/`](fw_analysis/)** | Exploratory disassembly & NVRAM analysis scripts behind [`docs/FIRMWARE_ANALYSIS.md`](../docs/FIRMWARE_ANALYSIS.md) |
