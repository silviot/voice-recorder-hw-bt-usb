/* One-shot RGB565 splash transition. SPDX-License-Identifier: MIT */
#ifndef OPENFW_BOOT_FADE_H
#define OPENFW_BOOT_FADE_H

#include <stdint.h>
#include "openfw.h"
#include "openfw_ui_colors.h"
#include "zirmeto_splash.h"

enum {
    BOOT_LOGO_X = (160u - ZIRMETO_SPLASH_WIDTH) / 2u, BOOT_LOGO_Y = 12,
    BOOT_BAR_X = 30, BOOT_BAR_Y = 62, BOOT_BAR_W = 100,
    BOOT_FADE_MS = 250
};

_Static_assert(ZIRMETO_SPLASH_WIDTH <= 160 && BOOT_LOGO_Y + ZIRMETO_SPLASH_HEIGHT <= BOOT_BAR_Y,
               "Boot logo must fit above the progress bar");

/* Smoothstep, with a five-bit weight for parallel RGB565 channel arithmetic. */
static inline uint32_t boot_weight(uint32_t ms)
{
    if (ms >= BOOT_FADE_MS) return 32u;
    uint32_t t = ms * 256u / BOOT_FADE_MS;
    return (t * t * (768u - 2u * t) + (1u << 18)) >> 19;
}

static inline uint16_t boot_mix(uint16_t from, uint16_t to, uint32_t weight)
{
    /* Separate G from RB, leaving five bits between channels for the products. */
    const uint32_t mask = 0x07e0f81fu;
    uint32_t a = ((uint32_t)from * 65537u) & mask;
    uint32_t b = ((uint32_t)to * 65537u) & mask;
    uint32_t c = ((a * (32u - weight) + b * weight) >> 5) & mask;
    return (uint16_t)(c | (c >> 16));
}

/* Reconstruct the completed progress bar and logo one scanline at a time.
 * Leave LVGL's Home frame untouched for the final blit and later dirty areas. */
OPENFW_FASTFUNC static void boot_fade_frame(const uint16_t *home, uint32_t weight)
{
    uint16_t line[160] __attribute__((aligned(4)));
    for (unsigned y = 0; y < 80u; ++y) {
        for (unsigned x = 0; x < 160u; ++x) line[x] = UI_COL_BG;
        if (y - BOOT_LOGO_Y < ZIRMETO_SPLASH_HEIGHT) {
            const uint16_t *row = ZIRMETO_SPLASH + (y - BOOT_LOGO_Y) * ZIRMETO_SPLASH_WIDTH;
            for (unsigned x = 0; x < ZIRMETO_SPLASH_WIDTH; ++x) line[BOOT_LOGO_X + x] = row[x];
        } else if (y - BOOT_BAR_Y < 4u) {
            if (y - BOOT_BAR_Y - 1u < 2u)
                for (unsigned x = 0; x < BOOT_BAR_W; ++x) line[BOOT_BAR_X + x] = UI_COL_DIM;
            for (unsigned x = 0; x < 4u; ++x) line[BOOT_BAR_X + BOOT_BAR_W - 4u + x] = UI_COL_TEXT;
        }
        for (unsigned x = 0; x < 160u; ++x) line[x] = boot_mix(line[x], home[x], weight);
        lcd_blit_rgb565(0, y, 160, 1, line);
        home += 160;
    }
}

OPENFW_FASTFUNC static void boot_fade(const uint16_t *home)
{
    uint32_t start = millis();
    /* Lead by one display transfer. Bound the frame count even with a
     * stopped tick (host simulation). Never dequeue an input on CPU1. */
    for (unsigned i = 0; i < 24u; ++i) {
        uint32_t elapsed = millis() - start;
        if (elapsed >= BOOT_FADE_MS - 12u || keys_read_rec_switch() || keys_last_activity(NULL)) break;
        uint32_t weight = boot_weight(elapsed + 12u);
        if (weight == 32u) weight = 31u;
        boot_fade_frame(home, weight);
    }
}

#endif
