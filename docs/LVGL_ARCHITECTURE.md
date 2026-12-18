# Zirmeto OpenFW — LVGL v9 UI Architecture, Multi-Device Porting & EEZ Studio Guide

`open_fw` uses **LVGL v9.2.2** (freestanding, `LV_STDLIB_BUILTIN`) organized into clean, decoupled layers so the firmware is easy to evolve and straightforward to adapt to other similar voice-recorder hardware.

---

## 1. Layered Architecture

```
open_fw/
├── include/
│   ├── board_config.h       # Device profile (resolution, color depth, compact mode, RAM budget)
│   ├── lv_conf.h            # Lean LVGL v9 config (RGB565, built-in TLSF/string/snprintf)
│   ├── lv_inttypes_shim.h   # Freestanding <inttypes.h> shim for bare-metal Cortex-M4F
│   └── openfw_ui.h          # Hardware-agnostic UI state model (ui_model_t) & screen IDs
├── src/
│   ├── lcd_st7735s.c        # Pure hardware LCD + PWM backlight driver (no UI logic)
│   ├── cpu1_ui.c            # Dedicated CPU1 UI worker + IPC Mailbox WFE sleep
│   ├── keys.c               # 1 kHz IRQ SARADC debouncer + SPSC event queue (never drops taps)
│   ├── ui_spectrogram.c     # Live 128-pt FFT Mel spectrogram (RGB565 buffer)
│   └── ui/
│       ├── ui_port.c/.h     # LVGL glue: display flush_cb, direct RGB565 buffer, tick, keypad indev
│       ├── ui_theme.c/.h    # Zirmeto palette, reusable styles, status bar, footer, VU meter, toast
│       ├── ui_fonts.c       # Generated 4-bit AA Noto Sans LVGL fonts (sm/md/lg, tabular digits)
│       ├── ui_screens.c     # Layout-free data binders mapping ui_model_t onto EEZ widgets
│       └── eez/             # Generated EEZ Studio LVGL v9 screens, styles & widget registry
├── zirmeto.eez-project      # Native EEZ Studio visual UI project (17 screens @ 160x80)
├── tools/
│   ├── gen_eez_project.py   # Generate/deduplicate zirmeto.eez-project + src/ui/eez/
│   └── gen_lvgl_fonts.py    # Compile TTF and Pinecone glyphs (Python, Pillow, Inkscape)
└── third_party/
    └── lvgl/                # Auto-fetched pinned LVGL v9.2.2 (gitignored)
```

### Memory & Dual-Core Architecture (SL6801 Cortex-M4F)
- **Dedicated UI Core (`cpu1_ui.c`):** On SL6801 silicon, LVGL binding, software rasterization, animations, 20 Hz spectrogram FFTs, and `10.4 ms` ST7735S LCD blits run asynchronously on **CPU1 (96 MHz)** via a lock-free 2-slot double-buffered handoff. When the screen is static or asleep, CPU1 halts in hardware **`WFE` sleep** woken in `< 1 µs` via the SL6801 IPC Mailbox (`0x40070000`, IRQ `55` + `SEVONPEND`) with an automatic 250 ms CPU0 stall fallback; CPU1 is parked in reset (`WFI` then `rom_rst_hold`) on shutdown/reboot or when hardware `WFE` is unavailable. On host tests or single-core QEMU, it automatically falls back to synchronous CPU0 rendering.
- **Flash and SRAM:** The UI and application share uncached XIP flash. Keep CPU1’s main loop, fault handlers and hot LVGL/LCD paths in SRAM. Check actual section sizes against the [linker layout](../open_fw/README.md#memory-layout-sl6801_firmld) for your build.
- **LVGL SRAM.** The direct RGB565 buffer uses 25 KiB (160 × 80 × 2 bytes). `BOARD_LVGL_MEM_SIZE` reserves a separate 24 KiB SRAM pool for the built-in allocator. It cannot grow. The Bluetooth-enabled renderer test on a 64-bit host peaked at 17,688 bytes out of 21,944 usable bytes. Use its heap report to check changes.
- **Album covers.** CPU0 checks for `/art` when scanning the Music root. [The cover reader](../open_fw/src/browse_cover.c) waits 150 ms for a stable selection, then yields to input between directory sectors and reads of up to three sectors. It averages each 2 × 2 block of the [80 × 80 source](../open_fw/README.md#optional-album-covers) directly into a 40 × 40 RGB565 thumbnail. Navigation cancels the request. The existing note stays visible until a complete thumbnail is available.
- **Image ownership.** Cover art and prepared transcript masks reuse the same four 3,600-byte pages in the 16 KiB experiment output area. CPU0 owns the producer page and a 1,536-byte input buffer after the four pages. It copies a complete image into the writable IPC slot before publishing the model. CPU1 copies that slot to the display page before releasing it, so LVGL can repaint after slot reuse. USB experiments and the headset probe also borrow this area in their own modes. No LVGL callback opens a file.
- **Screen lifetime.** [The screen loader](../open_fw/src/ui/eez/ui.c) reuses the active screen for refreshes. When switching screens it deletes the previous tree before creating the next. The host tests and device use the same policy.
- **`lv_layer_top()` Sizing Rule:** Because `LV_DPI_DEF = 160` in `lv_conf.h`, any manually created LVGL widget (`ui_box_create` / `lv_obj_create`) defaults to `160 × 160` px unless sized explicitly (`lv_obj_set_size(..., LV_SIZE_CONTENT, LV_SIZE_CONTENT)`). Always set explicit size on overlays such as `s_toast_pill`.
- **`LV_LABEL_LONG_DOT` needs a fixed label width:** a `LONG_DOT` label left at `LV_SIZE_CONTENT` is dotted against its pre-layout width (0 px), so the whole text becomes `...` (every toast used to show a `...` pill). `ui_toast_update()` sets the toast label to its measured text width (`lv_text_get_size`, capped at 136 px) and one line height before `lv_label_set_text()`; `test_ui_render` checks the toast label text and pill width for every image.

---

## 2. Adapting to Another Voice Recorder

To bring `open_fw` up on a different recorder with similar hardware:
1. **Display & layout geometry:** Edit `open_fw/include/board_config.h` (`BOARD_DISP_HOR_RES`, `BOARD_DISP_VER_RES`, `BOARD_DISP_BUF_LINES`, `BOARD_NAME`). Screens use LVGL flex/alignment and `BOARD_UI_COMPACT` automatically scales list row counts and chrome heights for larger panels.
2. **Display controller:** Replace or add a hardware driver providing `lcd_init()`, `lcd_set_rotation()`, `lcd_backlight_set()`, and `lcd_blit_rgb565(x, y, w, h, pixels)`. `ui_port.c` calls only `lcd_blit_rgb565()`.
3. **Buttons / switches:** Adapt `keys.c` to the new ADC ladder or GPIO pins while keeping the same `keys_pop_event()` / `keys_state()` API.
4. **Fonts:** Run `python3 open_fw/tools/gen_lvgl_fonts.py` with different sizes if targeting a higher-DPI screen.

---

## 3. Adding Animations Safely

`main.c` calls `ui_port_task_handler()` (`lv_timer_handler()`) every **~16 ms** (~60 Hz) whenever the screen is awake.
- **Keep animations lightweight:** Use translation (`x`/`y`), `width`/`height`, `lv_bar` value (`LV_ANIM_ON`), background/text color transitions, and simple opacity. Software rotation, zoom, and drop shadows are intentionally disabled in `lv_conf.h` for Cortex-M4F performance.
- **Short durations:** 120–200 ms eased transitions (`lv_anim_path_ease_out`) feel crisp on button-driven hardware without slowing down rapid key navigation.
- **No filesystem I/O in render callbacks or CPU1 UI code.** CPU0 reads exFAT and publishes `ui_model_t` snapshots. Use compiled-in fonts and static draw buffers; keep LVGL filesystem backends and memory-pool expansion disabled.

### Screen transitions (hardware-scroll push)

Every real screen change slides the new page in with one shared transition, `ui_transition(UI_TRANSITION_FORWARD | BACK | NONE)` in `src/ui/ui_port.c`. The only call site is `ui_render_screen_sync()` in `src/ui/ui_screens.c`, which calls it when the target EEZ screen changes. `nav_depth()` and `nav_family()` decide the direction: deeper screen = FORWARD (enters from the right), shallower = BACK. Boot, OFF, POWER, CHARGE and same-page variants (Files and the empty Files page, REC and REC error, Player and Player with transcript) switch instantly. Folder navigation inside Files also pushes: `main.c` calls `ui_model_nav(&g_ui, UI_NAV_FORWARD)` when entering a subfolder and `ui_model_nav(&g_ui, UI_NAV_BACK)` when going back to the parent. That bumps `nav_seq` in the model, so the request survives the CPU0 to CPU1 slot hand-off even if a slot is skipped. The next render then pushes the same page and also pushes Files into the empty-folder page. Toasts, live meters, cursor moves, list scrolling, reloads and other same-screen refreshes don't change `nav_seq` and never animate.

How it works: in landscape (MADCTL MV=1) the ST7735S "vertical" scroll (VSCRDEF 33h / VSCSAD 37h) rotates the 162 GRAM gate lines along the **X axis**. The old page stays in GRAM and the panel scrolls it out. LVGL renders the new page once into the full-frame draw buffer. Every 2 px of scroll, the two new columns go into the GRAM lines that just went off screen; the two hidden margin lines (addresses 0 and 161) hold the slack. Each column lands at its normal address, so after 162 px the scroll offset wraps back to 0 and nothing else in the LCD path knows about scrolling. The two hidden lines show as a 2 px black seam between the pages. The push uses an ease-out cubic over 160 ms. CPU1 runs the steps every 1 ms; a late tick catches up in 2 px steps that each stay glitch-free.

Cost per transition: 12,800 px of LCD writes (about one full blit, ~10 ms of bus time spread over the 160 ms) plus 81 scroll commands. There is no second frame buffer (0 B extra RAM) and no extra LVGL render. A push still running when the next screen change arrives is fast-forwarded first.

If a panel scrolls the other way (the old page moves the wrong way and the animation looks garbled, but the final frame is correct), build with `-DLCD_HSCROLL_SSA_INVERT=0`. `test_ui_render` models the GRAM ring and checks the panel before and after every scroll step. Run it with `TR_FRAMES_DIR=/dir` to dump 60 Hz frames. The wasm emulator emulates VSCSAD with the same model.

---

## 4. Editing Screens with EEZ Studio

The UI is authored as a native **EEZ Studio (LVGL 9.2.2)** project at **`open_fw/zirmeto.eez-project`**:

The [pinned Zirmeto colours](../assets/zirmeto-colors.json) supply the EEZ preview, `openfw_ui_colors.h` (RGB888, RGB565 and the recording spectrum) and `web_emu/colors.css`. The About glyph comes from the approved four-arc SVG at font generation time. The device reads no palette or artwork files.

For reproducible source changes, edit [`gen_eez_project.py`](../open_fw/tools/gen_eez_project.py) and run `python3 open_fw/tools/gen_eez_project.py` from the repository root. It regenerates the project, UI sources and both palettes, preserving the single-screen loader in `eez/ui.c`. Run the same command with `--check` to detect stale outputs without writing. Use EEZ Studio for visual inspection and prototyping.

1. Open **`open_fw/zirmeto.eez-project`** in [EEZ Studio](https://www.envox.eu/studio/studio-introduction/).
2. Edit any of the 17 screens (`home`, `rec`, `rec_err`, `saved`, `files`, `files_empty`, `player`, `player_tr`, `delete_confirm`, `settings`, `about`, `usb`, `bt`, `charge`, `power`, `off`, `album`), adjust styles/colors in the Dark theme, or tweak widget positions visually at `160×80`.
3. Click **Build** in EEZ Studio — it writes directly to **`open_fw/src/ui/eez/`** (`ui.c`, `screens.c`, `styles.c`, `images.c`, and headers).
4. **Keep hardware & app logic decoupled:**
   - Leave `ui_port.c` (display flush, tick, keypad `indev`) and `openfw_ui.h` (`ui_model_t`) untouched.
   - `open_fw/src/ui/ui_screens.c` binds `ui_model_t` to EEZ's generated `objects.*` widget handles and fits dynamic labels to the available space.
   - Rebuild and verify instantly on host with `make -C open_fw all test-host`.

---

## 5. UI Gallery & Text-Fit Audit

`open_fw/tests/ui_gallery.c` renders 311 UI states per language with logging enabled and 305 in the production configuration using the firmware UI code and the same [LCD mock](../open_fw/tests/ui_lcd_mock.h) as `test_ui_render`. It covers every screen, every settings row and value, the error and empty states, long recordings, long file and device names, one-item libraries, album thumbnails and placeholders, mixed singular and plural counts, the six named speaker colours and the unnamed speaker, transfers with and without a known size, every toast, and the player's overlays (volume in percent on each output, the `−10s` / `+10s` jump pill, every dial speed up to `64×`).

```
make -C open_fw ui-gallery                        # English screenshots
make -C open_fw ui-gallery UI_GALLERY_LANGS=IT,DE # or "all"
```

The output goes to `$(BUILD_DIR)/ui_gallery/` (default `/tmp/sl6801_openfw/ui_gallery/`):

- `sheet_<LANG>_<NN>.png`: captioned contact sheets at 3x, built by `open_fw/tools/ui_gallery_sheets.py` (needs Pillow).
- `NNN_<LANG>_<state>.ppm`: the single 160x80 screenshots.
- `audit.tsv`: the text-fit audit. It always covers all 18 languages, whatever `UI_GALLERY_LANGS` says.
- `contrast.tsv`: every text colour and the colour behind it as rendered, with the contrast ratio, lowest first.

The audit walks the LVGL object tree of each state and reports every visible label whose text does not fit. `make -C open_fw test-host` runs it as a gate (`--check`), so any finding fails the host tests:

| Kind | Meaning |
| :--- | :--- |
| `CLIP` | Text is wider than its label and is cut at the edge with no `...` |
| `DOT`, `ELLIPSIS` | Text was shortened with `...` (by LVGL, or by the presenter) |
| `WRAPCUT` | Text wraps to more lines than the label shows |
| `PARENTCUT` | A parent object or the panel edge cuts the text |
| `VCUT` | Rows of glyph ink are lost above or below (`base=` counts rows lost from letters without a descender) |
| `OVERLAP` | Glyphs of two labels touch the same pixels |
| `MISSING` | A character has no glyph in the label's font |
| `TOOLONG` | A toast text does not fit the 40-byte `ui_model_t.toast_msg` |
| `CONTRAST` | A text colour is too close to the colour behind it: below 4.5:1, or 3:1 for `ui_font_lg` (WCAG 2 ratio from the sRGB values) |

States whose name ends in `_long` hold deliberately long user data (file, book and device names). Shortening with `...` is the expected result there, so `DOT` and `ELLIPSIS` are not reported for them.

To add a state, set up a `ui_model_t` in one of the `sweep_*()` functions and call `show(screen, &m, "state_name")`.

