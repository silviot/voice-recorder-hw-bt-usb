/*
 * E2E Host Probe: M3 New UI Model & Grouped Library / Player Header / .cwx Toggle Fields
 * Will fail to compile with compile_missing_symbol until M3 lands new fields in openfw_ui.h.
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

extern const lv_font_t ui_font_sm;
extern const lv_font_t ui_font_md;

uint32_t openfw_mmio_rd32(uint32_t addr) { return (addr == LCDC_STATUS_ADDR) ? 0x80000000u : 0u; }
void openfw_mmio_wr32(uint32_t addr, uint32_t val) { (void)addr; (void)val; }
static uint32_t s_now = 1000u;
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
    for (int f = 0; f < 10; f++) { s_now += 16u; ui_port_task_handler(); }
    if (lv_screen_active()) lv_obj_update_layout(lv_screen_active());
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

static uint16_t lv_col565(lv_color_t c)
{
    return (uint16_t)(((c.red >> 3) << 11) | ((c.green >> 2) << 5) | (c.blue >> 3));
}

int main(void)
{
    ui_port_init();
    ui_model_t m;
    memset(&m, 0, sizeof(m));
    ui_settings_defaults(&m.cfg);
    m.now = (rtc_datetime_t){ 2026u, 11u, 30u, 0u, 14u, 32u, 0u };
    m.sd_ok = 1;
    m.batt_pct = 85u;
    m.hp_plugged = 1;
    m.books_count = 6u;
    m.books_authors = 4u;
    m.music_count = 21u;
    m.music_albums = 21u;
    m.music_tracks = 248u;

    /* 1. Home with Books & Music resume summaries populated */
    m.has_last = 1;
    m.last_lib = OPENFW_LIB_BOOKS;
    m.last_in_books = 1u;
    snprintf(m.last_file.filename, sizeof(m.last_file.filename), "03.wav");
    m.last_file.resume_sec   = 928u;
    m.last_file.duration_sec = 2265u;

    snprintf(m.books_resume_title, sizeof(m.books_resume_title), "Jekyll Hyde");
    m.books_resume_idx   = 3u;
    m.books_resume_total = 10u;

    snprintf(m.music_resume_title, sizeof(m.music_resume_title), "Live Set 01");
    m.music_resume_idx     = 3u;
    m.music_resume_total   = 5u;
    m.music_resume_shuffle = 0u;

    render_and_pump(UI_SCR_HOME, &m);
    char home_books_d1[64], home_music_d1[64];
    snprintf(home_books_d1, sizeof(home_books_d1), "%s", lv_label_get_text(objects.home_detail_2_1));
    snprintf(home_music_d1, sizeof(home_music_d1), "%s", lv_label_get_text(objects.home_detail_3_1));

    /* 1b. Long Home detail ellipsis */
    ui_model_t m_long = m;
    snprintf(m_long.books_resume_title, sizeof(m_long.books_resume_title), "An Extremely Long Audio");
    m_long.books_resume_idx     = 1u;
    m_long.books_resume_total   = 10u;
    m_long.last_lib             = OPENFW_LIB_FILES;
    m_long.last_in_books        = 0u;
    snprintf(m_long.last_file.filename, sizeof(m_long.last_file.filename), "01.wav");
    m_long.last_file.resume_sec   = 4528u;
    m_long.last_file.duration_sec = 9465u;
    render_and_pump(UI_SCR_HOME, &m_long);
    char home_books_long[64], home_last_d1[64];
    snprintf(home_books_long, sizeof(home_books_long), "%s", lv_label_get_text(objects.home_detail_2_1));
    snprintf(home_last_d1, sizeof(home_last_d1), "%s", lv_label_get_text(objects.home_detail_0_1));
    int home_books_dot   = (lv_label_get_long_mode(objects.home_detail_2_1) == LV_LABEL_LONG_DOT) ? 1 : 0;
    int home_books_obj_w = (int)lv_obj_get_width(objects.home_detail_2_1);
    int home_books_obj_h = (int)lv_obj_get_height(objects.home_detail_2_1);
    int home_books_tw    = (int)lv_text_get_width(home_books_long, (uint32_t)strlen(home_books_long), &ui_font_sm, 0);

    /* 2. Grouped Books root */
    ui_file_entry_t g[3];
    memset(g, 0, sizeof(g));
    snprintf(g[0].filename, sizeof(g[0].filename), "Austen");
    g[0].is_header = 1u;
    snprintf(g[1].filename, sizeof(g[1].filename), "Emma");
    g[1].is_dir = 1u; g[1].mark = 2u; g[1].parent_hdr_idx = 0u;
    snprintf(g[2].filename, sizeof(g[2].filename), "Persuasion");
    g[2].is_dir = 1u; g[2].mark = 0u; g[2].parent_hdr_idx = 0u;
    m.files = g; m.file_count = 3; m.files_cap = 3; m.file_sel = 2; m.file_scroll = 0;
    m.files_is_grouped = 1u;
    m.files_lib = OPENFW_LIB_BOOKS;
    snprintf(m.files_title, sizeof(m.files_title), "Books");
    render_and_pump(UI_SCR_FILES, &m);
    char grp_sub[32], grp_r0[32], grp_r1[32];
    snprintf(grp_sub, sizeof(grp_sub), "%s", lv_label_get_text(objects.files_bar_sub));
    snprintf(grp_r0, sizeof(grp_r0), "%s", lv_label_get_text(objects.files_name_0));
    snprintf(grp_r1, sizeof(grp_r1), "%s", lv_label_get_text(objects.files_name_1));
    uint16_t grp_r1_col = lv_col565(lv_obj_get_style_text_color(objects.files_name_1, LV_PART_MAIN));

    /* 2b. Chapter footer <= 152 px vs > 152 px */
    ui_file_entry_t ch_arr[1];
    memset(ch_arr, 0, sizeof(ch_arr));
    snprintf(ch_arr[0].filename, sizeof(ch_arr[0].filename), "01_Chapter.wav");
    ch_arr[0].is_dir       = 0u;
    ch_arr[0].duration_sec = 60u;
    ch_arr[0].resume_sec   = 10u;
    ui_model_t m_foot = m;
    m_foot.files = ch_arr; m_foot.file_count = 1; m_foot.files_cap = 1; m_foot.file_sel = 0; m_foot.file_scroll = 0;
    m_foot.files_is_grouped = 0u;
    m_foot.files_lib = OPENFW_LIB_BOOKS;
    snprintf(m_foot.files_title, sizeof(m_foot.files_title), "Book");
    render_and_pump(UI_SCR_FILES, &m_foot);
    char foot_short[64];
    snprintf(foot_short, sizeof(foot_short), "%s", lv_label_get_text(objects.files_footer));
    int foot_short_w = (int)lv_text_get_width(foot_short, (uint32_t)strlen(foot_short), &ui_font_sm, 0);

    ch_arr[0].duration_sec = 9465u;
    ch_arr[0].resume_sec   = 4528u;
    render_and_pump(UI_SCR_FILES, &m_foot);
    char foot_long[64];
    snprintf(foot_long, sizeof(foot_long), "%s", lv_label_get_text(objects.files_footer));
    int foot_long_w = (int)lv_text_get_width(foot_long, (uint32_t)strlen(foot_long), &ui_font_sm, 0);

    /* 3. Book player + Shuffle player + CWX hide toggle */
    memset(&m.play_file, 0, sizeof(m.play_file));
    snprintf(m.play_file.filename, sizeof(m.play_file.filename), "Dr Jekyll Was Quite at Ease");
    m.play_file.duration_sec = 2265u;
    m.play_pos_sec = 928u;
    m.play_has_transcript = 1;
    m.player_hide_cwx = 1u;
    m.play_item_idx   = 3u;
    m.play_item_total = 10u;
    snprintf(m.play_ctx_tag, sizeof(m.play_ctx_tag), "3/10");
    m.play_lib = OPENFW_LIB_BOOKS;
    snprintf(m.play_ctx_title, sizeof(m.play_ctx_title), "Jekyll Hyde");
    render_and_pump(UI_SCR_PLAYER, &m);
    char pb_l[48], pb_l2[48], pb_foot[64];
    int pb_hp_hid = lv_obj_has_flag(objects.play_bar_hp, LV_OBJ_FLAG_HIDDEN) ? 1 : 0;
    snprintf(pb_l, sizeof(pb_l), "%s", lv_label_get_text(objects.play_bar_l));
    snprintf(pb_l2, sizeof(pb_l2), "%s", lv_label_get_text(objects.player_date));
    snprintf(pb_foot, sizeof(pb_foot), "%s", lv_label_get_text(objects.player_footer));

    /* 3b. Player vol_hi=1 + scrub_speed=4 vs vol_hi=0 + scrub_speed=4 */
    ui_model_t m_vol = m;
    m_vol.play_has_transcript = 0;
    m_vol.player_hide_cwx     = 1u;
    m_vol.play_scrub_speed    = 4;
    m_vol.play_vol_hi         = 1u;
    render_and_pump(UI_SCR_PLAYER, &m_vol);
    char vol4_lbl[24];
    snprintf(vol4_lbl, sizeof(vol4_lbl), "%s", lv_label_get_text(objects.player_vol_lbl));
    uint16_t vol4_bg = lv_col565(lv_obj_get_style_bg_color(objects.player_vol_pill, LV_PART_MAIN));
    uint16_t vol4_fg = lv_col565(lv_obj_get_style_text_color(objects.player_vol_lbl, LV_PART_MAIN));

    m_vol.play_vol_hi = 0u;
    render_and_pump(UI_SCR_PLAYER, &m_vol);
    char scrub4_lbl[24];
    snprintf(scrub4_lbl, sizeof(scrub4_lbl), "%s", lv_label_get_text(objects.player_vol_lbl));
    uint16_t scrub4_bg = lv_col565(lv_obj_get_style_bg_color(objects.player_vol_pill, LV_PART_MAIN));
    uint16_t scrub4_fg = lv_col565(lv_obj_get_style_text_color(objects.player_vol_lbl, LV_PART_MAIN));

    m.player_hide_cwx = 0u;
    render_and_pump(UI_SCR_PLAYER, &m);
    char ptr_l[48], ptr_sub[48];
    snprintf(ptr_l, sizeof(ptr_l), "%s", lv_label_get_text(objects.ptr_bar_l));
    snprintf(ptr_sub, sizeof(ptr_sub), "%s", lv_label_get_text(objects.ptr_bar_sub));

    /* 3c. Shuffle .cwx long time */
    ui_model_t m_scwx = m;
    m_scwx.play_pos_sec        = 3723u;
    m_scwx.play_file.duration_sec = 5400u;
    m_scwx.play_is_shuffle     = 1u;
    m_scwx.play_has_transcript = 1;
    m_scwx.player_hide_cwx     = 0u;
    m_scwx.play_vol_hi         = 0u;
    m_scwx.play_scrub_speed    = 0;
    m_scwx.play_item_idx       = 0u;
    m_scwx.play_item_total     = 248u;
    snprintf(m_scwx.play_ctx_tag, sizeof(m_scwx.play_ctx_tag), "\xEE\x80\x85");
    render_and_pump(UI_SCR_PLAYER, &m_scwx);
    char shuf_cwx_l[48], shuf_cwx_sub[48];
    snprintf(shuf_cwx_l, sizeof(shuf_cwx_l), "%s", lv_label_get_text(objects.ptr_bar_l));
    snprintf(shuf_cwx_sub, sizeof(shuf_cwx_sub), "%s", lv_label_get_text(objects.ptr_bar_sub));
    int shuf_cwx_right_x = 0;
    {
        lv_obj_t *objs[4] = { objects.ptr_bar_l, objects.ptr_spk_dot, objects.ptr_bar_sub, objects.ptr_vol_pill };
        int is_lbl[4] = { 1, 0, 1, 0 };
        for (int k = 0; k < 4; k++) {
            if (!objs[k] || lv_obj_has_flag(objs[k], LV_OBJ_FLAG_HIDDEN)) continue;
            lv_area_t a;
            lv_obj_get_coords(objs[k], &a);
            int rx = (int)a.x2 + 1;
            if (is_lbl[k]) {
                const char *t = lv_label_get_text(objs[k]);
                int tw = (t && t[0]) ? (int)lv_text_get_width(t, (uint32_t)strlen(t), &ui_font_sm, 0) : 0;
                int tx_r = (int)a.x1 + tw;
                if (tx_r > rx) rx = tx_r;
                if (tw == 0) continue;
            }
            if (rx > shuf_cwx_right_x) shuf_cwx_right_x = rx;
        }
    }

    m.player_hide_cwx = 1u;
    m.play_has_transcript = 0;
    m.play_is_shuffle = 1u;
    m.player_track_first = 1u;
    m.play_item_idx   = 0u;
    m.play_item_total = 248u;
    snprintf(m.play_ctx_tag, sizeof(m.play_ctx_tag), "\xEE\x80\x85");
    m.play_lib = OPENFW_LIB_MUSIC;
    snprintf(m.play_ctx_title, sizeof(m.play_ctx_title), "Demo Artist");
    snprintf(m.play_file.filename, sizeof(m.play_file.filename), "Track One");
    render_and_pump(UI_SCR_PLAYER, &m);
    char shuf_l[48], shuf_l2[48], shuf_foot[64];
    snprintf(shuf_l, sizeof(shuf_l), "%s", lv_label_get_text(objects.play_bar_l));
    snprintf(shuf_l2, sizeof(shuf_l2), "%s", lv_label_get_text(objects.player_date));
    snprintf(shuf_foot, sizeof(shuf_foot), "%s", lv_label_get_text(objects.player_footer));

    printf("{\"home_books\":"); print_json_str(home_books_d1);
    printf(",\"home_music\":"); print_json_str(home_music_d1);
    printf(",\"home_books_long\":"); print_json_str(home_books_long);
    printf(",\"home_books_dot\":%d,\"home_books_obj_w\":%d,\"home_books_obj_h\":%d,\"home_books_tw\":%d",
           home_books_dot, home_books_obj_w, home_books_obj_h, home_books_tw);
    printf(",\"home_last_d1\":"); print_json_str(home_last_d1);
    printf(",\"grp_sub\":"); print_json_str(grp_sub);
    printf(",\"grp_r0\":"); print_json_str(grp_r0);
    printf(",\"grp_r1\":"); print_json_str(grp_r1);
    printf(",\"grp_r1_col\":%u", (unsigned)grp_r1_col);
    printf(",\"foot_short\":"); print_json_str(foot_short);
    printf(",\"foot_short_w\":%d", foot_short_w);
    printf(",\"foot_long\":"); print_json_str(foot_long);
    printf(",\"foot_long_w\":%d", foot_long_w);
    printf(",\"pb_l\":"); print_json_str(pb_l);
    printf(",\"pb_l2\":"); print_json_str(pb_l2);
    printf(",\"pb_foot\":"); print_json_str(pb_foot);
    printf(",\"pb_hp_hid\":%d", pb_hp_hid);
    printf(",\"vol4_lbl\":"); print_json_str(vol4_lbl);
    printf(",\"vol4_bg\":%u,\"vol4_fg\":%u", (unsigned)vol4_bg, (unsigned)vol4_fg);
    printf(",\"scrub4_lbl\":"); print_json_str(scrub4_lbl);
    printf(",\"scrub4_bg\":%u,\"scrub4_fg\":%u", (unsigned)scrub4_bg, (unsigned)scrub4_fg);
    printf(",\"ptr_l\":"); print_json_str(ptr_l);
    printf(",\"ptr_sub\":"); print_json_str(ptr_sub);
    printf(",\"shuf_cwx_l\":"); print_json_str(shuf_cwx_l);
    printf(",\"shuf_cwx_sub\":"); print_json_str(shuf_cwx_sub);
    printf(",\"shuf_cwx_right_x\":%d", shuf_cwx_right_x);
    printf(",\"shuf_l\":"); print_json_str(shuf_l);
    printf(",\"shuf_l2\":"); print_json_str(shuf_l2);
    printf(",\"shuf_foot\":"); print_json_str(shuf_foot);
    puts("}");
    return 0;
}
