/*
 * E2E Host Probe: UI & Fonts Base (LVGL 160x80 framebuffer + PUA glyph cmaps + 18-lang audit)
 * Compiles with or without -DOPENFW_BT_BLUEDROID=1.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board_config.h"
#include "sl6801_regs.h"
#include "openfw.h"
#include "openfw_ui.h"
#include "openfw_i18n.h"
#include "ui_port.h"
#include "eez/screens.h"
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
#include "openfw_i18n_bt.h"
#endif

extern const lv_font_t ui_font_sm;
extern const lv_font_t ui_font_md;
extern const lv_font_t ui_font_lg;
extern void lcd_set_rotation(int rot);

/* Minimal LCDC 8080 160x80 framebuffer mock (exact copy of test_ui_render.c semantics) */
#define GRAM_LINES 162
static uint16_t g_gram[80][GRAM_LINES];
static uint16_t g_fb[80][160];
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
static uint32_t s_now = 1000u;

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
        if (!g_have_hi) { g_pix_hi = b; g_have_hi = 1; }
        else {
            uint16_t px = (uint16_t)(((uint16_t)g_pix_hi << 8) | b);
            g_have_hi = 0;
            int ly = (int)g_cy - 26;
            if (g_cx < GRAM_LINES && ly >= 0 && ly < 80) {
                g_gram[ly][g_cx] = px;
                for (int x = 0; x < 160; x++) {
                    if (shown_addr(x) == g_cx) g_fb[ly][x] = px;
                }
            }
            if (++g_cx > g_x1) { g_cx = g_x0; if (++g_cy > g_y1) g_cy = g_y0; }
        }
        return;
    }
    if (g_nparam < 8) g_params[g_nparam++] = b;
    if (g_cmd == 0x2Au && g_nparam == 4) { g_x0 = (uint16_t)((g_params[0]<<8)|g_params[1]); g_x1 = (uint16_t)((g_params[2]<<8)|g_params[3]); }
    else if (g_cmd == 0x2Bu && g_nparam == 4) { g_y0 = (uint16_t)((g_params[0]<<8)|g_params[1]); g_y1 = (uint16_t)((g_params[2]<<8)|g_params[3]); }
    else if (g_cmd == 0x36u && g_nparam == 1) { g_madctl = g_params[0]; }
    else if (g_cmd == 0x37u && g_nparam == 2) { g_ssa = (uint16_t)((g_params[0]<<8)|g_params[1]); mock_refresh_fb(); }
}

uint32_t openfw_mmio_rd32(uint32_t addr) { return (addr == LCDC_STATUS_ADDR) ? 0x80000000u : 0u; }
void openfw_mmio_wr32(uint32_t addr, uint32_t val)
{
    if (addr == LCDC_CMD_REG_ADDR) g_cmd = (uint8_t)(val & 0xFFu);
    else if (addr == LCDC_TX_DATA_ADDR) g_tx_data = val;
    else if (addr == LCDC_DATA_LEN_ADDR) g_data_len = (val & 0xFFu) + 1u;
    else if (addr == LCDC_XFER_CTRL_ADDR) {
        if ((val & 0x0Fu) == 0x07u) { g_nparam = 0; g_ramwr = (g_cmd == 0x2Cu); g_have_hi = 0; if (g_ramwr) { g_cx = g_x0; g_cy = g_y0; } }
        else if ((val & 0x0Fu) == 0x0Bu) { for (uint32_t i = 0; i < g_data_len && i < 4u; i++) mock_put_byte((uint8_t)((g_tx_data >> (i*8u)) & 0xFFu)); }
    }
}
uint32_t millis(void) { return s_now; }
void mdelay(uint32_t ms) { (void)ms; }
void rom_clk_enable(uint32_t c) { (void)c; }
void rom_clk_div(uint32_t c, uint32_t d) { (void)c;(void)d; }
void rom_clk_set_src(uint32_t c, uint32_t s) { (void)c;(void)s; }
void rom_rst_release(uint32_t r) { (void)r; }
int  rom_rst_is_released(uint32_t r) { (void)r; return 1; }

static void render_and_pump(ui_screen_id_t scr, const ui_model_t *m)
{
    ui_render_screen(scr, m);
    for (int f = 0; f < 14; f++) { s_now += 16u; ui_port_task_handler(); }
}

static void print_json_str(const char *s)
{
    putchar('"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            if (*p == '"' || *p == '\\') printf("\\%c", *p);
            else if (*p < 0x20u) printf("\\u%04x", (unsigned)*p);
            else putchar((int)*p);
        }
    }
    putchar('"');
}

static uint32_t next_utf8(const char **p)
{
    const unsigned char *s = (const unsigned char *)*p;
    uint32_t c = s[0];
    if (c < 0x80u) { *p += 1; return c; }
    if ((c & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) { *p += 2; return ((c & 0x1Fu) << 6) | (s[1] & 0x3Fu); }
    if ((c & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) {
        *p += 3; return ((c & 0x0Fu) << 12) | ((s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu);
    }
    if ((c & 0xF8u) == 0xF0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) {
        *p += 4; return ((c & 0x07u) << 18) | ((s[1] & 0x3Fu) << 12) | ((s[2] & 0x3Fu) << 6) | (s[3] & 0x3Fu);
    }
    *p += 1;
    return 0xFFFDu;
}

static uint16_t lv_color_to_rgb565(lv_color_t c)
{
    return (uint16_t)(((c.red >> 3) << 11) | ((c.green >> 2) << 5) | (c.blue >> 3));
}

static int count_fb_color_in_rect(int x0, int y0, int x1, int y1, uint16_t col)
{
    int cnt = 0;
    for (int y = y0; y <= y1; y++) {
        if (y < 0 || y >= 80) continue;
        for (int x = x0; x <= x1; x++) {
            if (x < 0 || x >= 160) continue;
            if (g_fb[y][x] == col) cnt++;
        }
    }
    return cnt;
}

static void init_base_model(ui_model_t *m)
{
    memset(m, 0, sizeof(*m));
    ui_settings_defaults(&m->cfg);
    m->now = (rtc_datetime_t){ 2026u, 11u, 30u, 0u, 14u, 32u, 0u };
    m->batt_pct = 85u;
    m->batt_mv = 4020u;
    m->sd_ok = 1;
    m->sd_total_mb = 4096u;
    m->sd_free_sec = 36000u;
    snprintf(m->bt_name, sizeof(m->bt_name), "Zirmeto_1D");
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    lcd_set_rotation(1);
    ui_port_init();
    const char *cmd = argv[1];

    if (strcmp(cmd, "fonts") == 0) {
        printf("{\"sm\":[");
        for (uint32_t cp = 0xE000u; cp <= 0xE009u; cp++) {
            lv_font_glyph_dsc_t d;
            memset(&d, 0, sizeof(d));
            bool ok = lv_font_get_glyph_dsc(&ui_font_sm, &d, cp, 0u);
            if (cp > 0xE000u) putchar(',');
            printf("{\"cp\":%u,\"ok\":%d,\"w\":%u,\"h\":%u,\"adv\":%u}",
                   (unsigned)cp, ok ? 1 : 0, (unsigned)d.box_w, (unsigned)d.box_h, (unsigned)d.adv_w);
        }
        printf("],\"md\":[");
        for (uint32_t cp = 0xE000u; cp <= 0xE009u; cp++) {
            lv_font_glyph_dsc_t d;
            memset(&d, 0, sizeof(d));
            bool ok = lv_font_get_glyph_dsc(&ui_font_md, &d, cp, 0u);
            int mid_aa = 0, full_aa = 0;
            if (ok && d.box_w > 0 && d.box_h > 0) {
                lv_draw_buf_t dbuf;
                uint8_t raw[64 * 64];
                memset(raw, 0, sizeof(raw));
                lv_draw_buf_init(&dbuf, d.box_w, d.box_h, LV_COLOR_FORMAT_A8, d.box_w, raw, sizeof(raw));
                const lv_draw_buf_t *res_buf = (const lv_draw_buf_t *)lv_font_get_glyph_bitmap(&d, &dbuf);
                if (res_buf && res_buf->data) {
                    const uint8_t *px = (const uint8_t *)res_buf->data;
                    uint32_t stride = res_buf->header.stride ? res_buf->header.stride : d.box_w;
                    for (uint32_t y = 0; y < d.box_h; y++) {
                        for (uint32_t x = 0; x < d.box_w; x++) {
                            uint8_t v = px[y * stride + x];
                            if (v == 255u) full_aa++;
                            else if (v > 0u) mid_aa++;
                        }
                    }
                }
            }
            if (cp > 0xE000u) putchar(',');
            printf("{\"cp\":%u,\"ok\":%d,\"w\":%u,\"h\":%u,\"adv\":%u,\"mid_aa\":%d,\"full_aa\":%d}",
                   (unsigned)cp, ok ? 1 : 0, (unsigned)d.box_w, (unsigned)d.box_h, (unsigned)d.adv_w, mid_aa, full_aa);
        }
        /* Also test sparse cmap high-bit codepoints */
        static const uint32_t sp[] = { 0x0218u, 0x2713u, 0x041Au, 0x010Cu, 0x00F6u, 0xE000u, 0xE006u };
        printf("],\"sparse\":[");
        for (size_t i = 0; i < sizeof(sp)/sizeof(sp[0]); i++) {
            lv_font_glyph_dsc_t d;
            bool ok = lv_font_get_glyph_dsc(&ui_font_md, &d, sp[i], 0u);
            if (i > 0) putchar(',');
            printf("{\"cp\":%u,\"ok\":%d,\"w\":%u}", (unsigned)sp[i], ok ? 1 : 0, (unsigned)d.box_w);
        }
        puts("]}");
        return 0;
    }

    if (strcmp(cmd, "i18n_audit") == 0) {
        int empty_cnt = 0;
        int missing_sm = 0, missing_md = 0;
        int first_bad_lang = -1, first_bad_id = -1;
        uint32_t first_bad_cp = 0u;
        for (int lang = 0; lang < UI_LANG_COUNT; lang++) {
            for (int id = 0; id < UI_STR_COUNT; id++) {
                const char *s = ui_tr_lang((uint8_t)lang, (ui_str_id_t)id);
                if (!s || s[0] == '\0') { empty_cnt++; continue; }
                const char *p = s;
                while (*p) {
                    uint32_t cp = next_utf8(&p);
                    if (cp == ' ' || cp == '\n' || cp == '\r' || cp == '\t') continue;
                    lv_font_glyph_dsc_t d;
                    if (!lv_font_get_glyph_dsc(&ui_font_sm, &d, cp, 0u)) {
                        missing_sm++;
                        if (first_bad_lang < 0) { first_bad_lang = lang; first_bad_id = id; first_bad_cp = cp; }
                    }
                    if (!lv_font_get_glyph_dsc(&ui_font_md, &d, cp, 0u)) {
                        missing_md++;
                        if (first_bad_lang < 0) { first_bad_lang = lang; first_bad_id = id; first_bad_cp = cp; }
                    }
                }
            }
        }
        printf("{\"lang_count\":%d,\"str_count\":%d,\"empty\":%d,\"missing_sm\":%d,\"missing_md\":%d,"
               "\"first_bad\":[%d,%d,%u]}\n",
               UI_LANG_COUNT, UI_STR_COUNT, empty_cnt, missing_sm, missing_md,
               first_bad_lang, first_bad_id, (unsigned)first_bad_cp);
        return 0;
    }

    if (strcmp(cmd, "home") == 0) {
        /* args: sd_ok books music focus bt_bg_state bt_xfer_up bt_xfer_total bt_pct bt_pending bt_unsynced bt_auto_sync */
        ui_model_t m;
        init_base_model(&m);
        if (argc > 2) m.sd_ok       = atoi(argv[2]);
        if (argc > 3) m.books_count = (uint16_t)atoi(argv[3]);
        if (argc > 4) m.music_count = (uint16_t)atoi(argv[4]);
        if (argc > 5) m.home_focus  = (uint8_t)atoi(argv[5]);
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        if (argc > 6)  m.bt_bg_state       = (uint8_t)atoi(argv[6]);
        if (argc > 7)  m.bt_xfer_up        = (uint8_t)atoi(argv[7]);
        if (argc > 8)  m.bt_xfer_total     = (uint32_t)strtoul(argv[8], NULL, 0);
        if (argc > 9)  m.bt_pct            = (uint8_t)atoi(argv[9]);
        if (argc > 10) m.bt_sync_pending   = (uint8_t)atoi(argv[10]);
        if (argc > 11) m.bt_unsynced_count = (uint8_t)atoi(argv[11]);
        if (argc > 12) m.bt_auto_sync      = (uint8_t)atoi(argv[12]);
        if (m.bt_bg_state == UI_BT_BG_XFER) {
            snprintf(m.bt_xfer_name, sizeof(m.bt_xfer_name), "REC_0042.wav");
            m.bt_xfer_done = (m.bt_xfer_total * m.bt_pct) / 100u;
        }
#endif
        render_and_pump(UI_SCR_HOME, &m);
        lv_obj_update_layout(objects.home);

        lv_obj_t *tiles[6]   = { objects.home_tile_0, objects.home_tile_1, objects.home_tile_2,
                                 objects.home_tile_3, objects.home_tile_4, objects.home_tile_5 };
        lv_obj_t *ics[6]     = { objects.home_tile_ic_0, objects.home_tile_ic_1, objects.home_tile_ic_2,
                                 objects.home_tile_ic_3, objects.home_tile_ic_4, objects.home_tile_ic_5 };
        lv_obj_t *lbls[6]    = { objects.home_tile_lbl_0, objects.home_tile_lbl_1, objects.home_tile_lbl_2,
                                 objects.home_tile_lbl_3, objects.home_tile_lbl_4, objects.home_tile_lbl_5 };
        lv_obj_t *titles[6]  = { objects.home_detail_0_0, objects.home_detail_1_0, objects.home_detail_2_0,
                                 objects.home_detail_3_0, objects.home_detail_4_0, objects.home_detail_5_0 };
        lv_obj_t *details[6] = { objects.home_detail_0_1, objects.home_detail_1_1, objects.home_detail_2_1,
                                 objects.home_detail_3_1, objects.home_detail_4_1, objects.home_detail_5_1 };

        int vis_n = 0;
        for (int i = 0; i < 6; i++) {
            if (!lv_obj_has_flag(tiles[i], LV_OBJ_FLAG_HIDDEN)) vis_n++;
        }
        int strip_scroll_x = lv_obj_get_scroll_x(objects.home_strip);

        printf("{\"vis_n\":%d,\"strip_scroll_x\":%d,\"tiles\":[", vis_n, strip_scroll_x);
        for (int i = 0; i < 6; i++) {
            int hid = lv_obj_has_flag(tiles[i], LV_OBJ_FLAG_HIDDEN) ? 1 : 0;
            lv_area_t ta;
            lv_obj_get_coords(tiles[i], &ta);
            int tx = (int)ta.x1;
            int ty = (int)ta.y1;
            int tw = (int)(ta.x2 - ta.x1 + 1);
            int th = (int)(ta.y2 - ta.y1 + 1);
            uint16_t bg = lv_color_to_rgb565(lv_obj_get_style_bg_color(tiles[i], LV_PART_MAIN));
            uint16_t ic_c = lv_color_to_rgb565(lv_obj_get_style_text_color(ics[i], LV_PART_MAIN));
            int focus_bar_px = count_fb_color_in_rect(tx + 5, 41, tx + tw - 6, 42, UI_COL_FOCUS);
            if (i > 0) putchar(',');
            printf("{\"hid\":%d,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"bg\":%u,\"ic_col\":%u,\"focus_bar\":%d,\"ic\":",
                   hid, tx, ty, tw, th, (unsigned)bg, (unsigned)ic_c, focus_bar_px);
            print_json_str(lv_label_get_text(ics[i]));
            printf(",\"lbl\":"); print_json_str(lv_label_get_text(lbls[i]));
            printf(",\"d0\":"); print_json_str(lv_label_get_text(titles[i]));
            printf(",\"d0_col\":%u", (unsigned)lv_color_to_rgb565(lv_obj_get_style_text_color(titles[i], LV_PART_MAIN)));
            printf(",\"d1\":"); print_json_str(lv_label_get_text(details[i]));
            printf(",\"d1_col\":%u}", (unsigned)lv_color_to_rgb565(lv_obj_get_style_text_color(details[i], LV_PART_MAIN)));
        }
        printf("],\"sync_bar\":{");
        if (objects.home_sync_bar) {
            int sb_vis = lv_obj_has_flag(objects.home_sync_bar, LV_OBJ_FLAG_HIDDEN) ? 0 : 1;
            lv_area_t ba;
            lv_obj_get_coords(objects.home_sync_bar, &ba);
            uint16_t ind_c = lv_color_to_rgb565(lv_obj_get_style_bg_color(objects.home_sync_bar, LV_PART_INDICATOR));
            int32_t bval = lv_bar_get_value(objects.home_sync_bar);
            int fb_px = sb_vis ? count_fb_color_in_rect((int)ba.x1, (int)ba.y1, (int)ba.x2, (int)ba.y2, ind_c) : 0;
            printf("\"vis\":%d,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"ind_col\":%u,\"val\":%d,\"fb_px\":%d",
                   sb_vis, (int)ba.x1, (int)ba.y1, (int)(ba.x2 - ba.x1 + 1), (int)(ba.y2 - ba.y1 + 1),
                   (unsigned)ind_c, (int)bval, fb_px);
        } else {
            printf("\"vis\":0,\"x\":0,\"y\":0,\"w\":0,\"h\":0,\"ind_col\":0,\"val\":0,\"fb_px\":0");
        }
        printf("},\"sync_pip\":{");
        if (objects.home_sync_pip) {
            int sp_vis = lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN) ? 0 : 1;
            lv_area_t pa;
            lv_obj_get_coords(objects.home_sync_pip, &pa);
            uint16_t pip_c = lv_color_to_rgb565(lv_obj_get_style_bg_color(objects.home_sync_pip, LV_PART_MAIN));
            int fb_px = sp_vis ? count_fb_color_in_rect((int)pa.x1, (int)pa.y1, (int)pa.x2, (int)pa.y2, pip_c) : 0;
            printf("\"vis\":%d,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"col\":%u,\"fb_px\":%d",
                   sp_vis, (int)pa.x1, (int)pa.y1, (int)(pa.x2 - pa.x1 + 1), (int)(pa.y2 - pa.y1 + 1),
                   (unsigned)pip_c, fb_px);
        } else {
            printf("\"vis\":0,\"x\":0,\"y\":0,\"w\":0,\"h\":0,\"col\":0,\"fb_px\":0");
        }
        puts("}}");
        return 0;
    }

    if (strcmp(cmd, "files_render") == 0) {
        /* Test truncation / compact footer / empty state / scrollbar bounds */
        int lang = (argc > 2) ? atoi(argv[2]) : 0;
        int empty = (argc > 3) ? atoi(argv[3]) : 0;
        int f_count = (argc > 4) ? atoi(argv[4]) : 135;
        int f_sel = (argc > 5) ? atoi(argv[5]) : 0;
        int f_scroll = (argc > 6) ? atoi(argv[6]) : 0;
        const char *title_arg = (argc > 7) ? argv[7] : "War and Peace";
        uint32_t dur_arg = (argc > 8) ? (uint32_t)strtoul(argv[8], NULL, 10) : 9465u;
        uint32_t res_arg = (argc > 9) ? (uint32_t)strtoul(argv[9], NULL, 10) : 4528u;
        ui_model_t m;
        init_base_model(&m);
        m.cfg.lang = (uint8_t)lang;
        m.files_lib = OPENFW_LIB_BOOKS;
        m.hp_plugged = 1;
        m.charging = 1;
        ui_file_entry_t arr[3];
        memset(arr, 0, sizeof(arr));
        char raw_foot[96] = "";
        int raw_foot_w = 0;
        if (!empty) {
            snprintf(m.files_title, sizeof(m.files_title), "%s", title_arg);
            for (int k = 0; k < 3; k++) {
                snprintf(arr[k].filename, sizeof(arr[k].filename), "%02d_Chapter.wav", f_scroll + k + 1);
                arr[k].duration_sec = dur_arg;
                arr[k].resume_sec   = res_arg;
                arr[k].unplayed     = 1u;
            }
            m.files        = arr;
            m.files_offset = f_scroll;
            m.file_count   = f_count;
            m.files_cap    = 3;
            m.file_sel     = f_sel;
            m.file_scroll  = f_scroll;
            char pos_s[16], dur_s[16];
            if (res_arg > 0u) {
                ui_format_duration(pos_s, (int)sizeof(pos_s), res_arg);
                ui_format_duration(dur_s, (int)sizeof(dur_s), dur_arg);
                snprintf(raw_foot, sizeof(raw_foot), "OK %s %s / %s",
                         ui_tr_lang((uint8_t)lang, UI_STR_RESUME), pos_s, dur_s);
            } else {
                ui_format_duration(dur_s, (int)sizeof(dur_s), dur_arg);
                snprintf(raw_foot, sizeof(raw_foot), "OK %s \xC2\xB7 %s",
                         ui_tr_lang((uint8_t)lang, UI_STR_PLAY), dur_s);
            }
            raw_foot_w = (int)lv_text_get_width(raw_foot, (uint32_t)strlen(raw_foot), &ui_font_sm, 0);
        }
        render_and_pump(UI_SCR_FILES, &m);
        lv_obj_update_layout(lv_screen_active());
        const char *bar_l   = empty ? lv_label_get_text(objects.files_e_bar_l) : lv_label_get_text(objects.files_bar_l);
        const char *bar_sub = empty ? "" : lv_label_get_text(objects.files_bar_sub);
        const char *foot    = empty ? lv_label_get_text(objects.files_empty_foot) : lv_label_get_text(objects.files_footer);
        const char *etitle  = empty ? lv_label_get_text(objects.files_empty_title) : "";
        int foot_w = (int)lv_text_get_width(foot, (uint32_t)strlen(foot), &ui_font_sm, 0);
        int bar_l_x = 0, bar_l_w = 0, bar_l_obj_w = 0;
        int sub_x = 0, sub_w = 0, hp_x = 0, hp_w = 0, clk_x = 0, clk_tw = 0;
        int thumb_y = 0, thumb_h = 0, track_y = 0, track_h = 0;
        if (!empty) {
            lv_area_t a_l, a_sub, a_hp, a_clk;
            lv_obj_get_coords(objects.files_bar_l, &a_l);
            lv_obj_get_coords(objects.files_bar_sub, &a_sub);
            lv_obj_get_coords(objects.files_bar_hp, &a_hp);
            lv_obj_get_coords(objects.files_bar_r, &a_clk);
            bar_l_x     = (int)a_l.x1;
            bar_l_obj_w = (int)(a_l.x2 - a_l.x1 + 1);
            bar_l_w     = (int)lv_text_get_width(bar_l, (uint32_t)strlen(bar_l), &ui_font_sm, 0);
            sub_x       = (int)a_sub.x1;
            sub_w       = (int)lv_text_get_width(bar_sub, (uint32_t)strlen(bar_sub), &ui_font_sm, 0);
            hp_x        = lv_obj_has_flag(objects.files_bar_hp, LV_OBJ_FLAG_HIDDEN) ? 0 : (int)a_hp.x1;
            hp_w        = lv_obj_has_flag(objects.files_bar_hp, LV_OBJ_FLAG_HIDDEN) ? 0 : (int)(a_hp.x2 - a_hp.x1 + 1);
            const char *clk_txt = lv_label_get_text(objects.files_bar_r);
            clk_tw      = clk_txt ? (int)lv_text_get_width(clk_txt, (uint32_t)strlen(clk_txt), &ui_font_sm, 0) : 0;
            clk_x       = (int)a_clk.x2 + 1 - clk_tw;
            thumb_y     = (int)lv_obj_get_y(objects.files_scroll_thumb);
            thumb_h     = (int)lv_obj_get_height(objects.files_scroll_thumb);
            track_y     = (int)lv_obj_get_y(objects.files_scroll_track);
            track_h     = (int)lv_obj_get_height(objects.files_scroll_track);
        }
        printf("{\"bar_l\":"); print_json_str(bar_l);
        printf(",\"bar_sub\":"); print_json_str(bar_sub);
        printf(",\"foot\":"); print_json_str(foot);
        printf(",\"raw_foot\":"); print_json_str(raw_foot);
        printf(",\"raw_foot_w\":%d", raw_foot_w);
        printf(",\"etitle\":"); print_json_str(etitle);
        printf(",\"foot_w\":%d,\"bar_l_x\":%d,\"bar_l_w\":%d,\"bar_l_obj_w\":%d,"
               "\"sub_x\":%d,\"sub_w\":%d,\"hp_x\":%d,\"hp_w\":%d,\"clk_x\":%d,\"clk_tw\":%d,"
               "\"thumb_y\":%d,\"thumb_h\":%d,\"track_y\":%d,\"track_h\":%d}\n",
               foot_w, bar_l_x, bar_l_w, bar_l_obj_w,
               sub_x, sub_w, hp_x, hp_w, clk_x, clk_tw,
               thumb_y, thumb_h, track_y, track_h);
        return 0;
    }

    if (strcmp(cmd, "footer_boundary") == 0) {
        int found_152 = 0, found_153 = 0;
        int l152 = 0, l153 = 0, w152_raw = 0, w153_raw = 0;
        uint32_t r152 = 0, d152 = 0, r153 = 0, d153 = 0;
        char rf152[96] = "", rf153[96] = "";
        static const uint32_t cands[] = {
            65u, 71u, 3600u, 3661u, 3665u, 3718u, 4528u, 7200u, 9465u, 36000u, 36611u, 36688u, 360000u
        };
        for (int lang = 0; lang < UI_LANG_COUNT && (!found_152 || !found_153); lang++) {
            const char *res_str = ui_tr_lang((uint8_t)lang, UI_STR_RESUME);
            for (size_t i = 0; i < sizeof(cands)/sizeof(cands[0]) && (!found_152 || !found_153); i++) {
                for (size_t j = 0; j < sizeof(cands)/sizeof(cands[0]) && (!found_152 || !found_153); j++) {
                    char ps[16], ds[16], rf[96];
                    ui_format_duration(ps, (int)sizeof(ps), cands[i]);
                    ui_format_duration(ds, (int)sizeof(ds), cands[j]);
                    snprintf(rf, sizeof(rf), "OK %s %s / %s", res_str, ps, ds);
                    int rw = (int)lv_text_get_width(rf, (uint32_t)strlen(rf), &ui_font_sm, 0);
                    if (rw == 152 && !found_152) {
                        found_152 = 1; l152 = lang; r152 = cands[i]; d152 = cands[j];
                        w152_raw = rw; snprintf(rf152, sizeof(rf152), "%s", rf);
                    } else if (rw == 153 && !found_153) {
                        found_153 = 1; l153 = lang; r153 = cands[i]; d153 = cands[j];
                        w153_raw = rw; snprintf(rf153, sizeof(rf153), "%s", rf);
                    }
                }
            }
        }
        /* Fine fallback sweep if needed */
        for (int lang = 0; lang < UI_LANG_COUNT && (!found_152 || !found_153); lang++) {
            const char *res_str = ui_tr_lang((uint8_t)lang, UI_STR_RESUME);
            for (uint32_t t = 1u; t < 40000u && (!found_152 || !found_153); t += 17u) {
                char ps[16], ds[16], rf[96];
                ui_format_duration(ps, (int)sizeof(ps), t);
                ui_format_duration(ds, (int)sizeof(ds), t + 3600u);
                snprintf(rf, sizeof(rf), "OK %s %s / %s", res_str, ps, ds);
                int rw = (int)lv_text_get_width(rf, (uint32_t)strlen(rf), &ui_font_sm, 0);
                if (rw == 152 && !found_152) {
                    found_152 = 1; l152 = lang; r152 = t; d152 = t + 3600u;
                    w152_raw = rw; snprintf(rf152, sizeof(rf152), "%s", rf);
                } else if (rw == 153 && !found_153) {
                    found_153 = 1; l153 = lang; r153 = t; d153 = t + 3600u;
                    w153_raw = rw; snprintf(rf153, sizeof(rf153), "%s", rf);
                }
            }
        }
        printf("{");
        for (int k = 0; k < 2; k++) {
            int fnd = (k == 0) ? found_152 : found_153;
            int lng = (k == 0) ? l152 : l153;
            uint32_t rr = (k == 0) ? r152 : r153;
            uint32_t dd = (k == 0) ? d152 : d153;
            int rw = (k == 0) ? w152_raw : w153_raw;
            const char *rf = (k == 0) ? rf152 : rf153;
            char foot_out[96] = "";
            int fw = 0;
            if (fnd) {
                ui_model_t m;
                init_base_model(&m);
                m.cfg.lang = (uint8_t)lng;
                ui_file_entry_t arr[1];
                memset(arr, 0, sizeof(arr));
                snprintf(m.files_title, sizeof(m.files_title), "Book");
                snprintf(arr[0].filename, sizeof(arr[0].filename), "01_Chapter.wav");
                arr[0].duration_sec = dd;
                arr[0].resume_sec   = rr;
                m.files = arr; m.file_count = 1; m.files_cap = 1; m.file_sel = 0; m.file_scroll = 0;
                render_and_pump(UI_SCR_FILES, &m);
                lv_obj_update_layout(lv_screen_active());
                const char *ft = lv_label_get_text(objects.files_footer);
                snprintf(foot_out, sizeof(foot_out), "%s", ft ? ft : "");
                fw = (int)lv_text_get_width(foot_out, (uint32_t)strlen(foot_out), &ui_font_sm, 0);
            }
            if (k > 0) putchar(',');
            printf("\"%s\":{\"found\":%d,\"lang\":%d,\"raw_foot_w\":%d,\"foot_w\":%d,\"raw_foot\":",
                   (k == 0) ? "w152" : "w153", fnd, lng, rw, fw);
            print_json_str(rf);
            printf(",\"foot\":");
            print_json_str(foot_out);
            putchar('}');
        }
        puts("}");
        return 0;
    }

    return 2;
}
