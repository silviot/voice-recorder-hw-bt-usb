# First-Time Setup: Replacing Stock Firmware & Setting Up the microSD Card

This guide walks a new owner of a Smartlink SL6801 clip-on voice recorder (**HW_76 / HW-A1**) from unboxing the stock device to running `open_fw` with a clean, ready-to-use microSD directory structure.

All commands below assume **Linux** and should be run from the **repository root**.

---

## Before You Begin: How Flash & Storage Are Separated

Your recorder has **two completely separate storage areas**:

1. **Internal 2 MiB SPI NOR flash (inside the SL6801 SoC):** Holds the bootloader, firmware application, and per-device factory calibration.
   - `open_fw` only updates `0x00D000..end` (the partition table and `FIRM` application, **header-last**).
   - It **never** overwrites the factory Stage-1 `HLKJ` bootloader (`0x000000..0x00CFFF`) or your unit's unique `PSMP` NVRAM (`0x1FC000..0x1FFFFF`, Bluetooth MAC and RF crystal trim).
2. **microSD storage (the 64 GB exFAT card):** Holds your recordings, audiobooks, music, and `open_fw` settings.
   - Flashing `open_fw` **does not format or erase** the microSD card.
   - Any existing recordings in `/record/` remain intact.

### Recognizing the Three USB Modes

You can check which mode the recorder is in at any time with `python3 tools/dev_cycle.py status` (or `lsusb`):

| USB ID | Mode reported by `dev_cycle.py status` | What it is |
| :--- | :--- | :--- |
| **`301a:2801`** | `STOCK` | Factory firmware **Card Reader** mode (USB Mass Storage **only** — never send BootROM flash commands to `301a:2801`). |
| **`301a:2800`** | `DFU` | SL6801 **BootROM DFU** recovery/update mode (required for backing up factory flash, first-time flashing, and restoring stock). |
| **`1209:0001`** | `OPENFW` | **Zirmeto OpenFW** USB Disk + telemetry mode (mounts the microSD card and accepts automatic `dev_cycle.py` commands). |

---

## Step 1 — Install Linux Prerequisites & USB Permissions

On Debian/Ubuntu, install the build tools and host utilities:

```bash
sudo apt-get update
sudo apt-get install build-essential git clang lld llvm exfatprogs \
  python3 python3-pil python3-numpy meson ninja-build ffmpeg
```

*(Note: `meson` and `ninja-build` are used by the default `BT=1` Bluetooth build; `ffmpeg` is optional and used by `tools/media_to_device.py` when importing audiobooks or music.)*

Install the included `udev` rule once so all USB commands work **without `sudo`** and Linux avoids the stock firmware's 15-second USB reset bug:

```bash
sudo cp 50-smartlink-sl6801.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger
```

If the recorder is already plugged in, unplug and reconnect it once after reloading `udev`.

---

## Step 2 — Enter BootROM DFU (`301a:2800`) & Back Up Factory Flash

> [!IMPORTANT]
> Back up your recorder's **own 2 MiB SPI NOR flash** before flashing `open_fw`. Building a flashable image requires `dumps/firmware_2M.bin`, and keeping your unit's original dump lets you restore factory firmware at any time.

If you plug a stock recorder into USB normally and pick `Charge & Transfer`, it enters **`301a:2801`** (card reader). Instead, put it into **BootROM DFU (`301a:2800`)** using either method below:

- **Method A — From the stock on-screen menu (easiest):**
  1. **Unplug** the USB cable from the recorder.
  2. On the recorder, open **Settings → Update Options → `PC Upgrade`** and confirm.
  3. Plug the USB cable back into your computer.
- **Method B — Hardware button combo (works even if powered off):**
  1. Power the recorder completely **off** (hold the top Power button).
  2. Press and **hold `Prev`** (or **`Next`** on some board revisions) while plugging in the USB cable, then release after 1–2 seconds.

Confirm the recorder is in `DFU` (`301a:2800`) and save your verified 2 MiB factory backup:

```bash
python3 tools/dev_cycle.py status
# Expect:
#   USB mode: DFU
#   BootROM SPI NOR ID: 0x14851485

python3 tools/dev_cycle.py backup
```

What `backup` does:
- Strictly verifies the device is in `301a:2800` (refusing `301a:2801` and refusing to overwrite an existing `dumps/firmware_2M.bin`).
- Reads all `2,097,152` bytes (`0x000000..0x200000`) and verifies every 256 KiB block against the BootROM's hardware CRC-16 engine.
- Validates the `HLKJ` Stage-1 bootloader header, partition table, `FIRM` checksums, and `PSMP` NVRAM bounds before saving `dumps/firmware_2M.bin`.

**Copy `dumps/firmware_2M.bin` to a second safe place outside this repository** (cloud backup, external drive, etc.).

---

## Step 3 — Build, Flash `open_fw` & Provision the microSD Card

Fetch LVGL once, build and pack `open_fw` (`BT=1 LOGS=1` by default), then flash and provision the microSD card in one command:

```bash
make -C open_fw fetch-lvgl
make -C open_fw LOGS=1 all update-up
python3 tools/dev_cycle.py flash --provision-sd
```

> [!NOTE]
> **Two screen controllers exist.** Some recorders whose factory firmware also says `pen133_2.0.65` have a different LCD controller (ID bytes `98 50`, probably a Jadard JD9850) instead of the ST7735S. For those, run `make -C open_fw LOGS=1 LCD_PANEL=jd9850 all update-up`, then flash as above without `--build` (which rebuilds for the ST7735S). Run `make -C open_fw clean` when you switch panels. One known sign: the factory `FIRM` partition in `inspect_fw.py dumps/firmware_2M.bin` is `0x188F2C` bytes, not `0x165E8C`.

*(If you do not want Bluetooth support, build with `make -C open_fw BT=0 LOGS=1 all update-up` instead.)*

What `flash --provision-sd` does:
1. **Header-last partial flash:** Invalidates the boot header sector (`0x00D000`) **first**, erases and writes the `FIRM` payload (`0x00E000..end`), verifies hardware CRC-16 and full byte-for-byte readback, and writes `0x00D000` **last**. If USB power is ever interrupted mid-flash, the recorder falls straight back into `301a:2800` BootROM DFU on the next plug-in.
2. **Automatic reboot & health check:** Reboots into `open_fw` (`1209:0001`), verifies the `OFW1` live telemetry snapshot, and prints boot timings.
3. **microSD directory setup:** Mounts the recorder's exFAT volume (via `udisksctl` if not already auto-mounted by your desktop) and creates the `open_fw` folder structure and offline `README.html` guides without touching any existing files.

After upgrading, sync the recorder's hardware real-time clock so new recordings have accurate timestamps:

```bash
python3 tools/openfw_usb.py --rtc-sync
```

---

## Step 4 — Setting Up & Using the microSD Directory Structure

### Running microSD Setup Anytime (USB Disk or Card Reader)

If your desktop did not auto-mount the card during `flash`, or if you swap in a new microSD card later, you can set up the directory structure at any time:

```bash
# Option A: Recorder plugged in via USB Disk mode (OpenFW 1209:0001 or stock 301a:2801)
python3 tools/dev_cycle.py provision-sd

# Option B: microSD card inserted in an external card reader
python3 tools/dev_cycle.py provision-sd --mount /media/$USER/YOUR_CARD
```

### Filesystem Format & Existing Factory Folders

- **Keep the card formatted as exFAT:** The factory 64 GB card ships pre-formatted as exFAT and works out of the box. Do **not** run the stock-only `tools/fix_exfat_boundary.py` shrink for `open_fw` — `open_fw`'s clean-room SDIO + USB MSC stack has no end-of-disk bug.
- **Brand-new blank microSD card?** Format its partition as exFAT before provisioning (double-check `/dev/sdX1` with `lsblk` first!):
  ```bash
  sudo mkfs.exfat -n OPENFW /dev/sdX1
  ```
- **Leftover stock folders (`DBROOT/`, `LOST.DIR/`, `System Volume Information/`):** `open_fw` ignores these automatically. You can safely delete `DBROOT/` if you want a tidy root directory, while keeping `/record/` if you have existing recordings you want to preserve.

### Complete microSD Directory Layout

```text
/ (exFAT root)
├── README.html                  # Offline card overview (open in any web browser)
├── record/                      # Microphone recordings created on the device
│   ├── README.html
│   ├── REC_0001.wav             # Lossless mono/stereo WAV (or phone-compressed .mp3)
│   └── REC_0001.cwx             # Optional word-timed transcript sidecar
├── record-ns/                   # External / no-sync recordings (meetings, voice notes)
│   └── README.html              # Shown in Home -> Recordings, excluded from USB/BT sync
├── audiobooks/                  # Audiobooks library (Home -> Books)
│   ├── README.html
│   └── <Author>/
│       └── <Book Title>/
│           ├── 01 Chapter 1.mp3 # Or single-file .m4b with embedded chapters, .m4a, .wav
│           └── .autoplay.state  # Per-book chapter & timestamp resume (managed by OpenFW)
├── music/                       # Music library (Home -> Music)
│   ├── README.html
│   └── <Artist>/
│       └── <Album>/
│           ├── 01 Track.mp3     # .mp3, .m4a, .m4b, or .wav (+ optional .cwx lyrics)
│           └── 02 Track.mp3
└── cassini/                     # Internal OpenFW state — DO NOT place audio files here
    ├── README.html
    ├── settings.bin             # Saved UI, mic gain, sound mode, brightness & skip settings
    ├── last_loc.bin             # Saved playback cursors across Recordings, Books & Music
    └── crash.log                # Created only if a watchdog/fault recovery occurred
```

*(Note: Once you use Bluetooth pairing or encrypted `+XREC` phone sync, `open_fw` also maintains `bt_bonds.bin` and `cassini.key` in the card root — keep those if you want to preserve phone/headphone pairings.)*

### Practical Rules & Loading Media

1. **Auto-hiding `Books` and `Music` tiles:** On a freshly provisioned card, **Home** shows `Recordings` and `Settings` while hiding `Books` and `Music` until you place at least one playable audio file (`.m4b`, `.m4a`, `.mp3`, or `.wav`) inside `/audiobooks/` or `/music/`. (`README.html` files are ignored.)
2. **1-level vs. 2-level folders in `Books` and `Music`:**
   - Two levels (`/audiobooks/<Author>/<Book>/...` or `/music/<Artist>/<Album>/...`) group cleanly by Author or Artist.
   - One level (`/audiobooks/<Book>/...` or `/music/<Album>/...`) works too and groups automatically under **Other**.
3. **Filename & path lengths:** Keep individual filenames `<= 63` UTF-8 bytes and full paths `<= 159` bytes.
4. **Importing audiobooks, albums, or meetings automatically:** [`tools/media_to_device.py`](../tools/media_to_device.py) handles transcoding, chapter splitting, zero-padded numbering, safe path lengths, and optional `.lrc`/`.srt`/`.vtt` → `.cwx` timed captions:
   ```bash
   # Copy/convert an M4B audiobook (preserving embedded chapters) onto the mounted card:
   python3 tools/media_to_device.py ./MyBook.m4b --mode books --m4b \
     --author "Author Name" --book "Book Title" --mount /media/$USER/OPENFW

   # Import a music album folder as MP3 or AAC-LC M4A:
   python3 tools/media_to_device.py ./AlbumFolder --mode music --mp3 \
     --author "Artist Name" --book "Album Name" --mount /media/$USER/OPENFW
   ```
5. **Copying recordings off the recorder:**
   ```bash
   python3 tools/usb_sync.py --dest ~/Recordings/HW_76
   ```
6. **Always eject cleanly before unplugging USB:** Unmount/eject the drive on your computer first (or hold **Back** on the recorder's USB Disk screen) so exFAT metadata is flushed cleanly.

---

## Step 5 — Restoring Factory Stock Firmware (Optional)

If you ever want to return the recorder to its original factory firmware using the `dumps/firmware_2M.bin` backup you made in Step 2:

```bash
# 1. Verify your backup image and preview the flash range without touching hardware:
python3 tools/dev_cycle.py restore-stock --dry-run

# 2. Restore stock firmware (automatically transitions OpenFW 1209:0001 -> DFU 301a:2800):
python3 tools/dev_cycle.py restore-stock
```

`restore-stock` validates the `HLKJ` header and all stock partition CRCs, refuses images that contain `open_fw`, flashes `0x00D000..end` **header-last** while preserving `HLKJ` and your device's live `PSMP` NVRAM, and reboots back into the stock firmware.

---

## Troubleshooting

| Symptom | Fix |
| :--- | :--- |
| `USB permission denied` | Install `50-smartlink-sl6801.rules` from [Step 1](#step-1--install-linux-prerequisites--usb-permissions), run `sudo udevadm control --reload-rules && sudo udevadm trigger`, and unplug/replug the USB cable. |
| `dev_cycle.py status` shows `STOCK` (`301a:2801`) instead of `DFU` (`301a:2800`) | Unplug USB first, then either choose **Settings → Update Options → `PC Upgrade`** on the stock screen, or power off and hold **`Prev`** (or **`Next`**) while plugging in USB. |
| Recorder is sitting in `DFU` (`301a:2800`) and you want to exit without flashing | If `open_fw` is already installed, run `python3 tools/dev_cycle.py boot`. On stock firmware, unplug USB and hold the **Power** button for **8 seconds** to trigger a clean PMU reset. |
| USB cable was unplugged mid-flash / screen stays blank | Because flashing is **header-last**, an interrupted flash automatically boots back into `301a:2800` BootROM DFU when plugged into USB. Run `python3 tools/dev_cycle.py status` to confirm `DFU`, then re-run `python3 tools/dev_cycle.py flash`. |
| Recorder appears frozen | Hold the top **Power** button for **8 seconds** to force a hardware PMU reset. |
