# Zirmeto OpenFW — `160×80` Display System & UI/UX Guide

This document describes the display hardware, typography, dark-mode palette, physical control model, and design guidelines for **`open_fw`**'s **`0.96"` (`160×80`)** LVGL v9.2.2 + EEZ Studio UI.

![Zirmeto OpenFW 160x80 UI Showcase](assets/openfw_ui_showcase.png)

The recording spectrogram uses the bundled Cassini mission audio captured in the browser emulator. The other panels use the native LVGL renderer. See the [capture recipe](EMULATOR_GUIDE.md#reproducing-the-readme-galleries).

---

## 1. Display Hardware & Rendering Capabilities

| Property | Specification |
| :--- | :--- |
| **Panel** | `0.96"` TFT (`ST7735S`), **`160 × 80` px** landscape (`MADCTL = 0xA8`, `X_OFF = 1`, `Y_OFF = 26`) |
| **Color depth** | **16-bit RGB565** (`65,536` colors) |
| **UI framework** | **LVGL v9.2.2** (`LV_STDLIB_BUILTIN`) authored visually in **EEZ Studio** ([`open_fw/zirmeto.eez-project`](../open_fw/zirmeto.eez-project)) |
| **Rendering core** | Dedicated **CPU1 (96 MHz)** with full-screen `25 KiB` RGB565 direct buffer, zero-wait-state SRAM draw loops, and `10.4 ms` full-frame parallel 8080 LCD blits |
| **Text rendering** | **4-bit (16-level) grayscale anti-aliased** Noto Sans fonts with tabular digits (`0..9`) and crisp Unicode UI symbols |
| **Backlight** | PWM channel 3 (`0–100%`), driven low when blanked |
| **Firmware code and constants** | With `LOGS=1`, the ARM `.text` section uses ~`573 KiB` (`BT=0`) / ~`990 KiB` (`BT=1`) out of **2 MiB Quad 48 MHz XIP NOR** |

> **Why 4-bit grayscale AA (not ClearType subpixel AA)?**
> In landscape (`160×80`), the panel's R/G/B subpixel stripes are stacked vertically rather than horizontally, so horizontal RGB subpixel AA causes color fringing. 4-bit (16-level) grayscale AA gives crisp, fringe-free edges in both orientations.

---

## 2. Built-in Typography System (`open_fw/src/ui/ui_fonts.c`)

Three 4-bit anti-aliased LVGL v9 fonts (~`85.8 KiB` combined glyph bitmaps) are generated from system Noto Sans TTFs via [`open_fw/tools/gen_lvgl_fonts.py`](../open_fw/tools/gen_lvgl_fonts.py):

| LVGL Symbol | Font & Size | Approx. Chars / `160 px` | Best Used For | Bitmap Size |
| :--- | :--- | :---: | :--- | :---: |
| `ui_font_lg` | Noto Sans Bold **22 px** | ~10–12 chars | Hero timers (`13:21`, `02:00`), short device names, pairing codes, primary status | `50.1 KiB` |
| `ui_font_md` | Noto Sans Medium **14 px** | ~18–21 chars | File rows (`Today 14:32`), settings rows, transcript captions | `21.9 KiB` |
| `ui_font_sm` | Noto Sans Medium **11 px** | ~24–28 chars | Top status bar, durations, badges, bottom hint bar | `13.8 KiB` |

- **Tabular numerals:** Digits `0..9` share a uniform advance width so live recording and playback timers never jitter horizontally.
- **Included European scripts & UI symbols:** Full **Latin-1 Supplement** (`U+00A0..U+00FF`: German `ä ö ü Ä Ö Ü ß`, French, Spanish, Italian, Portuguese, Nordic, `« » ± · ×`), **Latin Extended-A** (`U+0100..U+017F` + Romanian `Ș ș Ț ț`: Polish, Czech, Slovak, Hungarian, Turkish, Croatian, Baltic), **Greek** (`U+0386..U+03CE`), **Cyrillic** (`U+0400..U+045F` + Ukrainian `Ґ ґ`), European punctuation (`– — ‘ ’ “ ” „ … €`), and UI symbols (`− ■ ▲ ▶ ▼ ◀ ● ✓`). The generator stops when neither the text font nor the symbol font has a requested character, instead of baking in an empty box.
- **Automatic truncation:** LVGL `LV_LABEL_LONG_DOT` handles clean ellipsis truncation on long names.

---

## 3. Dark-Mode Color Palette

The recorder adapts [Zirmeto's warm neutral colours](https://github.com/codemyriad/cassini-ux/pull/131) and the [approved Pinecone](https://github.com/codemyriad/cassini-ux/pull/134) to the fixed dark LCD. [Artwork and colour sources](../assets/README.md) include the upstream version and regeneration steps. The [generated header](../open_fw/include/openfw_ui_colors.h) pairs each LVGL colour with its RGB565 pixel. The EEZ preview and emulator use the same colour definitions.

| Token | Hex | RGB565 | Role |
| :--- | :---: | :---: | :--- |
| `UI_COL_BG` | `#110C08` | `0x1061` | Global dark canvas |
| `UI_COL_BAR` | `#211B16` | `0x20C2` | Top status bar, transcript footer |
| `UI_COL_TILE` | `#27211C` | `0x2103` | Neutral tiles and speed pills |
| `UI_COL_PILL` | `#352F2A` | `0x3165` | Secondary badge background |
| `UI_COL_TEXT` | `#EEE8DD` | `0xEF5B` | Primary text, focus marks, playback position, spectrogram markers and controls |
| `UI_COL_DIM` | `#B6B0A7` | `0xB594` | Secondary labels & footer hints |
| `UI_COL_FOCUS` | `#EEE8DD` | `0xEF5B` | Home outline and underline, selected row behind dark text |
| `UI_COL_FILES` | `#09B4BB` | `0x0DB7` | Recordings and Files on teal `#00383B` |
| `UI_COL_BOOKS` | `#EB7C33` | `0xEBE6` | Books on brown `#482612` |
| `UI_COL_MUSIC` | `#B082F7` | `0xB41E` | Music on violet `#35294A` |
| `UI_COL_BT` | `#679CFF` | `0x64FF` | Bluetooth and Sync on blue `#1F304F` |
| `UI_COL_MUTE` | `#948F87` | `0x9470` | Tertiary text: file name while recording, other transcript lines, finished marks |
| `UI_COL_HIGHLIGHT` | `#352F2A` | `0x3165` | Current word background |
| `UI_COL_PROGRESS` | `#83CDDF` | `0x867B` | Measured file transfers on a line-colour track |
| `UI_COL_RED` | `#FF7B7F` | `0xFBCF` | Red text and marks on dark: errors, overload, low battery |
| `UI_COL_RED_BAR` | `#C01C28` | `0xC0E5` | Red behind white text (`UI_COL_ON_RED`): REC and Delete bars, red toasts and warnings |
| `UI_COL_AMBER` | `#FCB700` | `0xFDA0` | Paused, VOR standby, warnings |
| `UI_COL_GREEN` | `#49BA71` | `0x4DCE` | Saved, charging, healthy VU level |
| `UI_COL_SPEAKER_0` | `#B8B3AB` | `0xBD95` | Unnamed speaker |

- **Navigation.** Pair each library icon with the same Zirmeto speaker and avatar colours on Home and in the status bar. Keep the colour with the library when an empty tile disappears. The outline, underline and inverted rows make the current selection visible in greyscale.
- **Phone sync.** Once a phone has authenticated, show **Auto sync Off** in amber when the recorder is set to manual sync. On Home, keep the unsynced count first and add the setting if it fits. On the Phone screen, keep pairing prompts, the queue and transfer progress ahead of the setting.
- **Music.** With [album covers](../open_fw/README.md#optional-album-covers) enabled, a 40 × 40 thumbnail sits beside up to three lines of title. The artist and position go above, the year and track count below. Track lists keep three text rows. The standard player uses the medium font for the song title. With lyrics visible, the title moves to the top bar beside the elapsed time. The track number or shuffle icon follows when it fits. Lyrics keep all four rows and use the small font for a single timed word that exceeds the line width.
- **Public examples.** Use fictional music metadata and generated covers for tests, screenshots and demos. The [UI gallery](../open_fw/tests/ui_gallery.c) draws its own sample sleeve. Keep private libraries and previews outside the repository.
- **Playback and sync.** Playback position uses ink. Pause and speed warnings use amber. The recorder applies the app’s import progress colour to Bluetooth file transfer fills. Unknown sizes get an activity dot on Home. Arrows show transfer direction.
- **Transcript.** Colour the speaker name, dot and turn stripe. Use ink on warm grey for the active word. Named speakers use blue, magenta, cyan, orange, violet and slate in order. The meeting converter keeps explicit recording colours, then uses the stored zero-based `colourIndex` or the time of each speaker’s first item. It preserves transcript file order. An unnamed speaker stays stone until named.
- **Recording.** The 64-level spectrum runs from ground to secondary ink. The marker line and notch use full ink. On solid REC, Delete, Saved and voice standby bars, the battery uses the bar’s foreground so its outline and fill remain visible at every charge level.
- **Recorder identity.** The About row and title use the four-arc symbolic Pinecone. Bluetooth shows the radio’s advertised `Zirmeto_XX` name once available. The bare `Zirmeto` name covers startup. `HW_76` identifies the board.

---

## 4. Physical Controls (No Touchscreen)

All interactions use physical buttons + 1 hardware slide switch (`1 kHz` IRQ SARADC debouncer in `open_fw/src/keys.c`):

| Control | Physical Input | UX Role in `open_fw` |
| :--- | :--- | :--- |
| **REC Slide Switch** | Side latch (`PB6`) | **Slide UP = Instant Record** (even from idle/playback); **Slide DOWN = Save & Stop** |
| **OK / PLAY** | Front (`PD0` ladder) | Confirm / Play / Pause / Drop spectrogram marker while recording / Hold to delete in Files |
| **BACK** | Front (`PD0` ladder) | Return one level / Stop sync / Hold to eject USB disk |
| **PREV / NEXT** | Side/front (`PD0` ladder) | Navigate tiles & lists; during playback see **Player controls** below |
| **VOL+ / VOL-** | Side (`PD0` ladder) | Player volume in 10 steps (`0%`…`100%`); adjust values in Settings; mic gain on the REC screen |
| **POWER (ON/OFF)** | Side (`PMU 0x31`) | Short press: wake / blank screen; hold 2 s: power off (or charging standby while on USB) |

### Player controls

The six keys share one resistor ladder, so two keys can never be pressed together: every gesture is a tap or a hold of one key.

| Key | All libraries, *Skip: Jump* (default) | All libraries, *Skip: Track* |
| :--- | :--- | :--- |
| **PREV / NEXT tap** (released within 350 ms) | At `1×`, playing or paused, **Music** uses previous / next track (PREV restarts the track from 3 s onward). **Books and Recordings** jump **10 s** back / forward on release. The jump stops at `0:00` and at the end of the file (End screen; the next track in an autoplay folder). Paused stays paused. `−10s` / `+10s` shows for 1 s in the title-line pill of the standard player (`◀◀ 10s` / `▶▶ 10s` in the status bar of the transcript view). At End, NEXT opens the next file and PREV plays the last 10 s again | Previous / next track (PREV restarts the track when it is 3 s or more in) |
| **PREV / NEXT hold** (350 ms) | Enters the **speed dial** in that direction (`2×` or `−1×`) and steps it again every 0.6 s while held | Scrubs while held; release returns to `1×` |
| **PREV / NEXT in the dial** | Each press steps the speed at once: `−64× −32× −16× −8× −4× −2× −1× 1× 2× 4× 8× 16× 32× 64×` (audible up to `4×`, silent seek from `8×`). The dial stays until OK, or until a press steps it back to `1×` (the next tap then jumps 10 s) | — |
| **OK** | Play / pause at `1×`; in the dial: back to `1×`. Hold 0.5 s: show or hide the transcript when the file has one | same |
| **VOL+ / VOL-** | One step of 10 % per press, repeating while held | same |

- **Volume** is a temporary overlay: it shows only while the volume changes and for 1.5 s after, as `SPK 60%` (speaker), headphones icon + `60%` (wired) or `BT 60%` (Bluetooth headphones). In the standard player it is a pill at the right of the title line, and the title has the whole line when the pill is gone; in the transcript view it is a pill in the status bar. The 10 steps sit on the 32 hardware levels at `0, 3, 6, 9, 12, 16, 19, 22, 25, 28, 31` (`ui_vol_step()` in `openfw_ui.h`); `settings.bin` still stores the level `0..31`. A press steps from the percent shown, so it always changes the number unless it already reads `0%` or `100%`: a level that is off this grid (the default `18` reads `60%`, a headset can set any level) moves to the next percent in the direction of the key (`18` → `22` = `70%` on VOL+, `16` = `50%` on VOL-). This is the same for the speaker, wired and Bluetooth levels. One 10 % step is 3 levels (4 from 40 % to 50 %): 4.8 dB (6.4 dB) on the software gain curve in `audio_dac.c` (1.6 dB a level, level 1 = −48 dB), and the DAC's analog volume register moves by the same number of codes. `0%` is mute, `10%` is −44.8 dB.
- **Wired headphones** show as an icon in the player's status bar, as on every other screen.
- **The speed pill** sits in the same place for as long as the dial is away from `1×` (amber when the seek is silent); a volume change covers it for its 1.5 s. The footer names the next speed on each side.
- **Calm text at high speed:** at `16×` and faster the time readout and the transcript lines are redrawn every 500 ms only, while the progress bar keeps moving. A key press still redraws at once, so the speed pill and the footer answer it. Each 500 ms turn also counts up `play_text_seq` in the model, so a turn still reaches the display when the latest-wins hand-off to CPU1 drops the turn's own frame.
- **Bluetooth headset buttons:** forward / backward do what a tap on NEXT / PREV does (a dial step in the dial, otherwise a track change in Music or track mode and a 10 s jump elsewhere).
- **Output follows the headset** (`BT=1`, Settings → Audio output; full rules in [BT_A2DP_HP_SESSION.md](BT_A2DP_HP_SESSION.md), "Output follows the headset"). Pairing a headset sets the output to Headphones, Forget sets it back to Speaker. With output Headphones and no headset, Play still plays: on the wired headphones when plugged, else on the speaker, with the amber toast `No headset: speaker`. When the headset connects, the file moves to it at the same position with the green toast `Headphones connected`. A headset that drops while playing never moves the sound to the speaker: the file pauses (`Headphones disconnected`), and only OK on the recorder with the display on starts the speaker. With the display off (pocket lock) OK cannot start the speaker, and neither can the headset's own buttons. When the headset needs pairing again, Play says `Pair headset again` instead of `No headset: speaker`. With output Both a lost headset leaves the speaker playing (`No headset: speaker`), and OK in the pocket resumes it.

**Pocket lock:** while the display is off, only **POWER** wakes it and the other keys do nothing, so the recorder can ride in a pocket. The player makes one exception: **VOL+ / VOL-** and **OK** (play/pause) still work with the display off, and the display stays off. PREV, NEXT and BACK stay locked.

---

## 5. Practical Design Guidelines for `0.96"` (`160×80`)

1. **Dark mode.** Use birch ink (`#EEE8DD`) on warm dark (`#110C08`). Keep focus indicators neutral. Use colour for library identity, recording, speakers, progress and status.
2. **Smartwatch glance density:** Keep 2–3 information zones per screen — a compact `14 px` top status bar, one hero focus zone (`22 px` timer, spectrogram, or 3-row list), and a subtle `15 px` footer hint.
3. **Focus.** Use a cream outline and underline on Home. In Files, Settings and Bluetooth, pair a cream selected row and dark text with a 2 × 8 px mark at the edge.
4. **Give text its whole line:** a label clips its text to its own box, and a font's line box is taller than its capitals. Size and place labels from the line metrics below, so descenders (`g j p q y`, `_`, `,`) and accents on capitals are both drawn. `make -C open_fw test-host` fails on any label that loses a row of glyph ink, is cut or shortened, or touches another label, in any of the 18 languages (see [LVGL_ARCHITECTURE.md](LVGL_ARCHITECTURE.md), section 5).

   | Font | Line box | Baseline below box top | Capitals | Accented capitals | Descenders |
   | :--- | :---: | :---: | :---: | :---: | :---: |
   | `ui_font_sm` | `16 px` | `12 px` | `8 px` | `11 px` | `3 px` |
   | `ui_font_md` | `20 px` | `15 px` | `10 px` | `14 px` (`ĥ`: `15 px`) | `4 px` |
   | `ui_font_lg` | `31 px` | `24 px` | `15 px` | `22 px` | `5 px` |

5. **Keep text at 4.5:1 or better against what is behind it** (3:1 for the 22 px headline font). The gallery writes rendered colour pairs to `contrast.tsv`. The lowest measured pair is the violet Music glyph on its dark tint at 4.83:1. These ratios use sRGB values after RGB565 conversion. Check legibility on the physical LCD as well. Use `UI_COL_RED` for red text on dark and the darker `UI_COL_RED_BAR` behind white text. Use `UI_COL_BLACK` for primary and secondary text on the cream selection.
6. **Edit visually in EEZ Studio, verify in `< 0.5 s` on host:** Open [`open_fw/zirmeto.eez-project`](../open_fw/zirmeto.eez-project), rebuild into `open_fw/src/ui/eez/`, and run `make -C open_fw test-host` to render all 14 screens to `/tmp/sl6801_openfw/ui_all_screens.ppm` and verify heap & pixel budgets. See **[LVGL_ARCHITECTURE.md](LVGL_ARCHITECTURE.md)** and **[EMULATOR_GUIDE.md](EMULATOR_GUIDE.md)** for full workflows.
