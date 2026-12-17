/*
 * Zirmeto OpenFW — LVGL Design Tokens, Formatting Helpers & Toast Overlay
 *
 * Centralizes the dark-mode palette, date/time/byte formatters,
 * icon glyphs, and the shared toast overlay rendered on lv_layer_top().
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_UI_THEME_H
#define OPENFW_UI_THEME_H

#include <stdint.h>
#include "lvgl.h"
#include "openfw_ui.h"

/* Convert a panel RGB565 color token (UI_COL_*) to lv_color_t */
static inline lv_color_t ui_color_from_rgb565(uint16_t c)
{
    uint8_t r = (uint8_t)(((c >> 11) & 0x1Fu) * 255u / 31u);
    uint8_t g = (uint8_t)(((c >> 5)  & 0x3Fu) * 255u / 63u);
    uint8_t b = (uint8_t)((c         & 0x1Fu) * 255u / 31u);
    return lv_color_make(r, g, b);
}

/* Helper: reset an lv_obj_t to a clean zero-padding, zero-border container */
lv_obj_t *ui_box_create(lv_obj_t *parent);

/* =========================================================================
 * Reusable Toast Overlay (rendered on lv_layer_top())
 * ========================================================================= */
void ui_toast_update(const char *msg, uint16_t rgb565_col);

/* =========================================================================
 * Shared Formatting & Calendar Helpers
 * ========================================================================= */
const char *ui_icon_glyph(ui_icon_t icon);
static inline const char *ui_icon_str(ui_icon_t icon) { return ui_icon_glyph(icon); }
const char *ui_weekday_name(uint16_t year, uint8_t month, uint8_t day);
const char *ui_weekday_name_lang(uint8_t lang, uint16_t year, uint8_t month, uint8_t day);
const char *ui_month_name(uint8_t month);
const char *ui_month_name_lang(uint8_t lang, uint8_t month);
void        ui_format_bytes_short(char *dst, int cap, uint64_t bytes);

#endif /* OPENFW_UI_THEME_H */
