# Zirmeto OpenFW — Standalone Open-Source SL6801 Firmware

Bare-metal C99 + **LVGL v9.2.2** firmware for the **Smartlink SL6801** dual-core Cortex-M4F voice recorder (`HW_76` / `HW-A1`).

Bluetooth advertises `Zirmeto_XX` and USB identifies the recorder as `Zirmeto OpenFW`.
The host sync tool also finds older `Cassini_XX` devices. Use a companion app that recognises the new name for pairing.
Keep `/cassini/` and `/cassini.key` on existing cards. The firmware continues to read the same settings, bookmarks, logs and pairing keys.

## Directory Structure

```text
open_fw/
├── Makefile                  # ARM build, LVGL auto-fetch, host/ASan tests, update.up, QEMU
├── sl6801_firm.ld            # Hybrid <= 4 KiB .ram_boot + Quad XIP (.text) + SRAM fast-path (.data)
├── zirmeto.eez-project       # Native EEZ Studio LVGL v9.2.2 visual UI project (17 screens @ 160x80)
├── include/                  # Public headers, board_config.h, lv_conf.h, SL6801 MMIO/ROM headers
├── src/
│   ├── startup.c             # .ram_boot trampoline (FPU, 96 MHz PLL0, Quad 48 MHz XIP), crash handler
│   ├── main.c                # Top-level app state machine, power/screen management, settings & sync loops
│   ├── cpu1_ui.c             # Dedicated CPU1 UI worker + IPC Mailbox WFE sleep
│   ├── lcd_st7735s.c         # ST7735S 8080 parallel LCD & PWM3 backlight driver
│   ├── ui_spectrogram.c      # Live 20 Hz 128-pt FFT Mel spectrogram renderer
│   ├── ui/                   # LVGL port, theme, generated 4-bit AA fonts, data binders & EEZ screens
│   ├── audio_dma.c           # Dual-mic AMIC1+AMIC2 DMAC CH1 ring capture
│   ├── audio_dac.c           # Stereo DAC0/DAC1 DMAC CH0 playback, PB30 speaker PA & 32-step log volume
│   ├── audio_dsp.c           # Clean-room Voice Clarity / ASR Raw / Bypass DSP + VOR gate
│   ├── recorder.c            # Checkpointed WAV recording state machine (+ Auto-PGA clip protection)
│   ├── browse_*.c            # CPU0 library scans, in-memory lists and navigation (see below)
│   ├── media_probe.c         # CPU0 browser: read duration/channels and check whether an entry can play
│   ├── player.c              # WAV (PCM/IMA-ADPCM), MP3, & M4A/M4B (AAC-LC + chapters) player with WSOLA speed dial & CWX captions
│   ├── audio_out.c           # BT=1 output dispatch (DAC / BT A2DP headset / Both)
│   ├── wav.c / mp3.c / m4a.c / cwx.c # WAV, FPU MP3, streaming MP4/AAC-LC decoder/demuxer & CWX1 timed-word engine
│   ├── sdio.c / exfat.c      # 1-bit SDIO driver (CMD18/CMD25) & crash-safe exFAT filesystem
│   ├── apmem.c / persist.c   # Per-folder playback auto-resume (.autoplay.state) & /cassini/settings.bin
│   ├── usb_musb.c / usb_scsi.c # Mentor MUSB Full-Speed USB MSC (EP2 2 KiB FIFO) + vendor 0xE0 SCSI
│   ├── bt_rf.c / xrec_proto.c # Classic BT RF calibration + +XREC v5 protocol
│   ├── rtos/                 # FreeRTOS V11.1.0 glue & boot self-test (RTOS=1 / BT=1)
│   ├── keys.c / pmu.c / rtc.c / uart.c / wdt_timer.c # Platform peripherals & SRAM log ring
│   ├── crypto.c              # SHA-256, HMAC-SHA256, CRC-16/CCITT-FALSE, constant-time compare
│   └── exp_runner.c          # SRAM experiment execution bridge (0x00850000 arena, DEV_EXP=1)
├── bt_port/                  # BT=1 Bluedroid host port (phone XREC, A2DP/AVRCP headphones, RW-BT glue)
├── tests/                    # Native host MMIO/UI/DSP/FS suites + tests/bt_host/ Bluedroid harness
├── exp/                      # Standalone Thumb-2 SRAM hardware probes (built via tools/run_exp.py)
├── tools/                    # FIRM packer, LVGL font & EEZ generators, QEMU runner & patch
└── third_party/lvgl/         # Auto-fetched pinned LVGL v9.2.2 (gitignored)
```

### Following a file from storage to screen

| Question | Start here |
| --- | --- |
| Which tracks can I browse? | CPU0 owns the mounted volume. The [scan API](include/openfw_browse_scan.h) builds separate author and book lists for Books and a grouped Music root (`browse_library.c`), lists one folder or shuffle window (`browse_folder.c`), and merges Recordings (`browse_recordings.c`). `browse_lookup.c` recovers the directory for an old bookmark or indexed album. |
| Where does a row go on screen? | The [list API](include/openfw_browse_list.h) works on rows without file I/O. `browse_nav.c` remembers each tile’s selection and scroll in RAM; `cpu1_ui.c` passes the model to the renderer. CPU1 never opens the file. |
| Can the selected file actually play? | `media_probe.c` checks individual files; `player.c` decodes and feeds the output. A displayed duration does not establish that playback started. |
| When is my place saved? | [`playback_checkpoint.c`](src/playback_checkpoint.c) decides when a **verified** live position is due. `main.c` also handles track/mode exits, recording deferral and power-off. `apmem.c` owns the chapter slots; `persist.c` owns the Home bookmark. |

For shared app code, add the source to `CORE_SRCS` in `Makefile`. The ARM build, WebAssembly emulator and native app simulator use this list; the simulators replace ARM startup with their platform glue.

## Build & Test Commands

`BT=1` (the default since plan step 9) links the Bluedroid host stack (`bt_port/`, `third_party/bluedroid/`) and
picolibc, built once by `tools/build_picolibc.sh` (needs `meson` + `ninja`); it forces `RTOS=1`. `BT=0` is the
supported image without Bluetooth (no picolibc). The WebAssembly build always uses the no-BT configuration. Keep `LOGS=1` (default) on developer hardware; `LOGS=0` is for final production units only. Run these commands from the repository root; see the [quick start](../README.md#quick-start) for packages.

```bash
# First checkout: fetch LVGL before Make enumerates its source files
make -C open_fw fetch-lvgl

# Build ARM Cortex-M4F FIRM binary (/tmp/sl6801_openfw/open_fw_firm.bin), Bluetooth included
make -C open_fw all

# Production zero-logging image (strips UART0 TX, 4 KiB SRAM log ring, SD bt.log/crash.log/HSPROBE.LOG, USB/XREC log reads)
make -C open_fw LOGS=0 BUILD_DIR=/tmp/sl6801_openfw_prod all

# The same without Bluetooth
make -C open_fw BT=0 all

# Bluetooth host tests (bt/host_tests.mk): port shims, controller shim, XREC session, headphones DSP, Bluedroid harness
make -C open_fw test-bt-port test-bt-ctrl test-bt-xrec test-bt-hp test-bt-host

# Boot checks + RTOS self-test in QEMU: without BT (RTOS=1) and with BT
make -C open_fw test-qemu-rtos test-qemu-bt

# Run all native host unit, MMIO driver, UI render, DSP, and fsck.exfat tests
make -C open_fw test-host

# Boot the native application on synthetic exFAT cards: multi-author Books and Music shuffle
make -C open_fw test-browser

# Exercise bookmark timing, failed starts, REC handoff, and USB remount
make -C open_fw test-resume

# Run the same host unit/MMIO suite under ASan + UBSan
make -C open_fw test-host-san

# Pack full 2 MiB flash image + 0:\update.up (requires local ../dumps/firmware_2M.bin)
make -C open_fw all update-up

# Boot and verify in SL6801 QEMU emulator (see ../docs/EMULATOR_GUIDE.md)
make -C open_fw test-qemu

# Build the interactive browser WebAssembly emulator (../web_emu/openfw.wasm)
make -C open_fw wasm
python3 web_emu/serve.py --open

# Build with SRAM experiment runner enabled for hardware probing (see ../docs/DEVELOPMENT_WORKFLOW.md)
make -C open_fw DEV_EXP=1 all update-up
```

### Diagnosing headset gaps in `cassini/bt.log`

With `LOGS=1`, the player samples `HH` every ten seconds during playback. Quiet samples
are omitted between five-minute heartbeats unless `PROFILE_PLAY=1` is set. Match `t`
(uptime seconds) with the nearest BT LOG header. A headset resume starts a fresh
measurement interval.

- `pad` counts packets with no source audio. `pad_pcm` counts missing output frames,
  including short gaps within partially filled packets. At 48 kHz, divide `pad_pcm`
  by 48 for milliseconds of padding. Check steady playback because starting, pausing
  and changing tracks can also produce silence.
- `nocp` is the stream pacer's longest observed completion gap in milliseconds for the
  session. The same value on successive lines can refer to a single earlier stall.
- `acl` is the longest time in milliseconds from handing a packet to the ROM controller
  to processing its completion **in this interval**. `full` sums milliseconds with all
  controller transmit credits occupied, charged when credits return. An interval crossing
  a sample boundary is counted at release. The first sample can include link setup.
- `bp` gives the current SBC bitpool. `adapt=1` means the player observed congestion
  control during the sample, even if the bitpool has since recovered.
  `q` shows queued source frames in the PCM ring
  and the total estimated backlog. Both are snapshots at the end of the interval.
- When `cl` rises and the ring still has audio, high `acl` and `full` point toward the
  controller or radio link. Low values suggest checking host queue progress and task
  scheduling. Controller timing alone cannot identify interference. `dry` counts wired
  underruns and `rs` counts source frames skipped to resynchronize the wired output.
  On an underrun, `poll_us` gives the time between the last two pump observations
  at the most recent empty edge. It does not measure silence duration. `cl` counts
  excess pacing credit rounded up to packets on each tick. A high count can occur
  without any PCM loss.
- During independent WAV playback, `wread` counts source frames supplied to the
  jack outside the Bluetooth ring in this interval, including decoded audio reused
  from the player. `lead_ms` estimates how far the jack leads the headset at the
  time of sampling. It uses whole DMA slots and a reported or assumed headset
  delay. A pause can clear the lead before the log line. At a dry edge, `trail`
  gives available tap frames and a zero target for independent playback, or
  virtual trail and target delay for a coupled DAC.

### Choosing a headset

Open **Bluetooth → Headphones**, turn headphones on and choose **Paired**.
Use PREV or NEXT to highlight a headset, then OK to connect. A check mark identifies
the active headset. The address suffix distinguishes headsets with the same name.
Older pairings may show the full address until the recorder learns their names.
The recorder supports four saved headset bonds and plays to one Bluetooth headset
at a time. Switching disconnects the active headset first. The last successful
connection becomes the automatic choice. Use **Search** to pair another headset
and **Settings → Audio output** to select Headphones or Both.

### Live button readings

On diagnostic builds, **Settings → Debug** shows the key on PD0, its raw 12-bit
ADC count and voltage as a percentage of the ADC reference, updated every 50 ms.
The board's reference voltage has not been calibrated. VBAT is the separate battery
reading in millivolts. Hold BACK to inspect that button and release it to return
to Settings. The REC switch continues to start recording.

### Sharing a WAV with wired and Bluetooth listeners

At normal speed, a plugged jack and headset start together as closely as the
available buffering allows. For PCM and IMA-ADPCM WAV, the jack can read ahead
from the file while Bluetooth is blocked. If the headset runs out of buffered
sound, it can pause and then continue behind the jack. The player keeps each
listener's place. Pause and resume join them at the earlier estimated position,
so the listener ahead may hear some words again. Automatic track changes wait
for both outputs to finish. A lost connection leaves the jack playing.

This applies in Headphones and Both. The speaker, speed dial, MP3 and AAC
retain their shared timing. See the [field measurements and regression tests](../docs/measurements/2026-12-18-wired-a2dp.md).

### Pause and resume with a headset

Use the same Pause and Play buttons on the recorder or headset. During
healthy playback a short pause keeps the stream open. After 20 seconds
of idle time, the existing power-saving suspend still applies.

If playback has been struggling, Pause asks the headset to suspend the
audio stream immediately. Play starts it with fresh buffering, pacing
and SBC encoder state. This can take longer. The recorder keeps the
Bluetooth connection, pairing and remote controls. A quick Play can
queue audio while the headset is still answering Pause.

The player watches for a wired underrun, missing encoder input during
playback, clipped pacing credit or a blocked writer at least 125 ms
behind. It remembers those signs for 20 seconds. A jack lead exceeding
the estimated headset latency by over 100 ms also triggers recovery.
Lower bitrate alone leaves a healthy pause fast. A headset that has
lost reception can still go silent again after a restart.

### Headset congestion control

During joint-stereo SBC playback with 128 samples per frame, the transmitter adds
the stack queue and outstanding media packets. Three consecutive ticks with at
least 120 ms of uncompleted audio trigger a smaller payload. The cap is 18 for
sources up to 16 kHz and 24 for higher rates, within the negotiated bitpool
range. For mono speech up to 16 kHz, the cap falls to 14 if congestion
persists and either the backlog reaches 180 ms or the transmit queue has at
most one free slot. At 240 ms or a full queue the cap falls to 9, trading
fidelity for a smaller payload. Recovery from that tier spends four seconds
of audio at 9, four at 14 and eight at 18 before returning to normal.
Continued congestion renews the applicable cap. Packet cadence, RTP clock
and frames per packet stay fixed.

An ordinary pause clears catch-up credit and can keep the bitrate reduction
through idle suspension. Queued silence can reveal congestion during that
pause, but only real unmuted audio counts toward recovery. A confirmed
recovery pause clears the reduction so Play can try normal quality again.
An unmuted seek, output drop, link loss or codec reconfiguration also clears
it. Explicit bench bitpools disable adaptation.

If the queue fills and the 320 ms catch-up budget runs out, the transmitter lets
the stack queue drain until at most one packet remains downstream before pulling
more PCM. With the jack running independently, the headset then resumes at
normal cadence. Other routes keep their bounded catch-up burst.

`make -C open_fw test-bt-hp` exercises both recovery paths. The byte-limited test
measures the largest delay in packet delivery relative to the RTP clock. That is
the initial playout reserve needed in the model. The actual headset buffer is
unknown. The model includes 17 bytes of L2CAP, RTP and SBC headers per packet
and uses a fixed service rate. It does not simulate baseband retransmissions.

### Field check for compressed playback starvation

Build with `make -C open_fw BT=1 LOGS=1 PROFILE_PLAY=1 all update-up`, then use the normal
`tools/dev_cycle.py flash` (without `--build`). Play the problem MP3 or M4A/M4B at 1× for
30 seconds without seeking or pausing. With Skip set to Track, hold
RIGHT for about one second, release at 4×, and listen through the return to 1×.
Track mode steps the dial every half second after the initial hold. In Jump mode,
release at 2×, step to 4× and use OK to return to 1×. Exit playback, enter USB Disk mode,
and read `cassini/bt.log`. Compare the `HH` and `PH` windows by uptime `t`.

`PROFILE_PLAY=1` writes `PH` summaries to the existing SRAM log at ten-second intervals.
An audible speed change, pause or exit also closes a window of at least 500 ms.
`speed` gives the signed dial setting. Speeds of 8× and above seek silently by design.
`pcm` counts frames accepted at the file sample rate in `ms` elapsed milliseconds.
At 2× or 4× this should still be close to rate × ms / 1000, since the speed dial
advances the source position further for each output frame. `blk` counts codec
calls, including AAC pre-roll. `dec_ms`, `io_ms` and `out_ms` measure wall time in
the codec, aligned player reads and PCM submission. These times include preemption.
`max_us` gives the worst codec call, file read, submission and interval between
successful submissions, in that order. `full` counts writes that accepted no frames.
A full queue can produce these without losing audio. Check `HH pad_pcm` for silence
and measure steady playback separately from startup, track changes and seeks.

For a track change, tap RIGHT or LEFT and let the next song play normally.
Subtract `PH skip_ms` from the following `PH first_pcm_ms` using unsigned 32-bit
arithmetic. Both are uptime in milliseconds. This measures the time from the
skip event (key release on the recorder) to the first samples accepted by the
output. The time holding the key, Bluetooth transmission and buffering inside
the headphones add to the delay the listener hears.

Forward 2× and 4× stereo AAC at 32 kHz and up uses groups of four consecutive AAC
access units. When the headset holds less than 100 ms of audio or the DAC runs
dry, the next group can span seven units to reduce pre-roll work. The player
matches and crossfades the stereo samples at each join. It can end a group at
the next access unit after a key press. Reverse and lower-rate audio retain the
smaller WSOLA grains. The host test `test-bt-hp` exercises the dial on synthetic
44.1 kHz AAC with a running Bluetooth consumer and a simulated decode cost.

## Memory Layout (`sl6801_firm.ld`)

The [linker script](sl6801_firm.ld) defines the region limits. Actual section sizes vary with build flags and codecs; inspect `open_fw.elf` using the [memory budget checks](../docs/DEVELOPMENT_WORKFLOW.md#memory-budget-checks).

| Region | Address | Purpose |
| --- | --- | --- |
| `.ram_boot` | `0x00804C00` | Stage-1 loads at most 4 KiB of bootstrap code and vectors. |
| Lower SRAM | `0x00805C00..0x0081A37F` | Hot BT/SBC and UI code, diagnostic statics when enabled, then the lower RTOS heap. |
| `.text` / `.rodata` | `0x00C0F430` | Quad SPI NOR XIP; hot routines and selected tables are copied into SRAM. |
| Main SRAM | `0x0081A380..0x0084FFFF` | `.data`, `.bss` and `.noinit`, including hot LVGL/LCD code, frame buffer, audio rings and static LVGL pool. |
| Experiment / decoder region | `0x00850000..0x00857FFF` | Uploaded probes with `DEV_EXP=1`. Normal BT images keep the headset filters and MP3 probe tables here and load the active AAC or MP3 decoder alongside them. |
| Experiment output | `0x00858000..0x0085BFFF` | 16 KiB capture buffer. |
| `.bss_hi` | `0x0085C000..0x00866FFF` | Upper static buffers below the main stack. |
| Upper RTOS region | `0x0086B000..0x0087FFFF` | RTOS and Bluetooth statics, then the upper FreeRTOS heap. |

CPU0 copies the decoder from flash on the first frame and on changes between AAC
and MP3. The two decoders share a run address. Keep their entry points, metadata
probes and anything used by the Bluetooth task outside both overlays. The
`T1-F06-01` test checks the SRAM layout and compares each flash copy in
`xip.bin` with its ELF section.

## microSD Disk Layout (exFAT)

The recorder uses a single exFAT partition on the microSD card with the following directory and file conventions:

```text
/
├── record/                     # On-device voice recordings saved by recorder.c (browsed in Home -> Recordings)
│   ├── REC_0001.wav            # 16 kHz mono/stereo PCM WAV (newest-first in Files root)
│   └── REC_0001.cwx            # Optional synced word-timed transcript sidecar (CWX1)
├── record-ns/                  # Second recordings directory, merged into the same flat Files list
├── audiobooks/                 # Dedicated audiobook library (browsed in auto-showing Home -> Books tile)
│   └── <Author>/<Book_Name>/   # One-level book folders are also supported (grouped under Other)
│       ├── .autoplay.state     # Firmware-written chapter memory; books need no .autoplay marker
│       ├── 01_Cap1.wav         # Chapters listed in natural filename order
│       └── 01_Cap1.cwx         # Optional synced transcript with the same stem
├── book-art/                   # Optional cover.rgb files mirroring audiobooks/ book directories
├── music/                      # Albums and loose tracks (Home -> Music)
├── art/                        # Optional cover.rgb files mirroring music/ album directories
├── cassini/                    # Firmware state & metadata
│   ├── settings.bin            # Persisted UI/audio settings
│   └── last_loc.bin            # Home bookmark and per-library cursors
├── cassini.key                 # +XREC v5 paired host key ("CSK5" + 32 B)
├── bt_bonds.bin                # BT=1: phone-mode Bluedroid bonds (bt_port/bt_xrec_fw.c)
├── bt_phone_cfg.bin            # BT=1: phone-mode auto-sync & auto-off preferences
├── bt_hp_bonds.bin             # BT=1: headphones-mode bonds (headsets)
├── bt_hp_cfg.bin               # BT=1: headphones settings (output mode, volume, last headset)
└── update.up                   # Optional SD OTA firmware update package (Stage-1 HLKJ)
```

Other files and folders at disk root `/` (including stock/OS folders such as `DBROOT`, `LOST.DIR`, `System Volume Information`, and `$RECYCLE.BIN`) are ignored by the UI browser.

A `bt_keys.bin` left by the legacy Bluetooth host (removed in plan step 9) is ignored: bonds are not migrated
(docs/BLUETOOTH_BLUEDROID_PLAN.md D8), so phones and headsets pair again once.

### Automatic phone sync

The recorder and the Android app have separate Auto sync settings. To sync during a recording, pair the phone,
enable **Auto sync** and **Sync while the recorder records** in the app, then open **Settings → Auto sync**
on the recorder. Use **+** or **−** to select **On** and press **BACK** to save. Enabling this setting also
requests a sync for recordings already waiting on the recorder.

With the recorder setting off, use **Bluetooth → Phone (sync)** and **Sync now** in the app. A paired recorder
shows **Auto sync Off** when waiting on the Phone screen. The Bluetooth tile on Home also shows it beside
the unsynced count when both labels fit. Pairing again leaves the recorder setting unchanged.

### File Browser Rules
- **Dedicated Home libraries (`Recordings`, `Books` & `Music`):** Disk root `/` is ignored. The **Recordings** Home tile opens **Files**, merging `/record/` and `/record-ns/` (`.wav`, `.mp3`, `.m4a`, `.m4b`, deduplicating matching `<stem>.wav` + `<stem>.mp3` companion pairs in favor of `.wav`, sorted newest-first; `.m4a`/`.m4b` tracks are never collapsed as companions of `.wav`/`.mp3`, and folder scans skip `.mp3` files with a `.wav` sibling before bounded top-N admission so `.mp3` sort order cannot evict unrelated tracks). The **Books** (`/audiobooks/`) and **Music** (`/music/`) Home tiles appear automatically whenever at least one listable WAV, MP3, M4A or M4B exists in that library; **Last** resumes whichever recording, audiobook chapter, or music track/shuffle was played most recently, seamlessly migrating saved resume offsets and timestamps when a lossless `<stem>.wav` recording is replaced by a compressed `<stem>.mp3`.
- **Transitive empty- & system-folder filtering:** Any directory tree with zero listable audio files (for example folders holding only `.db`/`.txt` files or empty nested subdirectories such as stock `/DBROOT/ebook/`), as well as `DBROOT`, `LOST.DIR`, `System Volume Information`, `$RECYCLE.BIN`, and dotfiles/folders starting with `.`, is excluded from both **Recordings** and **Books**.
- **Inside a folder (`OK` to enter, `BACK` to step up):** Within a book or album, the list shows its direct audio tracks in natural filename order (`2` before `10`). BACK returns to the books of the selected author or to the Music library. With the *Skip: Track* setting, prev/next in the player navigates only within audio files and skips folder rows.
- **Display titles:** Generic recorder names (`REC_*` or `YYYY*` timestamps) render as friendly dates (`Today 14:32`); custom names (folders and audiobook chapters) strip `.wav` and replace `_` with spaces (e.g., `Jekyll_Hyde` → `Jekyll Hyde`, `JH_01a_Cap1.wav` → `JH 01a Cap1`).
- **Transcripts (`.cwx`):** Any `<stem>.cwx` sitting in the same directory as a matching audio track is automatically matched and displayed as live karaoke captions during playback.
- **Hidden files:** Names starting with `.` (the `.autoplay` marker, the `.autoplay.state` memory file, macOS `._*` AppleDouble twins) are never listed as tracks, counted as chapters, or returned by `+XREC:LS`; dot-directories are never listed as folders or counted as subfolders either.

### Browsing Books

Choose **Books** on Home to see authors and series with their book counts. OK opens
the selected author, then a book, then a chapter. BACK returns one level at a time
and restores the selection and scroll position. PREV and NEXT stay within the current
list. VOL+ and VOL− step between authors or jump five books or chapters at a time.

**Other** contains book folders without an author and individual audio files at the
root of `/audiobooks/`. It is a virtual group. The browser reuses its 160 rows at
each level, so each author can have up to 160 visible books. A bookmark opens
the corresponding author and book when you enter each level.

### Optional book covers

Create `/book-art/` to browse Books one cover at a time. Mirror the folder names under
`/audiobooks/`. For example, `/audiobooks/Stevenson/Jekyll Hyde/01.mp3` uses
`/book-art/Stevenson/Jekyll Hyde/cover.rgb`. A book without an author folder uses
`/book-art/Dracula/cover.rgb`, even when it appears under **Other** in the list.

Use the same [80 × 80 RGB565 format as album covers](#optional-album-covers).
For portrait artwork, resize to 80 pixels high and pad both sides to make a square.
The recorder displays the result at 40 × 40 pixels.

An author shows the first usable cover in its mirrored artwork directory in card order.
**Other** uses the book icon. Inside an author the browser shows the title and chapter count,
progress or completion status. A book icon appears while loading or if artwork is missing
or unreadable. OK opens the chapter list. Without `/book-art/` both levels use three-row lists.
Music and Books each use their own artwork folder.

### Optional album covers

For `/music/Artist/2026 - Album/01 - Track.m4a`, put the cover at
`/art/Artist/2026 - Album/cover.rgb`. One-level albums use `/art/Album/cover.rgb`.
Keep the original folder names, including any year. The file is exactly 12,800 bytes,
80 × 80 pixels of little-endian RGB565 in row order from the top left, without a header.
No index or per-track images are required.

With `/art` present, PREV and NEXT browse one album at a time. The music note stays
visible while the cover loads or if the file is missing or unreadable. OK opens
the three-row track list. Playback uses the full width for text and timed lyrics.
Without `/art`, Music keeps its grouped list. Shuffle and loose tracks always use the list.

### Playback and resume

- **Books** remember each chapter’s position and the folder’s last focused file, without a marker. Within a book, reaching the end advances to the next chapter; the last chapter stops. A completed chapter (or one left within the last `min(10 s, duration / 10)`) is marked done and restarts at zero.
- **Recordings** keep the Home bookmark even without per-file memory. A `.autoplay` file enables per-file memory and same-folder advance.
- **Music** remembers each track’s position. At normal speed, tap NEXT to skip a track or PREV to go back (after 3 seconds, PREV restarts the current track). Holding either button still follows the Skip setting. Playback advances through the album or loose tracks in order and stops after the last track. Shuffle remembers both the current track’s playhead and the order of the deck.
- **What is durable:** Last changes only after audio starts, so opening a corrupt file does not discard the previous bookmark. Changed positions are saved on pause, periodically during playback (60 s normally, 15 s below 3.5 V), on track/mode changes and clean shutdown (applying the same tail-window completion snap as normal player exit). Paused skips are coalesced for 5 s; scrubbing waits for a verified playhead. `playback_checkpoint_t.saved_pos` uses `UINT32_MAX` (`APMEM_POS_DONE`) at EOF and when opening a completed chapter so pausing replay at `0:00` or `duration_sec` never aliases `saved_pos`. A failed live save is retried after 5 s, subject to the write-failure limit, and a failed immediate slot write never marks a chapter `UI_MARK_DONE` in RAM. The REC slide defers the chapter slot and its done-count update until recording closes.
- **Where to look on the card:** `/cassini/last_loc.bin` holds the library cursors (including clearing inactive `OPENFW_LIB_FILES` cursors when that recording is deleted while another library is active). A book, album, loose Music folder or marker-enabled folder uses one hidden 16 KiB `.autoplay.state` file keyed by filename and 32-bit `size_tag`. When `.autoplay.state` exists (`apmem_has_state()`), a missing/mismatched slot (`apmem_load_pos() == -1`, e.g. after replacing a chapter file on SD) resets `resume_sec` to `0` rather than falling back to a stale `last_loc.bin` offset; `last_loc.bin` only acts as a fallback when `.autoplay.state` is absent or encounters an I/O error (`-2`). See the [record layout](include/openfw_apmem.h) and the [resume tests](tests/test_playback_checkpoint.c).

### Playback, Probe & Codec Invariants

| Area | Invariant | Verified by |
| --- | --- | --- |
| Browser probe vs. player (`media_probe.c`, `player.c`) | `media_read_metadata()` reports header-described duration even if payload bytes are truncated, whereas `media_entry_is_playable()` mirrors `openfw_play_file_ui()` content-first dispatch (`WAV -> M4A -> MP3`, even-padded odd `fmt ` chunks past 512 B, RIFF-wrapped MP3 `wFormatTag = 0x0055` fallthrough, 0-block malformed stereo IMA-ADPCM rejection, and multi-block torn stereo IMA-ADPCM treated as runtime `read_error` rather than false `EOF`). | `test_media_probe.c`, `test_player.c` (R4-2) |
| Route `BOTH` lockstep slack (`audio_out.c`) | In lockstep at up to 24 kHz, `pump_dac()` can prefill a third 512-frame slot from delayed PCM to cover short player stalls. Higher rates retain the two-slot refill policy. `aout_has_read_slack()` caps `dac_need` to `7 * AOUT_TAP_FRAMES / 4` (`896` frames) so 32–48 kHz lockstep playback can still run incremental MP3 catch-up indexing and periodic bookmarks. | `test_audio_out.c` (`test_lockstep_drift_and_dry` R3) |
| Dead-route chapter skips (`player.c`) | Disconnected-headset / unplugged-jack guards and `TRACK_PREV` / `TRACK_NEXT` share `player_resolve_track_skip()`, refusing in-file M4A/M4B chapter jumps while paused on a dead route instead of unpausing silently. | `test_player_bt.c` (`m4b_disc_chap_hook`) |
| MP3 coarse epochs & `duration_known` (`player.c`, `mp3.c`) | Backward seeks (`-10 s`, reverse WSOLA) below `epoch_origin_fidx` extend the epoch backward via verified physical frame chains (`player_mp3_extend_epoch_back()`) instead of looping on flat Xing TOC buckets; returning to `cur_epoch == 0` clears `approx_seek_used` and upgrades `duration_known` once physical EOF confirms declared frames. | `test_player.c` (`test_mp3_playback_and_features`) |
| M4A/M4B workspace, HE-AAC & chapters (`openfw_m4a.h`, `m4a.c`) | In-place 2048-float IMDCT runs over an explicit enclosing `fb_work[2048]` union (no cross-member subobject indexing under UBSan); explicit/implicit HE-AAC `iTunSMPB` tags in SBR output samples are scaled to core AAC-LC rates; `tref -> chap` inspects up to 4 track IDs so `[vide_id, text_id]` binds `text_id`. | `test_core.c` (`test_m4a_probe_decode_and_browse`), `test-host-san` |
| CWX transcript pager (`cwx.c`) | Seeking into `> 12 s` silences anchors on the upcoming line without 33 Hz thrashing (`anchor_prev_end_ms`), while backward jumps (`pos_ms < last_pos_ms`) into `< 11 s` post-speech silence or into `lines[0]` (`first_word_idx > 0`) re-anchor once to restore spoken/top-context rows. | `test_core.c` (`test_cwx_engine`) |

For deeper technical details, see **[../docs/LVGL_ARCHITECTURE.md](../docs/LVGL_ARCHITECTURE.md)**, **[../docs/SL6801_HW76_HARDWARE.md](../docs/SL6801_HW76_HARDWARE.md)**, and **[../docs/DEVELOPMENT_WORKFLOW.md](../docs/DEVELOPMENT_WORKFLOW.md)**.
