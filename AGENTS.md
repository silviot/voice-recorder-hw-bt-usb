# `open_fw` Engineering Rules & Invariants

## Silicon, Flash & Boot Safety
- **Header-last flashing:** Any host flasher or updater touching `0x00D000` (partition table/boot header) MUST erase/invalidate `0x00D000` first, program `0x00E000..end` next, and write `0x00D000` **last** so interrupted flashes fall back to `301a:2800` BootROM even when `PD0` is on the SARADC button ladder.
- **Strict USB PID guard:** Never send BootROM commands to `301a:2801` (MSC card-reader mode); only talk BootROM protocol to `301a:2800`.
- **Always flash `LOGS=1` on the developer device:** Keep `LOGS=1` (the default) whenever building or flashing the connected development device so full diagnostics remain available; reserve `LOGS=0` strictly for final production builds.
- **Keep CPU1 hot loops in SRAM:** The SL6801 has no XIP flash cache. Place CPU1 main loops, fault handlers, hot LVGL/LCD draw paths, and BT controller/SBC hot loops in SRAM (`.fast_ramtext`, `.ramtext`, `.bt_fast.text`) to prevent CPU1/CPU0 XIP fetch deadlocks.

## Concurrency, Interrupts & LVGL
- **No long `PRIMASK` locks:** Never use `OPENFW_IRQ_SAVE` / `__disable_irq()` around exFAT, recorder, or UI work. Use FreeRTOS `BASEPRI` (`taskENTER_CRITICAL`, threshold `0x80`) for shared state, and keep audio ADC/DAC DMAC IRQs (61/60) at priority `0x00` so they preempt BT (`0x80`) and are never masked.
- **Zero SD/file I/O on the LVGL/UI path:** Keep `LV_USE_FS_* = 0`. Never read exFAT/SD files or reopen assets inside LVGL render callbacks or CPU1 UI code; CPU0 owns all storage I/O and publishes lock-free `ui_model_t` snapshots.
- **Static LVGL memory only:** Keep LVGL heap and draw buffers statically sized in SRAM (`LV_MEM_POOL_EXPAND_SIZE = 0`) with compiled-in fonts.

## Storage, USB MSC & Recording Integrity
- **MSC/exFAT boundary:** Flush and unmount/remount exFAT cleanly around `run_usb_msc_mode()`, zero `cbw->signature` after handling a SCSI CBW, and verify local exFAT writes vs. USB MSC host reads with SHA-256 parity tests.
- **Battery & file-size guards:** Preserve the `< 3450 mV` low-battery recording cutoff (with 100 mV hysteresis), the 2 GiB WAV auto-split (`REC_MAX_PCM_BYTES`), and free-cluster remaining-time reporting.
- **Cleanroom licensing:** `open_fw` is MIT. Never vendor source from GPL/unlicensed reference repos (Rockbox, `smartlink_flash`, Betaflight, etc.); adopt only wire protocols, test invariants, and architectural patterns cleanly.

## Bluetooth, Timers & UX
- **Strict BT privacy:** Keep Classic BT SSP MITM-only (purge non-MITM bonds), auto-close discoverability after pairing/failure, and never re-open unauthenticated file access on disconnect.
- **Wrap-safe timers:** Use 64-bit `us_timer_now()` for microseconds and wrap-safe subtraction (`(int32_t)(millis() - deadline) >= 0`) for 32-bit `millis()`.
- **Auto-resume durability & authority:** Commit playback position (`apmem` + `last_loc.bin`) periodically, on pause, on every track/mode switch, and on clean power-off (with tail-window snapping). Keep `UINT32_MAX` (`APMEM_POS_DONE`) as the checkpoint `saved_pos` sentinel at EOF / `DONE` start so pausing replay at `0:00` or `dur_sec` never aliases `saved_pos`; treat an existing `.autoplay.state` (`apmem_has_state()`) as authoritative over stale `last_loc.bin` offsets on `size_tag` mismatch; and never set `UI_MARK_DONE` in RAM when an immediate SD slot write failed.

## Playback, Codecs & Browser Parity
- **Probe vs. player contract:** `media_read_metadata()` reports header-described duration even when payload bytes are missing, whereas `media_entry_is_playable()` must match `openfw_play_file_ui()` content-first playability (even-padded odd `fmt ` chunks in `> 512 B` WAVs, RIFF-wrapped MP3 fallthrough, and 0-block malformed stereo IMA-ADPCM rejection while keeping multi-block torn ADPCM tails as runtime `read_error` rather than false `EOF`).
- **Route `BOTH` lockstep & dead-route skips:** Cap `aout_has_read_slack()` DAC thresholds in `!early_on` lockstep to `7 * AOUT_TAP_FRAMES / 4` (`896` frames) so 32–48 kHz lockstep streams never deadlock background MP3 indexing or bookmarks, and share `player_resolve_track_skip()` between dead-route unpause guards and `TRACK_PREV` / `TRACK_NEXT` (including in-file M4A/M4B chapters).
- **Codec & scratch invariants:** Use explicit enclosing unions (`openfw_m4a_scratch_t.fb_work[2048]`) instead of indexing across adjacent struct fields in `g_openfw_mode_scratch`; extend MP3 coarse-seek epochs backward via verified physical frame chains (`player_mp3_extend_epoch_back()`) so flat Xing TOCs and VBR backward seeks never loop; scale SBR-domain HE-AAC `iTunSMPB` counts down to core AAC-LC rates; and check all `tref/chap` track IDs.
- **`.wav` / `.mp3`-only companions:** Only `<stem>.wav` and `<stem>.mp3` form `+XREC` recording companion pairs (`openfw_is_wav_mp3_pair()`). Never collapse `.m4a` / `.m4b` with `.wav` / `.mp3`, and skip `.mp3` entries that have a `.wav` sibling *before* bounded top-N folder admission.
