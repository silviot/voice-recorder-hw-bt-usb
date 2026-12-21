/*
 * Host MMIO visual renderer & unit test for the Zirmeto OpenFW 160x80 UI.
 *
 * Emulates the SL6801 8080 parallel LCDC (0x40095000) into a 160x80 RGB565
 * framebuffer, renders all 14 UI screens/sub-states using the exact firmware
 * C code (lcd_st7735s.c, ui_spectrogram.c, ui_screens.c, ui_theme.c, ui_port.c),
 * and writes a combined 2x contact sheet PPM for visual verification.
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "board_config.h"
#include "sl6801_regs.h"
#include "openfw.h"
#include "openfw_ui.h"
#include "openfw_i18n.h"
#include "ui_port.h"
#include "ui_theme.h"
#include "eez/screens.h"
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
#include "openfw_i18n_bt.h"
#endif

#include "ui_lcd_mock.h"
#include "boot_fade.h"

/* Simulate a 16 ms panel transfer per frame and interrupt at a chosen frame. */
static unsigned boot_frame, rec_at, key_at;
static uint16_t boot_home[80][160];

int keys_read_rec_switch(void) { return boot_frame == rec_at; }
int keys_last_activity(uint32_t *ms)
{
    assert(!ms);
    s_now += 16u;
    return boot_frame++ == key_at;
}

static void check_boot_fade(const uint16_t *home)
{
    memcpy(boot_home, home, sizeof(boot_home));
    const uint32_t start = s_now;
    unsigned written = g_written_pixels;
    rec_at = key_at = 100;
    s_now = UINT32_MAX - 100u;
    boot_fade(home);
    assert(boot_frame == 15u);
    assert(g_written_pixels - written == 15u * 160u * 80u);
    assert(memcmp(boot_home, home, sizeof(boot_home)) == 0);

    boot_frame = rec_at = 0;
    written = g_written_pixels;
    boot_fade(home);
    assert(g_written_pixels == written);
    rec_at = 100;
    key_at = 1;
    boot_fade(home);
    assert(g_written_pixels - written == 160u * 80u);
    s_now = start;

    boot_fade_frame(home, 0u);
    for (unsigned y = 0; y < ZIRMETO_SPLASH_HEIGHT; ++y)
        assert(memcmp(&g_fb[BOOT_LOGO_Y + y][BOOT_LOGO_X], ZIRMETO_SPLASH + y * ZIRMETO_SPLASH_WIDTH,
                      ZIRMETO_SPLASH_WIDTH * sizeof(uint16_t)) == 0);
    assert(g_fb[63][30] == UI_COL_DIM && g_fb[62][129] == UI_COL_TEXT);
    assert(g_fb[62][30] == UI_COL_BG && g_fb[64][130] == UI_COL_BG);
    assert(boot_weight(0) == 0 && boot_weight(125) == 16 && boot_weight(250) == 32);
    for (unsigned t = 1; t <= BOOT_FADE_MS; ++t)
        assert(boot_weight(t) >= boot_weight(t - 1));
    assert(boot_mix(0xf81f, 0x07e0, 16) == 0x7bef);
    boot_fade_frame(home, 16u);
    assert(g_fb[63][30] == boot_mix(UI_COL_DIM, boot_home[63][30], 16u));
}

static uint16_t pixel565(lv_color_t c)
{
    return (uint16_t)(((c.red >> 3) << 11) | ((c.green >> 2) << 5) | (c.blue >> 3));
}

#define NUM_SCREENS 14
static uint16_t g_shots[NUM_SCREENS][80][160];
static size_t   g_peak_heap_used = 0u;

static void sample_heap(const char *tag)
{
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    size_t used = mon.total_size - mon.free_size;
    if (mon.max_used > g_peak_heap_used) {
        g_peak_heap_used = mon.max_used;
    }
    if (used > g_peak_heap_used) {
        g_peak_heap_used = used;
    }
    (void)tag;
}

static const uint16_t (*g_tr_old)[160];
static const uint16_t (*g_tr_new)[160];
static int g_tr_back, g_tr_d;

/* Expected panel at push offset d: old page, 2 px seam (hidden GRAM lines,
 * black), new page; mirrored for BACK. */
static uint16_t tr_expected(int x, int y, int d)
{
    int xf = g_tr_back ? 159 - x : x;
    if (xf < 160 - d) {
        int src = xf + d;
        return g_tr_old[y][g_tr_back ? 159 - src : src];
    }
    if (xf < 162 - d) return 0u;
    int src = xf - 162 + d;
    return g_tr_new[y][g_tr_back ? 159 - src : src];
}

static void tr_check_hook(int before)
{
    if (!before) g_tr_d += 2;
    for (int y = 0; y < 80; y++) {
        for (int x = 0; x < 160; x++) {
            assert(g_fb[y][x] == tr_expected(x, y, g_tr_d));
        }
    }
}

/* Optional: TR_FRAMES_DIR=/path writes the panel every 16 ms (≈ one 60 Hz
 * panel refresh) during the push test as 4x PPMs. */
static void dump_tr_frame(int forward, int idx)
{
    const char *dir = getenv("TR_FRAMES_DIR");
    if (!dir) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/%s_%02d.ppm", dir, forward ? "fwd" : "back", idx);
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    fprintf(fp, "P6\n%d %d\n255\n", 160 * 4, 80 * 4);
    for (int y = 0; y < 80 * 4; y++) {
        for (int x = 0; x < 160 * 4; x++) {
            uint8_t rgb[3];
            rgb565_to_rgb888(g_fb[y / 4][x / 4], &rgb[0], &rgb[1], &rgb[2]);
            fwrite(rgb, 1, 3, fp);
        }
    }
    fclose(fp);
}

static void capture_shot(int idx)
{
    for (int frame = 0; frame < 14; frame++) {
        s_now += 16u;
        ui_port_task_handler();
    }
    sample_heap("shot");
    memcpy(g_shots[idx], g_fb, sizeof(g_fb));
}


/* The visible toast's label (the pill on lv_layer_top() is the only visible child with a child). */
static lv_obj_t *toast_label(void)
{
    lv_obj_t *top = lv_layer_top();
    for (uint32_t i = 0; i < lv_obj_get_child_count(top); i++) {
        lv_obj_t *c = lv_obj_get_child(top, (int32_t)i);
        if (!lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN) && lv_obj_get_child_count(c) > 0u) {
            return lv_obj_get_child(c, 0);
        }
    }
    return NULL;
}

/* Toasts show their text, not a "..." pill (LONG_DOT on a content-sized label used to dot against a 0 px width):
 * short messages are shown whole on one line and the rendered pill is as wide as the text; only a message wider
 * than 136 px is dotted. Runs for every image (default and BT=1). */
static void check_toast_text(ui_model_t *m)
{
    ui_model_t b = *m;
    static const char *const msgs[] = { "Saved", "Start of list", "PIN 246810" };
    const lv_font_t *font = NULL;
    for (unsigned k = 0; k < sizeof(msgs) / sizeof(msgs[0]); k++) {
        strcpy(b.toast_msg, msgs[k]);
        b.toast_col = UI_COL_AMBER;
        ui_render_screen(UI_SCR_HOME, &b);
        for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
        lv_obj_t *tl = toast_label();
        assert(tl != NULL);
        lv_obj_update_layout(tl);
        font = lv_obj_get_style_text_font(tl, 0);
        lv_point_t tsz;
        lv_text_get_size(&tsz, msgs[k], font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int min_x = 160, max_x = -1;
        for (int y = 56; y < 80; y++) {
            for (int x = 0; x < 160; x++) {
                if (g_fb[y][x] == UI_COL_AMBER) {
                    if (x < min_x) min_x = x;
                    if (x > max_x) max_x = x;
                }
            }
        }
        printf("toast: [%s] label w=%d (text %d) pill px %d..%d\n", lv_label_get_text(tl),
               (int)lv_obj_get_width(tl), (int)tsz.x, min_x, max_x);
        assert(strcmp(lv_label_get_text(tl), msgs[k]) == 0);
        assert(tsz.x < 136 && lv_obj_get_width(tl) == tsz.x);
        assert(lv_obj_get_height(tl) == lv_font_get_line_height(font));
        assert(max_x >= 0 && max_x - min_x + 1 >= tsz.x + 16);   /* text width + 2 x 8 px padding */
    }
    strcpy(b.toast_msg, "Long warning toast clipped cleanly!!!");
    ui_render_screen(UI_SCR_HOME, &b);
    for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
    lv_obj_t *tl = toast_label();
    assert(tl != NULL);
    lv_obj_update_layout(tl);
    printf("long toast: [%s] w=%d h=%d\n", lv_label_get_text(tl), (int)lv_obj_get_width(tl),
           (int)lv_obj_get_height(tl));
    assert(strstr(lv_label_get_text(tl), "Long warning") != NULL && strstr(lv_label_get_text(tl), "...") != NULL &&
           lv_obj_get_width(tl) == 136 && lv_obj_get_height(tl) == lv_font_get_line_height(font));
    b.toast_msg[0] = '\0';
    ui_render_screen(UI_SCR_HOME, &b);
    for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
}

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
/* BT=1 strings (include/openfw_i18n_bt.h): every language non-empty, every glyph in ui_font_sm/md, and each string
 * fits the buffer it is copied into and the pixels of the label that shows it (no "..." on a translated toast). */
static int utf8_glyphs_ok(const char *str)
{
    const uint8_t *p = (const uint8_t *)str;
    while (*p) {
        uint32_t cp;
        if (*p < 0x80u) {
            cp = *p++;
        } else if ((*p & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
            p += 2;
        } else if ((*p & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
            p += 3;
        } else {
            return 0;
        }
        lv_font_glyph_dsc_t g;
        if (!lv_font_get_glyph_dsc(&ui_font_sm, &g, cp, 0u) || !lv_font_get_glyph_dsc(&ui_font_md, &g, cp, 0u)) {
            fprintf(stderr, "missing glyph U+%04X in \"%s\"\n", (unsigned)cp, str);
            return 0;
        }
    }
    return 1;
}

static int32_t px(const char *s, const lv_font_t *f)
{
    return lv_text_get_width(s, (uint32_t)strlen(s), f, 0);
}

enum { BK_TOAST, BK_FOOT, BK_BTFOOT, BK_BTL2, BK_LBL, BK_VAL, BK_SETVAL, BK_SETLBL, BK_PREFIX };
static const struct { ui_bt_str_id_t id; uint8_t kind; } k_bt_kinds[] = {
    { UI_BT_STR_PAIR_Q_FMT, BK_BTL2 },        { UI_BT_STR_PAIR_KEYS, BK_BTFOOT },
    { UI_BT_STR_PAIR_OPEN_FMT, BK_BTL2 },     { UI_BT_STR_BONDED, BK_BTL2 },
    { UI_BT_STR_PAIR_UNAVAIL, BK_TOAST },     { UI_BT_STR_AUDIO_OUTPUT, BK_SETLBL },
    { UI_BT_STR_OUT_SPEAKER, BK_SETVAL },     { UI_BT_STR_HEADPHONES, BK_LBL },
    { UI_BT_STR_OUT_BOTH, BK_SETVAL },        { UI_BT_STR_OUT_BT, BK_SETVAL },
    { UI_BT_STR_DESC_AUDIO_OUTPUT, BK_FOOT }, { UI_BT_STR_PHONE_SYNC, BK_LBL },
    { UI_BT_STR_DESC_PHONE, BK_FOOT },        { UI_BT_STR_DESC_HP, BK_FOOT },
    { UI_BT_STR_BT_FAULT, BK_LBL },           { UI_BT_STR_STARTING, BK_LBL },
    { UI_BT_STR_DISCONNECT, BK_LBL },         { UI_BT_STR_PAIRING, BK_LBL },
    { UI_BT_STR_CONNECTING, BK_LBL },         { UI_BT_STR_LINK_STALLED, BK_LBL },
    { UI_BT_STR_RECONNECTING, BK_LBL },       { UI_BT_STR_NOT_CONNECTED, BK_LBL },
    { UI_BT_STR_SEARCHING, BK_LBL },          { UI_BT_STR_SEARCH, BK_LBL },
    { UI_BT_STR_FORGET_PREFIX, BK_PREFIX },   { UI_BT_STR_AUDIO, BK_VAL },
    { UI_BT_STR_OTHER, BK_VAL },              { UI_BT_STR_HP_FOOT, BK_FOOT },
    { UI_BT_STR_HP_PAIR_HINT, BK_FOOT },      { UI_BT_STR_SEARCH_DONE, BK_FOOT },
    { UI_BT_STR_SEARCH_FAILED, BK_FOOT },     { UI_BT_STR_PAIR_FAILED, BK_FOOT },
    { UI_BT_STR_PAIR_REFUSED, BK_FOOT },      { UI_BT_STR_HP_CONNECTED, BK_FOOT },
    { UI_BT_STR_CONNECT_FAILED, BK_FOOT },    { UI_BT_STR_HP_DISCONNECTED, BK_TOAST },
    { UI_BT_STR_HP_FORGOTTEN, BK_FOOT },      { UI_BT_STR_LINK_STALLED_RECONN, BK_FOOT },
    { UI_BT_STR_HP_NOT_READY, BK_TOAST },     { UI_BT_STR_NOT_IN_BUILD, BK_FOOT },
    { UI_BT_STR_HP_NOT_CONNECTED, BK_TOAST }, { UI_BT_STR_HP_PAUSED, BK_TOAST },
    { UI_BT_STR_LOWBATT_BT_OFF, BK_TOAST },   { UI_BT_STR_HP_PAIR_AGAIN, BK_FOOT },
    { UI_BT_STR_HP_SPK_ONLY, BK_TOAST },      { UI_BT_STR_NO_SPEECH, BK_LBL },
    { UI_BT_STR_SYNC_DEFER_OFF, BK_TOAST },   { UI_BT_STR_AUTO_SYNC, BK_SETLBL },
    { UI_BT_STR_DESC_AUTO_SYNC, BK_FOOT },    { UI_BT_STR_AUTO_OFF, BK_SETLBL },
    { UI_BT_STR_DESC_AUTO_OFF, BK_FOOT },     { UI_BT_STR_TRANSCRIBING, BK_BTL2 },
    { UI_BT_STR_IN_QUEUE_FMT, BK_BTL2 },      { UI_BT_STR_BT_RESTART, BK_TOAST },
};

static void check_bt_i18n(void)
{
    ui_model_t *mm = NULL;
    assert(sizeof(k_bt_kinds) / sizeof(k_bt_kinds[0]) == (size_t)UI_BT_STR_COUNT);
    int bad = 0;
    for (unsigned i = 0; i < (unsigned)UI_BT_STR_COUNT; i++) {
        assert(k_bt_kinds[i].id == (ui_bt_str_id_t)i);
    }
    for (uint8_t lang = 0u; lang < (uint8_t)UI_LANG_COUNT; lang++) {
        assert(strstr(ui_tr_lang(lang, UI_STR_BT_OPEN_APP), BOARD_PRODUCT_NAME) != NULL);
        for (unsigned i = 0; i < (unsigned)UI_BT_STR_COUNT; i++) {
            const char *s = ui_tr_bt_lang(lang, (ui_bt_str_id_t)i);
            char f[64];
            size_t len = strlen(s);
            size_t cap = 0;          /* bytes incl. NUL of the buffer it is copied into (0: none) */
            int32_t w = 0, wmax = 0;
            if (s[0] == '\0' || !utf8_glyphs_ok(s)) {
                fprintf(stderr, "BT string %u lang %u empty or bad glyph\n", i, (unsigned)lang);
                bad++;
                continue;
            }
            switch (k_bt_kinds[i].kind) {
            case BK_TOAST:  cap = sizeof(mm->toast_msg); w = px(s, &ui_font_sm); wmax = 136; /* LONG_DOT max */ break;
            case BK_FOOT:   cap = sizeof(mm->list_foot); w = px(s, &ui_font_sm); wmax = 160; break;
            case BK_BTFOOT: w = px(s, &ui_font_sm); wmax = 160; break;
            case BK_BTL2:
                lv_snprintf(f, sizeof(f), s, 60u);
                cap = 32u;                   /* bind_bt l2s */
                len = strlen(f);
                w = px(f, &ui_font_sm);
                wmax = 120;
                break;
            case BK_LBL: {
                cap = sizeof(mm->list_lbl[0]);
                /* the widest value a row can carry next to it: "On"/"Off" or "60 s" */
                const char *v = (i == UI_BT_STR_HEADPHONES) ? (px(ui_tr_lang(lang, UI_STR_OFF), &ui_font_sm) >
                                                            px(ui_tr_lang(lang, UI_STR_ON), &ui_font_sm)
                                                                ? ui_tr_lang(lang, UI_STR_OFF)
                                                                : ui_tr_lang(lang, UI_STR_ON))
                              : (i == UI_BT_STR_RECONNECTING || i == UI_BT_STR_SEARCHING) ? "60 s" : "";
                int32_t vw = v[0] ? px(v, &ui_font_sm) + 2 : 0;
                w = px(s, &ui_font_md);
                wmax = 146 - vw - 8;
                if (i == UI_BT_STR_HEADPHONES && len + 1u > sizeof(mm->list_title)) {
                    cap = sizeof(mm->list_title);   /* also the headphones screen's title */
                }
                break;
            }
            case BK_VAL:    cap = sizeof(mm->list_val[0]); w = px(s, &ui_font_sm); wmax = 70; break;
            case BK_SETVAL:
            case BK_SETLBL:  break;      /* the Audio output row below */
            case BK_PREFIX: cap = 16u; break;
            default: break;
            }
            if ((cap != 0u && len + 1u > cap) || (wmax != 0 && w > wmax)) {
                fprintf(stderr, "BT string %u lang %u \"%s\": %zu B (buffer %zu), %d px (max %d)\n", i,
                        (unsigned)lang, s, len, cap, (int)w, (int)wmax);
                bad++;
            }
        }
        /* The headphones screen's messages are also raised as toasts (src/main.c hp_msg_text(), ui_show_toast()):
         * they must fit ui_model_t.toast_msg whole (a byte-wise cut would split a Cyrillic letter) and the 136 px
         * toast label. */
        static const ui_bt_str_id_t hp_msgs[] = {
            UI_BT_STR_SEARCH_DONE, UI_BT_STR_SEARCH_FAILED, UI_BT_STR_BONDED, UI_BT_STR_PAIR_FAILED,
            UI_BT_STR_PAIR_REFUSED, UI_BT_STR_HP_CONNECTED, UI_BT_STR_CONNECT_FAILED, UI_BT_STR_HP_DISCONNECTED,
            UI_BT_STR_RECONNECTING, UI_BT_STR_HP_FORGOTTEN, UI_BT_STR_PAIR_UNAVAIL, UI_BT_STR_LINK_STALLED_RECONN,
            UI_BT_STR_HP_NOT_READY, UI_BT_STR_NOT_IN_BUILD, UI_BT_STR_HP_PAIR_AGAIN,
        };
        for (unsigned k = 0; k < sizeof(hp_msgs) / sizeof(hp_msgs[0]); k++) {
            const char *t = ui_tr_bt_lang(lang, hp_msgs[k]);
            if (strlen(t) + 1u > sizeof(mm->toast_msg) || px(t, &ui_font_sm) > 136) {
                fprintf(stderr, "Headphones message %u lang %u \"%s\" as a toast: %zu B (buffer %zu), %d px (max 136)\n",
                        (unsigned)hp_msgs[k], (unsigned)lang, t, strlen(t), sizeof(mm->toast_msg),
                        (int)px(t, &ui_font_sm));
                bad++;
            }
        }
        /* Settings "Audio output" row with its widest value selected ("- X +", ui_screens.c bind_settings) */
        static const ui_bt_str_id_t vals[3] = { UI_BT_STR_OUT_SPEAKER, UI_BT_STR_OUT_BT, UI_BT_STR_OUT_BOTH };
        for (unsigned k = 0; k < 3u; k++) {
            char v[40];
            const char *vs = ui_tr_bt_lang(lang, vals[k]);
            snprintf(v, sizeof(v), "- %s +", vs);
            int32_t vw = px(v, &ui_font_sm) + 2;
            int32_t lw = px(ui_tr_bt_lang(lang, UI_BT_STR_AUDIO_OUTPUT), &ui_font_md);
            if (strlen(vs) + 1u > 24u || vw > 96 || lw > 146 - vw - 8) {
                fprintf(stderr, "Settings Audio output row lang %u: label %d px, value \"%s\" %d px\n", (unsigned)lang,
                        (int)lw, v, (int)vw);
                bad++;
            }
        }
        /* Settings "Auto sync" and "Auto off" rows with their widest values selected */
        {
            const char *on_s = ui_tr_lang(lang, UI_STR_ON), *off_s = ui_tr_lang(lang, UI_STR_OFF);
            char hint[32];
            int n = snprintf(hint, sizeof(hint), "%s %s", ui_tr_bt_lang(lang, UI_BT_STR_AUTO_SYNC), off_s);
            if (n < 0 || (size_t)n >= sizeof(hint) || px(hint, &ui_font_sm) > 120) {
                fprintf(stderr, "Auto sync hint lang %u: %d bytes, %d px\n", (unsigned)lang, n, (int)px(hint, &ui_font_sm));
                bad++;
            }
            const char * sync_vals[2] = { on_s, off_s };
            for (unsigned k = 0; k < 2u; k++) {
                char v[40];
                snprintf(v, sizeof(v), "- %s +", sync_vals[k]);
                int32_t vw = px(v, &ui_font_sm) + 2;
                int32_t lw = px(ui_tr_bt_lang(lang, UI_BT_STR_AUTO_SYNC), &ui_font_md);
                if (vw > 96 || lw > 146 - vw - 8) {
                    fprintf(stderr, "Settings Auto sync row lang %u: label %d px, value \"%s\" %d px\n",
                            (unsigned)lang, (int)lw, v, (int)vw);
                    bad++;
                }
            }
            const char *off_vals[4] = { off_s, "2m", "5m", "15m" };
            for (unsigned k = 0; k < 4u; k++) {
                char v[40];
                snprintf(v, sizeof(v), "- %s +", off_vals[k]);
                int32_t vw = px(v, &ui_font_sm) + 2;
                int32_t lw = px(ui_tr_bt_lang(lang, UI_BT_STR_AUTO_OFF), &ui_font_md);
                if (vw > 96 || lw > 146 - vw - 8) {
                    fprintf(stderr, "Settings Auto off row lang %u: label %d px, value \"%s\" %d px\n",
                            (unsigned)lang, (int)lw, v, (int)vw);
                    bad++;
                }
            }
        }
    }
    printf("BT=1 i18n: %u strings x %u languages checked, %d problems\n", (unsigned)UI_BT_STR_COUNT,
           (unsigned)UI_LANG_COUNT, bad);
    assert(bad == 0);
    assert(strcmp(ui_tr_bt_lang(200u, UI_BT_STR_BONDED), ui_tr_bt_lang(UI_LANG_EN, UI_BT_STR_BONDED)) == 0);
    assert(ui_tr_bt_lang(UI_LANG_DE, UI_BT_STR_COUNT)[0] == '\0');
}

/* BT=1 phone-mode UI checks (review findings): the toast label shows its text (not "...") on the BT screen, a long
 * peer name on the BT status line ends in "..." on one line instead of wrapping out of the 12 px label. */
static void check_bt_ui(ui_model_t *m)
{
    check_bt_i18n();
    ui_model_t b = *m;
    b.toast_msg[0] = '\0';
    b.bt_state = 1u;
    b.bt_bonded = 1u;
    strcpy(b.bt_peer, "Silvio's Pixel 8 Pro");
    ui_render_screen(UI_SCR_BT, &b);
    for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
    lv_obj_update_layout(objects.bt_l1_lbl);
    const char *l1 = lv_label_get_text(objects.bt_l1_lbl);
    printf("BT=1 status line: [%s] h=%d\n", l1, (int)lv_obj_get_height(objects.bt_l1_lbl));
    assert(strstr(l1, "Silvio") != NULL && strstr(l1, "...") != NULL);   /* dotted, not wrapped away */
    strcpy(b.bt_peer, "44:55:66");
    ui_render_screen(UI_SCR_BT, &b);
    l1 = lv_label_get_text(objects.bt_l1_lbl);
    assert(strstr(l1, "44:55:66") != NULL && strstr(l1, "...") == NULL);  /* a short peer is shown whole */

    /* Silicon session 6: the prompt's peer is the address until the name arrives, then the name in the same place
     * (the digits stay); after the prompt a link that is not connected shows the waiting line, not "connected". */
    b.bt_prompt = 1u;
    b.bt_prompt_s = 27u;
    strcpy(b.bt_digits, "333198");
    strcpy(b.bt_peer, "00:5B:1A:51:7E:E5");
    ui_render_screen(UI_SCR_BT, &b);
    assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), "00:5B:1A:51:7E:E5") == 0);
    assert(strcmp(lv_label_get_text(objects.bt_name_lbl), "333198") == 0);
    strcpy(b.bt_peer, "martianbfg");
    ui_render_screen(UI_SCR_BT, &b);
    printf("BT=1 prompt peer after the late name: [%s] value [%s]\n", lv_label_get_text(objects.bt_l1_lbl),
           lv_label_get_text(objects.bt_name_lbl));
    assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), "martianbfg") == 0);
    assert(strcmp(lv_label_get_text(objects.bt_name_lbl), "333198") == 0);
    char connected_line[52];
    lv_snprintf(connected_line, sizeof(connected_line), ui_tr(UI_STR_BT_CONNECTED_FMT), "martianbfg");
    b.bt_prompt = 0u;
    b.bt_digits[0] = '\0';
    b.bt_state = 0u;                                  /* BACK: the host is ending the link */
    b.bt_bonded = 0u;
    ui_render_screen(UI_SCR_BT, &b);
    assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), connected_line) != 0);
    assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), ui_tr(UI_STR_BT_WAITING)) == 0);

    /* A known phone can be idle even with both Android sync switches enabled. */
    b.bt_auto_sync = 0u;
    b.bt_phone_known = 0u;
    ui_render_screen(UI_SCR_BT, &b);
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), ui_tr(UI_STR_BT_OPEN_APP)) == 0);
    b.bt_phone_known = 1u;
    ui_render_screen(UI_SCR_BT, &b);
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), "Auto sync Off") == 0);
    b.bt_window_s = 26u;
    ui_render_screen(UI_SCR_BT, &b);
    assert(strstr(lv_label_get_text(objects.bt_l2_lbl), "26") != NULL);
    b.bt_window_s = 0u;
    b.bt_sync_pending = 1u;
    ui_render_screen(UI_SCR_BT, &b);
    assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), ui_tr_bt(UI_BT_STR_TRANSCRIBING)) == 0);
    b.bt_sync_pending = 0u;

    /* File transfer view (bt_status_t.xfer_*): sizes with their own units, a long name dotted on one line, an upload
     * (total unknown) without a bar, and back to the connected line with the eez layout. */
    b.bt_state = 2u;
    b.bt_bonded = 1u;
    b.bt_xfer_up = 0u;
    strcpy(b.bt_xfer_name, "2026-11-25_14-03-22.WAV");
    b.bt_xfer_done = 700u * 1024u;
    b.bt_xfer_total = 3u * 1024u * 1024u + 300u * 1024u;
    b.bt_pct = 21u;
    ui_render_screen(UI_SCR_BT, &b);
    for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
    lv_obj_update_layout(objects.bt_l1_lbl);
    printf("BT=1 transfer: [%s] [%s] bar %d\n", lv_label_get_text(objects.bt_l1_lbl),
           lv_label_get_text(objects.bt_l2_lbl), (int)lv_bar_get_value(objects.bt_prog));
    assert(strncmp(lv_label_get_text(objects.bt_l1_lbl), "\xE2\x96\xBC 2026-11-25", 14) == 0);
    assert(strstr(lv_label_get_text(objects.bt_l1_lbl), "...") != NULL);       /* dotted, not wrapped away */
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), "700 KB / 3.2 MB") == 0);
    assert(lv_bar_get_value(objects.bt_prog) == 21 && !lv_obj_has_flag(objects.bt_prog, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_y(objects.bt_l2_lbl) > lv_obj_get_y(objects.bt_prog));   /* sizes below the bar */
    uint32_t px_before = g_written_pixels;
    ui_render_screen(UI_SCR_BT, &b);
    for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
    assert(g_written_pixels == px_before);                                      /* same model: nothing redrawn */
    /* a 2-byte-script name cut by xrec_proto (20 bytes + U+2026) fits the label: the ellipsis itself shows the cut */
    {
        static const char cut[] = "\xD0\x98\xD0\xBD\xD1\x82\xD0\xB5\xD1\x80\xD0\xB2\xD1\x8C\xD1\x8E_\xD1\x81_"
                                  "\xE2\x80\xA6";                     /* "Интервью_с_…" */
        lv_font_glyph_dsc_t g;
        assert(lv_font_get_glyph_dsc(&ui_font_sm, &g, 0x2026u, 0u));
        assert(sizeof(cut) <= sizeof(b.bt_xfer_name));
        strcpy(b.bt_xfer_name, cut);
        ui_render_screen(UI_SCR_BT, &b);
        lv_obj_update_layout(objects.bt_l1_lbl);
        printf("BT=1 cut name: [%s]\n", lv_label_get_text(objects.bt_l1_lbl));
        assert(strncmp(lv_label_get_text(objects.bt_l1_lbl), "\xE2\x96\xBC ", 4) == 0 &&
               strcmp(lv_label_get_text(objects.bt_l1_lbl) + 4, cut) == 0);   /* whole, ends in U+2026 */
    }
    b.bt_xfer_up = 1u;
    strcpy(b.bt_xfer_name, "notes.cwx");
    b.bt_xfer_done = 12u * 1024u;
    b.bt_xfer_total = 0u;
    b.bt_pct = 0u;
    ui_render_screen(UI_SCR_BT, &b);
    printf("BT=1 upload: [%s] [%s]\n", lv_label_get_text(objects.bt_l1_lbl), lv_label_get_text(objects.bt_l2_lbl));
    assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), "\xE2\x96\xB2 notes.cwx") == 0);
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), "12 KB") == 0);
    assert(lv_obj_has_flag(objects.bt_prog, LV_OBJ_FLAG_HIDDEN));
    b.bt_xfer_total = 2048u;
    b.bt_xfer_done = 1500u;
    b.bt_xfer_up = 0u;
    ui_render_screen(UI_SCR_BT, &b);
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), "1.4 / 2.0 KB") == 0);
    b.bt_state = 1u;
    ui_render_screen(UI_SCR_BT, &b);
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), "Auto sync Off") == 0);
    b.bt_auto_sync = 1u;
    ui_render_screen(UI_SCR_BT, &b);
    printf("BT=1 after the transfer: [%s] [%s]\n", lv_label_get_text(objects.bt_l1_lbl),
           lv_label_get_text(objects.bt_l2_lbl));
    assert(strncmp(lv_label_get_text(objects.bt_l1_lbl), connected_line, 8) == 0);   /* may end in "..." */
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), ui_tr_bt(UI_BT_STR_BONDED)) == 0);
    assert(lv_obj_get_y(objects.bt_l1_lbl) == 39 && lv_obj_get_y(objects.bt_l2_lbl) == 52 &&
           lv_obj_has_flag(objects.bt_prog, LV_OBJ_FLAG_HIDDEN));   /* eez layout back */

    static const char *const msgs[] = { "Pairing unavailable", "PIN 246810", "Saved" };
    b.bt_state = 0u;
    b.bt_bonded = 0u;
    for (unsigned k = 0; k < sizeof(msgs) / sizeof(msgs[0]); k++) {
        strcpy(b.toast_msg, msgs[k]);
        b.toast_col = UI_COL_AMBER;
        ui_render_screen(UI_SCR_BT, &b);
        for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
        lv_obj_t *tl = toast_label();
        assert(tl != NULL);
        lv_obj_update_layout(tl);
        printf("BT=1 toast: [%s] w=%d\n", lv_label_get_text(tl), (int)lv_obj_get_width(tl));
        assert(strcmp(lv_label_get_text(tl), msgs[k]) == 0);
    }
    strcpy(b.toast_msg, "Long warning toast clipped cleanly!!!");
    ui_render_screen(UI_SCR_HOME, &b);
    for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
    lv_obj_t *tl = toast_label();
    assert(tl != NULL);
    lv_obj_update_layout(tl);
    printf("BT=1 long toast: [%s] w=%d h=%d\n", lv_label_get_text(tl), (int)lv_obj_get_width(tl),
           (int)lv_obj_get_height(tl));
    assert(strstr(lv_label_get_text(tl), "Long warning") != NULL && strstr(lv_label_get_text(tl), "...") != NULL &&
           lv_obj_get_width(tl) == 136 && lv_obj_get_height(tl) == lv_font_get_line_height(lv_obj_get_style_text_font(tl, 0)));
    b.toast_msg[0] = '\0';
    ui_render_screen(UI_SCR_HOME, &b);
    for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }

    /* Background sync & queue indicators on Home Sync tile, Files list, and BT screen */
    b.home_focus = 3u;
    b.bt_auto_sync = 1u;
    b.bt_unsynced_count = 2u;
    b.bt_bg_state = UI_BT_BG_OFF;
    ui_render_screen(UI_SCR_HOME, &b);
    assert(strcmp(lv_label_get_text(objects.home_tile_ic_3), "\xEE\x80\x84") == 0);
    assert(!lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(objects.home_sync_bar, LV_OBJ_FLAG_HIDDEN));
    assert(strcmp(lv_label_get_text(objects.home_detail_3_0), "Bluetooth") == 0);
    assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "2 unsynced \xC2\xB7 Zirmeto_1D") == 0);

    b.bt_bg_state = UI_BT_BG_CONN;
    ui_render_screen(UI_SCR_HOME, &b);
    assert(strcmp(lv_label_get_text(objects.home_tile_ic_3), "\xEE\x80\x84") == 0);
    assert(!lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(objects.home_sync_bar, LV_OBJ_FLAG_HIDDEN));
    assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "Connecting\xE2\x80\xA6") == 0);

    b.bt_bg_state = UI_BT_BG_XFER;
    b.bt_xfer_up = 0u;
    strcpy(b.bt_xfer_name, "REC_0056.wav");
    b.bt_xfer_done = 420u * 1024u;
    b.bt_xfer_total = 1000u * 1024u;
    b.bt_pct = 42u;
    ui_render_screen(UI_SCR_HOME, &b);
    assert(strcmp(lv_label_get_text(objects.home_tile_ic_3), "\xEE\x80\x84") == 0);
    assert(lv_text_get_width(lv_label_get_text(objects.home_tile_ic_3),
                             (uint32_t)strlen(lv_label_get_text(objects.home_tile_ic_3)),
                             &ui_font_md, 0) <= 24);
    assert(!lv_obj_has_flag(objects.home_sync_bar, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN));
    assert(lv_bar_get_value(objects.home_sync_bar) == 42);
    assert(strcmp(lv_label_get_text(objects.home_detail_3_0), "Bluetooth") == 0);
    assert(strncmp(lv_label_get_text(objects.home_detail_3_1), "\xE2\x96\xBC REC_0056", 12) == 0);
    assert(strstr(lv_label_get_text(objects.home_detail_3_1), "420 / 1000 KB") != NULL);

    /* Upload direction (▲) */
    b.bt_xfer_up = 1u;
    strcpy(b.bt_xfer_name, "REC_0042.cwx");
    b.bt_xfer_done = 18u * 1024u;
    b.bt_xfer_total = 36u * 1024u;
    b.bt_pct = 50u;
    ui_render_screen(UI_SCR_HOME, &b);
    assert(strncmp(lv_label_get_text(objects.home_detail_3_1), "\xE2\x96\xB2 REC_0042", 12) == 0);
    assert(lv_bar_get_value(objects.home_sync_bar) == 50);
    assert(pixel565(lv_obj_get_style_bg_color(objects.home_sync_bar, LV_PART_INDICATOR)) == UI_COL_PROGRESS);
    b.bt_pct = 2u;
    ui_render_screen(UI_SCR_HOME, &b);
    assert(lv_bar_get_value(objects.home_sync_bar) == 2);
    b.bt_xfer_total = 0u;
    ui_render_screen(UI_SCR_HOME, &b);
    assert(lv_obj_has_flag(objects.home_sync_bar, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN));

    ui_render_screen(UI_SCR_FILES, &b);
    assert(strcmp(lv_label_get_text(objects.files_badge_2), "\xE2\x80\xA6") == 0);
    /* Generic 4-digit/REC names outside /record (e.g. /record-ns) must NOT get the sync badge */
    {
        ui_file_entry_t non_rec = m->files[2];
        non_rec.in_record_dir = 0u;
        non_rec.in_record_ns  = 1u;
        b.files = &non_rec;
        b.file_count = 1;
        b.file_sel = 0;
        b.file_scroll = 0;
        ui_render_screen(UI_SCR_FILES, &b);
        assert(lv_obj_has_flag(objects.files_badge_0, LV_OBJ_FLAG_HIDDEN));
        b.files = m->files;
        b.file_count = m->file_count;
        b.file_sel = m->file_sel;
        b.file_scroll = m->file_scroll;
    }

    b.bt_bg_state = UI_BT_BG_QUEUE;
    b.bt_sync_pending = 2u;
    ui_render_screen(UI_SCR_HOME, &b);
    assert(strcmp(lv_label_get_text(objects.home_tile_ic_3), "\xEE\x80\x84") == 0);
    assert(!lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(objects.home_sync_bar, LV_OBJ_FLAG_HIDDEN));
    assert(strcmp(lv_label_get_text(objects.home_detail_3_0), "Bluetooth") == 0);
    assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "Transcribing\xE2\x80\xA6 \xC2\xB7 In queue: 2") == 0);
    b.bt_window_s = 0u;
    b.bt_prompt = 0u;
    for (uint8_t connected = 0u; connected <= 1u; ++connected) {
        b.bt_state = connected;
        ui_render_screen(UI_SCR_BT, &b);
        assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), "Transcribing\xE2\x80\xA6") == 0);
        assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), "In queue: 2") == 0);
        assert(pixel565(lv_obj_get_style_text_color(objects.bt_l1_lbl, LV_PART_MAIN)) == UI_COL_TEXT);
        assert(pixel565(lv_obj_get_style_text_color(objects.bt_l2_lbl, LV_PART_MAIN)) == UI_COL_DIM);
        assert(lv_obj_has_flag(objects.bt_prog, LV_OBJ_FLAG_HIDDEN));
        ui_port_render_now();
        px_before = g_written_pixels;
        ui_render_screen(UI_SCR_BT, &b);
        ui_port_render_now();
        assert(g_written_pixels == px_before);
    }

    /* 5-tile all-visible Home (Books visible): Sync moves to slot 4 while Setup stays on slot 3. */
    b.books_count = 3u;
    b.music_count = 0u;
    b.home_focus = 4u;
    ui_render_screen(UI_SCR_HOME, &b);
    s_now += 300u;
    ui_port_task_handler();
    ui_port_render_now();
    assert(lv_obj_get_scroll_x(objects.home_strip) == 0);
    assert(strcmp(lv_label_get_text(objects.home_tile_ic_3), "\xEE\x80\x83") == 0);
    assert(strcmp(lv_label_get_text(objects.home_tile_ic_4), "\xEE\x80\x84") == 0);
    assert(!lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN));
    assert(strcmp(lv_label_get_text(objects.home_detail_4_0), "Bluetooth") == 0);
    assert(strcmp(lv_label_get_text(objects.home_detail_4_1), "Transcribing\xE2\x80\xA6 \xC2\xB7 In queue: 2") == 0);
}
#endif

static void check_m3_ui(const ui_model_t *base)
{
    /* 1. PUA glyphs U+E000..U+E017 in sm/md fonts + excluded from lg + icon helpers */
    {
        const lv_font_t *fonts[2] = { &ui_font_sm, &ui_font_md };
        for (uint32_t cp = 0xE000u; cp <= 0xE017u; cp++) {
            lv_font_glyph_dsc_t gd;
            for (int fi = 0; fi < 2; fi++) {
                assert(lv_font_get_glyph_dsc(fonts[fi], &gd, cp, 0u));
                assert(gd.box_w > 0u && gd.box_h > 0u && gd.adv_w > 0u);
            }
            assert(!lv_font_get_glyph_dsc(&ui_font_lg, &gd, cp, 0u));
        }
        assert(strcmp(ui_icon_glyph(UI_ICON_FILES),   "\xEE\x80\x80") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_BOOK),    "\xEE\x80\x81") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_MUSIC),   "\xEE\x80\x82") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_SETUP),   "\xEE\x80\x83") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_BT),      "\xEE\x80\x84") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_SHUFFLE), "\xEE\x80\x85") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_HP),      "\xEE\x80\x86") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_MIC),     "\xEE\x80\x87") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_PINECONE), "\xEE\x80\x88") == 0);
        assert(strcmp(ui_icon_glyph(UI_ICON_USB),     "\xEE\x80\x89") == 0);
        assert(strcmp(ui_icon_str(UI_ICON_SHUFFLE),   ui_icon_glyph(UI_ICON_SHUFFLE)) == 0);
    }

    /* 2. Home: 6-tile AA icons, ink focus bar y=43..44, Books/Music/Last resume, and 4-tile !sd_ok */
    {
        ui_model_t hm = *base;
        hm.sd_ok = 1;
        hm.books_count = 6u;
        hm.books_authors = 4u;
        hm.music_count = 21u;
        hm.music_albums = 21u;
        hm.music_tracks = 248u;
        hm.home_focus = 2u;
        strcpy(hm.books_resume_title, "Jekyll Hyde");
        hm.books_resume_idx = 3u;
        hm.books_resume_total = 10u;
        strcpy(hm.music_resume_title, "Live Set 01");
        hm.music_resume_idx = 3u;
        hm.music_resume_total = 5u;
        hm.music_resume_shuffle = 0u;
        hm.has_last = 1;
        hm.last_lib = OPENFW_LIB_MUSIC;
        ui_render_screen(UI_SCR_HOME, &hm);
        for (int f = 0; f < 14; f++) { s_now += 16u; ui_port_task_handler(); }

        assert(strcmp(lv_label_get_text(objects.home_detail_2_0), "Books") == 0);
        assert(strcmp(lv_label_get_text(objects.home_detail_2_1), "Jekyll Hyde \xC2\xB7 ch 3 of 10") == 0);
        assert(strcmp(lv_label_get_text(objects.home_detail_3_0), "Music") == 0);
        assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "Live Set 01 \xC2\xB7 3 of 5") == 0);

        /* Verify 4-bit AA on the Books icon, excluding the cream focus rim. */
        int mid_aa = 0, full_aa = 0;
        for (int y = 22; y < 38; y++) {
            for (int x = 58; x < 76; x++) {
                uint16_t c = g_fb[y][x];
                if (c == UI_COL_BOOKS) full_aa++;
                else if (c != UI_COL_BOOKS_BG) mid_aa++;
            }
        }
        assert(full_aa > 10 && mid_aa > 5);

        /* Verify the 2px cream underline inside focused tile 2 only. */
        int ink_on_t2 = 0, ink_on_t1 = 0;
        for (int y = 41; y <= 42; y++) {
            for (int x = 60; x < 74; x++) if (g_fb[y][x] == UI_COL_FOCUS) ink_on_t2++;
            for (int x = 34; x < 48; x++) if (g_fb[y][x] == UI_COL_FOCUS) ink_on_t1++;
        }
        assert(ink_on_t2 >= 16 && ink_on_t1 == 0);

        /* Music stats fallback & Shuffle all Last detail */
        hm.books_resume_idx = 0u;
        hm.music_resume_idx = 0u;
        hm.music_resume_shuffle = 1u;
        ui_render_screen(UI_SCR_HOME, &hm);
        assert(strcmp(lv_label_get_text(objects.home_detail_2_1), "6 books \xC2\xB7 4 authors") == 0);
        assert(strcmp(lv_label_get_text(objects.home_detail_0_1), "Shuffle all \xC2\xB7 248 tracks") == 0);
        hm.music_resume_shuffle = 0u;
        ui_render_screen(UI_SCR_HOME, &hm);
        assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "248 tracks \xC2\xB7 21 albums") == 0);

        hm.books_count = hm.books_authors = hm.music_tracks = hm.music_albums = 1u;
        ui_render_screen(UI_SCR_HOME, &hm);
        assert(strcmp(lv_label_get_text(objects.home_detail_2_1), "1 book · 1 author") == 0);
        assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "1 track · 1 album") == 0);
        hm.books_count = hm.music_tracks = 3u;
        ui_render_screen(UI_SCR_HOME, &hm);
        assert(strcmp(lv_label_get_text(objects.home_detail_2_1), "3 books · 1 author") == 0);
        assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "3 tracks · 1 album") == 0);
        hm.music_albums = 0u;
        ui_render_screen(UI_SCR_HOME, &hm);
        assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "3 tracks") == 0);

        assert(strcmp(ui_count_word(UI_LANG_RU, UI_NOUN_BOOK, 21), "книга") == 0);
        assert(strcmp(ui_count_word(UI_LANG_RU, UI_NOUN_BOOK, 12), "книг") == 0);
        assert(strcmp(ui_count_word(UI_LANG_RU, UI_NOUN_BOOK, 22), "книги") == 0);
        assert(strcmp(ui_count_word(UI_LANG_PL, UI_NOUN_TRACK, 21), "utworów") == 0);
        assert(strcmp(ui_count_word(UI_LANG_PL, UI_NOUN_TRACK, 22), "utwory") == 0);
        assert(strcmp(ui_count_word(UI_LANG_SL, UI_NOUN_CHAPTER, 102), "poglavji") == 0);
        assert(strcmp(ui_count_word(UI_LANG_RO, UI_NOUN_TRACK, 20), "de piese") == 0);

        /* !sd_ok 4-tile state with red fault line on all 4 tiles */
        hm.sd_ok = 0;
        hm.home_focus = 1u;
        ui_render_screen(UI_SCR_HOME, &hm);
        for (int f = 0; f < 14; f++) { s_now += 16u; ui_port_task_handler(); }
        assert(lv_obj_has_flag(objects.home_tile_4, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.home_tile_5, LV_OBJ_FLAG_HIDDEN));
        assert(strcmp(lv_label_get_text(objects.home_detail_1_0), "Recordings") == 0);
        assert(strcmp(lv_label_get_text(objects.home_detail_1_1), "Storage error \xC2\xB7 connect USB") == 0);
        int red_px = 0;
        for (int y = 66; y < 80; y++)
            for (int x = 0; x < 160; x++)
                if (g_fb[y][x] == UI_COL_RED) red_px++;
        assert(red_px > 20);
    }

    /* 3. Grouped Books/Music rows, headers/rules, marks, title_off, statusMaxX truncation,
     *    compact footer >152 px fallback, and zero-leak switch back to flat Files */
    {
        ui_file_entry_t grp[4];
        memset(grp, 0, sizeof(grp));
        strcpy(grp[0].filename, "Stevenson");
        grp[0].is_header = 1u;
        strcpy(grp[1].filename, "Jekyll Hyde");
        grp[1].is_dir = 1u; grp[1].mark = UI_MARK_PLAY; grp[1].resume_sec = 3u; grp[1].duration_sec = 10u;
        strcpy(grp[2].filename, "Treasure Island");
        grp[2].is_dir = 1u; grp[2].mark = UI_MARK_DONE; grp[2].duration_sec = 8u;
        strcpy(grp[3].filename, "Other");
        grp[3].is_header  = 1u;
        grp[3].loose_root = 1u;

        ui_model_t gm = *base;
        gm.files = grp;
        gm.file_count = 4;
        gm.files_cap = 4;
        gm.file_sel = 1;
        gm.file_scroll = 0;
        gm.files_is_grouped = 1u;
        gm.files_lib = OPENFW_LIB_BOOKS;
        strcpy(gm.files_title, "Books");
        ui_render_screen(UI_SCR_FILES, &gm);

        assert(strcmp(lv_label_get_text(objects.files_bar_sub), "1 / 2") == 0);
        assert(strcmp(lv_label_get_text(objects.files_name_0), "STEVENSON") == 0);
        assert(lv_obj_get_style_text_font(objects.files_name_0, LV_PART_MAIN) == &ui_font_sm);
        assert(!lv_obj_has_flag(objects.files_hdr_rule_0, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.files_dot_0, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.files_mark_0, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.files_dur_0, LV_OBJ_FLAG_HIDDEN));

        assert(!lv_obj_has_flag(objects.files_mark_1, LV_OBJ_FLAG_HIDDEN));
        assert(strcmp(lv_label_get_text(objects.files_mark_1), "\xE2\x96\xB6") == 0);
        assert(lv_obj_get_style_width(objects.files_name_1, LV_PART_MAIN) == 134);
        assert(strcmp(lv_label_get_text(objects.files_footer), "OK Open \xC2\xB7 ch 3 of 10") == 0);

        assert(!lv_obj_has_flag(objects.files_mark_2, LV_OBJ_FLAG_HIDDEN));
        assert(strcmp(lv_label_get_text(objects.files_mark_2), "\xE2\x9C\x93") == 0);
        assert(lv_color_eq(lv_obj_get_style_text_color(objects.files_name_2, LV_PART_MAIN),
                           lv_color_hex(UI_HEX_DIM)));
        gm.file_sel = 2;
        ui_render_screen(UI_SCR_FILES, &gm);
        assert(strcmp(lv_label_get_text(objects.files_footer), "OK Open \xC2\xB7 Finished") == 0);

        /* Music root with Shuffle all row + Loose tracks */
        ui_file_entry_t mgrp[2];
        memset(mgrp, 0, sizeof(mgrp));
        strcpy(mgrp[0].filename, "Shuffle all");
        mgrp[0].mark = UI_MARK_SHUFFLE; mgrp[0].duration_sec = 248u;
        strcpy(mgrp[1].filename, "Loose tracks");
        mgrp[1].is_dir = 1u; mgrp[1].loose_root = 1u; mgrp[1].duration_sec = 4u;
        gm.files = mgrp;
        gm.file_count = 2;
        gm.files_cap = 2;
        gm.file_sel = 0;
        gm.files_lib = OPENFW_LIB_MUSIC;
        strcpy(gm.files_title, "Music");
        ui_render_screen(UI_SCR_FILES, &gm);
        assert(strcmp(lv_label_get_text(objects.files_mark_0), "\xEE\x80\x85") == 0);
        assert(strcmp(lv_label_get_text(objects.files_footer), "OK Play \xC2\xB7 248 tracks") == 0);

        mgrp[0].duration_sec = mgrp[1].duration_sec = 1u;
        ui_render_screen(UI_SCR_FILES, &gm);
        assert(strcmp(lv_label_get_text(objects.files_footer), "OK Play · 1 track") == 0);
        gm.file_sel = 1;
        ui_render_screen(UI_SCR_FILES, &gm);
        assert(strcmp(lv_label_get_text(objects.files_footer), "OK Open · 1 track") == 0);
        gm.files_lib = OPENFW_LIB_BOOKS;
        strcpy(gm.files_title, "Books");
        ui_render_screen(UI_SCR_FILES, &gm);
        assert(strcmp(lv_label_get_text(objects.files_footer), "OK Open · 1 chapter") == 0);

        /* statusMaxX() truncation on "War and Peace" + "2/135" + hp_plugged=1, title_off,
         * and >152 px compact footer across EN/FR/DE/RU */
        ui_file_entry_t chs[2];
        memset(chs, 0, sizeof(chs));
        strcpy(chs[0].filename, "01 - War and Peace - First Chapter.wav");
        chs[0].title_off = 21u; chs[0].mark = UI_MARK_DONE; chs[0].duration_sec = 600u;
        strcpy(chs[1].filename, "02 - War and Peace - Long Chapter.wav");
        chs[1].title_off = 21u; chs[1].mark = UI_MARK_PLAY; chs[1].resume_sec = 4528u; chs[1].duration_sec = 9465u;
        gm.files = chs;
        gm.file_count = 135;
        gm.files_cap = 2;
        gm.file_sel = 1;
        gm.file_scroll = 0;
        gm.files_is_grouped = 0u;
        gm.hp_plugged = 1u;
        strcpy(gm.files_title, "War and Peace");
        for (uint8_t li = 0u; li < (uint8_t)UI_LANG_COUNT; li++) {
            gm.cfg.lang = li;
            ui_render_screen(UI_SCR_FILES, &gm);
            lv_obj_update_layout(objects.files_bar);
            int32_t bar_l_end = lv_obj_get_x(objects.files_bar_l) +
                lv_text_get_width(lv_label_get_text(objects.files_bar_l),
                                  (uint32_t)strlen(lv_label_get_text(objects.files_bar_l)), &ui_font_sm, 0);
            int32_t sub_end = lv_obj_get_x(objects.files_bar_sub) +
                lv_text_get_width(lv_label_get_text(objects.files_bar_sub),
                                  (uint32_t)strlen(lv_label_get_text(objects.files_bar_sub)), &ui_font_sm, 0);
            assert(bar_l_end < lv_obj_get_x(objects.files_bar_sub));
            assert(sub_end <= lv_obj_get_x(objects.files_bar_hp));
            assert(strstr(lv_label_get_text(objects.files_bar_l), "...") != NULL);
            assert(strcmp(lv_label_get_text(objects.files_bar_sub), "2/135") == 0);
            assert(strcmp(lv_label_get_text(objects.files_name_0), "First Chapter") == 0);
            assert(strcmp(lv_label_get_text(objects.files_name_1), "Long Chapter") == 0);
            const char *ft = lv_label_get_text(objects.files_footer);
            assert(lv_text_get_width(ft, (uint32_t)strlen(ft), &ui_font_sm, 0) <= 152);
            if (li == UI_LANG_FR || li == UI_LANG_SK || li == UI_LANG_RU) {
                assert(strcmp(ft, "OK \xE2\x96\xB6 1:15:28 / 2:37:45") == 0);
            } else if (li == UI_LANG_EN) {
                assert(strcmp(ft, "OK Resume 1:15:28 / 2:37:45") == 0);
            }
        }
        /* Two-digit-hour chapter triggers compact fallback even in EN */
        chs[1].resume_sec = 36000u;
        chs[1].duration_sec = 45296u;
        gm.cfg.lang = UI_LANG_EN;
        ui_render_screen(UI_SCR_FILES, &gm);
        assert(strcmp(lv_label_get_text(objects.files_footer), "OK \xE2\x96\xB6 10:00:00 / 12:34:56") == 0);

        /* Switch back to flat Files: zero state leaked from header/done rows */
        ui_model_t fm = *base;
        ui_render_screen(UI_SCR_FILES, &fm);
        assert(lv_obj_has_flag(objects.files_hdr_rule_0, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.files_mark_0, LV_OBJ_FLAG_HIDDEN));
        assert(!lv_obj_has_flag(objects.files_dot_0, LV_OBJ_FLAG_HIDDEN));
        assert(!lv_obj_has_flag(objects.files_dur_0, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_get_style_text_font(objects.files_name_0, LV_PART_MAIN) == &ui_font_md);
        assert(lv_obj_get_style_y(objects.files_name_0, LV_PART_MAIN) == -2);   /* the md line box starts 2 rows above the 16 px row */
        assert(lv_obj_get_style_width(objects.files_name_0, LV_PART_MAIN) == 92);
        assert(lv_color_eq(lv_obj_get_style_text_color(objects.files_name_2, LV_PART_MAIN),
                           lv_color_hex(UI_HEX_TEXT)));
    }

    /* 4. Book / Shuffle / .cwx Player headers + player_hide_cwx toggle */
    {
        ui_model_t pm = *base;
        memset(&pm.play_file, 0, sizeof(pm.play_file));
        strcpy(pm.play_file.filename, "03_Dr_Jekyll_Was_Quite_at_Ease.wav");
        pm.play_file.title_off = 3u;
        pm.play_file.duration_sec = 2265u;
        pm.play_pos_sec = 928u;
        pm.play_has_transcript = 1;
        pm.player_hide_cwx = 1u;
        pm.play_item_idx = 3u;
        pm.play_item_total = 10u;
        strcpy(pm.play_ctx_title, "Jekyll Hyde");
        pm.hp_plugged = 0;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(lv_obj_has_flag(objects.play_bar_hp, LV_OBJ_FLAG_HIDDEN));
        assert(strcmp(lv_label_get_text(objects.play_bar_l), "3/10 \xC2\xB7 Jekyll Hyde") == 0);

        /* wired headphones: the icon is back in the player's status bar (the volume pill no longer says it).
         * It takes 11 px from the book title next to it, which is shortened to end before the icon. */
        pm.hp_plugged = 1u;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(!lv_obj_has_flag(objects.play_bar_hp, LV_OBJ_FLAG_HIDDEN));
        assert(strcmp(lv_label_get_text(objects.play_bar_hp), "\xEE\x80\x86") == 0);
        assert(strncmp(lv_label_get_text(objects.play_bar_l), "3/10 \xC2\xB7 Jekyll", 14) == 0);
        lv_obj_update_layout(objects.play_bar);
        assert(lv_obj_get_x(objects.play_bar_l) + lv_text_get_width(lv_label_get_text(objects.play_bar_l),
                   (uint32_t)strlen(lv_label_get_text(objects.play_bar_l)), &ui_font_sm, 0)
               <= lv_obj_get_x(objects.play_bar_hp));
        /* no volume pill at 1x: the title has the whole line and this one now fits without "..." */
        assert(lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_get_style_width(objects.player_date, LV_PART_MAIN) == 152);
        assert(strcmp(lv_label_get_text(objects.player_date), "Dr Jekyll Was Quite at Ease") == 0);
        assert(lv_text_get_width("Dr Jekyll Was Quite at Ease", 27u, &ui_font_sm, 0) <= 152);
        assert(strcmp(lv_label_get_text(objects.player_footer),
                      "\xE2\x97\x80 10s \xC2\xB7 OK Pause \xC2\xB7 10s \xE2\x96\xB6") == 0);
        /* while the volume changes the pill is up and the title makes room for it */
        pm.play_vol_hi = 1u;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(!lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "\xEE\x80\x86 60%") == 0);
        assert(lv_obj_get_style_width(objects.player_date, LV_PART_MAIN) ==
               lv_obj_get_style_x(objects.player_vol_pill, LV_PART_MAIN) - 8);
        pm.play_vol_hi = 0u;
        pm.hp_plugged  = 0u;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.play_bar_hp, LV_OBJ_FLAG_HIDDEN));

        /* Shorter chapter title with title_off fits completely without ellipsis */
        strcpy(pm.play_file.filename, "03_The_Carew_Case.wav");
        pm.play_file.title_off = 3u;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(strcmp(lv_label_get_text(objects.player_date), "The Carew Case") == 0);
        strcpy(pm.play_file.filename, "03_Dr_Jekyll_Was_Quite_at_Ease.wav");
        pm.play_file.title_off = 3u;

        /* Toggle .cwx back ON -> player_tr with no push transition + "· 3/10" */
        pm.player_hide_cwx = 0u;
        pm.tr_speaker_name[0] = '\0';
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(!ui_transition_busy());
        assert(strcmp(lv_label_get_text(objects.ptr_bar_sub), "/ 37:45 \xC2\xB7 3/10") == 0);

        /* Shuffle .cwx long time -> "· \xEE\x80\x85" fits before battery (x < 140) */
        pm.play_is_shuffle = 1u;
        pm.play_pos_sec = 3723u;
        pm.play_file.duration_sec = 5400u;
        strcpy(pm.play_ctx_tag, "\xF0\x9F\x94\x80");
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(strcmp(lv_label_get_text(objects.ptr_bar_sub), "/ 1:30:00 \xC2\xB7 \xEE\x80\x85") == 0);
        int32_t sub_r = lv_obj_get_x(objects.ptr_bar_sub) +
            lv_text_get_width(lv_label_get_text(objects.ptr_bar_sub),
                              (uint32_t)strlen(lv_label_get_text(objects.ptr_bar_sub)), &ui_font_sm, 0);
        assert(sub_r < 140);

        /* Shuffle standard player + player_track_first + speed-dial on hold */
        pm.player_hide_cwx = 1u;
        pm.player_track_first = 1u;
        pm.play_pos_sec = 204u;
        pm.play_file.duration_sec = 619u;
        strcpy(pm.play_ctx_title, "Demo Artist");
        strcpy(pm.play_file.filename, "Track One.wav");
        pm.play_file.title_off = 0u;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(strcmp(lv_label_get_text(objects.play_bar_l), "\xEE\x80\x85 \xC2\xB7 Demo Artist") == 0);
        assert(strcmp(lv_label_get_text(objects.player_date), "Track One") == 0);
        assert(strcmp(lv_label_get_text(objects.player_footer),
                      "\xE2\x97\x80 Prev \xC2\xB7 OK Pause \xC2\xB7 \xE2\x96\xB6 Next") == 0);

        /* Music keeps the track hints even with the default speed dial. */
        pm.play_lib = OPENFW_LIB_MUSIC;
        pm.cfg.skip_mode = UI_SKIP_JUMP;
        pm.player_track_first = 0u;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(strstr(lv_label_get_text(objects.player_footer), "Prev"));
        assert(strstr(lv_label_get_text(objects.player_footer), "Next"));
        pm.play_scrub_speed = 2;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(strncmp(lv_label_get_text(objects.play_bar_l), "Fast", 4) == 0);
        assert(strstr(lv_label_get_text(objects.player_footer), "4\xC3\x97") != NULL);
        pm.play_scrub_speed = 0;

        pm.play_lib = base->play_lib;
        pm.player_track_first = 1u;
        /* Narrow < 24 px context omission guard */
        pm.play_is_shuffle = 0u;
        strcpy(pm.play_ctx_tag, "123/4567890");
        strcpy(pm.play_ctx_title, "Long Context");
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(strcmp(lv_label_get_text(objects.play_bar_l), "123/4567890") == 0);

        /* Regression: >= 10h .cwx (10:23:45 / 12:34:56 · 135/135) both with and without tr_speaker_name */
        pm.play_has_transcript = 1;
        pm.player_hide_cwx = 0u;
        pm.play_scrub_speed = 0;
        pm.play_state = 0u;
        pm.play_pos_sec = 37425u;
        pm.play_file.duration_sec = 45296u;
        pm.play_item_idx = 135u;
        pm.play_item_total = 135u;
        pm.play_ctx_tag[0] = '\0';
        pm.tr_speaker_name[0] = '\0';
        ui_render_screen(UI_SCR_PLAYER, &pm);
        lv_obj_update_layout(objects.ptr_bar);
        assert(strcmp(lv_label_get_text(objects.ptr_bar_l), "10:23:45") == 0);
        assert(lv_obj_get_self_height(objects.ptr_bar_l) <= lv_font_get_line_height(&ui_font_sm));
        assert(strstr(lv_label_get_text(objects.ptr_bar_sub), "135/135") != NULL);
        {
            const char *sub_txt = lv_label_get_text(objects.ptr_bar_sub);
            int32_t ptr_sub_r = lv_obj_get_x(objects.ptr_bar_sub) +
                lv_text_get_width(sub_txt, (uint32_t)strlen(sub_txt), &ui_font_sm, 0);
            assert(ptr_sub_r < 140);
        }

        strcpy(pm.tr_speaker_name, "Speaker");
        ui_render_screen(UI_SCR_PLAYER, &pm);
        lv_obj_update_layout(objects.ptr_bar);
        {
            const char *pos_txt = lv_label_get_text(objects.ptr_bar_l);
            int32_t pos_w = lv_text_get_width(pos_txt, (uint32_t)strlen(pos_txt), &ui_font_sm, 0);
            assert(lv_obj_get_self_height(objects.ptr_bar_l) <= lv_font_get_line_height(&ui_font_sm));
            assert(lv_obj_get_x(objects.ptr_bar_l) + pos_w < lv_obj_get_x(objects.ptr_spk_dot));
            assert(lv_obj_get_x(objects.ptr_spk_dot) + lv_obj_get_width(objects.ptr_spk_dot) <
                   lv_obj_get_x(objects.ptr_bar_sub));
        }

        /* Regression: FFW / REW / PAUSE icons never wrap (>1 line) or overlap bar_l on player & player_tr */
        for (int tr_mode = 0; tr_mode < 2; tr_mode++) {
            static const struct { int8_t speed; uint8_t state; } ic_cases[3] = {
                {  2, 0u }, /* UI_ICON_FFW / UI_ICON_RIGHT */
                { -2, 0u }, /* UI_ICON_REW / UI_ICON_LEFT  */
                {  0, 1u }, /* UI_ICON_PAUSE               */
            };
            pm.player_hide_cwx = (uint8_t)(tr_mode ? 0u : 1u);
            for (size_t ci = 0; ci < 3u; ci++) {
                pm.play_scrub_speed = ic_cases[ci].speed;
                pm.play_state       = ic_cases[ci].state;
                ui_render_screen(UI_SCR_PLAYER, &pm);
                lv_obj_t *bar = tr_mode ? objects.ptr_bar : objects.play_bar;
                lv_obj_t *ic  = tr_mode ? objects.ptr_bar_ic : objects.play_bar_ic;
                lv_obj_t *bl  = tr_mode ? objects.ptr_bar_l : objects.play_bar_l;
                lv_obj_update_layout(bar);
                const char *ic_txt = lv_label_get_text(ic);
                int32_t ic_w = lv_text_get_width(ic_txt, (uint32_t)strlen(ic_txt), &ui_font_sm, 0);
                assert(lv_obj_get_self_height(ic) <= lv_font_get_line_height(&ui_font_sm));
                assert(lv_obj_get_x(bl) >= lv_obj_get_x(ic) + ic_w + 2);
            }
        }
    }

    /* A Music CWX uses "Lyrics" as its speaker label. Show the track title there. */
    {
        ui_model_t pm = *base;
        pm.play_lib = OPENFW_LIB_MUSIC;
        pm.play_file = (ui_file_entry_t){ .filename = "02_Night_Train.m4a", .title_off = 3, .duration_sec = 205 };
        pm.play_has_transcript = 1;
        pm.play_item_idx = 2;
        pm.play_item_total = 12;
        strcpy(pm.tr_speaker_name, "Lyrics");
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(lv_obj_has_flag(objects.ptr_spk_dot, LV_OBJ_FLAG_HIDDEN));
        assert(!strcmp(lv_label_get_text(objects.ptr_bar_sub), "Night Train · 2/12"));

        pm.play_vol_hi = 1;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(lv_obj_has_flag(objects.ptr_bar_sub, LV_OBJ_FLAG_HIDDEN));
        pm.play_vol_hi = 0;
        pm.play_scrub_speed = 4;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(strstr(lv_label_get_text(objects.ptr_bar_sub), "4×"));
        pm.play_scrub_speed = 0;
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(!lv_obj_has_flag(objects.ptr_bar_sub, LV_OBJ_FLAG_HIDDEN));
        assert(!strcmp(lv_label_get_text(objects.ptr_bar_sub), "Night Train · 2/12"));

        /* A new track can arrive before its first timed line. */
        pm.tr_speaker_name[0] = '\0';
        pm.play_is_shuffle = 1;
        pm.play_file.shared_credit = 1;
        strcpy(pm.play_file.filename, "03_Long Repeated Band Name - Étoile.mp3");
        ui_render_screen(UI_SCR_PLAYER, &pm);
        assert(!strcmp(lv_label_get_text(objects.ptr_bar_sub), "Étoile · \xEE\x80\x85"));

        pm.play_file.shared_credit = 0;
        strcpy(pm.play_file.filename, "04_A_very_long_song_title_that_needs_more_space.wav");
        ui_render_screen(UI_SCR_PLAYER, &pm);
        lv_obj_update_layout(objects.ptr_bar);
        const char *title = lv_label_get_text(objects.ptr_bar_sub);
        assert(!strncmp(title, "A very long", 11) && strstr(title, "..."));
        assert(lv_obj_get_x(objects.ptr_bar_sub) + lv_text_get_width(title, (uint32_t)strlen(title), &ui_font_sm, 0)
               < lv_obj_get_x(objects.ptr_batt));
    }

    /* R3-2..R3-16 M6 Phase 3 UI regressions */
    {
        /* R3-2: Windowed grouped list uses CPU0 file_sel_ord / file_sel_total */
        ui_file_entry_t win[3];
        memset(win, 0, sizeof(win));
        strcpy(win[0].filename, "Artist B");
        win[0].is_header = 1u;
        strcpy(win[1].filename, "Album 1");
        win[1].is_dir = 1u;
        strcpy(win[2].filename, "Album 2");
        win[2].is_dir = 1u;
        ui_model_t wm = *base;
        wm.files = win;
        wm.files_offset = 2;
        wm.files_cap = 3;
        wm.file_count = 5;
        wm.file_sel = 3;
        wm.file_scroll = 2;
        wm.file_sel_ord = 2u;
        wm.file_sel_total = 3u;
        wm.files_is_grouped = 1u;
        wm.files_lib = OPENFW_LIB_MUSIC;
        strcpy(wm.files_title, "Music");
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(strcmp(lv_label_get_text(objects.files_bar_sub), "2 / 3") == 0);
        assert(pixel565(lv_obj_get_style_bg_color(objects.files_row_1, LV_PART_MAIN)) == UI_COL_FOCUS);
        assert(pixel565(lv_obj_get_style_text_color(objects.files_name_1, LV_PART_MAIN)) == UI_COL_BLACK);

        /* Only the album rows are in this IPC window. The artist is supplied
         * by CPU0, and a delayed refresh must survive slot reuse. */
        wm.files = win + 1;
        wm.files_offset = wm.file_scroll = 3;
        wm.files_cap = 2;
        strcpy(wm.files_title, "Artist B");
        strcpy(win[1].filename, "2026 - Album 1");
        win[1].duration_sec = 10;
        wm.cover_page = UI_COVER_NOTE;
        ui_render_screen(UI_SCR_FILES, &wm);
        s_now += 300u;
        ui_port_task_handler();
        ui_port_render_now();
        assert(!strcmp(lv_label_get_text(objects.album_bar_l), "Artist B"));
        assert(!strcmp(lv_label_get_text(objects.album_line_0), "Album 1"));
        assert(strstr(lv_label_get_text(objects.album_footer), "2026") != NULL);
        assert(lv_obj_has_flag(objects.album_cover, LV_OBJ_FLAG_HIDDEN));
        assert(!lv_obj_has_flag(objects.album_note, LV_OBJ_FLAG_HIDDEN));
        for (unsigned slot = CWR_SLOT0; slot <= CWR_SLOT1; slot++) {
            unsigned fill = slot == CWR_SLOT0 ? 0x5Au : 0xA5u;
            memset(cwr_page(CWR_PLAYER), fill, UI_COVER_BYTES);
            wm.cover_page = wm.tr_page = CWR_PLAYER + 1;
            ui_stage_snapshot_media(&wm, UI_SCR_FILES, slot - CWR_SLOT0);
            assert(wm.cover_page == slot + 1 && !wm.tr_page);
            memset(cwr_page(CWR_PLAYER), 0x11, UI_COVER_BYTES);
            ui_render_screen(UI_SCR_FILES, &wm);
            assert(lv_obj_has_flag(objects.album_note, LV_OBJ_FLAG_HIDDEN));
            assert(!lv_obj_has_flag(objects.album_cover, LV_OBJ_FLAG_HIDDEN));
            assert(g_fb[20][2] == fill * 257u);
            memset(cwr_page(slot), 0xCC, UI_COVER_BYTES);
            lv_obj_invalidate(objects.album_cover);
            ui_port_render_now();
            for (unsigned y = 0; y < UI_COVER_SIDE; y++)
                for (unsigned x = 0; x < UI_COVER_SIDE; x++)
                    assert(g_fb[y + 20][x + 2] == fill * 257u);
        }
        wm.files_lib = OPENFW_LIB_BOOKS;
        strcpy(wm.files_title, "Orwell");
        strcpy(win[1].filename, "1984 - I");
        win[1].mark = UI_MARK_PLAY;
        win[1].resume_sec = 3;
        wm.cover_page = UI_COVER_NOTE;
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(!strcmp(lv_label_get_text(objects.album_note), ui_icon_glyph(UI_ICON_BOOK)));
        assert(!strcmp(lv_label_get_text(objects.album_line_0), "1984 - I"));
        assert(strstr(lv_label_get_text(objects.album_footer), "ch 3 of 10"));
        win[1].mark = UI_MARK_DONE;
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(strstr(lv_label_get_text(objects.album_footer), "Finished"));
        wm.files_lib = OPENFW_LIB_MUSIC;
        strcpy(wm.files_title, "Artist B");
        win[1].mark = win[1].resume_sec = 0;
        wm.file_sel = 4;
        wm.cover_page = UI_COVER_NOTE;
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(lv_obj_has_flag(objects.album_cover, LV_OBJ_FLAG_HIDDEN));
        assert(!strcmp(lv_label_get_text(objects.album_note), ui_icon_glyph(UI_ICON_MUSIC)));
        assert(!strcmp(lv_label_get_text(objects.album_line_0), "Album 2"));
        assert(!strstr(lv_label_get_text(objects.album_footer), "2026"));
        wm.cover_page = 0;
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(!strcmp(lv_label_get_text(objects.files_name_1), "Album 2"));

        /* Names that would share the same visible prefix must still let
         * the user pick the intended song or take at the normal font size. */
        wm.files_is_grouped = 0;
        win[1].is_dir = win[2].is_dir = 0;
        win[1].shared_credit = win[2].shared_credit = 1;
        strcpy(win[1].filename, "Long Repeated Band Name - First.mp3");
        strcpy(win[2].filename, "Long Repeated Band Name - Last.mp3");
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(!strcmp(lv_label_get_text(objects.files_name_0), "First"));
        assert(!strcmp(lv_label_get_text(objects.files_name_1), "Last"));
        win[1].shared_credit = win[2].shared_credit = 0;
        win[1].has_versions = win[2].has_versions = 1;
        strcpy(win[1].filename, "The Show (live session 2024).mp3");
        strcpy(win[2].filename, "The Show (live session 2025).mp3");
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(!strcmp(lv_label_get_text(objects.files_name_0), "The Show · 2024"));
        assert(!strcmp(lv_label_get_text(objects.files_name_1), "The Show · 2025"));
        assert(lv_obj_get_style_text_font(objects.files_name_1, LV_PART_MAIN) == &ui_font_md);

        /* R3-3: Speaker truncation preserves Book/Shuffle tag */
        ui_model_t spm = *base;
        spm.play_has_transcript = 1;
        spm.player_hide_cwx = 0u;
        spm.play_pos_sec = 37425u;
        spm.play_file.duration_sec = 45296u;
        spm.play_item_idx = 3u;
        spm.play_item_total = 10u;
        strcpy(spm.tr_speaker_name, "Long Speaker Name.");
        ui_render_screen(UI_SCR_PLAYER, &spm);
        lv_obj_update_layout(objects.ptr_bar);
        assert(strstr(lv_label_get_text(objects.ptr_bar_sub), "3/10") != NULL);
        {
            const char *pt = lv_label_get_text(objects.ptr_bar_l);
            int32_t pw = lv_text_get_width(pt, (uint32_t)strlen(pt), &ui_font_sm, 0);
            assert(lv_obj_get_x(objects.ptr_bar_l) + pw < lv_obj_get_x(objects.ptr_spk_dot));
        }
        spm.play_is_shuffle = 1u;
        ui_render_screen(UI_SCR_PLAYER, &spm);
        assert(strstr(lv_label_get_text(objects.ptr_bar_sub), "\xEE\x80\x85") != NULL);

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        /* R3-4: Idle Sync pip + detail shown when bt_unsynced_count > 0 even with bt_auto_sync == 0 */
        {
            ui_model_t sy = *base;
            sy.sd_ok = 1;
            sy.books_count = 1u;
            sy.music_count = 0u;
            sy.bt_auto_sync = 0u;
            sy.bt_unsynced_count = 3u;
            sy.bt_bg_state = UI_BT_BG_OFF;
            strcpy(sy.bt_name, "Zirmeto_1D");
            sy.home_focus = 0u;
            ui_render_screen(UI_SCR_HOME, &sy);
            for (int f = 0; f < 14; f++) { s_now += 16u; ui_port_task_handler(); }
            assert(!lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN));
            assert(strcmp(lv_label_get_text(objects.home_detail_4_1), "3 unsynced \xC2\xB7 Zirmeto_1D") == 0);
            sy.bt_phone_known = 1u;
            ui_render_screen(UI_SCR_HOME, &sy);
            assert(strcmp(lv_label_get_text(objects.home_detail_4_1), "3 unsynced \xC2\xB7 Auto sync Off") == 0);
            sy.bt_auto_sync = 1u;
            ui_render_screen(UI_SCR_HOME, &sy);
            assert(strcmp(lv_label_get_text(objects.home_detail_4_1), "3 unsynced \xC2\xB7 Zirmeto_1D") == 0);
        }
#endif

        /* R3-5 & R3-8: Music Shuffle priority over stale album fields + long title truncation before suffix */
        {
            ui_model_t hm = *base;
            hm.sd_ok = 1;
            hm.books_count = 4u;
            hm.books_authors = 2u;
            hm.music_count = 8u;
            hm.music_albums = 8u;
            hm.music_tracks = 42u;
            strcpy(hm.books_resume_title, "Very Long Book Title!");
            hm.books_resume_idx = 3u;
            hm.books_resume_total = 12u;
            strcpy(hm.music_resume_title, "Very Long Album Name!");
            hm.music_resume_idx = 2u;
            hm.music_resume_total = 10u;
            hm.music_resume_shuffle = 1u;
            ui_render_screen(UI_SCR_HOME, &hm);
            for (int f = 0; f < 14; f++) { s_now += 16u; ui_port_task_handler(); }
            const char *bdet = lv_label_get_text(objects.home_detail_2_1);
            assert(strlen(bdet) >= strlen("ch 3 of 12") &&
                   strcmp(bdet + strlen(bdet) - strlen("ch 3 of 12"), "ch 3 of 12") == 0);
            assert(lv_text_get_width(bdet, (uint32_t)strlen(bdet), &ui_font_sm, 0) <= 154);
            assert(strcmp(lv_label_get_text(objects.home_detail_3_1), "Shuffle all \xC2\xB7 42 tracks") == 0);
            hm.music_resume_shuffle = 0u;
            ui_render_screen(UI_SCR_HOME, &hm);
            const char *mdet = lv_label_get_text(objects.home_detail_3_1);
            assert(strlen(mdet) >= strlen("2 of 10") &&
                   strcmp(mdet + strlen(mdet) - strlen("2 of 10"), "2 of 10") == 0);
            assert(lv_text_get_width(mdet, (uint32_t)strlen(mdet), &ui_font_sm, 0) <= 154);
        }

        /* R3-6, R3-14, R3-15, R3-16, F-12/T3-23: Strict recording pattern, /record-ns date title, >=1h Files dur, loose_root guard, Turkish I/S */
        {
            ui_file_entry_t fl[6];
            memset(fl, 0, sizeof(fl));
            strcpy(fl[0].filename, "1984.wav");
            fl[0].in_record_dir = 1u;
            fl[0].duration_sec = 4528u; /* 1:15:28 */
            strcpy(fl[1].filename, "REC_0043.wav");
            fl[1].in_record_dir = 0u;
            strcpy(fl[2].filename, "REC_0043.wav");
            fl[2].in_record_dir = 1u;
            fl[2].dt = (rtc_datetime_t){ .year = 2026u, .month = 5u, .day = 1u, .hour = 14u, .minute = 30u };
            strcpy(fl[3].filename, "REC_0043.wav");
            fl[3].in_record_dir = 0u;
            fl[3].in_record_ns = 1u;
            fl[3].dt = (rtc_datetime_t){ .year = 2026u, .month = 5u, .day = 1u, .hour = 14u, .minute = 30u };
            strcpy(fl[4].filename, "Other");
            fl[4].loose_root = 0u;
            strcpy(fl[5].filename, "\xC4\xB1 \xC5\xBF"); /* ı ſ */
            fl[5].is_header = 1u;

            ui_model_t fm = *base;
            fm.cfg.lang = UI_LANG_DE;
            fm.now = (rtc_datetime_t){ .year = 2026u, .month = 5u, .day = 1u, .hour = 15u, .minute = 0u };
            fm.files = fl;
            fm.files_offset = 0;
            fm.files_cap = 6;
            fm.file_count = 6;
            fm.file_sel = 0;
            fm.file_scroll = 0;
            fm.files_is_grouped = 0u;
            fm.files_title[0] = '\0';
            ui_render_screen(UI_SCR_FILES, &fm);
            lv_obj_update_layout(objects.files_row_0);
            assert(strcmp(lv_label_get_text(objects.files_name_0), "1984") == 0);
            assert(strcmp(lv_label_get_text(objects.files_dur_0), "1:15:28") == 0);
            assert(lv_obj_get_self_height(objects.files_dur_0) <= lv_font_get_line_height(&ui_font_sm));
            assert(lv_obj_get_x(objects.files_name_0) + lv_obj_get_width(objects.files_name_0) <=
                   lv_obj_get_x(objects.files_dur_0));
            assert(strcmp(lv_label_get_text(objects.files_name_1), "REC 0043") == 0);
            assert(strcmp(lv_label_get_text(objects.files_name_2), "Heute 14:30") == 0);

            fm.file_scroll = 1;
            fm.file_sel = 3;
            ui_render_screen(UI_SCR_FILES, &fm);
            assert(strcmp(lv_label_get_text(objects.files_name_2), "Heute 14:30") == 0);

            /* Verify /record-ns generic name formats as timestamp on Home (Last) and Player */
            fm.has_last = 1;
            fm.last_in_books = 0u;
            fm.last_lib = OPENFW_LIB_FILES;
            fm.last_file = fl[3];
            fm.home_focus = 0u;
            ui_render_screen(UI_SCR_HOME, &fm);
            assert(strncmp(lv_label_get_text(objects.home_detail_0_1), "Heute 14:30", 11) == 0);
            fm.play_file = fl[3];
            fm.play_has_transcript = 0;
            ui_render_screen(UI_SCR_PLAYER, &fm);
            assert(strcmp(lv_label_get_text(objects.player_date), "Heute 14:30") == 0);

            fm.file_scroll = 4;
            fm.file_sel = 4;
            ui_render_screen(UI_SCR_FILES, &fm);
            assert(strcmp(lv_label_get_text(objects.files_name_0), "Other") == 0); /* loose_root==0: NOT translated */
            assert(strcmp(lv_label_get_text(objects.files_name_1), "I S") == 0);
        }

        /* R3-9: CPU1 render ignores/does not mutate global g_ui_lang */
        {
            ui_i18n_set_lang(UI_LANG_FR);
            ui_model_t lm = *base;
            lm.cfg.lang = UI_LANG_DE;
            lm.hp_plugged = 0u;
            lm.set_scroll = 0;
            lm.set_sel = 0;
            ui_render_screen(UI_SCR_SETTINGS, &lm);
            assert(strncmp(lv_label_get_text(objects.set_bar_l), "Einstell", 8) == 0);
            const char *sound = lv_label_get_text(objects.set_lbl_0);
            assert(strncmp(sound, ui_icon_glyph(UI_ICON_EQUALIZER), 3) == 0 && sound[3] == ' ');
            assert(strcmp(sound + 4, ui_tr_lang(UI_LANG_DE, UI_STR_SET_SOUND)) == 0);
            assert(ui_i18n_get_lang() == UI_LANG_FR);
            ui_i18n_set_lang(UI_LANG_EN);
        }
    }

    /* 5. Regression: Loose tracks localized in files_bar_l, Greek ϊ/ϋ uppercased, lone bytes & is_header footer */
    {
        ui_model_t lm = *base;
        lm.hp_plugged = 0u;
        strcpy(lm.files_title, "Loose tracks");
        lm.cfg.lang = UI_LANG_DE;
        ui_render_screen(UI_SCR_FILES, &lm);
        assert(strcmp(lv_label_get_text(objects.files_bar_l), ui_tr_lang(UI_LANG_DE, UI_STR_LOOSE_TRACKS)) == 0);
        lm.cfg.lang = UI_LANG_IT;
        ui_render_screen(UI_SCR_FILES, &lm);
        assert(strcmp(lv_label_get_text(objects.files_bar_l), ui_tr_lang(UI_LANG_IT, UI_STR_LOOSE_TRACKS)) == 0);

        ui_file_entry_t hdr_test[2];
        memset(hdr_test, 0, sizeof(hdr_test));
        strcpy(hdr_test[0].filename, "\xCF\x8A \xCF\x8B"); /* "ϊ ϋ" */
        hdr_test[0].is_header = 1u;
        strcpy(hdr_test[1].filename, "A\xE1" "B");         /* invalid lone byte 0xE1 */
        hdr_test[1].is_header = 1u;
        lm.cfg.lang = UI_LANG_EN;
        lm.files = hdr_test;
        lm.file_count = 2;
        lm.files_cap = 2;
        lm.file_sel = 0;
        lm.file_scroll = 0;
        lm.files_is_grouped = 1u;
        lm.files_lib = OPENFW_LIB_BOOKS;
        strcpy(lm.files_title, "Books");
        ui_render_screen(UI_SCR_FILES, &lm);
        assert(strcmp(lv_label_get_text(objects.files_name_0), "\xCE\xAA \xCE\xAB") == 0); /* "Ϊ Ϋ" */
        assert(strcmp(lv_label_get_text(objects.files_name_1), "A\xE1" "B") == 0);
        assert(strcmp(lv_label_get_text(objects.files_footer), "") == 0);
    }
}

int main(int argc, char **argv)
{
    const char *out_ppm = (argc > 1) ? argv[1] : "/tmp/sl6801_openfw/ui_all_screens.ppm";

    lcd_set_rotation(1);

    /* Sanity-check LCD bounds/NULL/digits guards */
    lcd_draw_str(0u, 0u, NULL, UI_COL_TEXT, UI_COL_BG);
    lcd_draw_str_2x(0u, 0u, NULL, UI_COL_TEXT, UI_COL_BG);
    lcd_draw_hex(0u, 0u, 0xDEADBEEFu, 12u, UI_COL_TEXT, UI_COL_BG);
    lcd_fill_rect(65530u, 65530u, 20u, 20u, UI_COL_BG);
    {
        uint16_t tmp_px[16];
        for (int i = 0; i < 16; i++) tmp_px[i] = UI_COL_TEXT;
        lcd_blit_rgb565_stride(158u, 78u, 4u, 4u, tmp_px, 4u);
        lcd_blit_rgb565_alpha(158u, 78u, 4u, 4u, tmp_px, 255u);
        lcd_blit_rgb565_alpha(158u, 78u, 4u, 4u, tmp_px, 0u);
        lcd_blit_rgb565_alpha(158u, 78u, 4u, 4u, tmp_px, 128u);
    }

    ui_spectrogram_t spec;
    ui_spec_reset(&spec);
    {
        int16_t silent[128] = {0};
        ui_spec_push_pcm(&spec, silent, 128u, 1u, 1);
        for (unsigned row = 0; row < UI_SPEC_H; ++row) {
            assert(spec.pixels[row][0] == UI_COL_BG);
            assert(spec.pixels[row][UI_SPEC_W - 1] == UI_COL_BG);
        }
    }
    /* Feed realistic synthetic voice sweep into spectrogram + drop 2 markers */
    for (int col = 0; col < 144; col++) {
        int16_t pcm[128];
        float f0 = 300.0f + 900.0f * (0.5f + 0.5f * sinf((float)col * 0.11f));
        float amp = ((col % 28) < 20) ? 14000.0f : 800.0f;
        for (int i = 0; i < 128; i++) {
            float t = (float)i / 16000.0f;
            float s = sinf(6.2831853f * f0 * t) * 0.6f
                    + sinf(6.2831853f * (f0 * 2.0f) * t) * 0.3f
                    + sinf(6.2831853f * (f0 * 3.0f) * t) * 0.15f;
            pcm[i] = (int16_t)(s * amp);
        }
        ui_spec_push_pcm(&spec, pcm, 128u, 1u, 0);
        if (col == 60 || col == 112) {
            ui_spec_drop_marker(&spec);
        }
    }

    /* Markers keep the brightest ink. Spectral peaks stop at ink-2. */
    for (unsigned row = 0; row < UI_SPEC_H; ++row) {
        assert(spec.pixels[row][60] == UI_COL_TEXT);
        assert(spec.pixels[row][112] == UI_COL_TEXT);
        for (unsigned col = 0; col < UI_SPEC_W; ++col) {
            if (spec.pixels[row][col] == UI_COL_TEXT) {
                assert(row < 2 || spec.markers[col]);
            } else {
                assert(spec.pixels[row][col] <= UI_COL_DIM);
            }
        }
    }

    static const ui_file_entry_t demo_files[4] = {
        { .filename = "REC_0043.wav", .dt = { 2026, 11, 20, 5, 14, 32, 0 }, .duration_sec = 192,  .resume_sec = 65, .unplayed = 1, .has_transcript = 1, .channels = 2, .is_dir = 0, .in_record_dir = 1 },
        { .filename = "REC_0042.wav", .dt = { 2026, 11, 20, 5,  9,  5, 0 }, .duration_sec = 1475, .resume_sec = 0,  .unplayed = 0, .has_transcript = 1, .channels = 2, .is_dir = 0, .in_record_dir = 1 },
        { .filename = "REC_0041.wav", .dt = { 2026, 11, 19, 4, 18, 47, 0 }, .duration_sec = 38,   .resume_sec = 0,  .unplayed = 1, .has_transcript = 0, .channels = 1, .is_dir = 0, .in_record_dir = 1 },
        { .filename = "REC_0040.wav", .dt = { 2026, 11, 16, 1,  8,  2, 0 }, .duration_sec = 245,  .resume_sec = 0,  .unplayed = 0, .has_transcript = 0, .channels = 2, .is_dir = 0, .in_record_dir = 1 },
    };

    ui_model_t m;
    memset(&m, 0, sizeof(m));
    ui_settings_defaults(&m.cfg);
    assert(m.cfg.sound_mode == AUDIO_DSP_VOICE_CLARITY);
    m.now          = (rtc_datetime_t){ 2026, 11, 20, 5, 14, 32, 0 };
    m.batt_pct     = 72;
    m.batt_mv      = 3920;
    m.hp_plugged   = 1;
    m.sd_ok        = 1;
    m.sd_total_mb  = 59596;
    m.sd_free_sec  = 18u * 3600u + 20u * 60u;
    strcpy(m.bt_name, "Zirmeto_1D");
    m.home_focus   = 1;
    m.has_last     = 1;
    m.last_file    = demo_files[0];
    m.files        = demo_files;
    m.file_count   = 4;
    m.file_sel     = 0;
    m.file_scroll  = 0;
    m.spec         = &spec;

    /* 0: Home (Files focused) */
    ui_port_boot_fade(check_boot_fade);
    ui_render_screen(UI_SCR_HOME, &m);
    assert(boot_frame == 2 && memcmp(g_fb, boot_home, sizeof(g_fb)) == 0);
    capture_shot(0);

    /* Drive the real UI timers at 60 Hz. Only the footer and underline
     * should be flushed once the newly selected tiles have been painted. */
    lv_obj_t *footer = objects.home_details;
    int32_t page_width = lv_obj_get_width(footer);
    assert(lv_obj_get_scroll_x(footer) == page_width);
    m.home_focus = 0;
    ui_render_screen(UI_SCR_HOME, &m);
    int32_t last_scroll = page_width;
    unsigned moving_frames = 0;
    for (unsigned frame = 0; frame < 10; frame++) {
        uint32_t start = g_written_pixels;
        s_now += 16u;
        ui_port_task_handler();
        int32_t offset = lv_obj_get_scroll_x(footer);
        assert(offset <= last_scroll);
        if (g_written_pixels > start) moving_frames++;
        assert(g_written_pixels - start <= 160u * 38u);
        last_scroll = offset;
    }
    assert(last_scroll == 0 && moving_frames >= 5);
    assert(!ui_port_is_animating());
    int32_t mid_x = lv_obj_get_x(objects.home_focus_mark);
    uint32_t before;

    for (uint8_t focus = 1; focus <= 3; focus++) {
        m.home_focus = focus;
        ui_render_screen(UI_SCR_HOME, &m);
        assert(lv_obj_get_x(objects.home_focus_mark) == mid_x);
        assert(lv_anim_count_running() == 1u);
        s_now += 16u;
        ui_port_task_handler();
        ui_port_render_now();
        mid_x = lv_obj_get_x(objects.home_focus_mark);
    }
    s_now += 300u;
    ui_port_task_handler();
    ui_port_render_now();
    assert(lv_obj_get_x(objects.home_focus_mark) == lv_obj_get_x(objects.home_tile_3) +
           (lv_obj_get_width(objects.home_tile_3) - lv_obj_get_width(objects.home_focus_mark)) / 2);
    assert(lv_obj_get_scroll_x(footer) == 3 * page_width);
    assert(!ui_port_is_animating());
    before = g_written_pixels;
    ui_render_screen(UI_SCR_HOME, &m);
    assert(g_written_pixels == before);

    /* Clamped out-of-range home_focus stays safe */
    m.home_focus = 99;
    ui_render_screen(UI_SCR_HOME, &m);
    assert(lv_obj_get_scroll_x(footer) == 3 * page_width);

    /* 4/5/6-tile all-visible Home stepping (non-scrolling strip + exact integer widths) */
    {
        lv_obj_t *home_tiles[UI_HOME_MAX_TILES] = {
            objects.home_tile_0, objects.home_tile_1, objects.home_tile_2,
            objects.home_tile_3, objects.home_tile_4, objects.home_tile_5
        };
        lv_obj_t *home_lbls[UI_HOME_MAX_TILES] = {
            objects.home_tile_lbl_0, objects.home_tile_lbl_1, objects.home_tile_lbl_2,
            objects.home_tile_lbl_3, objects.home_tile_lbl_4, objects.home_tile_lbl_5
        };
        static const int32_t w4[4] = { 37, 37, 37, 37 };
        static const int32_t w5[5] = { 30, 29, 29, 29, 29 };
        static const int32_t w6[6] = { 24, 24, 24, 24, 24, 24 };
        uint8_t tile_ids[UI_HOME_MAX_TILES];

        assert(ui_home_build_tiles(&m, tile_ids) == 4u);
        for (int i = 0; i < 4; i++) {
            assert(lv_obj_get_width(home_tiles[i]) == w4[i]);
            assert(lv_obj_has_flag(home_lbls[i], LV_OBJ_FLAG_HIDDEN));
        }

        m.books_count = 3u;
        m.music_count = 0u;
        assert(ui_home_build_tiles(&m, tile_ids) == 5u);
        assert(tile_ids[0] == UI_HOME_TILE_LAST && tile_ids[1] == UI_HOME_TILE_FILES &&
               tile_ids[2] == UI_HOME_TILE_BOOKS && tile_ids[3] == UI_HOME_TILE_SETUP &&
               tile_ids[4] == UI_HOME_TILE_SYNC);

        for (int f = 0; f < 5; f++) {
            m.home_focus = f;
            ui_render_screen(UI_SCR_HOME, &m);
            s_now += 300u;
            ui_port_task_handler();
            ui_port_render_now();
            for (int i = 0; i < 5; i++) {
                assert(lv_obj_get_width(home_tiles[i]) == w5[i]);
            }
            lv_coord_t exp_x = lv_obj_get_x(home_tiles[f]) +
                (lv_obj_get_width(home_tiles[f]) - lv_obj_get_width(objects.home_focus_mark)) / 2;
            assert(lv_obj_get_x(objects.home_focus_mark) == exp_x);
            assert(lv_obj_get_scroll_x(footer) == f * page_width);
            assert(lv_obj_get_scroll_x(objects.home_strip) == 0);
        }

        m.books_count = 3u;
        m.music_count = 5u;
        assert(ui_home_build_tiles(&m, tile_ids) == 6u);
        assert(tile_ids[0] == UI_HOME_TILE_LAST && tile_ids[1] == UI_HOME_TILE_FILES &&
               tile_ids[2] == UI_HOME_TILE_BOOKS && tile_ids[3] == UI_HOME_TILE_MUSIC &&
               tile_ids[4] == UI_HOME_TILE_SETUP && tile_ids[5] == UI_HOME_TILE_SYNC);

        m.home_focus = 0;
        ui_render_screen(UI_SCR_HOME, &m);
        s_now += 300u;
        ui_port_task_handler();
        ui_port_render_now();
        assert(lv_obj_get_scroll_x(objects.home_strip) == 0);
        for (int i = 0; i < 6; i++) {
            assert(lv_obj_get_width(home_tiles[i]) == w6[i]);
        }

        for (int f = 1; f < 6; f++) {
            m.home_focus = f;
            ui_render_screen(UI_SCR_HOME, &m);
            s_now += 300u;
            ui_port_task_handler();
            ui_port_render_now();
            lv_coord_t exp_x = lv_obj_get_x(home_tiles[f]) +
                (lv_obj_get_width(home_tiles[f]) - lv_obj_get_width(objects.home_focus_mark)) / 2;
            assert(lv_obj_get_x(objects.home_focus_mark) == exp_x);
            assert(lv_obj_get_scroll_x(footer) == f * page_width);
            assert(lv_obj_get_scroll_x(objects.home_strip) == 0);
        }

        for (int f = 4; f >= 0; f--) {
            m.home_focus = f;
            ui_render_screen(UI_SCR_HOME, &m);
            s_now += 300u;
            ui_port_task_handler();
            ui_port_render_now();
            lv_coord_t exp_x = lv_obj_get_x(home_tiles[f]) +
                (lv_obj_get_width(home_tiles[f]) - lv_obj_get_width(objects.home_focus_mark)) / 2;
            assert(lv_obj_get_x(objects.home_focus_mark) == exp_x);
            assert(lv_obj_get_scroll_x(footer) == f * page_width);
            assert(lv_obj_get_scroll_x(objects.home_strip) == 0);
        }

        /* Restore 4-tile Home focus=3 state for the following animation test */
        m.books_count = 0u;
        m.music_count = 0u;
        m.home_focus = 3;
        ui_render_screen(UI_SCR_HOME, &m);
        s_now += 300u;
        ui_port_task_handler();
        ui_port_render_now();
    }

    /* Enter recording while the return animation is running. */
    m.home_focus = 1;
    ui_render_screen(UI_SCR_HOME, &m);

    /* 1: Recording (live spectrogram + markers) */
    m.rec_sec     = 13u * 60u + 21u;
    m.rec_blink   = 1;
    m.rec_vu_l    = 68;
    m.rec_vu_r    = 62;
    m.rec_peak_l  = 82;
    m.rec_peak_r  = 74;
    m.rec_markers = 2;
    strcpy(m.rec_filename, "REC_0043.wav");
    ui_render_screen(UI_SCR_REC, &m);
    capture_shot(1);

    /* Unchanged UI_SCR_REC must write 0 pixels */
    before = g_written_pixels;
    ui_render_screen(UI_SCR_REC, &m);
    assert(g_written_pixels == before);

    /* Blinking REC dot must NOT redraw the footer or spectrogram */
    m.rec_blink = 0;
    before = g_written_pixels;
    ui_render_screen(UI_SCR_REC, &m);
    assert(g_written_pixels > before && g_written_pixels - before < 160u * 14u);
    m.rec_blink = 1;
    ui_render_screen(UI_SCR_REC, &m);

    /* 2: Recording VOR Wait */
    /* Solid status bars must keep both battery fill and outline visible. */
    m.batt_pct = 10;
    ui_render_screen(UI_SCR_REC, &m);
    assert(g_fb[7][144] == UI_COL_ON_RED && g_fb[7][142] == UI_COL_ON_RED);
    m.batt_pct = 25;
    m.rec_vor_wait = 1;
    ui_render_screen(UI_SCR_REC, &m);
    capture_shot(2);
    assert(g_fb[7][144] == UI_COL_BLACK && g_fb[7][142] == UI_COL_BLACK);
    m.batt_pct = 72;
    m.rec_vor_wait = 0;

    /* 3: Saved card */
    m.saved_sec      = 12u * 60u + 34u;
    m.saved_channels = 2;
    m.saved_frac_pct = 65;
    m.saved_dt       = m.now;
    strcpy(m.saved_filename, "REC_0043.wav");
    ui_render_screen(UI_SCR_SAVED, &m);
    capture_shot(3);

    /* Unchanged UI_SCR_SAVED must write 0 pixels */
    before = g_written_pixels;
    ui_render_screen(UI_SCR_SAVED, &m);
    assert(g_written_pixels == before);

    m.charging = 1;
    ui_render_screen(UI_SCR_SAVED, &m);
    assert(g_fb[7][145] == UI_COL_BLACK && g_fb[7][142] == UI_COL_BLACK);
    m.charging = 0;

    /* Final 5% SAVED countdown frame -> UI_SCR_HOME transition must complete hardware push
     * AND rebind home_scroll_event even if LVGL TLSF reuses the prior home_details pointer. */
    m.saved_frac_pct = 5;
    ui_render_screen(UI_SCR_SAVED, &m);
    ui_render_screen(UI_SCR_HOME, &m);
    assert(ui_port_is_animating());
    s_now += 200u;
    ui_port_task_handler();
    assert(!ui_port_is_animating());
    assert(g_ssa == 0u);
    assert(lv_obj_get_scrollbar_mode(objects.home_details) == LV_SCROLLBAR_MODE_OFF);
    m.home_focus = 2;
    ui_render_screen(UI_SCR_HOME, &m);
    s_now += 300u;
    ui_port_task_handler();
    ui_port_render_now();
    assert(lv_obj_get_x(objects.home_focus_mark) == lv_obj_get_x(objects.home_tile_2) +
           (lv_obj_get_width(objects.home_tile_2) - lv_obj_get_width(objects.home_focus_mark)) / 2);
    assert(lv_obj_get_scroll_x(objects.home_details) == 2 * page_width);
    m.home_focus = 1;
    ui_render_screen(UI_SCR_HOME, &m);
    s_now += 300u;
    ui_port_task_handler();
    assert(!ui_port_is_animating());

    /* 4: Files list */
    ui_render_screen(UI_SCR_FILES, &m);
    capture_shot(4);
    assert(g_fb[22 + 17 * (m.file_sel - m.file_scroll)][0] == UI_COL_TEXT);
    before = g_written_pixels;
    ui_render_screen(UI_SCR_FILES, &m);
    assert(g_written_pixels == before);

    /* Negative file_scroll guard must not crash or read out of bounds */
    m.file_scroll = -2;
    ui_render_screen(UI_SCR_FILES, &m);
    m.file_scroll = 0;
    ui_render_screen(UI_SCR_FILES, &m);

    /* Exercise folder row + Italian accented audiobook title rendering */
    {
        static const ui_file_entry_t folder_files[2] = {
            { .filename = "Jekyll_Hyde",     .dt = { 2026, 11, 20, 5, 14, 32, 0 }, .duration_sec = 41,  .resume_sec = 0, .unplayed = 0, .has_transcript = 0, .channels = 0, .is_dir = 1, .in_record_dir = 0 },
            { .filename = "JH_01a_Cap1.wav", .dt = { 2026, 11, 20, 5, 14, 32, 0 }, .duration_sec = 185, .resume_sec = 0, .unplayed = 1, .has_transcript = 1, .channels = 1, .is_dir = 0, .in_record_dir = 0 },
        };
        m.files = folder_files;
        m.file_count = 2;
        m.files_lib = OPENFW_LIB_BOOKS;
        strcpy(m.files_title, "Jekyll Hyde");
        ui_render_screen(UI_SCR_FILES, &m);
        assert(strcmp(lv_label_get_text(objects.files_name_0), "Jekyll Hyde") == 0);
        assert(strcmp(lv_label_get_text(objects.files_name_1), "JH 01a Cap1") == 0);
        m.files = demo_files;
        m.file_count = 4;
        m.files_lib = OPENFW_LIB_FILES;
        m.files_title[0] = '\0';
        ui_render_screen(UI_SCR_FILES, &m);
    }

    /* Verify European glyph coverage (Latin-1, Latin Ext-A, Greek, Cyrillic) across all 3 fonts */
    {
        static const uint32_t euro_cps[] = {
            0x00E4u, 0x00F6u, 0x00FCu, 0x00C4u, 0x00D6u, 0x00DFu, /* ä ö ü Ä Ö ß */
            0x0142u, 0x0159u, 0x0219u,                             /* ł ř ș */
            0x0394u, 0x03B1u, 0x03C9u, 0x03ACu,                    /* Δ α ω ά */
            0x0414u, 0x0416u, 0x044Fu, 0x0451u, 0x0491u,           /* Д Ж я ё ґ */
            0x20ACu,                                               /* € */
        };
        const lv_font_t *fonts[3] = { &ui_font_sm, &ui_font_md, &ui_font_lg };
        for (int f = 0; f < 3; f++) {
            for (size_t i = 0; i < sizeof(euro_cps) / sizeof(euro_cps[0]); i++) {
                lv_font_glyph_dsc_t gd;
                bool ok = lv_font_get_glyph_dsc(fonts[f], &gd, euro_cps[i], 0u);
                assert(ok && gd.box_w > 0u && gd.box_h > 0u);
            }
        }
    }

    /* 5: Player (Time-first) */
    m.play_file           = demo_files[0];
    m.play_pos_sec        = 120;
    m.play_state          = 0;
    m.play_vu_l           = 55;
    m.play_vu_r           = 48;
    m.play_has_transcript = 0;
    ui_render_screen(UI_SCR_PLAYER, &m);
    capture_shot(5);
    assert(pixel565(lv_obj_get_style_bg_color(objects.player_prog, LV_PART_INDICATOR)) == UI_COL_TEXT);
    uint32_t player_pixels = g_written_pixels;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(g_written_pixels == player_pixels);
    m.play_vu_l = 20u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(g_written_pixels > player_pixels && g_written_pixels - player_pixels < 160u * 10u);

    /* BT headphone route must label volume pill "BT <vol>", not "SPK"/"HP" */
    m.play_bt_audio = 1u;
    m.play_bt_vol   = 31u;
    m.play_vol_hi   = 1u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "BT 100%") == 0);
    m.play_bt_audio = 0u;
    m.play_bt_vol   = 0u;
    m.play_vol_hi   = 0u;

    /* 5a: the pill on the title line is an overlay: volume in percent (with the output), a jump, the speed */
    {
        ui_model_t vm = m;
        const lv_font_t *pf = lv_obj_get_style_text_font(objects.player_vol_lbl, LV_PART_MAIN);
        /* nothing to show: hidden, and the title has the whole line */
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_get_style_width(objects.player_date, LV_PART_MAIN) == 152);
        uint32_t no_pill_px = g_written_pixels;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(g_written_pixels == no_pill_px);                 /* and an unchanged model redraws nothing */

        /* every level 0..31 on each output: the percent of its 10 % step, text inside the pill, pill on screen,
         * and the title ends 8 px before the pill */
        static const uint8_t grid[11] = { 0, 3, 6, 9, 12, 16, 19, 22, 25, 28, 31 };
        vm.play_vol_hi = 1u;
        for (int out = 0; out < 3; out++) {
            static const char *const tag[3] = { "SPK", "\xEE\x80\x86", "BT" };
            vm.hp_plugged    = (out == 1);
            vm.play_bt_audio = (out == 2) ? 1u : 0u;
            for (unsigned v = 0; v <= 31u; v++) {
                char want[24];
                unsigned step = 0;
                for (unsigned k = 1; k <= 10u; k++) {
                    if (abs((int)grid[k] - (int)v) < abs((int)grid[step] - (int)v) ||
                        (abs((int)grid[k] - (int)v) == abs((int)grid[step] - (int)v) && grid[k] > grid[step])) step = k;
                }
                vm.cfg.spk_vol = (uint8_t)((out == 0) ? v : 1u);
                vm.cfg.hp_vol  = (uint8_t)((out == 1) ? v : 2u);
                vm.play_bt_vol = (uint8_t)((out == 2) ? v : 4u);
                ui_render_screen(UI_SCR_PLAYER, &vm);
                snprintf(want, sizeof(want), "%s %u%%", tag[out], step * 10u);
                if (strcmp(lv_label_get_text(objects.player_vol_lbl), want) != 0) {
                    fprintf(stderr, "volume pill out=%d level=%u: \"%s\" != \"%s\"\n", out, v,
                            lv_label_get_text(objects.player_vol_lbl), want);
                    assert(0);
                }
                int32_t px = lv_obj_get_style_x(objects.player_vol_pill, LV_PART_MAIN);
                int32_t pw = lv_obj_get_style_width(objects.player_vol_pill, LV_PART_MAIN);
                assert(!lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
                assert(px + pw == 156 && px >= 80);
                assert(lv_text_get_width(want, (uint32_t)strlen(want), pf, 0) + 8 <= pw);
                assert(lv_obj_get_style_width(objects.player_vol_lbl, LV_PART_MAIN) == pw);
                assert(lv_obj_get_style_width(objects.player_date, LV_PART_MAIN) == px - 8);
                assert(lv_color_eq(lv_obj_get_style_bg_color(objects.player_vol_pill, LV_PART_MAIN),
                                   lv_color_hex(UI_HEX_TEXT)));
            }
        }
        /* the saved default (18, off the grid) reads 60 %; 1 reads 0 %, 30 reads 100 % */
        vm.hp_plugged = 0; vm.play_bt_audio = 0u; vm.cfg.spk_vol = 18u;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "SPK 60%") == 0);

        /* a jump: "−10s" / "+10s" in ink on the quiet pill; the volume wins while both are up, and so does
         * the dial's speed */
        vm.play_vol_hi = 0u;
        vm.play_jump   = -1;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(!lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "\xE2\x88\x92" "10s") == 0);
        assert(lv_color_eq(lv_obj_get_style_bg_color(objects.player_vol_pill, LV_PART_MAIN), lv_color_hex(UI_HEX_TILE)));
        assert(lv_color_eq(lv_obj_get_style_text_color(objects.player_vol_lbl, LV_PART_MAIN), lv_color_hex(UI_HEX_TEXT)));
        assert(strcmp(lv_label_get_text(objects.play_bar_l), "Playing") == 0);     /* still 1x: no dial header */
        vm.play_jump = 1;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "+10s") == 0);
        vm.play_state = 1u;                                                          /* paused: the same */
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "+10s") == 0);
        assert(strcmp(lv_label_get_text(objects.play_bar_l), "Paused") == 0);
        vm.play_state  = 0u;
        vm.play_vol_hi = 1u;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "SPK 60%") == 0);
        vm.play_vol_hi = 0u;
        vm.play_scrub_speed = 2;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "2\xC3\x97") == 0);
        vm.play_scrub_speed = 0;
        vm.play_jump = 0;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_get_style_width(objects.player_date, LV_PART_MAIN) == 152);

        /* wired headphones show in the status bar again, also while the headset plays (BT + jack) */
        vm.hp_plugged = 1;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(!lv_obj_has_flag(objects.play_bar_hp, LV_OBJ_FLAG_HIDDEN));
        vm.hp_plugged = 0;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(lv_obj_has_flag(objects.play_bar_hp, LV_OBJ_FLAG_HIDDEN));

        /* Calm text: with play_text_hold the time readout keeps what its last turn showed, the progress bar
         * follows the live position */
        vm.play_file.duration_sec = 3600u;
        vm.play_pos_sec = 100u;
        vm.play_scrub_speed = 16;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_pos), "01:40") == 0);
        int32_t bar0 = lv_bar_get_value(objects.player_prog);
        vm.play_pos_sec   = 1900u;
        vm.play_text_hold = 1u;
        vm.play_scrub_speed = 32;                               /* a key in between: pill and footer answer */
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_pos), "01:40") == 0);
        assert(lv_bar_get_value(objects.player_prog) > bar0);
        assert(strcmp(lv_label_get_text(objects.player_vol_lbl), "32\xC3\x97") == 0);
        assert(strstr(lv_label_get_text(objects.player_footer), "64\xC3\x97") != NULL);
        vm.play_pos_sec   = 2000u;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_pos), "01:40") == 0);
        vm.play_text_hold = 0u;                                 /* its turn (every 500 ms) */
        vm.play_text_seq++;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_pos), "33:20") == 0);
        vm.play_pos_sec   = 2300u;
        vm.play_text_hold = 1u;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_pos), "33:20") == 0);
        /* The hand-off to CPU1 keeps only the newest snapshot: the frame of the next turn (hold 0, 2600 s) can be
         * overwritten by a held frame (a VOL key, 2610 s) before CPU1 reads it. The held frame carries the new
         * play_text_seq, so the readout moves now and does not wait 500 ms for the turn after. */
        {
            ui_model_t due = vm;
            due.play_pos_sec   = 2600u;
            due.play_text_hold = 0u;
            due.play_text_seq++;                                /* published, never rendered */
            vm = due;
            vm.play_pos_sec   = 2610u;
            vm.play_text_hold = 1u;
            vm.play_vol_hi    = 1u;
            ui_render_screen(UI_SCR_PLAYER, &vm);
            assert(strcmp(lv_label_get_text(objects.player_pos), "43:30") == 0);
            vm.play_pos_sec   = 2620u;                          /* the held frames after it keep that */
            ui_render_screen(UI_SCR_PLAYER, &vm);
            assert(strcmp(lv_label_get_text(objects.player_pos), "43:30") == 0);
            vm.play_vol_hi    = 0u;
        }
        /* a held model on a screen that was not showing the player draws the real position */
        ui_render_screen(UI_SCR_HOME, &vm);
        vm.play_pos_sec   = 2500u;
        vm.play_text_hold = 1u;
        ui_render_screen(UI_SCR_PLAYER, &vm);
        assert(strcmp(lv_label_get_text(objects.player_pos), "41:40") == 0);
        vm.play_text_hold = 0u;
        vm.play_scrub_speed = 0;
        ui_render_screen(UI_SCR_PLAYER, &m);
    }

    /* Windowed CPU1 IPC file slice (files_offset / files_cap) preserves full file_count/index */
    {
        static const ui_file_entry_t slice_files[2] = {
            { .filename = "WIN_0041.wav", .dt = { 2026, 11, 20, 5, 14, 32, 0 }, .duration_sec = 42, .resume_sec = 0, .unplayed = 1, .has_transcript = 1, .channels = 1, .is_dir = 0, .in_record_dir = 1 },
            { .filename = "WIN_0042.wav", .dt = { 2026, 11, 20, 5, 15,  0, 0 }, .duration_sec = 99, .resume_sec = 0, .unplayed = 1, .has_transcript = 0, .channels = 2, .is_dir = 0, .in_record_dir = 1 },
        };
        ui_model_t wm = m;
        wm.files        = slice_files;
        wm.files_offset = 41;
        wm.files_cap    = 2;
        wm.file_count   = 50;
        wm.file_sel     = 42;
        wm.file_scroll  = 41;
        ui_render_screen(UI_SCR_FILES, &wm);
        assert(strcmp(lv_label_get_text(objects.files_bar_sub), "43 / 50") == 0);
        assert(!lv_obj_has_flag(objects.files_row_0, LV_OBJ_FLAG_HIDDEN));
        assert(!lv_obj_has_flag(objects.files_row_1, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.files_row_2, LV_OBJ_FLAG_HIDDEN));

        wm.files_offset = 42;
        wm.files_cap    = 1;
        wm.files        = &slice_files[1];
        ui_render_screen(UI_SCR_DELETE, &wm);
        assert(strstr(lv_label_get_text(objects.del_sub), "WIN_0042.wav") != NULL);
    }

    /* 5b: Player speed dial: speed pill, header state, and dial footer */
    {
        static const struct { int8_t speed; uint8_t state; const char *pill, *head, *foot; } dial[] = {
            {   0, 0u, NULL,   "Playing", "\xE2\x97\x80 10s \xC2\xB7 OK Pause \xC2\xB7 10s \xE2\x96\xB6" },
            {   0, 1u, NULL,   "Paused",  "\xE2\x97\x80 10s \xC2\xB7 OK Play \xC2\xB7 10s \xE2\x96\xB6" },
            {   2, 0u, "2\xC3\x97", "Fast", "\xE2\x97\x80 1\xC3\x97 \xC2\xB7 OK 1\xC3\x97 \xC2\xB7 4\xC3\x97 \xE2\x96\xB6" },
            {  -4, 0u, "\xE2\x88\x92" "4\xC3\x97", "Reverse",
               "\xE2\x97\x80 \xE2\x88\x92" "8\xC3\x97 \xC2\xB7 OK 1\xC3\x97 \xC2\xB7 \xE2\x88\x92" "2\xC3\x97 \xE2\x96\xB6" },
            {  16, 0u, "16\xC3\x97", "Seeking", "\xE2\x97\x80 8\xC3\x97 \xC2\xB7 OK 1\xC3\x97 \xC2\xB7 32\xC3\x97 \xE2\x96\xB6" },
            {  32, 0u, "32\xC3\x97", "Seeking", "\xE2\x97\x80 16\xC3\x97 \xC2\xB7 OK 1\xC3\x97 \xC2\xB7 64\xC3\x97 \xE2\x96\xB6" },
            { -32, 0u, "\xE2\x88\x92" "32\xC3\x97", "Seeking",
               "\xE2\x97\x80 \xE2\x88\x92" "64\xC3\x97 \xC2\xB7 OK 1\xC3\x97 \xC2\xB7 \xE2\x88\x92" "16\xC3\x97 \xE2\x96\xB6" },
            /* 64x is the end of the dial both ways: that side of the footer is left out */
            {  64, 0u, "64\xC3\x97", "Seeking", "\xE2\x97\x80 32\xC3\x97 \xC2\xB7 OK 1\xC3\x97" },
            { -64, 0u, "\xE2\x88\x92" "64\xC3\x97", "Seeking", "OK 1\xC3\x97 \xC2\xB7 \xE2\x88\x92" "32\xC3\x97 \xE2\x96\xB6" },
        };
        for (size_t i = 0; i < sizeof(dial) / sizeof(dial[0]); i++) {
            m.play_scrub_speed = dial[i].speed;
            m.play_state       = dial[i].state;
            ui_render_screen(UI_SCR_PLAYER, &m);
            assert(strcmp(lv_label_get_text(objects.play_bar_l), dial[i].head) == 0);
            if (strcmp(lv_label_get_text(objects.player_footer), dial[i].foot) != 0) {
                fprintf(stderr, "dial footer %d: \"%s\" != \"%s\"\n", dial[i].speed,
                        lv_label_get_text(objects.player_footer), dial[i].foot);
                assert(0);
            }
            if (dial[i].pill) {
                /* the speed pill: shown, its text inside it (the widest is "−64×"), amber when seeking silently */
                int32_t pw = lv_obj_get_style_width(objects.player_vol_pill, LV_PART_MAIN);
                int silent = dial[i].speed >= UI_SPEED_SILENT || dial[i].speed <= -UI_SPEED_SILENT;
                assert(!lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));
                assert(strcmp(lv_label_get_text(objects.player_vol_lbl), dial[i].pill) == 0);
                assert(lv_text_get_width(dial[i].pill, (uint32_t)strlen(dial[i].pill), &ui_font_sm, 0) + 8 <= pw);
                assert(lv_obj_get_style_x(objects.player_vol_pill, LV_PART_MAIN) + pw == 156);
                assert(lv_color_eq(lv_obj_get_style_bg_color(objects.player_vol_pill, LV_PART_MAIN),
                                   lv_color_hex(silent ? UI_HEX_AMBER : UI_HEX_TILE)));
            } else {
                assert(lv_obj_has_flag(objects.player_vol_pill, LV_OBJ_FLAG_HIDDEN));   /* 1x: no pill */
            }
            int32_t fw = lv_text_get_width(dial[i].foot, (uint32_t)strlen(dial[i].foot),
                                           lv_obj_get_style_text_font(objects.player_footer, LV_PART_MAIN), 0);
            assert(fw <= 156);
        }
        m.cfg.skip_mode = UI_SKIP_TRACK;
        m.play_scrub_speed = 0;
        ui_render_screen(UI_SCR_PLAYER, &m);
        assert(strcmp(lv_label_get_text(objects.player_footer),
                      "\xE2\x97\x80 Prev \xC2\xB7 OK Pause \xC2\xB7 \xE2\x96\xB6 Next") == 0);
        m.cfg.skip_mode = UI_SKIP_JUMP;
        /* Every language's dial header word fits where the longest play state does. */
        const lv_font_t *hf = lv_obj_get_style_text_font(objects.play_bar_l, LV_PART_MAIN);
        for (uint8_t lang = 0u; lang < (uint8_t)UI_LANG_COUNT; lang++) {
            static const ui_str_id_t ids[] = { UI_STR_FAST, UI_STR_REVERSE, UI_STR_SEEKING };
            for (size_t k = 0; k < 3; k++) {
                const char *t = ui_tr_lang(lang, ids[k]);
                int32_t w = lv_text_get_width(t, (uint32_t)strlen(t), hf, 0);
                if (w > 60) {
                    fprintf(stderr, "Player header too wide for lang=%u: \"%s\" %d px\n", (unsigned)lang, t, (int)w);
                    assert(0);
                }
            }
        }
        m.play_scrub_speed = 0;
        m.play_state       = 0;
        ui_render_screen(UI_SCR_PLAYER, &m);
    }

    /* 6: Player (Full-Height Smooth-Scrolling Transcript mode) */
    /* First verify cwx_measure_md_px matches ui_font_md glyph-for-glyph for all ASCII 0x20..0x7E */
    for (int cp = 0x20; cp <= 0x7E; cp++) {
        char ch[2] = { (char)cp, '\0' };
        uint32_t cwx_w  = cwx_measure_md_px(ch, 1u);
        int32_t  lvgl_w = lv_text_get_width(ch, 1u, &ui_font_md, 0);
        assert((int32_t)cwx_w == lvgl_w);
    }

    m.play_has_transcript = 1;
    m.play_pos_sec        = 28;
    m.play_pos_ms         = 28400u;
    m.play_dur_ms         = 64783u;
    m.play_file           = demo_files[1];
    m.play_file.duration_sec = 65u;
    m.play_state          = 0u;
    m.play_scrub_speed    = 0;
    m.play_vol_hi         = 0u;
    m.tr_speaker          = 3u;
    m.tr_speaker_color    = UI_COL_SPEAKER_4; /* Orange (Earl Maize) */
    strcpy(m.tr_speaker_name, "Earl Maize");
    memset(m.tr_lines, 0, sizeof(m.tr_lines));
    m.tr_lines[0] = (cwx_tr_slot_t){ 0, UI_COL_SPEAKER_3, 2u, 1u, .text = "Okay, we call loss of" };
    m.tr_lines[1] = (cwx_tr_slot_t){ 1, UI_COL_SPEAKER_4, 3u, 1u, .text = "left, but just heard" };
    m.tr_lines[2] = (cwx_tr_slot_t){ 2, UI_COL_SPEAKER_4, 3u, 0u, .text = "the signal from the" };
    m.tr_lines[3] = (cwx_tr_slot_t){ 3, UI_COL_SPEAKER_4, 3u, 0u, .text = "spacecraft is gone," };
    m.tr_lines[4] = (cwx_tr_slot_t){ 4, UI_COL_SPEAKER_4, 3u, 0u, .text = "and within the next" };
    m.tr_lines[5] = (cwx_tr_slot_t){ 5, UI_COL_SPEAKER_4, 3u, 0u, .text = "forty-five seconds," };
    m.tr_top_line_id = 1;
    m.tr_active_slot = 2; /* Row 1 = "the signal from the" */
    m.tr_spoken_len  = 10u; /* "the signal" */
    m.tr_word_start  = 4u;  /* "signal" */
    m.tr_word_len    = 6u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    capture_shot(6);
    assert(pixel565(lv_obj_get_style_bg_color(objects.ptr_prog, LV_PART_INDICATOR)) == UI_COL_TEXT);
    assert(pixel565(lv_obj_get_style_bg_color(objects.ptr_word_pill, LV_PART_MAIN)) == UI_COL_HIGHLIGHT);
    assert(pixel565(lv_obj_get_style_text_color(objects.ptr_bar_sub, LV_PART_MAIN)) == UI_COL_SPEAKER_4);

    /* Verify spoken (white) vs upcoming (dim) color distinction on active line (Row 1: y=32..47)
     * and full 4-line utilization reaching the bottom of the screen (y=64..79) */
    {
        int has_spoken_bright = 0, has_upcoming_dim = 0, has_row3_ink = 0;
        for (int y = 32; y < 48; y++) {
            for (int x = 6; x < 75; x++) {
                if (g_fb[y][x] == UI_COL_TEXT) has_spoken_bright = 1;
            }
            for (int x = 75; x < 158; x++) {
                if (g_fb[y][x] == UI_COL_DIM) has_upcoming_dim = 1;
            }
        }
        for (int y = 65; y < 79; y++) {
            for (int x = 6; x < 150; x++) {
                if (g_fb[y][x] != UI_COL_BG) has_row3_ink = 1;
            }
        }
        assert(has_spoken_bright && has_upcoming_dim && has_row3_ink);
    }

    /* A long timed word shrinks only its own row and the matching overlay.
     * The next prepared mask and ordinary text must restore their own fonts. */
    {
        ui_model_t long_word = m;
        long_word.tr_lines[2].overwide = 1u;
        ui_render_screen(UI_SCR_PLAYER, &long_word);
        assert(lv_obj_get_style_text_font(objects.ptr_line_2, LV_PART_MAIN) == &ui_font_sm);
        assert(lv_obj_get_style_text_font(objects.ptr_curr_upcoming, LV_PART_MAIN) == &ui_font_sm);
        assert(lv_obj_get_style_text_font(objects.ptr_line_1, LV_PART_MAIN) == &ui_font_md);
    }

    /* Full-ink test mask. RTL first word on the right, then move left. */
    {
        ui_model_t rendered = m;
        rendered.tr_page = CWR_PLAYER + 1;
        /* An explicit colour on a prepared transcript must leave the word highlight neutral. */
        rendered.tr_speaker_color = rendered.tr_lines[2].speaker_color = 0xFC15u;
        memset(cwr_page(CWR_PLAYER), 255, CWR_PAGE_BYTES);
        rendered.tr_lines[2].geometry.count = 2;
        rendered.tr_lines[2].geometry.spans[0][0] = 80;
        rendered.tr_lines[2].geometry.spans[0][1] = 150;
        rendered.tr_lines[2].geometry.spans[1][0] = 0;
        rendered.tr_lines[2].geometry.spans[1][1] = 75;
        rendered.tr_spoken_len = 1;
        rendered.tr_word_start = 80;
        rendered.tr_word_len = 70;
        rendered.cover_page = CWR_PLAYER + 1;
        ui_stage_snapshot_media(&rendered, UI_SCR_PLAYER, 1);
        assert(rendered.tr_page == CWR_SLOT1 + 1 && !rendered.cover_page);
        memset(cwr_page(CWR_PLAYER), 0, CWR_PAGE_BYTES);
        ui_render_screen(UI_SCR_PLAYER, &rendered);
        assert(g_fb[40][120] == UI_COL_TEXT && g_fb[40][20] == UI_COL_DIM);
        assert(pixel565(lv_obj_get_style_bg_color(objects.ptr_word_pill, LV_PART_MAIN)) == UI_COL_HIGHLIGHT);
        assert(pixel565(lv_obj_get_style_text_color(objects.ptr_bar_sub, LV_PART_MAIN)) == 0xFC15u);
        before = g_written_pixels;
        ui_render_screen(UI_SCR_PLAYER, &rendered);
        assert(g_written_pixels == before);
        rendered.tr_spoken_len = 2;
        rendered.tr_word_start = 0;
        rendered.tr_word_len = 75;
        ui_render_screen(UI_SCR_PLAYER, &rendered);
        assert(g_fb[40][20] == UI_COL_TEXT);
        ui_render_screen(UI_SCR_PLAYER, &m);
        assert(lv_obj_get_style_text_font(objects.ptr_line_2, LV_PART_MAIN) == &ui_font_md);
        assert(lv_obj_get_style_text_font(objects.ptr_curr_upcoming, LV_PART_MAIN) == &ui_font_md);
    }

    /* Unchanged transcript state produces 0 redraw pixels */
    before = g_written_pixels;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(g_written_pixels == before);

    /* Advance active word on same line -> snaps immediately with zero LVGL animations (lowers CPU1 XIP contention) */
    int32_t pill_x0 = lv_obj_get_style_x(objects.ptr_word_pill, LV_PART_MAIN);
    m.tr_spoken_len = 15u; /* "the signal from" */
    m.tr_word_start = 11u; /* "from" */
    m.tr_word_len   = 4u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(!ui_port_is_animating());
    assert(lv_obj_get_style_x(objects.ptr_word_pill, LV_PART_MAIN) > pill_x0 + 20);

    /* Advance top_line_id by +1 locally -> vertical scroll animation on ptr_track */
    m.tr_lines[0] = (cwx_tr_slot_t){ 1, UI_COL_SPEAKER_4, 3u, 1u, .text = "left, but just heard" };
    m.tr_lines[1] = (cwx_tr_slot_t){ 2, UI_COL_SPEAKER_4, 3u, 0u, .text = "the signal from the" };
    m.tr_lines[2] = (cwx_tr_slot_t){ 3, UI_COL_SPEAKER_4, 3u, 0u, .text = "spacecraft is gone," };
    m.tr_lines[3] = (cwx_tr_slot_t){ 4, UI_COL_SPEAKER_4, 3u, 0u, .text = "and within the next" };
    m.tr_lines[4] = (cwx_tr_slot_t){ 5, UI_COL_SPEAKER_4, 3u, 0u, .text = "forty-five seconds," };
    m.tr_lines[5] = (cwx_tr_slot_t){ 6, UI_COL_SPEAKER_4, 3u, 0u, .text = "so will be the" };
    m.tr_top_line_id = 2;
    m.tr_active_slot = 2;
    m.tr_spoken_len  = 10u; /* "spacecraft" */
    m.tr_word_start  = 0u;
    m.tr_word_len    = 10u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(ui_port_is_animating());
    int32_t trk_y_prev = lv_obj_get_style_y(objects.ptr_track, LV_PART_MAIN);
    assert(trk_y_prev > -19);
    for (int f = 0; f < 16; f++) {
        s_now += 16u;
        ui_port_task_handler();
        int32_t trk_y_now = lv_obj_get_style_y(objects.ptr_track, LV_PART_MAIN);
        assert(trk_y_now <= trk_y_prev);
        trk_y_prev = trk_y_now;
    }
    assert(!ui_port_is_animating() && trk_y_prev == -19);

    /* Advance top_line_id while BT audio plays -> snaps immediately with zero LVGL animations */
    m.play_bt_audio  = 1u;
    m.tr_top_line_id = 3;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(!ui_port_is_animating() && lv_obj_get_style_y(objects.ptr_track, LV_PART_MAIN) == -19);
    m.play_bt_audio  = 0u;

    /* Exercise volume pill + scrub badge + silence pause in transcript mode */
    m.play_vol_hi = 1u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(!lv_obj_has_flag(objects.ptr_vol_pill, LV_OBJ_FLAG_HIDDEN));
    m.play_bt_audio = 1u;
    m.play_bt_vol   = 31u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(strcmp(lv_label_get_text(objects.ptr_vol_lbl), "BT 100%") == 0);
    /* the widest volume text fits the status bar pill on each output */
    {
        static const char *const widest[3] = { "SPK 100%", "\xEE\x80\x86 100%", "BT 100%" };
        const int hp0 = m.hp_plugged;
        const uint8_t spk0 = m.cfg.spk_vol, hpv0 = m.cfg.hp_vol;
        for (int out = 0; out < 3; out++) {
            m.play_bt_audio = (out == 2) ? 1u : 0u;
            m.hp_plugged    = (out == 1);
            m.cfg.spk_vol   = 31u;
            m.cfg.hp_vol    = 31u;
            ui_render_screen(UI_SCR_PLAYER, &m);
            assert(strcmp(lv_label_get_text(objects.ptr_vol_lbl), widest[out]) == 0);
            assert(lv_text_get_width(widest[out], (uint32_t)strlen(widest[out]), &ui_font_sm, 0) + 4
                   <= lv_obj_get_style_width(objects.ptr_vol_pill, LV_PART_MAIN));
        }
        m.hp_plugged  = hp0;
        m.cfg.spk_vol = spk0;
        m.cfg.hp_vol  = hpv0;
    }
    m.play_bt_audio    = 0u;
    m.play_bt_vol      = 0u;
    m.play_vol_hi      = 0u;
    /* a jump shows where the dial shows its speed, in ink; the volume pill wins over it */
    m.play_jump = -1;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(lv_obj_has_flag(objects.ptr_vol_pill, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(objects.ptr_bar_sub, LV_OBJ_FLAG_HIDDEN));
    assert(strcmp(lv_label_get_text(objects.ptr_bar_sub), "\xE2\x97\x80\xE2\x97\x80 10s") == 0);
    assert(lv_color_eq(lv_obj_get_style_text_color(objects.ptr_bar_sub, LV_PART_MAIN), lv_color_hex(UI_HEX_TEXT)));
    m.play_jump = 1;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(strcmp(lv_label_get_text(objects.ptr_bar_sub), "\xE2\x96\xB6\xE2\x96\xB6 10s") == 0);
    m.play_vol_hi = 1u;
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(!lv_obj_has_flag(objects.ptr_vol_pill, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(objects.ptr_bar_sub, LV_OBJ_FLAG_HIDDEN));
    m.play_vol_hi = 0u;
    m.play_jump   = 0;
    /* Calm text in the transcript view: the held time readout keeps its text, the 2 px bar follows */
    {
        uint32_t keep_sec = m.play_pos_sec, keep_ms = m.play_pos_ms;
        ui_render_screen(UI_SCR_PLAYER, &m);
        assert(strcmp(lv_label_get_text(objects.ptr_bar_l), "00:28") == 0);
        int32_t bar0 = lv_bar_get_value(objects.ptr_prog);
        m.play_pos_sec     = 50u;
        m.play_pos_ms      = 50000u;
        m.play_scrub_speed = 16;
        m.play_text_hold   = 1u;
        ui_render_screen(UI_SCR_PLAYER, &m);
        assert(strcmp(lv_label_get_text(objects.ptr_bar_l), "00:28") == 0);
        assert(lv_bar_get_value(objects.ptr_prog) > bar0);
        assert(strstr(lv_label_get_text(objects.ptr_bar_sub), "16\xC3\x97") != NULL);
        m.play_text_hold   = 0u;
        ui_render_screen(UI_SCR_PLAYER, &m);
        assert(strcmp(lv_label_get_text(objects.ptr_bar_l), "00:50") == 0);
        m.play_scrub_speed = 64;                                /* the widest speed text in the status bar */
        ui_render_screen(UI_SCR_PLAYER, &m);
        assert(strcmp(lv_label_get_text(objects.ptr_bar_sub), "\xE2\x96\xB6\xE2\x96\xB6 64\xC3\x97") == 0);
        m.play_scrub_speed = -64;
        ui_render_screen(UI_SCR_PLAYER, &m);
        assert(strcmp(lv_label_get_text(objects.ptr_bar_sub), "\xE2\x97\x80\xE2\x97\x80 64\xC3\x97") == 0);
        m.play_scrub_speed = 0;
        m.play_pos_sec     = keep_sec;
        m.play_pos_ms      = keep_ms;
        ui_render_screen(UI_SCR_PLAYER, &m);
    }
    m.play_scrub_speed = 3;
    m.tr_word_len      = 0u; /* silence hides pill */
    ui_render_screen(UI_SCR_PLAYER, &m);
    assert(lv_obj_has_flag(objects.ptr_word_pill, LV_OBJ_FLAG_HIDDEN));
    m.play_scrub_speed    = 0;
    m.play_has_transcript = 0;

    /* 7: Delete? */
    m.del_hold_pct = 55;
    m.del_holding  = 1;
    ui_render_screen(UI_SCR_DELETE, &m);
    capture_shot(7);
    before = g_written_pixels;
    ui_render_screen(UI_SCR_DELETE, &m);
    assert(g_written_pixels == before);

    /* 8: Settings */
    m.set_sel = 0;
    m.set_scroll = 0;
    ui_render_screen(UI_SCR_SETTINGS, &m);
    capture_shot(8);
    assert(g_fb[22][0] == UI_COL_TEXT);
    before = g_written_pixels;
    ui_render_screen(UI_SCR_SETTINGS, &m);
    assert(g_written_pixels == before);

    /* Every setting retains its own pictogram as the three labels are recycled. */
    unsigned seen_icons = 0;
    for (int i = 0; i < UI_SET_COUNT; ++i) {
        m.set_sel = i;
        m.set_scroll = i > 2 ? i - 2 : 0;
        ui_render_screen(UI_SCR_SETTINGS, &m);
        lv_obj_t *labels[] = { objects.set_lbl_0, objects.set_lbl_1, objects.set_lbl_2 };
        const unsigned char *caption = (const unsigned char *)lv_label_get_text(labels[i - m.set_scroll]);
        assert(caption[0] == 0xEE && caption[1] == 0x80 && caption[2] >= 0x80 && caption[2] <= 0x97);
        assert(caption[3] == ' ' && caption[4]);
        unsigned bit = 1u << (caption[2] - 0x80);
        assert(!(seen_icons & bit));
        seen_icons |= bit;
    }
    m.set_sel = 0;

    /* Negative set_scroll guard must not read out of bounds */
    m.set_scroll = -1;
    ui_render_screen(UI_SCR_SETTINGS, &m);
    m.set_scroll = 0;

    /* 9: Settings Clock Edit */
    m.set_sel        = 5;
    m.set_scroll     = 4;
    m.set_edit_clock = 1;
    m.set_edit_h     = 14;
    m.set_edit_m     = 32;
    ui_render_screen(UI_SCR_SETTINGS, &m);
    capture_shot(9);
    assert(g_fb[39][0] == UI_COL_TEXT && g_fb[22][0] != UI_COL_TEXT);
    m.set_edit_clock = 0;

    /* 10: About + verify about_title matches BOARD_FW_TITLE_STR */
    m.set_sel = UI_SET_ROW_ABOUT;
    m.set_scroll = UI_SET_ROW_ABOUT - 2;
    ui_render_screen(UI_SCR_SETTINGS, &m);
    assert(strstr(lv_label_get_text(objects.set_lbl_2), ui_icon_glyph(UI_ICON_PINECONE)) != NULL);
    m.set_sel = 5;
    m.set_scroll = 4;
    ui_render_screen(UI_SCR_ABOUT, &m);
    capture_shot(10);
    assert(strcmp(lv_label_get_text(objects.about_bar_ic), ui_icon_glyph(UI_ICON_PINECONE)) == 0);
    assert(strcmp(lv_label_get_text(objects.about_title), BOARD_FW_TITLE_STR) == 0);
    before = g_written_pixels;
    ui_render_screen(UI_SCR_ABOUT, &m);
    assert(g_written_pixels == before);
    {
        ui_model_t card = m;
        card.sd_total_mb = 32u;
        card.sd_free_sec = 8u * 60u;
        ui_render_screen(UI_SCR_ABOUT, &card);
        assert(strcmp(lv_label_get_text(objects.about_storage), "Storage 32.0 MB · 8m left") == 0);
        card.sd_free_sec = 59u;
        ui_render_screen(UI_SCR_ABOUT, &card);
        assert(strstr(lv_label_get_text(objects.about_storage), "59s left"));
        card.sd_free_sec = 0u;
        ui_render_screen(UI_SCR_ABOUT, &card);
        assert(strstr(lv_label_get_text(objects.about_storage), "0m left"));
        card.sd_ok = 0;
        ui_render_screen(UI_SCR_ABOUT, &card);
        assert(strcmp(lv_label_get_text(objects.about_storage), ui_tr_lang(card.cfg.lang, UI_STR_STORAGE_ERROR)) == 0);
    }

    /* 11: USB Disk */
    m.charging      = 1;
    m.usb_read_act  = 1;
    m.usb_write_act = 1;
    m.usb_tx_bytes  = 14800000ull; /* 14.1 MB */
    m.usb_rx_bytes  = 262144ull;   /* 256 KB */
    ui_render_screen(UI_SCR_USB, &m);
    capture_shot(11);
    assert(strcmp(lv_label_get_text(objects.usb_badge_lbl), ui_icon_glyph(UI_ICON_USB)) == 0);
    assert(strcmp(lv_label_get_text(objects.usb_tx_lbl), "\xE2\x96\xBC 14.1 MB") == 0);
    assert(strcmp(lv_label_get_text(objects.usb_rx_lbl), "\xE2\x96\xB2 256 KB") == 0);
    before = g_written_pixels;
    ui_render_screen(UI_SCR_USB, &m);
    assert(g_written_pixels == before);

    /* 12: Bluetooth Sync (a file going to the phone: name, sizes, real percent; not "Sending 3162 of 41") */
    m.charging = 0;
    m.bt_state = 2;
    m.bt_xfer_up = 0;
    strcpy(m.bt_xfer_name, "REC_0012.WAV");
    m.bt_xfer_done  = 1310720u;              /* 1.25 MiB: "1.2 MB" */
    m.bt_xfer_total = 7864320u;              /* 7.5 MB */
    m.bt_pct   = 16;
    ui_render_screen(UI_SCR_BT, &m);
    printf("BT transfer view: [%s] [%s] bar %d\n", lv_label_get_text(objects.bt_l1_lbl),
           lv_label_get_text(objects.bt_l2_lbl), (int)lv_bar_get_value(objects.bt_prog));
    assert(strcmp(lv_label_get_text(objects.bt_l1_lbl), "\xE2\x96\xBC REC_0012.WAV") == 0);
    assert(strcmp(lv_label_get_text(objects.bt_l2_lbl), "1.2 / 7.5 MB") == 0);
    assert(!lv_obj_has_flag(objects.bt_l2_lbl, LV_OBJ_FLAG_HIDDEN) && !lv_obj_has_flag(objects.bt_prog, LV_OBJ_FLAG_HIDDEN));
    assert(lv_bar_get_value(objects.bt_prog) == 16);
    assert(pixel565(lv_obj_get_style_bg_color(objects.bt_prog, LV_PART_INDICATOR)) == UI_COL_PROGRESS);
    assert(pixel565(lv_obj_get_style_bg_color(objects.bt_prog, LV_PART_MAIN)) == UI_COL_OFF);
    assert(strcmp(lv_label_get_text(objects.bt_name_lbl), "Zirmeto_1D") == 0);
    capture_shot(12);
    before = g_written_pixels;
    ui_render_screen(UI_SCR_BT, &m);
    assert(g_written_pixels == before);
    m.bt_name[0] = '\0';
    ui_render_screen(UI_SCR_BT, &m);
    assert(strcmp(lv_label_get_text(objects.bt_name_lbl), BOARD_PRODUCT_NAME) == 0);
    strcpy(m.bt_name, "Zirmeto_1D");

    /* Headset button probe screen (About layout) incl. prompt + unknown plug, then About
     * must render exactly as before (probe binder must not leak label state). */
#if OPENFW_LOGS
    {
        ui_render_screen(UI_SCR_ABOUT, &m);
        capture_shot(0);
        static uint16_t about_ref[80][160];
        memcpy(about_ref, g_fb, sizeof(about_ref));
        m.hsp_secs_left = 27; m.hsp_phase = 1; m.hsp_prompt = 0; m.hsp_plug = 1;
        ui_render_screen(UI_SCR_HSPROBE, &m);
        capture_shot(0);
        m.hsp_prompt = 2; m.hsp_phase = 2;
        ui_render_screen(UI_SCR_HSPROBE, &m);
        capture_shot(0);
        assert(!ui_port_is_animating());
        {
            int amber = 0;
            for (int y = 14; y < 34; y++)
                for (int x = 0; x < 160; x++)
                    if (g_fb[y][x] == UI_COL_AMBER) amber++;
            assert(amber > 20); /* "PRESS button now" highlighted */
        }
        m.hsp_prompt = 0; m.hsp_phase = 3; m.hsp_plug = -1;
        ui_render_screen(UI_SCR_HSPROBE, &m);
        sample_heap("hsprobe");
        m.debug_adc = 2048u;
        m.debug_key = KEY_VOL_DOWN;
        ui_render_screen(UI_SCR_DEBUG, &m);
        assert(strstr(lv_label_get_text(objects.about_title), "VOL-") != NULL);
        assert(strstr(lv_label_get_text(objects.about_title), "2048") != NULL);
        assert(strstr(lv_label_get_text(objects.about_storage), "50.0% Vref") != NULL);
        assert(strstr(lv_label_get_text(objects.about_batt_lbl), "mV") != NULL);
        m.debug_adc = 4095u;
        m.debug_key = KEY_NONE;
        ui_render_screen(UI_SCR_DEBUG, &m);
        assert(strstr(lv_label_get_text(objects.about_storage), "100.0% Vref") != NULL);
        sample_heap("debug");
        ui_render_screen(UI_SCR_ABOUT, &m);
        capture_shot(0);
        assert(memcmp(g_fb, about_ref, sizeof(about_ref)) == 0);
        int saved_sel = m.set_sel, saved_scroll = m.set_scroll;
        m.set_sel = UI_SET_HSPROBE; m.set_scroll = UI_SET_COUNT - 3;
        ui_render_screen(UI_SCR_SETTINGS, &m);
        sample_heap("settings_hsprobe");
        m.set_sel = saved_sel; m.set_scroll = saved_scroll;
    }
#endif

    /* Exercise extra sub-screens for heap measurement */
    ui_render_screen(UI_SCR_CHARGE, &m);
    sample_heap("charge");
    before = g_written_pixels;
    ui_render_screen(UI_SCR_CHARGE, &m);
    assert(g_written_pixels == before);

    m.sd_ok = 0;
    ui_render_screen(UI_SCR_REC, &m);
    sample_heap("rec_err");
    m.sd_ok = 1;
    {
        ui_model_t re = m;
        re.rec_stopped = 1u;
        re.rec_filename[0] = '\0';
        re.rec_sec = 0u;
        strcpy(re.rec_stop_reason, "Write error");
        ui_render_screen(UI_SCR_REC, &re);
        assert(strcmp(lv_label_get_text(objects.rec_err_l1), ui_tr_lang(re.cfg.lang, UI_STR_NOTHING_RECORDED)) == 0);
        assert(strcmp(lv_label_get_text(objects.rec_err_l2), "") == 0);
        strcpy(re.rec_filename, "REC_0043.wav");
        re.rec_sec = 5u;
        ui_render_screen(UI_SCR_REC, &re);
        assert(strcmp(lv_label_get_text(objects.rec_err_l1), "Saved REC_0043.wav") == 0);
    }

    m.file_count = 0;
    ui_render_screen(UI_SCR_FILES, &m);
    sample_heap("files_empty");
    m.file_count = 4;

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    check_bt_ui(&m);
#endif
    check_m3_ui(&m);
    /* 0-word CWX sidecar ("No speech"): player transcript view hides speaker stripes/pill and renders "No speech". */
    {
        ui_model_t ns = m;
        ns.play_has_transcript = 2;
        ns.play_dur_ms = 12000u;
        ns.play_pos_ms = 3000u;
        ns.play_pos_sec = 3u;
        ns.play_file.duration_sec = 12u;
        ui_render_screen(UI_SCR_PLAYER, &ns);
        for (int frame = 0; frame < 14; frame++) { s_now += 16u; ui_port_task_handler(); }
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        assert(strcmp(lv_label_get_text(objects.ptr_line_2), ui_tr_bt(UI_BT_STR_NO_SPEECH)) == 0);
#else
        assert(strcmp(lv_label_get_text(objects.ptr_line_2), "No speech") == 0);
#endif
        assert(!lv_obj_has_flag(objects.ptr_line_2, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.ptr_bar_2, LV_OBJ_FLAG_HIDDEN));
        assert(lv_obj_has_flag(objects.ptr_word_pill, LV_OBJ_FLAG_HIDDEN));
    }
    check_toast_text(&m);
    /* Verify visible toast (including long truncated toast) is a compact bottom pill
     * (never a full-screen 160x160 default-sized circle) and produces 0 redraw pixels when unchanged */
    strcpy(m.toast_msg, "Long warning toast clipped cleanly!!!");
    m.toast_col = UI_COL_AMBER;
    ui_render_screen(UI_SCR_HOME, &m);
    capture_shot(0); /* wait for any transition, then re-test toast stability */
    {
        int top_amber = 0, bot_amber = 0;
        for (int y = 0; y < 52; y++) {
            for (int x = 0; x < 160; x++) {
                if (g_fb[y][x] == UI_COL_AMBER) top_amber++;
            }
        }
        for (int y = 56; y < 80; y++) {
            for (int x = 0; x < 160; x++) {
                if (g_fb[y][x] == UI_COL_AMBER) bot_amber++;
            }
        }
        assert(top_amber == 0 && bot_amber > 100);
    }
    before = g_written_pixels;
    ui_render_screen(UI_SCR_HOME, &m);
    assert(g_written_pixels == before);
    sample_heap("home_with_toast");

    /* 13: Power Off — verify active toast is hidden on SCREEN_ID_POWER */
    m.power_hold_pct = 60;
    ui_render_screen(UI_SCR_POWER, &m);
    capture_shot(13);
    /* Compare against rendering UI_SCR_POWER with no toast message */
    m.toast_msg[0] = '\0';
    m.toast_col    = 0u;
    ui_render_screen(UI_SCR_POWER, &m);
    assert(memcmp(g_fb, g_shots[13], sizeof(g_fb)) == 0);

    /* Show all library colours on the contact sheet and exercise the
     * densest Home layout in the two-way reveal test. */
    m.books_count = 3;
    m.music_count = 5;
    m.home_focus = 1;
    ui_render_screen(UI_SCR_HOME, &m);
    capture_shot(0);

    /* Drive the production push transition in both directions. The SSA hook
     * checks the panel before and after every scroll step: it must always show
     * exactly old page | 2 px seam | new page at the current offset. Forward
     * runs on a 1 ms tick (CPU1 cadence), back on 8 ms ticks (late-tick catch-up). */
    ui_render_screen(UI_SCR_HOME, &m);
    s_now += 300u;
    ui_port_task_handler();
    for (int forward = 1; forward >= 0; forward--) {
        int incoming = forward ? 4 : 0;
        int outgoing = forward ? 0 : 4;
        assert(memcmp(g_fb, g_shots[outgoing], sizeof(g_fb)) == 0);
        g_tr_old  = g_shots[outgoing];
        g_tr_new  = g_shots[incoming];
        g_tr_back = !forward;
        g_tr_d    = 0;
        g_ssa_hook = tr_check_hook;
        unsigned ssa0 = g_ssa_writes;
        uint32_t start = g_written_pixels;
        ui_render_screen(forward ? UI_SCR_FILES : UI_SCR_HOME, &m);
        sample_heap(forward ? "home->files" : "files->home");
        assert(ui_transition_busy() && ui_port_is_animating());
        uint32_t t0 = s_now, tick = forward ? 1u : 8u;
        int frame_no = 0;
        dump_tr_frame(forward, frame_no++);
        while (s_now - t0 < 200u) {
            s_now += tick;
            ui_port_task_handler();
            if (((s_now - t0) % 16u) == 0u) dump_tr_frame(forward, frame_no++);
            if (s_now - t0 == 80u) assert(g_tr_d >= 120 && g_tr_d < 162);
        }
        g_ssa_hook = NULL;
        assert(!ui_transition_busy() && !ui_port_is_animating());
        assert(g_tr_d == 162 && g_ssa == 0u && g_ssa_writes - ssa0 == 81u);
        assert(g_written_pixels - start == 160u * 80u);
        assert(memcmp(g_fb, g_shots[incoming], sizeof(g_fb)) == 0);
    }

    /* Folder navigation inside Files: enter = FORWARD, leave = BACK, driven by
     * ui_model_nav(); cursor moves, reloads and refreshes must not animate. */
    {
        static uint16_t root_shot[80][160], sub_shot[80][160];
        static ui_file_entry_t sub_files[2];
        memset(sub_files, 0, sizeof(sub_files));
        strcpy(sub_files[0].filename, "Chapter 01.mp3");
        sub_files[0].dt = m.now;
        sub_files[0].duration_sec = 1834;
        sub_files[0].channels = 2;
        strcpy(sub_files[1].filename, "Chapter 02.mp3");
        sub_files[1].dt = m.now;
        sub_files[1].duration_sec = 2101;
        sub_files[1].channels = 2;
        ui_model_t root = m, sub = m;
        sub.files = sub_files;
        sub.file_count = 2;
        sub.file_sel = 0;
        sub.file_scroll = 0;
        sub.files_lib = OPENFW_LIB_BOOKS;
        strcpy(sub.files_title, "Audiobook");

        /* Reference frames, switched without navigation (no push). */
        ui_render_screen(UI_SCR_FILES, &root);
        s_now += 300u;
        ui_port_task_handler();
        unsigned ssa0 = g_ssa_writes;
        memcpy(root_shot, g_fb, sizeof(g_fb));
        ui_render_screen(UI_SCR_FILES, &sub);
        s_now += 300u;
        ui_port_task_handler();
        memcpy(sub_shot, g_fb, sizeof(g_fb));
        ui_render_screen(UI_SCR_FILES, &root);
        s_now += 300u;
        ui_port_task_handler();
        assert(g_ssa_writes == ssa0 && !ui_transition_busy());
        assert(memcmp(g_fb, root_shot, sizeof(g_fb)) == 0);
        assert(memcmp(root_shot, sub_shot, sizeof(g_fb)) != 0);

        for (int enter = 1; enter >= 0; enter--) {
            ui_model_t *to = enter ? &sub : &root;
            to->nav_seq = root.nav_seq;
            ui_model_nav(to, enter ? UI_NAV_FORWARD : UI_NAV_BACK);
            root.nav_seq = sub.nav_seq = to->nav_seq;
            g_tr_old  = enter ? root_shot : sub_shot;
            g_tr_new  = enter ? sub_shot : root_shot;
            g_tr_back = !enter;
            g_tr_d    = 0;
            g_ssa_hook = tr_check_hook;
            unsigned w0 = g_ssa_writes;
            ui_render_screen(UI_SCR_FILES, to);
            assert(ui_transition_busy());
            /* A live refresh mid-push (same nav_seq) must not restart it. */
            s_now += 30u;
            ui_port_task_handler();
            ui_render_screen(UI_SCR_FILES, to);
            for (int i = 0; i < 200; i++) {
                s_now += 1u;
                ui_port_task_handler();
            }
            g_ssa_hook = NULL;
            assert(!ui_transition_busy() && g_ssa == 0u && g_tr_d == 162);
            assert(g_ssa_writes - w0 == 81u);
            assert(memcmp(g_fb, enter ? sub_shot : root_shot, sizeof(g_fb)) == 0);
        }

        /* Cursor move and same-folder reload after navigation: no push. */
        unsigned w1 = g_ssa_writes;
        root.file_sel = 1;
        ui_render_screen(UI_SCR_FILES, &root);
        ui_render_screen(UI_SCR_FILES, &root);
        s_now += 300u;
        ui_port_task_handler();
        root.file_sel = 0;
        ui_render_screen(UI_SCR_FILES, &root);
        s_now += 300u;
        ui_port_task_handler();
        assert(g_ssa_writes == w1 && !ui_transition_busy());
        assert(memcmp(g_fb, root_shot, sizeof(g_fb)) == 0);
        m.nav_seq = root.nav_seq;

        /* Entering an empty folder (Files -> empty-Files page) also pushes. */
        ui_model_t empty = root;
        empty.files = NULL;
        empty.file_count = 0;
        ui_model_nav(&empty, UI_NAV_FORWARD);
        w1 = g_ssa_writes;
        ui_render_screen(UI_SCR_FILES, &empty);
        assert(ui_transition_busy());
        s_now += 300u;
        ui_port_task_handler();
        assert(!ui_transition_busy() && g_ssa_writes - w1 == 81u);
        ui_model_nav(&root, UI_NAV_BACK);
        ui_render_screen(UI_SCR_FILES, &root);
        s_now += 300u;
        ui_port_task_handler();
        assert(memcmp(g_fb, root_shot, sizeof(g_fb)) == 0);
        m.nav_seq = root.nav_seq;
    }

    /* Measure worst-case two-screen peak heap during HOME <-> REC transition */
    ui_render_screen(UI_SCR_HOME, &m);
    ui_render_screen(UI_SCR_REC, &m);
    sample_heap("home->rec");
    ui_render_screen(UI_SCR_HOME, &m);
    sample_heap("rec->home");

    /* Interrupt an in-flight push with another push (fast-forwards the first),
     * then with an instant screen: the panel must end unscrolled and exact. */
    ui_render_screen(UI_SCR_FILES, &m);
    s_now += 40u;
    ui_port_task_handler();
    assert(ui_transition_busy() && g_ssa != 0u);
    ui_render_screen(UI_SCR_HOME, &m);
    s_now += 300u;
    ui_port_task_handler();
    assert(!ui_transition_busy() && g_ssa == 0u);
    assert(memcmp(g_fb, g_shots[0], sizeof(g_fb)) == 0);
    ui_render_screen(UI_SCR_FILES, &m);
    s_now += 80u;
    ui_port_task_handler();
    ui_render_screen(UI_SCR_POWER, &m);
    assert(!ui_transition_busy() && g_ssa == 0u);
    assert(memcmp(g_fb, g_shots[13], sizeof(g_fb)) == 0);
    s_now += 200u;
    ui_port_task_handler();
    assert(memcmp(g_fb, g_shots[13], sizeof(g_fb)) == 0);

    /* Verify UI_SCR_OFF cleanly renders and reports final LVGL heap stats */
    ui_render_screen(UI_SCR_OFF, &m);
    sample_heap("off");

    /* Verify i18n: all 17 languages have non-empty strings and 100% glyph coverage
     * in ui_font_sm and ui_font_md (zero missing glyphs / tofu boxes). */
    {
        size_t total_strings = 0u;
        size_t total_glyphs  = 0u;
        for (uint8_t lang = 0u; lang < (uint8_t)UI_LANG_COUNT; lang++) {
            const char *lname = ui_lang_native_name(lang);
            assert(lname && lname[0] != '\0');
            static const uint32_t counts[] = { 1u, 2u, 3u, 5u, 20u };
            const char *check_list[UI_STR_COUNT + 1 + 7 + 12 + UI_NOUN_COUNT * (sizeof(counts) / sizeof(counts[0]))];
            size_t ncheck = 0u;
            check_list[ncheck++] = lname;
            for (uint8_t w = 0u; w < 7u; w++) {
                check_list[ncheck++] = ui_i18n_weekday(lang, w);
            }
            for (uint8_t mo = 1u; mo <= 12u; mo++) {
                check_list[ncheck++] = ui_i18n_month(lang, mo);
            }
            for (unsigned id = 0u; id < (unsigned)UI_STR_COUNT; id++) {
                check_list[ncheck++] = ui_tr_lang(lang, (ui_str_id_t)id);
            }
            for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); ++c) {
                for (unsigned id = 0; id < UI_NOUN_COUNT; ++id) {
                    check_list[ncheck++] = ui_count_word(lang, (ui_noun_t)id, counts[c]);
                }
            }
            for (size_t si = 0u; si < ncheck; si++) {
                const uint8_t *p = (const uint8_t *)check_list[si];
                assert(p && p[0] != '\0');
                total_strings++;
                while (*p) {
                    uint32_t cp = 0u;
                    if (*p < 0x80u) {
                        cp = *p++;
                    } else if ((*p & 0xE0u) == 0xC0u) {
                        cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
                        p += 2;
                    } else if ((*p & 0xF0u) == 0xE0u) {
                        cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) |
                             (uint32_t)(p[2] & 0x3Fu);
                        p += 3;
                    } else {
                        assert(!"Unexpected 4-byte UTF-8 in i18n table");
                    }
                    lv_font_glyph_dsc_t dsc_sm, dsc_md;
                    if (!lv_font_get_glyph_dsc(&ui_font_sm, &dsc_sm, cp, 0u) ||
                        !lv_font_get_glyph_dsc(&ui_font_md, &dsc_md, cp, 0u)) {
                        fprintf(stderr, "Missing glyph U+%04X in lang=%u (%s) string=\"%s\"\n",
                                (unsigned)cp, (unsigned)lang, lname, check_list[si]);
                        assert(0);
                    }
                    total_glyphs++;
                }
            }
        }
        /* Verify every language's "Language" label + "- <NativeName> +" fits on the 140px
         * settings row without wrapping or colliding. */
        for (uint8_t lang = 0u; lang < (uint8_t)UI_LANG_COUNT; lang++) {
            const char *lbl = ui_tr_lang(lang, UI_STR_SET_LANGUAGE);
            const char *nam = ui_lang_native_name(lang);
            char val_disp[40];
            snprintf(val_disp, sizeof(val_disp), "- %s +", nam);
            int32_t lw = lv_text_get_width(lbl, (uint32_t)strlen(lbl), &ui_font_md, 0);
            int32_t vw = lv_text_get_width(val_disp, (uint32_t)strlen(val_disp), &ui_font_sm, 0);
            if (lw + vw + 4 > 140) {
                fprintf(stderr, "Settings Language row overflow for lang=%u (%s): lw=%d vw=%d\n",
                        (unsigned)lang, nam, (int)lw, (int)vw);
                assert(0);
            }
            static const ui_str_id_t home_titles[6] = {
                UI_STR_TILE_LAST, UI_STR_TILE_FILES, UI_STR_TILE_BOOKS,
                UI_STR_TILE_MUSIC, UI_STR_SETTINGS, UI_STR_TILE_SYNC
            };
            for (int ti = 0; ti < 6; ti++) {
                const char *tl = ui_tr_lang(lang, home_titles[ti]);
                int32_t tw = lv_text_get_width(tl, (uint32_t)strlen(tl), &ui_font_md, 0);
                if (tw > 154) {
                    fprintf(stderr, "Home detail title overflow for lang=%u (%s): \"%s\"=%d\n",
                            (unsigned)lang, nam, tl, (int)tw);
                    assert(0);
                }
            }
            const char *err_s = ui_tr_lang(lang, UI_STR_STORAGE_ERR_USB);
            if (lv_text_get_width(err_s, (uint32_t)strlen(err_s), &ui_font_sm, 0) > 154) {
                fprintf(stderr, "Home storage error overflow for lang=%u (%s): \"%s\"\n",
                        (unsigned)lang, nam, err_s);
                assert(0);
            }
            char buf[64];
            snprintf(buf, sizeof(buf), "6 %s · 4 %s", ui_count_word(lang, UI_NOUN_BOOK, 6u),
                     ui_count_word(lang, UI_NOUN_AUTHOR, 4u));
            if (lv_text_get_width(buf, (uint32_t)strlen(buf), &ui_font_sm, 0) > 154) {
                fprintf(stderr, "Books stats overflow for lang=%u (%s): \"%s\"\n", (unsigned)lang, nam, buf);
                assert(0);
            }
            snprintf(buf, sizeof(buf), "248 %s · 21 %s", ui_count_word(lang, UI_NOUN_TRACK, 248u),
                     ui_count_word(lang, UI_NOUN_ALBUM, 21u));
            if (lv_text_get_width(buf, (uint32_t)strlen(buf), &ui_font_sm, 0) > 154) {
                fprintf(stderr, "Music stats overflow for lang=%u (%s): \"%s\"\n", (unsigned)lang, nam, buf);
                assert(0);
            }
            const char *shuf_s = ui_tr_lang(lang, UI_STR_SHUFFLE_ALL);
            if (lv_text_get_width(shuf_s, (uint32_t)strlen(shuf_s), &ui_font_md, 0) > 134) {
                fprintf(stderr, "Shuffle all row overflow for lang=%u (%s): \"%s\"\n", (unsigned)lang, nam, shuf_s);
                assert(0);
            }
        }
        /* Render key screens across representative languages (incl. Bulgarian Cyrillic,
         * Polish, Czech, Hungarian, Romanian, German, Italian) to verify zero layout/heap issues */
        static const uint8_t sample_langs[] = {
            UI_LANG_IT, UI_LANG_FR, UI_LANG_DE, UI_LANG_PL,
            UI_LANG_CS, UI_LANG_HU, UI_LANG_BG, UI_LANG_RO, UI_LANG_RU
        };
        for (size_t li = 0u; li < sizeof(sample_langs) / sizeof(sample_langs[0]); li++) {
            m.cfg.lang   = sample_langs[li];
            m.set_sel    = 7;
            m.set_scroll = 5;
            ui_render_screen(UI_SCR_SETTINGS, &m);
            ui_render_screen(UI_SCR_HOME, &m);
            ui_render_screen(UI_SCR_ABOUT, &m);
            ui_render_screen(UI_SCR_POWER, &m);
        }
        m.cfg.lang = UI_LANG_EN;
        ui_i18n_set_lang(UI_LANG_EN);
        ui_render_screen(UI_SCR_OFF, &m);
        printf("i18n check OK: %u languages, %zu strings, %zu glyphs verified in sm/md fonts\n",
               (unsigned)UI_LANG_COUNT, total_strings, total_glyphs);
    }

    {
        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);
        printf("LVGL heap (host 64-bit): peak=%zu B / total=%zu B (%u%%), end_used=%zu B\n",
               g_peak_heap_used, mon.total_size,
               (unsigned)((g_peak_heap_used * 100u) / mon.total_size),
               mon.total_size - mon.free_size);
        assert(g_peak_heap_used < mon.total_size);
        assert(g_peak_heap_used <= (18u * 1024u));
    }

    /* Write 2-column x 7-row contact sheet at 2x scale (664 x 1184) */
    const int scale = 2;
    const int cols = 2, rows = 7;
    const int pad = 8;
    const int sw = 160 * scale, sh = 80 * scale;
    const int W = pad + cols * (sw + pad);
    const int H = pad + rows * (sh + pad);

    FILE *fp = fopen(out_ppm, "wb");
    if (!fp) {
        perror("fopen");
        return 1;
    }
    fprintf(fp, "P6\n%d %d\n255\n", W, H);
    uint8_t *rowbuf = (uint8_t *)malloc((size_t)W * 3u);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint8_t r = 24, g = 28, b = 36;
            int col = (x - pad) / (sw + pad);
            int row = (y - pad) / (sh + pad);
            int lx = (x - pad) - col * (sw + pad);
            int ly = (y - pad) - row * (sh + pad);
            if (col >= 0 && col < cols && row >= 0 && row < rows &&
                lx >= 0 && lx < sw && ly >= 0 && ly < sh) {
                int idx = row * cols + col;
                if (idx < NUM_SCREENS) {
                    rgb565_to_rgb888(g_shots[idx][ly / scale][lx / scale], &r, &g, &b);
                }
            }
            rowbuf[x * 3 + 0] = r;
            rowbuf[x * 3 + 1] = g;
            rowbuf[x * 3 + 2] = b;
        }
        fwrite(rowbuf, 1u, (size_t)W * 3u, fp);
    }
    free(rowbuf);
    fclose(fp);
    printf("Rendered all %d Zirmeto UI screens to %s (%dx%d)\n", NUM_SCREENS, out_ppm, W, H);
    return 0;
}
