/*
 * Smartlink SL6801 Bare-Metal 8080 8-bit Parallel ST7735S LCD (80x160 RGB565)
 * and PWM3 Backlight Driver (0x40095000 + 0x40084080)
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include "sl6801_regs.h"
#include "sl6801_rom.h"
#include "openfw.h"

#define LCDC_POLL_LIMIT 100000u

static uint16_t g_lcd_w     = LCD_WIDTH;
static uint16_t g_lcd_h     = LCD_HEIGHT;
static uint16_t g_lcd_x_off = 26u;
static uint16_t g_lcd_y_off = 0u;
static volatile int s_pwm_inited = 0; /* read by lcd_backlight_fade_tick() */

static inline void lcdc_wait_idle(void)
{
    for (uint32_t i = 0u; i < LCDC_POLL_LIMIT; i++) {
        if ((openfw_mmio_rd32(LCDC_STATUS_ADDR) & 0x60000000u) == 0u) {
            return;
        }
    }
}

static inline void lcdc_wait_done(void)
{
    for (uint32_t i = 0u; i < LCDC_POLL_LIMIT; i++) {
        if ((int32_t)openfw_mmio_rd32(LCDC_STATUS_ADDR) < 0) {
            openfw_mmio_wr32(LCDC_STATUS_ADDR, 0x80000000u); /* W1C DONE */
            return;
        }
    }
    openfw_mmio_wr32(LCDC_STATUS_ADDR, 0x80000000u);
}

static inline void lcd_write_word4(uint32_t data_ctrl, uint32_t word)
{
    openfw_mmio_wr32(LCDC_TX_DATA_ADDR, word);
    lcdc_wait_idle();
    openfw_mmio_wr32(LCDC_XFER_CTRL_ADDR, data_ctrl);
    lcdc_wait_done();
}

OPENFW_FASTFUNC static void st7735s_write_cmd(uint8_t cmd)
{
    openfw_mmio_wr32(LCDC_CMD_REG_ADDR, (uint32_t)cmd);
    lcdc_wait_idle();
    openfw_mmio_rmw32(LCDC_XFER_CTRL_ADDR, 0x30Eu, 0x07u);
    lcdc_wait_done();
}

OPENFW_FASTFUNC static void st7735s_write_data(uint32_t data, uint8_t len)
{
    openfw_mmio_wr32(LCDC_TX_DATA_ADDR,  data);
    openfw_mmio_wr32(LCDC_DATA_LEN_ADDR, (uint32_t)(len - 1u));
    lcdc_wait_idle();
    openfw_mmio_rmw32(LCDC_XFER_CTRL_ADDR, 0x0Eu, 0x0Bu);
    lcdc_wait_done();
}

static void st7735s_write_u8(uint8_t val)
{
    st7735s_write_data((uint32_t)val, 1u);
}

static void st7735s_write_bytes(const uint8_t *buf, uint32_t n)
{
    uint32_t i = 0u;
    while ((i + 4u) <= n) {
        uint32_t w = (uint32_t)buf[i]
                   | ((uint32_t)buf[i + 1u] << 8)
                   | ((uint32_t)buf[i + 2u] << 16)
                   | ((uint32_t)buf[i + 3u] << 24);
        st7735s_write_data(w, 4u);
        i += 4u;
    }
    uint32_t rem = n - i;
    if (rem > 0u) {
        uint32_t w = 0u;
        for (uint32_t j = 0u; j < rem; j++) {
            w |= ((uint32_t)buf[i + j] << (j * 8u));
        }
        st7735s_write_data(w, (uint8_t)rem);
    }
}

static inline uint32_t rev16_u32(uint32_t w)
{
#if defined(__arm__) && !defined(OPENFW_HOST_MMIO)
    uint32_t out;
    __asm__("rev16 %0, %1" : "=r"(out) : "r"(w));
    return out;
#else
    return ((w & 0x00FF00FFu) << 8) | ((w & 0xFF00FF00u) >> 8);
#endif
}

static inline uint32_t pack_be16_pair(uint16_t p0, uint16_t p1)
{
    return rev16_u32((uint32_t)p0 | ((uint32_t)p1 << 16));
}

/* Task context only: connects PWM3 to PB17 on first use (BUSY wait). */
static void pwm3_set_duty(uint32_t duty)
{
    int connect_pwm = !s_pwm_inited || !rom_rst_is_released(CRU_RST_PWM);
    if (connect_pwm) {
        if (!rom_rst_is_released(CRU_RST_PWM)) {
            rom_rst_release(CRU_RST_PWM);
        }
        rom_clk_set_src(CRU_CLK_PWM, CRU_CLK_SRC_HOSC24M);
        rom_clk_enable(CRU_CLK_PWM);
        openfw_mmio_wr32(PWM3_CTRL_ADDR, 0x40u);
    }

    if ((openfw_mmio_rd32(PWM3_CTRL_ADDR) & 0x3Fu) != 0x3Fu) {
        openfw_mmio_set32(PWM3_CTRL_ADDR, 0x3Fu);
    }
    for (uint32_t i = 0u; i < LCDC_POLL_LIMIT; i++) {
        if ((openfw_mmio_rd32(PWM3_CTRL_ADDR) & (1u << 28)) == 0u) {
            break;
        }
    }
    openfw_mmio_wr32(PWM3_PERIOD_DUTY_ADDR, (48000u << 16) | duty);
    if (connect_pwm) {
        gpio_set_mux(GPIO_PORT_B, 17u, 5u);
        s_pwm_inited = 1;
    }
}

/*
 * Backlight fade. lcd_backlight_fade() (task context) connects the PWM at the
 * start level and arms a ramp; lcd_backlight_fade_tick() runs from the 1 ms
 * SysTick and only rewrites the PWM3 duty, one step per BL_FADE_STEP_MS.
 * Perceptual curve: level L in 0..1000 moves linearly in time and
 * duty = L^2 * 48000 / 1000^2 (gamma 2), so 100 % -> L 1000, 20 % -> L 447.
 * Reversing a running ramp starts from its current level (no jump).
 * Any lcd_backlight_set() cancels a running ramp; disconnecting the pad at
 * 0 % is left to the caller once lcd_backlight_fading() reports done.
 */
#define BL_FADE_STEP_MS 10u
static volatile uint8_t  s_fade_n;      /* total steps; 0 = idle */
static volatile uint8_t  s_fade_step;
static volatile uint8_t  s_fade_ms;
static volatile int16_t  s_fade_l0, s_fade_l1, s_fade_l; /* s_fade_l: current */
static volatile uint16_t s_fade_duty_end;

static int16_t bl_pct_to_level(uint8_t pct) /* isqrt(pct * 10000) */
{
    uint32_t sq = (uint32_t)pct * 10000u, l = 0u;
    while ((l + 1u) * (l + 1u) <= sq) {
        l++;
    }
    return (int16_t)l;
}

void lcd_backlight_fade(uint8_t from_pct, uint8_t to_pct, uint32_t ms)
{
    int running = s_fade_n != 0u;
    s_fade_n    = 0u;
    from_pct    = (from_pct > 100u) ? 100u : from_pct;
    to_pct      = (to_pct > 100u) ? 100u : to_pct;
    uint32_t n  = ms / BL_FADE_STEP_MS;
    uint32_t l0 = running ? (uint32_t)s_fade_l : (uint32_t)bl_pct_to_level(from_pct);
    s_fade_l0 = s_fade_l = (int16_t)l0;
    s_fade_l1       = bl_pct_to_level(to_pct);
    s_fade_duty_end = (uint16_t)(to_pct * 480u);
    s_fade_step     = 0u;
    s_fade_ms       = 0u;
    pwm3_set_duty(running ? (l0 * l0 * 48u) / 1000u : (uint32_t)from_pct * 480u);
    s_fade_n = (uint8_t)((n == 0u) ? 1u : (n > 255u) ? 255u : n);
}

int lcd_backlight_fading(void)
{
    return s_fade_n != 0u;
}

/* SysTick context: must reside in SRAM (.fast_ramtext). */
OPENFW_FASTFUNC void lcd_backlight_fade_tick(void)
{
    uint32_t n = s_fade_n;
    if (n == 0u || !s_pwm_inited || ++s_fade_ms < BL_FADE_STEP_MS) {
        return;
    }
    if ((openfw_mmio_rd32(PWM3_CTRL_ADDR) & (1u << 28)) != 0u) {
        return; /* previous duty not latched yet: retry next ms */
    }
    s_fade_ms     = 0u;
    uint32_t step = ++s_fade_step;
    uint32_t duty = s_fade_duty_end;
    if (step < n) {
        int32_t l = s_fade_l0 + ((int32_t)s_fade_l1 - s_fade_l0) * (int32_t)step / (int32_t)n;
        s_fade_l  = (int16_t)l;
        duty      = ((uint32_t)l * (uint32_t)l * 48u) / 1000u;
    } else {
        s_fade_n = 0u;
    }
    openfw_mmio_wr32(PWM3_PERIOD_DUTY_ADDR, (48000u << 16) | duty);
}

void lcd_backlight_set(uint8_t percent)
{
    s_fade_n = 0u; /* cancel any ramp */
    if (percent > 100u) {
        percent = 100u;
    }

    if (percent == 0u) {
        /* Preload the output latch before disconnecting PWM from the pad. */
        gpio_write(GPIO_PORT_B, 17u, 0);
        gpio_set_mux(GPIO_PORT_B, 17u, 1u);
        if (s_pwm_inited && rom_rst_is_released(CRU_RST_PWM)) {
            openfw_mmio_clr32(PWM3_CTRL_ADDR, 0x3Fu);
        }
        s_pwm_inited = 0;
        return;
    }
    pwm3_set_duty((uint32_t)percent * 480u);
}

void lcd_shutdown(void)
{
#ifndef OPENFW_HOST_MMIO
    cpu1_ui_stop();
#endif
    lcd_backlight_set(0u);
    st7735s_write_cmd(0x28u); /* DISPOFF */
    st7735s_write_cmd(0x10u); /* SLPIN */
    mdelay(5u);
}

uint64_t lcd_init_begin(void)
{
    /* Release LCDC reset & clock at 24 MHz HOSC (10.6 ms full-screen, ~0.15 ms per 2-column push step) */
    if (!rom_rst_is_released(CRU_RST_LCDC)) {
        rom_rst_release(CRU_RST_LCDC);
    }
    rom_clk_set_src(CRU_CLK_LCDC, CRU_CLK_SRC_HOSC24M);
    rom_clk_div(CRU_CLK_LCDC, 1u);
    rom_clk_enable(CRU_CLK_LCDC);

    /* Configure all 11 LCDC 8080 bus pads (mux=12): PB0..PB5, PB18, PD1..PD3, PD10 */
    for (uint32_t pin = 0u; pin <= 5u; pin++) {
        gpio_set_mux(GPIO_PORT_B, pin, 12u);
    }
    gpio_set_mux(GPIO_PORT_B, 18u, 12u);
    for (uint32_t pin = 1u; pin <= 3u; pin++) {
        gpio_set_mux(GPIO_PORT_D, pin, 12u);
    }
    gpio_set_mux(GPIO_PORT_D, 10u, 12u);

    /* Mandatory pad enable & LCDC crossbar routing (D0..D7, CS#, DC/RS, WR#) */
    openfw_mmio_set32(GPIO_LCD_PAD_EN_ADDR, 0x0000FFD0u);
    openfw_mmio_wr32(LCDC_XBAR0_ADDR,       0xABF1FFFFu);
    openfw_mmio_wr32(LCDC_XBAR1_ADDR,       0x58764029u);
    openfw_mmio_wr32(LCDC_MCU_TIMING_ADDR,  0u);
    openfw_mmio_clr32(LCDC_IF_CTRL_ADDR,    1u); /* 8080 8-bit parallel mode */

    /* Hardware reset LCD via PB10 */
    gpio_set_mux(GPIO_PORT_B, 10u, 1u);
    gpio_write(GPIO_PORT_B, 10u, 1);
    mdelay(10u);
    gpio_write(GPIO_PORT_B, 10u, 0);
    mdelay(10u);
    gpio_write(GPIO_PORT_B, 10u, 1);
    mdelay(120u);

    /* ST7735S SLPOUT requires 120 ms before DISPON; caller may overlap SD init here */
    st7735s_write_cmd(0x11u); /* SLPOUT */
#ifdef OPENFW_HOST_MMIO
    return 0ull;
#else
    return us_timer_now();
#endif
}

#if BOARD_LCD_JD9850
/* Register values this panel needs, observed from its factory firmware: { cmd, len, data... }. */
static const uint8_t s_jd9850_init[] = {
    0xDFu, 2u, 0x98u, 0x50u,                                 /* unlock / controller ID */
    0xDEu, 1u, 0x00u,                                        /* register page 0 */
    0xB2u, 1u, 0x17u,
    0xB7u, 2u, 0x1Eu, 0x1Eu,
    0xB9u, 3u, 0x17u, 0x03u, 0x00u,
    0xBBu, 6u, 0x6Cu, 0x55u, 0xA2u, 0xBBu, 0x7Fu, 0xEFu,
    0xC1u, 5u, 0x22u, 0x1Bu, 0x6Au, 0x1Bu, 0x6Au,
    0xC3u, 8u, 0x01u, 0xA8u, 0xFEu, 0x3Fu, 0x87u, 0xF2u, 0xA4u, 0xA4u,
    0xC4u, 7u, 0x00u, 0x00u, 0x50u, 0x49u, 0x44u, 0x35u, 0x16u,
    0xC8u, 32u,                                              /* gamma */
    0x7Fu, 0x74u, 0x6Cu, 0x68u, 0x29u, 0x2Bu, 0x24u, 0x24u,
    0x20u, 0x1Eu, 0x18u, 0x07u, 0x02u, 0x00u, 0x00u, 0x80u,
    0x3Fu, 0x34u, 0x2Cu, 0x28u, 0x29u, 0x2Bu, 0x24u, 0x24u,
    0x20u, 0x1Eu, 0x18u, 0x07u, 0x02u, 0x00u, 0x00u, 0x80u,
    0xD0u, 4u, 0x06u, 0x84u, 0x98u, 0x0Fu,
    0xD3u, 2u, 0x13u, 0xFFu,
    0xD7u, 2u, 0x6Au, 0xE0u,
    0xDEu, 1u, 0x01u,                                        /* register page 1 */
    0xB2u, 2u, 0x10u, 0xA2u,
    0xB7u, 4u, 0x19u, 0x15u, 0x1Du, 0x20u,
    0xC2u, 3u, 0x16u, 0x00u, 0xEEu,
    0xC5u, 2u, 0x11u, 0x00u,
    0x35u, 1u, 0x00u,                                        /* TEON */
};

static void jd9850_init_finish(void)
{
    for (uint32_t i = 0u; i + 1u < sizeof(s_jd9850_init); i += 2u + s_jd9850_init[i + 1u]) {
        st7735s_write_cmd(s_jd9850_init[i]);
        st7735s_write_bytes(&s_jd9850_init[i + 2u], s_jd9850_init[i + 1u]);
    }
    lcd_set_rotation(0);
    st7735s_write_cmd(0x3Au); /* COLMOD: 16-bit RGB565 */
    st7735s_write_u8(0x05u);
    st7735s_write_cmd(0x11u); /* SLPOUT again, as the factory sequence does */
    mdelay(120u);
    lcd_fill_rect(0u, 0u, LCD_WIDTH, LCD_HEIGHT, 0u); /* no edge snow at DISPON */
    st7735s_write_cmd(0x29u); /* DISPON */
    mdelay(10u);
}
#endif

void lcd_init_finish(uint64_t t_slpout_us)
{
#if !BOARD_LCD_JD9850
    static const uint8_t init_b1[] = { 0x05u, 0x3Au, 0x3Au };
    static const uint8_t init_b3[] = { 0x05u, 0x3Au, 0x3Au, 0x05u, 0x3Au, 0x3Au };
    static const uint8_t init_c0[] = { 0x62u, 0x02u, 0x04u };
    static const uint8_t init_c2[] = { 0x0Du, 0x00u };
    static const uint8_t init_c3[] = { 0x8Du, 0x2Au };
    static const uint8_t init_c4[] = { 0x8Du, 0xEEu };
    static const uint8_t init_e0[] = {
        0x10u, 0x0Eu, 0x02u, 0x03u, 0x0Eu, 0x07u, 0x02u, 0x07u,
        0x0Au, 0x12u, 0x27u, 0x37u, 0x00u, 0x0Du, 0x0Eu, 0x10u,
    };
    static const uint8_t init_e1[] = {
        0x10u, 0x0Eu, 0x03u, 0x03u, 0x0Fu, 0x06u, 0x02u, 0x08u,
        0x0Au, 0x13u, 0x26u, 0x36u, 0x00u, 0x0Du, 0x0Eu, 0x10u,
    };
#endif

#ifdef OPENFW_HOST_MMIO
    (void)t_slpout_us;
    mdelay(120u);
#else
    uint64_t elapsed_us = us_timer_now() - t_slpout_us;
    if (elapsed_us < 120000ull) {
        mdelay((uint32_t)((120000ull - elapsed_us + 999ull) / 1000ull));
    }
#endif

#if BOARD_LCD_JD9850
    jd9850_init_finish();
#else
    st7735s_write_cmd(0xB1u);
    st7735s_write_bytes(init_b1, sizeof(init_b1));
    st7735s_write_cmd(0xB2u);
    st7735s_write_bytes(init_b1, sizeof(init_b1));
    st7735s_write_cmd(0xB3u);
    st7735s_write_bytes(init_b3, sizeof(init_b3));
    st7735s_write_cmd(0xB4u);
    st7735s_write_u8(0x03u);

    st7735s_write_cmd(0xC0u);
    st7735s_write_bytes(init_c0, sizeof(init_c0));
    st7735s_write_cmd(0xC1u);
    st7735s_write_u8(0xC0u);
    st7735s_write_cmd(0xC2u);
    st7735s_write_bytes(init_c2, sizeof(init_c2));
    st7735s_write_cmd(0xC3u);
    st7735s_write_bytes(init_c3, sizeof(init_c3));
    st7735s_write_cmd(0xC4u);
    st7735s_write_bytes(init_c4, sizeof(init_c4));
    st7735s_write_cmd(0xC5u);
    st7735s_write_u8(0x0Eu);

    st7735s_write_cmd(0x21u); /* INVON */

    st7735s_write_cmd(0xE0u);
    st7735s_write_bytes(init_e0, sizeof(init_e0));
    st7735s_write_cmd(0xE1u);
    st7735s_write_bytes(init_e1, sizeof(init_e1));

    st7735s_write_cmd(0x3Au); /* COLMOD: 16-bit RGB565 */
    st7735s_write_u8(0x05u);
    lcd_set_rotation(0);
    /* Clear full 132x162 ST7735S GRAM before DISPON so no edge snow ever shows */
    st7735s_write_cmd(0x2Au);
    st7735s_write_data(pack_be16_pair(0u, 131u), 4u);
    st7735s_write_cmd(0x2Bu);
    st7735s_write_data(pack_be16_pair(0u, 161u), 4u);
    st7735s_write_cmd(0x2Cu);
    const uint32_t data_ctrl = (openfw_mmio_rd32(LCDC_XFER_CTRL_ADDR) & ~0x0Eu) | 0x0Bu;
    openfw_mmio_wr32(LCDC_DATA_LEN_ADDR, 3u);
    for (uint32_t i = 0u; i < (132u * 162u) / 2u; i++) {
        lcd_write_word4(data_ctrl, 0u);
    }
    st7735s_write_cmd(0x29u); /* DISPON */
    mdelay(10u);
#endif
}

void lcd_init(void)
{
    lcd_init_finish(lcd_init_begin());
}

#if BOARD_LCD_JD9850
/* Portrait addressing starts at (0, 0) in the factory firmware. Landscape clears MX, so a
 * controller RAM wider than the 80-column glass would show up as a row offset here. */
#ifndef LCD_JD9850_LANDSCAPE_Y_OFF
#define LCD_JD9850_LANDSCAPE_Y_OFF 0u
#endif

void lcd_set_rotation(int landscape)
{
    st7735s_write_cmd(0x36u); /* MADCTL */
    st7735s_write_u8(landscape ? 0xB0u : 0xD0u); /* MY=1, ML=1, RGB; MV=1 or MX=1 */
    g_lcd_w     = landscape ? LCD_HEIGHT : LCD_WIDTH;
    g_lcd_h     = landscape ? LCD_WIDTH : LCD_HEIGHT;
    g_lcd_x_off = 0u;
    g_lcd_y_off = landscape ? LCD_JD9850_LANDSCAPE_Y_OFF : 0u;
}
#else
void lcd_set_rotation(int landscape)
{
    st7735s_write_cmd(0x36u); /* MADCTL */
    if (landscape) {
        st7735s_write_u8(0xA8u); /* MY=1, MX=0, MV=1, BGR=1 (90 deg CCW -> 160x80) */
        g_lcd_w     = 160u;
        g_lcd_h     = 80u;
        g_lcd_x_off = 1u; /* 162-col GRAM -> 1 px margin on left/right */
        g_lcd_y_off = 26u;
    } else {
        st7735s_write_u8(0xC8u); /* MY=1, MX=1, MV=0, BGR=1 (portrait -> 80x160) */
        g_lcd_w     = LCD_WIDTH;
        g_lcd_h     = LCD_HEIGHT;
        g_lcd_x_off = 26u;
        g_lcd_y_off = 1u; /* 162-row GRAM -> 1 px margin on top/bottom */
    }
}
#endif

/*
 * Landscape horizontal hardware scroll (ST7735S VSCRDEF 33h / VSCSAD 37h).
 *
 * The ST7735S "vertical" scroll rotates the 162 gate lines of GRAM. With
 * MADCTL MV=1 those gate lines are addressed by CASET, i.e. they run along the
 * landscape X axis: column address a = x + 1 holds logical column x, and the
 * two addresses 0 and 161 are hidden margin lines (cleared at init).
 *
 * lcd_hscroll_set(off) makes screen column x show address (x + 1 + off) % 162,
 * so increasing off moves the picture left. MADCTL MY=1 reverses gate order
 * relative to CASET, so the controller start address is 162 - off.
 * Build with -DLCD_HSCROLL_SSA_INVERT=0 if a panel scrolls the other way.
 */
#ifndef LCD_HSCROLL_SSA_INVERT
#define LCD_HSCROLL_SSA_INVERT 1
#endif

OPENFW_FASTFUNC void lcd_hscroll_set(uint16_t offset)
{
    static uint8_t s_defined;
    offset = (uint16_t)(offset % LCD_HSCROLL_LINES);
    if (!s_defined) {
        s_defined = 1u;
        st7735s_write_cmd(0x33u); /* VSCRDEF: TFA=0, VSA=162, BFA=0 */
        st7735s_write_data(pack_be16_pair(0u, LCD_HSCROLL_LINES), 4u);
        st7735s_write_data(pack_be16_pair(0u, 0u) & 0xFFFFu, 2u);
    }
    uint16_t ssa = offset;
    if (LCD_HSCROLL_SSA_INVERT && ssa != 0u) {
        ssa = (uint16_t)(LCD_HSCROLL_LINES - ssa);
    }
    st7735s_write_cmd(0x37u); /* VSCSAD */
    st7735s_write_data(pack_be16_pair(ssa, 0u) & 0xFFFFu, 2u);
}

uint16_t lcd_get_width(void)
{
    return g_lcd_w;
}

uint16_t lcd_get_height(void)
{
    return g_lcd_h;
}

OPENFW_FASTFUNC void lcd_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint16_t xs = (uint16_t)(x0 + g_lcd_x_off);
    uint16_t xe = (uint16_t)(x1 + g_lcd_x_off);
    uint16_t ys = (uint16_t)(y0 + g_lcd_y_off);
    uint16_t ye = (uint16_t)(y1 + g_lcd_y_off);

    st7735s_write_cmd(0x2Au); /* CASET */
    st7735s_write_data(pack_be16_pair(xs, xe), 4u);

    st7735s_write_cmd(0x2Bu); /* RASET */
    st7735s_write_data(pack_be16_pair(ys, ye), 4u);

    st7735s_write_cmd(0x2Cu); /* RAMWR */
}

void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    if (w == 0u || h == 0u || x >= g_lcd_w || y >= g_lcd_h) {
        return;
    }
    uint32_t x1 = (uint32_t)x + (uint32_t)w - 1u;
    uint32_t y1 = (uint32_t)y + (uint32_t)h - 1u;
    if (x1 >= g_lcd_w) x1 = (uint32_t)g_lcd_w - 1u;
    if (y1 >= g_lcd_h) y1 = (uint32_t)g_lcd_h - 1u;

    lcd_set_window(x, y, (uint16_t)x1, (uint16_t)y1);
    uint32_t total = (x1 - (uint32_t)x + 1u) * (y1 - (uint32_t)y + 1u);
    uint32_t pair  = pack_be16_pair(color, color);
    const uint32_t data_ctrl = (openfw_mmio_rd32(LCDC_XFER_CTRL_ADDR) & ~0x0Eu) | 0x0Bu;
    openfw_mmio_wr32(LCDC_DATA_LEN_ADDR, 3u);
    while (total >= 2u) {
        lcd_write_word4(data_ctrl, pair);
        total -= 2u;
    }
    if (total != 0u) {
        st7735s_write_data(pair & 0xFFFFu, 2u);
    }
}

OPENFW_FASTFUNC void lcd_blit_rgb565(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *pixels)
{
    lcd_blit_rgb565_stride(x, y, w, h, pixels, w);
}

OPENFW_FASTFUNC void lcd_blit_rgb565_stride(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                            const uint16_t *pixels, uint16_t stride)
{
    if (w == 0u || h == 0u || !pixels || x >= g_lcd_w || y >= g_lcd_h) {
        return;
    }
    uint32_t max_w = (uint32_t)g_lcd_w - (uint32_t)x;
    uint32_t max_h = (uint32_t)g_lcd_h - (uint32_t)y;
    if (w > max_w) w = (uint16_t)max_w;
    if (h > max_h) h = (uint16_t)max_h;

    lcd_set_window(x, y, (uint16_t)(x + w - 1u), (uint16_t)(y + h - 1u));
    /* Each RAMWR window uses one data-transfer mode. Stream pixel pairs
     * across row boundaries so even an odd-width window has only one tail. */
    const uint32_t data_ctrl = (openfw_mmio_rd32(LCDC_XFER_CTRL_ADDR) & ~0x0Eu) | 0x0Bu;
    openfw_mmio_wr32(LCDC_DATA_LEN_ADDR, 3u);
    uint16_t pending = 0u;
    int have_pending = 0;
    for (uint16_t row = 0u; row < h; row++) {
        const uint16_t *line = pixels + (uint32_t)row * stride;
        uint32_t i = 0u;
        if (have_pending) {
            lcd_write_word4(data_ctrl, pack_be16_pair(pending, line[i++]));
            have_pending = 0;
        }
        if ((((uintptr_t)(line + i)) & 3u) == 0u) {
            const uint32_t *wp = (const uint32_t *)(const void *)(line + i);
            uint32_t pairs = ((uint32_t)w - i) >> 1;
            for (uint32_t k = 0u; k < pairs; k++) {
                lcd_write_word4(data_ctrl, rev16_u32(wp[k]));
            }
            i += pairs << 1;
        } else {
            for (; i + 1u < w; i += 2u) {
                lcd_write_word4(data_ctrl, pack_be16_pair(line[i], line[i + 1u]));
            }
        }
        if (i < w) {
            pending = line[i];
            have_pending = 1;
        }
    }
    if (have_pending) {
        st7735s_write_data(pack_be16_pair(pending, 0u) & 0xFFFFu, 2u);
    }
}

static inline uint16_t rgb565_scale(uint16_t c, uint8_t alpha)
{
    if (alpha >= 255u) {
        return c;
    }
    if (alpha == 0u || c == 0u) {
        return 0u;
    }
    uint32_t a = (uint32_t)alpha + 1u;
    uint32_t r = (((uint32_t)(c >> 11) & 0x1Fu) * a) >> 8;
    uint32_t g = (((uint32_t)(c >> 5)  & 0x3Fu) * a) >> 8;
    uint32_t b = (((uint32_t)c         & 0x1Fu) * a) >> 8;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

void lcd_blit_rgb565_alpha(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           const uint16_t *pixels, uint8_t alpha)
{
    if (w == 0u || h == 0u || !pixels || x >= g_lcd_w || y >= g_lcd_h) {
        return;
    }
    if (alpha == 0u) {
        lcd_fill_rect(x, y, w, h, 0u);
        return;
    }
    if (alpha == 255u) {
        lcd_blit_rgb565(x, y, w, h, pixels);
        return;
    }
    uint16_t stride = w;
    uint32_t max_w = (uint32_t)g_lcd_w - (uint32_t)x;
    uint32_t max_h = (uint32_t)g_lcd_h - (uint32_t)y;
    if (w > max_w) w = (uint16_t)max_w;
    if (h > max_h) h = (uint16_t)max_h;

    lcd_set_window(x, y, (uint16_t)(x + w - 1u), (uint16_t)(y + h - 1u));
    const uint32_t data_ctrl = (openfw_mmio_rd32(LCDC_XFER_CTRL_ADDR) & ~0x0Eu) | 0x0Bu;
    openfw_mmio_wr32(LCDC_DATA_LEN_ADDR, 3u);
    uint16_t pending = 0u;
    int have_pending = 0;
    for (uint16_t row = 0u; row < h; row++) {
        const uint16_t *line = pixels + (uint32_t)row * stride;
        uint32_t i = 0u;
        if (have_pending) {
            uint16_t p1 = rgb565_scale(line[i++], alpha);
            lcd_write_word4(data_ctrl, pack_be16_pair(pending, p1));
            have_pending = 0;
        }
        for (; i + 1u < w; i += 2u) {
            uint16_t p0 = rgb565_scale(line[i], alpha);
            uint16_t p1 = rgb565_scale(line[i + 1u], alpha);
            lcd_write_word4(data_ctrl, pack_be16_pair(p0, p1));
        }
        if (i < w) {
            pending = rgb565_scale(line[i], alpha);
            have_pending = 1;
        }
    }
    if (have_pending) {
        st7735s_write_data(pack_be16_pair(pending, 0u) & 0xFFFFu, 2u);
    }
}

/* Compact 5x7 ASCII bitmap font (0x20..0x7E): bit0=top row, bit6=bottom row */
static const uint8_t FONT5X7[95][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, /* ' ' */
    {0x00, 0x00, 0x5F, 0x00, 0x00}, /* '!' */
    {0x00, 0x07, 0x00, 0x07, 0x00}, /* '"' */
    {0x14, 0x7F, 0x14, 0x7F, 0x14}, /* '#' */
    {0x24, 0x2A, 0x7F, 0x2A, 0x12}, /* '$' */
    {0x23, 0x13, 0x08, 0x64, 0x62}, /* '%' */
    {0x36, 0x49, 0x55, 0x22, 0x50}, /* '&' */
    {0x00, 0x05, 0x03, 0x00, 0x00}, /* ''' */
    {0x00, 0x1C, 0x22, 0x41, 0x00}, /* '(' */
    {0x00, 0x41, 0x22, 0x1C, 0x00}, /* ')' */
    {0x08, 0x2A, 0x1C, 0x2A, 0x08}, /* '*' */
    {0x08, 0x08, 0x3E, 0x08, 0x08}, /* '+' */
    {0x00, 0x50, 0x30, 0x00, 0x00}, /* ',' */
    {0x08, 0x08, 0x08, 0x08, 0x08}, /* '-' */
    {0x00, 0x60, 0x60, 0x00, 0x00}, /* '.' */
    {0x20, 0x10, 0x08, 0x04, 0x02}, /* '/' */
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, /* '0' */
    {0x00, 0x42, 0x7F, 0x40, 0x00}, /* '1' */
    {0x42, 0x61, 0x51, 0x49, 0x46}, /* '2' */
    {0x21, 0x41, 0x45, 0x4B, 0x31}, /* '3' */
    {0x18, 0x14, 0x12, 0x7F, 0x10}, /* '4' */
    {0x27, 0x45, 0x45, 0x45, 0x39}, /* '5' */
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, /* '6' */
    {0x01, 0x71, 0x09, 0x05, 0x03}, /* '7' */
    {0x36, 0x49, 0x49, 0x49, 0x36}, /* '8' */
    {0x06, 0x49, 0x49, 0x29, 0x1E}, /* '9' */
    {0x00, 0x36, 0x36, 0x00, 0x00}, /* ':' */
    {0x00, 0x56, 0x36, 0x00, 0x00}, /* ';' */
    {0x00, 0x08, 0x14, 0x22, 0x41}, /* '<' */
    {0x14, 0x14, 0x14, 0x14, 0x14}, /* '=' */
    {0x41, 0x22, 0x14, 0x08, 0x00}, /* '>' */
    {0x02, 0x01, 0x51, 0x09, 0x06}, /* '?' */
    {0x32, 0x49, 0x79, 0x41, 0x3E}, /* '@' */
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, /* 'A' */
    {0x7F, 0x49, 0x49, 0x49, 0x36}, /* 'B' */
    {0x3E, 0x41, 0x41, 0x41, 0x22}, /* 'C' */
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, /* 'D' */
    {0x7F, 0x49, 0x49, 0x49, 0x41}, /* 'E' */
    {0x7F, 0x09, 0x09, 0x01, 0x01}, /* 'F' */
    {0x3E, 0x41, 0x41, 0x51, 0x32}, /* 'G' */
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, /* 'H' */
    {0x00, 0x41, 0x7F, 0x41, 0x00}, /* 'I' */
    {0x20, 0x40, 0x41, 0x3F, 0x01}, /* 'J' */
    {0x7F, 0x08, 0x14, 0x22, 0x41}, /* 'K' */
    {0x7F, 0x40, 0x40, 0x40, 0x40}, /* 'L' */
    {0x7F, 0x02, 0x04, 0x02, 0x7F}, /* 'M' */
    {0x7F, 0x04, 0x08, 0x10, 0x7F}, /* 'N' */
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, /* 'O' */
    {0x7F, 0x09, 0x09, 0x09, 0x06}, /* 'P' */
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, /* 'Q' */
    {0x7F, 0x09, 0x19, 0x29, 0x46}, /* 'R' */
    {0x46, 0x49, 0x49, 0x49, 0x31}, /* 'S' */
    {0x01, 0x01, 0x7F, 0x01, 0x01}, /* 'T' */
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, /* 'U' */
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, /* 'V' */
    {0x7F, 0x20, 0x18, 0x20, 0x7F}, /* 'W' */
    {0x63, 0x14, 0x08, 0x14, 0x63}, /* 'X' */
    {0x03, 0x04, 0x78, 0x04, 0x03}, /* 'Y' */
    {0x61, 0x51, 0x49, 0x45, 0x43}, /* 'Z' */
    {0x00, 0x00, 0x7F, 0x41, 0x41}, /* '[' */
    {0x02, 0x04, 0x08, 0x10, 0x20}, /* '\' */
    {0x41, 0x41, 0x7F, 0x00, 0x00}, /* ']' */
    {0x04, 0x02, 0x01, 0x02, 0x04}, /* '^' */
    {0x40, 0x40, 0x40, 0x40, 0x40}, /* '_' */
    {0x00, 0x01, 0x02, 0x04, 0x00}, /* '`' */
    {0x20, 0x54, 0x54, 0x54, 0x78}, /* 'a' */
    {0x7F, 0x48, 0x44, 0x44, 0x38}, /* 'b' */
    {0x38, 0x44, 0x44, 0x44, 0x20}, /* 'c' */
    {0x38, 0x44, 0x44, 0x48, 0x7F}, /* 'd' */
    {0x38, 0x54, 0x54, 0x54, 0x18}, /* 'e' */
    {0x08, 0x7E, 0x09, 0x01, 0x02}, /* 'f' */
    {0x08, 0x14, 0x54, 0x54, 0x3C}, /* 'g' */
    {0x7F, 0x08, 0x04, 0x04, 0x78}, /* 'h' */
    {0x00, 0x44, 0x7D, 0x40, 0x00}, /* 'i' */
    {0x20, 0x40, 0x44, 0x3D, 0x00}, /* 'j' */
    {0x00, 0x7F, 0x10, 0x28, 0x44}, /* 'k' */
    {0x00, 0x41, 0x7F, 0x40, 0x00}, /* 'l' */
    {0x7C, 0x04, 0x18, 0x04, 0x78}, /* 'm' */
    {0x7C, 0x08, 0x04, 0x04, 0x78}, /* 'n' */
    {0x38, 0x44, 0x44, 0x44, 0x38}, /* 'o' */
    {0x7C, 0x14, 0x14, 0x14, 0x08}, /* 'p' */
    {0x08, 0x14, 0x14, 0x18, 0x7C}, /* 'q' */
    {0x7C, 0x08, 0x04, 0x04, 0x08}, /* 'r' */
    {0x48, 0x54, 0x54, 0x54, 0x20}, /* 's' */
    {0x04, 0x3F, 0x44, 0x40, 0x20}, /* 't' */
    {0x3C, 0x40, 0x40, 0x20, 0x7C}, /* 'u' */
    {0x1C, 0x20, 0x40, 0x20, 0x1C}, /* 'v' */
    {0x3C, 0x40, 0x30, 0x40, 0x3C}, /* 'w' */
    {0x44, 0x28, 0x10, 0x28, 0x44}, /* 'x' */
    {0x0C, 0x50, 0x50, 0x50, 0x3C}, /* 'y' */
    {0x44, 0x64, 0x54, 0x4C, 0x44}, /* 'z' */
    {0x00, 0x08, 0x36, 0x41, 0x00}, /* '{' */
    {0x00, 0x00, 0x7F, 0x00, 0x00}, /* '|' */
    {0x00, 0x41, 0x36, 0x08, 0x00}, /* '}' */
    {0x08, 0x08, 0x2A, 0x1C, 0x08}, /* '~' -> arrow */
};

void lcd_draw_char(uint16_t x, uint16_t y, char c, uint16_t fg, uint16_t bg)
{
    if ((uint32_t)x + 6u > (uint32_t)g_lcd_w || (uint32_t)y + 8u > (uint32_t)g_lcd_h) {
        return;
    }
    uint8_t uc = (uint8_t)c;
    if (uc < 0x20u || uc > 0x7Eu) {
        uc = '?';
    }
    const uint8_t *cols = FONT5X7[uc - 0x20u];

    lcd_set_window(x, y, (uint16_t)(x + 5u), (uint16_t)(y + 7u));
    const uint32_t data_ctrl = (openfw_mmio_rd32(LCDC_XFER_CTRL_ADDR) & ~0x0Eu) | 0x0Bu;
    openfw_mmio_wr32(LCDC_DATA_LEN_ADDR, 3u);
    for (uint16_t row = 0u; row < 8u; row++) {
        uint16_t row_px[6];
        for (uint16_t col = 0u; col < 5u; col++) {
            uint8_t on = (row < 7u) ? (uint8_t)((cols[col] >> row) & 1u) : 0u;
            row_px[col] = on ? fg : bg;
        }
        row_px[5] = bg;
        lcd_write_word4(data_ctrl, pack_be16_pair(row_px[0], row_px[1]));
        lcd_write_word4(data_ctrl, pack_be16_pair(row_px[2], row_px[3]));
        lcd_write_word4(data_ctrl, pack_be16_pair(row_px[4], row_px[5]));
    }
}

void lcd_draw_str(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg)
{
    if (!s) {
        return;
    }
    uint32_t cx = x;
    while (*s != '\0' && cx + 6u <= (uint32_t)g_lcd_w) {
        lcd_draw_char((uint16_t)cx, y, *s++, fg, bg);
        cx += 6u;
    }
}

void lcd_draw_char_2x(uint16_t x, uint16_t y, char c, uint16_t fg, uint16_t bg)
{
    if ((uint32_t)x + 12u > (uint32_t)g_lcd_w || (uint32_t)y + 16u > (uint32_t)g_lcd_h) {
        return;
    }
    uint8_t uc = (uint8_t)c;
    if (uc < 0x20u || uc > 0x7Eu) {
        uc = '?';
    }
    const uint8_t *cols = FONT5X7[uc - 0x20u];

    lcd_set_window(x, y, (uint16_t)(x + 11u), (uint16_t)(y + 15u));
    const uint32_t data_ctrl = (openfw_mmio_rd32(LCDC_XFER_CTRL_ADDR) & ~0x0Eu) | 0x0Bu;
    openfw_mmio_wr32(LCDC_DATA_LEN_ADDR, 3u);
    for (uint16_t row = 0u; row < 8u; row++) {
        uint16_t px[6];
        for (uint16_t col = 0u; col < 5u; col++) {
            uint8_t on = (row < 7u) ? (uint8_t)((cols[col] >> row) & 1u) : 0u;
            px[col] = on ? fg : bg;
        }
        px[5] = bg;
        for (int dup = 0; dup < 2; dup++) {
            for (int col = 0; col < 6; col++) {
                lcd_write_word4(data_ctrl, pack_be16_pair(px[col], px[col]));
            }
        }
    }
}

void lcd_draw_str_2x(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg)
{
    if (!s) {
        return;
    }
    uint32_t cx = x;
    while (*s != '\0' && cx + 12u <= (uint32_t)g_lcd_w) {
        lcd_draw_char_2x((uint16_t)cx, y, *s++, fg, bg);
        cx += 12u;
    }
}

void lcd_draw_u32(uint16_t x, uint16_t y, uint32_t v, uint16_t fg, uint16_t bg)
{
    char buf[12];
    int i = 0;
    if (v == 0u) {
        lcd_draw_char(x, y, '0', fg, bg);
        return;
    }
    while (v > 0u && i < 11) {
        buf[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    uint32_t cx = x;
    while (i > 0 && cx + 6u <= (uint32_t)g_lcd_w) {
        lcd_draw_char((uint16_t)cx, y, buf[--i], fg, bg);
        cx += 6u;
    }
}

void lcd_draw_hex(uint16_t x, uint16_t y, uint32_t v, uint8_t digits, uint16_t fg, uint16_t bg)
{
    static const char hex[] = "0123456789ABCDEF";
    if (digits > 8u) {
        digits = 8u;
    }
    uint32_t cx = x;
    for (int d = (int)digits - 1; d >= 0 && cx + 6u <= (uint32_t)g_lcd_w; d--) {
        lcd_draw_char((uint16_t)cx, y, hex[(v >> (d * 4)) & 0xFu], fg, bg);
        cx += 6u;
    }
}
