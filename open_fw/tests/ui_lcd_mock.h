/*
 * Host LCD mock shared by the UI host programs (tests/test_ui_render.c, tests/ui_gallery.c).
 *
 * Include it once, from the program's main .c file: it defines the MMIO hooks, millis() and the ROM stubs that
 * lcd_st7735s.c and the UI code link against under OPENFW_HOST_MMIO, and keeps the emulated panel in g_fb.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_TESTS_UI_LCD_MOCK_H
#define OPENFW_TESTS_UI_LCD_MOCK_H

#include <assert.h>
#include <stdint.h>
#include "sl6801_regs.h"
#include "openfw.h"

/* Minimal host MMIO mock for LCDC (0x40095000) + ROM/GPIO stubs.
 *
 * Models the ST7735S GRAM in landscape (MADCTL MV=1): CASET addresses the 162
 * gate lines (logical x = address - 1, addresses 0/161 hidden), RASET the
 * source lines (logical y = address - 26). VSCSAD rotates the gate lines; with
 * MY=1 gate order is reversed relative to CASET. g_fb is what the panel shows. */
#define GRAM_LINES 162
static uint16_t g_gram[80][GRAM_LINES];
static uint16_t g_fb[80][160];
static uint32_t g_written_pixels;
static uint8_t  g_cmd = 0u;
static uint8_t  g_params[8];
static int      g_nparam = 0;
static uint16_t g_x0 = 0, g_x1 = 159, g_y0 = 0, g_y1 = 79;
static uint16_t g_cx = 0, g_cy = 0;
static uint32_t g_tx_data = 0u;
static uint32_t g_data_len = 0u;
static int      g_ramwr = 0;
static uint8_t  g_pix_hi = 0u;
static int      g_have_hi = 0;
static uint8_t  g_madctl = 0u;
static uint16_t g_ssa = 0u;
static unsigned g_ssa_writes = 0u;
static void   (*g_ssa_hook)(int before);

/* CASET address shown at logical screen column x under the current SSA. */
static int shown_addr(int x)
{
    int my = (g_madctl & 0x80u) != 0u;
    int a = x + 1;
    int gate = my ? GRAM_LINES - 1 - a : a;
    int row = (gate + g_ssa) % GRAM_LINES;
    return my ? GRAM_LINES - 1 - row : row;
}

static void mock_refresh_fb(void)
{
    for (int x = 0; x < 160; x++) {
        int a = shown_addr(x);
        for (int y = 0; y < 80; y++) g_fb[y][x] = g_gram[y][a];
    }
}

static void mock_put_byte(uint8_t b)
{
    if (g_ramwr) {
        if (!g_have_hi) {
            g_pix_hi = b;
            g_have_hi = 1;
        } else {
            uint16_t rgb565_val = (uint16_t)(((uint16_t)g_pix_hi << 8) | b);
            g_have_hi = 0;
            int lx = (int)g_cx - 1;
            int ly = (int)g_cy - 26;
            if (g_cx < GRAM_LINES && ly >= 0 && ly < 80) {
                if (lx >= 0 && lx < 160) g_written_pixels++;
                g_gram[ly][g_cx] = rgb565_val;
                for (int x = 0; x < 160; x++) {
                    if (shown_addr(x) == g_cx) g_fb[ly][x] = rgb565_val;
                }
            }
            g_cx++;
            if (g_cx > g_x1) {
                g_cx = g_x0;
                g_cy++;
                if (g_cy > g_y1) {
                    g_cy = g_y0;
                }
            }
        }
        return;
    }
    if (g_nparam < 8) {
        g_params[g_nparam++] = b;
    }
    if (g_cmd == 0x2Au && g_nparam == 4) {
        g_x0 = (uint16_t)((g_params[0] << 8) | g_params[1]);
        g_x1 = (uint16_t)((g_params[2] << 8) | g_params[3]);
    } else if (g_cmd == 0x2Bu && g_nparam == 4) {
        g_y0 = (uint16_t)((g_params[0] << 8) | g_params[1]);
        g_y1 = (uint16_t)((g_params[2] << 8) | g_params[3]);
    } else if (g_cmd == 0x36u && g_nparam == 1) {
        g_madctl = g_params[0];
    } else if (g_cmd == 0x33u && g_nparam == 6) {
        assert(g_params[0] == 0 && g_params[1] == 0);       /* TFA = 0 */
        assert(g_params[2] == 0 && g_params[3] == 162);     /* VSA = 162 */
        assert(g_params[4] == 0 && g_params[5] == 0);       /* BFA = 0 */
    } else if (g_cmd == 0x37u && g_nparam == 2) {
        uint16_t ssa = (uint16_t)((g_params[0] << 8) | g_params[1]);
        assert(ssa < GRAM_LINES);
        if (g_ssa_hook) g_ssa_hook(1);
        g_ssa = ssa;
        g_ssa_writes++;
        mock_refresh_fb();
        if (g_ssa_hook) g_ssa_hook(0);
    }
}

uint32_t openfw_mmio_rd32(uint32_t addr)
{
    if (addr == LCDC_STATUS_ADDR) {
        return 0x80000000u; /* DONE=1, IDLE */
    }
    return 0u;
}

void openfw_mmio_wr32(uint32_t addr, uint32_t val)
{
    if (addr == LCDC_CMD_REG_ADDR) {
        g_cmd = (uint8_t)(val & 0xFFu);
    } else if (addr == LCDC_TX_DATA_ADDR) {
        g_tx_data = val;
    } else if (addr == LCDC_DATA_LEN_ADDR) {
        g_data_len = (val & 0xFFu) + 1u;
    } else if (addr == LCDC_XFER_CTRL_ADDR) {
        if ((val & 0x0Fu) == 0x07u) {
            g_nparam = 0;
            g_ramwr = (g_cmd == 0x2Cu);
            g_have_hi = 0;
            if (g_ramwr) {
                g_cx = g_x0;
                g_cy = g_y0;
            }
        } else if ((val & 0x0Fu) == 0x0Bu) {
            for (uint32_t i = 0u; i < g_data_len && i < 4u; i++) {
                mock_put_byte((uint8_t)((g_tx_data >> (i * 8u)) & 0xFFu));
            }
        }
    }
}

static uint32_t s_now = 1000u;
uint32_t millis(void) { return s_now; }

void mdelay(uint32_t ms) { (void)ms; }
void rom_clk_enable(uint32_t clk_id) { (void)clk_id; }
void rom_clk_div(uint32_t clk_id, uint32_t div) { (void)clk_id; (void)div; }
void rom_clk_set_src(uint32_t clk_id, uint32_t src) { (void)clk_id; (void)src; }
void rom_rst_release(uint32_t rst_id) { (void)rst_id; }
int  rom_rst_is_released(uint32_t rst_id) { (void)rst_id; return 1; }

static void rgb565_to_rgb888(uint16_t c, uint8_t *r, uint8_t *g, uint8_t *b)
{
    *r = (uint8_t)(((c >> 11) & 0x1Fu) * 255u / 31u);
    *g = (uint8_t)(((c >> 5)  & 0x3Fu) * 255u / 63u);
    *b = (uint8_t)((c         & 0x1Fu) * 255u / 31u);
}

#endif /* OPENFW_TESTS_UI_LCD_MOCK_H */
