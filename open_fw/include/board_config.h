/*
 * Board & Device Hardware Profile Configuration
 *
 * Centralizes display geometry, color depth, partial-render buffer sizing,
 * and logical UI parameters so adapting open_fw to similar voice-recorder
 * hardware requires only small, localized edits here.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_BOARD_CONFIG_H
#define OPENFW_BOARD_CONFIG_H

/* =========================================================================
 * Target Device Identity
 * ========================================================================= */
#ifndef BOARD_NAME
#define BOARD_NAME              "SL6801 HW_76"
#endif

#define BOARD_PRODUCT_NAME      "Zirmeto"

#ifndef BOARD_FW_VERSION_STR
#define BOARD_FW_VERSION_STR    "v0.7"
#endif

#ifndef BOARD_FW_TITLE_STR
#define BOARD_FW_TITLE_STR      BOARD_PRODUCT_NAME " OpenFW " BOARD_FW_VERSION_STR
#endif

/* =========================================================================
 * Display Panel Geometry (landscape logical coordinates)
 * ========================================================================= */
#ifndef BOARD_DISP_HOR_RES
#define BOARD_DISP_HOR_RES      160
#endif

#ifndef BOARD_DISP_VER_RES
#define BOARD_DISP_VER_RES      80
#endif

#ifndef BOARD_DISP_COLOR_DEPTH
#define BOARD_DISP_COLOR_DEPTH  16
#endif

/* Panel controller. Units with the same stock version string (pen133_2.0.65) ship with either:
 *   0: ST7735S (default)
 *   1: a controller with ID bytes 98 50 (probably Jadard JD9850); build with LCD_PANEL=jd9850.
 * Bus pins, crossbar and reset are identical. The bus has no RD# line, so it cannot be probed. */
#ifndef BOARD_LCD_JD9850
#define BOARD_LCD_JD9850        0
#endif

/* Full-screen draw buffer (160 * 80 * 2 B = 25.6 KiB SRAM): single-pass render, fastest animations */
#ifndef BOARD_DISP_BUF_LINES
#define BOARD_DISP_BUF_LINES    80
#endif

/* Compact UI mode for small strip displays (e.g., 160x80 / 128x64) */
#define BOARD_UI_COMPACT        ((BOARD_DISP_VER_RES) <= 100)

/* Shared UI Chrome Dimensions (adapt cleanly to larger displays) */
#if BOARD_UI_COMPACT
#define BOARD_UI_BAR_H          14
#define BOARD_UI_FOOTER_H       13
#define BOARD_UI_LIST_ROWS      3
#define BOARD_UI_ROW_H          16
#else
#define BOARD_UI_BAR_H          20
#define BOARD_UI_FOOTER_H       18
#define BOARD_UI_LIST_ROWS      5
#define BOARD_UI_ROW_H          24
#endif

/* =========================================================================
 * LVGL Memory Pool Budget (bytes, static SRAM via LV_STDLIB_BUILTIN)
 * test_ui_render reports the usable heap and peak across screen switches,
 * recording, transcript playback and overlays in both Bluetooth builds.
 * ========================================================================= */
#ifndef BOARD_LVGL_MEM_SIZE
#define BOARD_LVGL_MEM_SIZE     (24u * 1024u)
#endif

#endif /* OPENFW_BOARD_CONFIG_H */
