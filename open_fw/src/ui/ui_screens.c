/*
 * Zirmeto OpenFW — EEZ Studio LVGL Presenter / Data Binder
 *
 * All screen layouts, widget positions, sizes, and visual styles are defined
 * visually in open_fw/zirmeto.eez-project and generated into src/ui/eez/.
 *
 * This file contains ONLY the clean, layout-free binding from firmware state
 * (ui_model_t) onto EEZ Studio's generated `objects.*` LVGL widget handles.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include "board_config.h"
#include "openfw.h"
#include "openfw_ui.h"
#include "openfw_browse_list.h"
#include "ui_port.h"
#include "ui_theme.h"
#include "eez/ui.h"
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
#include "openfw_i18n_bt.h"
#endif

static lv_image_dsc_t          s_spec_dsc;
static enum ScreensEnum        s_active_eez_scr   = (enum ScreensEnum)0;
static lv_obj_t               *s_home_bound_view  = NULL;
static lv_obj_t               *s_home_bound_strip = NULL;
static uint8_t                 s_home_prev_n      = 0u;
static uint8_t                 s_home_prev_tiles[UI_HOME_MAX_TILES];
static uint8_t                 s_home_tx[UI_HOME_MAX_TILES];
static uint8_t                 s_home_tw[UI_HOME_MAX_TILES];
static uint8_t                 s_home_prev_focus  = 0u;
static const ui_spectrogram_t *s_last_spec_ptr    = NULL;
static uint32_t                s_last_spec_sig    = 0u;

#define TR_ROW_H         16
#define TR_TRACK_REST_Y  (-19)

static int32_t s_tr_top_line_id   = -1;
static int32_t s_tr_active_line   = -1;
static int32_t s_tr_pill_target_x = -1;
static int32_t s_tr_pill_target_y = -1;
static int32_t s_tr_pill_target_w = -1;
static int     s_tr_pill_visible  = 0;

OPENFW_UI_FASTFUNC static void anim_set_y_cb(void *obj, int32_t v) { lv_obj_set_y((lv_obj_t *)obj, v); }

static void start_ease_out_anim(lv_obj_t *obj, lv_anim_exec_xcb_t cb,
                                int32_t from, int32_t to, uint32_t dur_ms)
{
    lv_anim_delete(obj, cb);
    if (from == to) {
        cb(obj, to);
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, dur_ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

/* =========================================================================
 * Common Formatting & Helpers
 * ========================================================================= */
static const char *sound_mode_name(uint8_t lang, uint8_t mode)
{
    if (mode == 0u) return ui_tr_lang(lang, UI_STR_SND_RAW);
    if (mode == 1u) return ui_tr_lang(lang, UI_STR_SND_CLARITY);
    return ui_tr_lang(lang, UI_STR_SND_BYPASS);
}

static const char *skip_mode_name(uint8_t lang, uint8_t mode)
{
    return ui_tr_lang(lang, mode == UI_SKIP_TRACK ? UI_STR_SKIP_TRACK : UI_STR_SKIP_JUMP);
}

static const char *screen_off_name(uint8_t lang, uint8_t idx)
{
    if (idx == 0u) return "15s";
    if (idx == 1u) return "30s";
    if (idx == 2u) return "1m";
    if (idx == 3u) return "5m";
    if (idx == 4u) return ui_tr_lang(lang, UI_STR_NEVER);
    return "30s";
}

static int is_ascii_digit(char c)
{
    return (c >= '0' && c <= '9') ? 1 : 0;
}

static int has_wav_ext_ci(const char *s, int len)
{
    if (!s || len < 4) return 0;
    char c0 = s[len - 4], c1 = s[len - 3], c2 = s[len - 2], c3 = s[len - 1];
    if (c1 >= 'A' && c1 <= 'Z') c1 = (char)(c1 + ('a' - 'A'));
    if (c2 >= 'A' && c2 <= 'Z') c2 = (char)(c2 + ('a' - 'A'));
    if (c3 >= 'A' && c3 <= 'Z') c3 = (char)(c3 + ('a' - 'A'));
    return (c0 == '.' &&
            ((c1 == 'w' && c2 == 'a' && c3 == 'v') ||
             (c1 == 'm' && c2 == 'p' && c3 == '3') ||
             (c1 == 'm' && c2 == '4' && (c3 == 'a' || c3 == 'b')))) ? 1 : 0;
}

static int is_generic_recording_name(const char *name)
{
    if (!name || name[0] == '\0') return 0;
    int len = (int)lv_strlen(name);
    if (!has_wav_ext_ci(name, len)) return 0;
    int stem = len - 4;
    /* 1. Device-generated REC_<4+ digits>.wav (case-insensitive) */
    if (stem >= 8) {
        char c0 = name[0], c1 = name[1], c2 = name[2];
        if (c0 >= 'a' && c0 <= 'z') c0 = (char)(c0 - ('a' - 'A'));
        if (c1 >= 'a' && c1 <= 'z') c1 = (char)(c1 - ('a' - 'A'));
        if (c2 >= 'a' && c2 <= 'z') c2 = (char)(c2 - ('a' - 'A'));
        if (c0 == 'R' && c1 == 'E' && c2 == 'C' && name[3] == '_') {
            int ok = 1;
            for (int i = 4; i < stem; i++) {
                if (!is_ascii_digit(name[i])) {
                    ok = 0;
                    break;
                }
            }
            if (ok) return 1;
        }
    }
    /* 2. YYYYMMDD_HHMMSS.wav */
    if (stem == 15 && name[8] == '_') {
        int ok = 1;
        for (int i = 0; i < 15; i++) {
            if (i != 8 && !is_ascii_digit(name[i])) {
                ok = 0;
                break;
            }
        }
        if (ok) return 1;
    }
    /* 3. YYYY-MM-DD_HH-MM-SS.wav */
    if (stem == 19 && name[4] == '-' && name[7] == '-' && name[10] == '_' &&
        name[13] == '-' && name[16] == '-') {
        int ok = 1;
        for (int i = 0; i < 19; i++) {
            if (i != 4 && i != 7 && i != 10 && i != 13 && i != 16 && !is_ascii_digit(name[i])) {
                ok = 0;
                break;
            }
        }
        if (ok) return 1;
    }
    return 0;
}

static int str_eq_ci_local(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static int utf8_char_bytes(const char *s)
{
    uint8_t b0 = (uint8_t)s[0];
    if (b0 < 0x80u) return 1;
    if ((b0 & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) return 2;
    if ((b0 & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) return 3;
    if ((b0 & 0xF8u) == 0xF0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) return 4;
    return 1;
}

static void trunc_utf8_px(char *dst, int cap, const char *src, int32_t max_px, const lv_font_t *font)
{
    if (!dst || cap <= 0) return;
    if (!src || src[0] == '\0' || max_px <= 0) {
        dst[0] = '\0';
        return;
    }
    uint32_t slen = (uint32_t)lv_strlen(src);
    if (lv_text_get_width(src, slen, font, 0) <= max_px && (int)slen < cap) {
        lv_memcpy(dst, src, slen + 1u);
        return;
    }
    int32_t ell_w = lv_text_get_width("...", 3u, font, 0);
    int32_t lim   = max_px - ell_w;
    if (lim < 0) lim = 0;

    int best = 0;
    int pos  = 0;
    while (src[pos] != '\0') {
        int step = utf8_char_bytes(&src[pos]);
        if (pos + step > cap - 4) break;
        if (lv_text_get_width(src, (uint32_t)(pos + step), font, 0) > lim) break;
        pos += step;
        best = pos;
    }
    while (best > 0 && dst && src[best - 1] == ' ') {
        best--;
    }
    if (best > 0) {
        lv_memcpy(dst, src, (size_t)best);
    }
    if (best + 3 < cap) {
        dst[best++] = '.';
        dst[best++] = '.';
        dst[best++] = '.';
    }
    dst[best] = '\0';
}

static void utf8_to_upper(char *dst, int cap, const char *src)
{
    if (!dst || cap <= 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    int out = 0;
    const uint8_t *p = (const uint8_t *)src;
    while (*p != '\0') {
        uint32_t cp = 0u;
        int step = utf8_char_bytes((const char *)p);
        if (step == 1 && p[0] >= 0x80u) {
            if (out + 1 >= cap) break;
            dst[out++] = (char)*p++;
            continue;
        }
        if (step == 1) {
            cp = p[0];
        } else if (step == 2) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        } else if (step == 3) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
        } else {
            cp = 0xFFFDu;
        }
        p += step;

        if (cp >= 'a' && cp <= 'z') {
            cp -= 0x20u;
        } else if (cp >= 0x00E0u && cp <= 0x00FEu && cp != 0x00F7u) {
            cp -= 0x20u;
        } else if (cp == 0x0131u) {
            cp = 'I';
        } else if (cp == 0x017Fu) {
            cp = 'S';
        } else if (cp >= 0x0101u && cp <= 0x0137u && (cp & 1u) != 0u) {
            cp -= 1u;
        } else if (cp >= 0x013Au && cp <= 0x0148u && (cp & 1u) == 0u) {
            cp -= 1u;
        } else if (cp >= 0x014Bu && cp <= 0x0177u && (cp & 1u) != 0u) {
            cp -= 1u;
        } else if (cp >= 0x017Au && cp <= 0x017Eu && (cp & 1u) == 0u) {
            cp -= 1u;
        } else if (cp == 0x0219u || cp == 0x021Bu) {
            cp -= 1u;
        } else if (cp == 0x03C2u) {
            cp = 0x03A3u;
        } else if (cp == 0x03CAu) {
            cp = 0x03AAu;
        } else if (cp == 0x03CBu) {
            cp = 0x03ABu;
        } else if (cp >= 0x03B1u && cp <= 0x03C9u) {
            cp -= 0x20u;
        } else if (cp == 0x03ACu) {
            cp = 0x0386u;
        } else if (cp == 0x03ADu) {
            cp = 0x0388u;
        } else if (cp == 0x03AEu) {
            cp = 0x0389u;
        } else if (cp == 0x03AFu) {
            cp = 0x038Au;
        } else if (cp == 0x03CCu) {
            cp = 0x038Cu;
        } else if (cp == 0x03CDu) {
            cp = 0x038Eu;
        } else if (cp == 0x03CEu) {
            cp = 0x038Fu;
        } else if (cp >= 0x0430u && cp <= 0x044Fu) {
            cp -= 0x20u;
        } else if (cp >= 0x0450u && cp <= 0x045Fu) {
            cp -= 0x50u;
        } else if (cp == 0x0491u) {
            cp = 0x0490u;
        }

        if (cp < 0x80u) {
            if (out + 1 >= cap) break;
            dst[out++] = (char)cp;
        } else if (cp < 0x800u) {
            if (out + 2 >= cap) break;
            dst[out++] = (char)(0xC0u | (cp >> 6));
            dst[out++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            if (out + 3 >= cap) break;
            dst[out++] = (char)(0xE0u | (cp >> 12));
            dst[out++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            dst[out++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    dst[out] = '\0';
}

static void clean_copy_name(char *dst, int cap, const char *src, int len)
{
    if (!dst || cap <= 0) return;
    int out = 0;
    for (int i = 0; i < len && src[i] != '\0' && out < cap - 1;) {
        int step = utf8_char_bytes(&src[i]);
        if (step == 1) {
            char c = src[i++];
            if (c == '_') c = ' ';
            if (c == ' ' && (out == 0 || dst[out - 1] == ' ')) continue;
            dst[out++] = c;
        } else {
            if (i + step > len || out + step >= cap) break;
            for (int k = 0; k < step; k++) dst[out++] = src[i + k];
            i += step;
        }
    }
    while (out > 0 && dst[out - 1] == ' ') out--;
    dst[out] = '\0';
}

static void format_file_title(char *dst, int cap, uint8_t lang,
                              const rtc_datetime_t *now, const ui_file_entry_t *f)
{
    if (!dst || cap <= 0) return;
    if (!f) {
        ui_format_date_label_lang(dst, cap, now, now, lang);
        return;
    }
    if (f->is_header) {
        const char *hdr = (f->loose_root && str_eq_ci_local(f->filename, "Other"))
                        ? ui_tr_lang(lang, UI_STR_OTHER_GROUP)
                        : f->filename;
        lv_snprintf(dst, (size_t)cap, "%s", hdr);
        return;
    }
    if (f->mark == UI_MARK_SHUFFLE) {
        lv_snprintf(dst, (size_t)cap, "%s", ui_tr_lang(lang, UI_STR_SHUFFLE_ALL));
        return;
    }
    if (f->is_dir) {
        if (f->loose_root) {
            lv_snprintf(dst, (size_t)cap, "%s", ui_tr_lang(lang, UI_STR_LOOSE_TRACKS));
            return;
        }
        int len = (int)lv_strlen(f->filename);
        clean_copy_name(dst, cap, f->filename, len);
        if (dst[0] == '\0') lv_snprintf(dst, (size_t)cap, "%s", f->filename);
        return;
    }
    if (f->title_off > 0u) {
        int full_len = (int)lv_strlen(f->filename);
        int off = (int)f->title_off;
        if (off < full_len) {
            const char *sub = f->filename + off;
            int slen = full_len - off;
            if (slen >= 4 && sub[slen - 4] == '.') slen -= 4;
            clean_copy_name(dst, cap, sub, slen);
            if (dst[0] != '\0') return;
        }
    }
    if ((f->in_record_dir || f->in_record_ns) && is_generic_recording_name(f->filename)) {
        ui_format_date_label_lang(dst, cap, now, &f->dt, lang);
        return;
    }
    int len = (int)lv_strlen(f->filename);
    if (len >= 4 && f->filename[len - 4] == '.') {
        len -= 4;
    }
    clean_copy_name(dst, cap, f->filename, len);
    if (dst[0] == '\0') lv_snprintf(dst, (size_t)cap, "%s", f->filename);
}

void ui_settings_defaults(ui_settings_t *cfg)
{
    cfg->lang           = (uint8_t)UI_LANG_EN;
    cfg->mic_gain       = 20u;
    cfg->sound_mode     = AUDIO_DSP_DEFAULT_PROFILE;
    cfg->channels       = 2u;
    cfg->vor_enabled    = 0u;
    cfg->brightness_idx = 3u;
    cfg->screen_off_idx = UI_SCR_OFF_30S;
    cfg->skip_mode      = UI_SKIP_JUMP;
    cfg->hp_vol         = 18u;
    cfg->spk_vol        = 18u;
}

static uint32_t hash_str_nonzero(const char *s)
{
    uint32_t h = 2166136261u;
    if (s) {
        while (*s) {
            h ^= (uint8_t)*s++;
            h *= 16777619u;
        }
    }
    return h ? h : 1u;
}

OPENFW_UI_FASTFUNC static uint32_t spec_signature(const ui_spectrogram_t *sp)
{
    if (!sp) return 0u;
    uint32_t h = 2166136261u ^ (uint32_t)sp->col_count;
    h *= 16777619u;
    static OPENFW_FAST_RODATA const uint32_t sample_cols[3] = { 0u, UI_SPEC_W / 2u, UI_SPEC_W - 1u };
    for (uint32_t ci = 0u; ci < 3u; ci++) {
        uint32_t c = sample_cols[ci];
        h ^= (uint32_t)sp->markers[c];
        h *= 16777619u;
        for (uint32_t r = 0u; r < UI_SPEC_H; r++) {
            h ^= (uint32_t)sp->pixels[r][c];
            h *= 16777619u;
        }
    }
    return h;
}

/* LVGL invalidates a label even when its text is identical, and
 * LV_LABEL_LONG_DOT mutates label->text in place with "..." so comparing
 * lv_label_get_text() against the source string misfires on truncated text. */
static void set_changed_text(lv_obj_t *obj, const char *text)
{
    if (!obj) return;
    if (!text) text = "";
    if (lv_label_get_long_mode(obj) == LV_LABEL_LONG_DOT) {
        uintptr_t tag  = (uintptr_t)hash_str_nonzero(text);
        uintptr_t prev = (uintptr_t)lv_obj_get_user_data(obj);
        if (prev == tag) {
            return;
        }
        lv_obj_set_user_data(obj, (void *)tag);
        if (prev != 0u || lv_strcmp(lv_label_get_text(obj), text) != 0) {
            lv_label_set_text(obj, text);
        }
        return;
    }
    if (lv_strcmp(lv_label_get_text(obj), text) != 0) {
        lv_label_set_text(obj, text);
    }
}

static void set_changed_text_static(lv_obj_t *obj, const char *text)
{
    if (!obj || !text) return;
    if (lv_strcmp(lv_label_get_text(obj), text) != 0) {
        lv_label_set_text_static(obj, text);
    }
}

static void set_changed_text_color(lv_obj_t *obj, lv_color_t color)
{
    if (!obj) return;
    if (!lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), color)) {
        lv_obj_set_style_text_color(obj, color, 0);
    }
}

OPENFW_UI_FASTFUNC static void set_changed_bg_color(lv_obj_t *obj, lv_color_t color)
{
    if (!obj) return;
    if (!lv_color_eq(lv_obj_get_style_bg_color(obj, LV_PART_MAIN), color)) {
        lv_obj_set_style_bg_color(obj, color, 0);
    }
}

static void set_changed_ind_bg_color(lv_obj_t *obj, lv_color_t color)
{
    if (!obj) return;
    if (!lv_color_eq(lv_obj_get_style_bg_color(obj, LV_PART_INDICATOR), color)) {
        lv_obj_set_style_bg_color(obj, color, LV_PART_INDICATOR);
    }
}

static void set_changed_bg_opa(lv_obj_t *obj, lv_opa_t opa)
{
    if (!obj) return;
    if (lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) != opa) {
        lv_obj_set_style_bg_opa(obj, opa, 0);
    }
}

static void set_changed_border_color(lv_obj_t *obj, lv_color_t color)
{
    if (!obj) return;
    if (!lv_color_eq(lv_obj_get_style_border_color(obj, LV_PART_MAIN), color)) {
        lv_obj_set_style_border_color(obj, color, 0);
    }
}

static void set_changed_text_align(lv_obj_t *obj, lv_text_align_t align)
{
    if (!obj) return;
    if (lv_obj_get_style_text_align(obj, LV_PART_MAIN) != align) {
        lv_obj_set_style_text_align(obj, align, 0);
    }
}

static void set_changed_text_font(lv_obj_t *obj, const lv_font_t *font)
{
    if (!obj || !font) return;
    if (lv_obj_get_style_text_font(obj, LV_PART_MAIN) != font) {
        lv_obj_set_style_text_font(obj, font, 0);
    }
}

static void set_changed_x(lv_obj_t *obj, int32_t x)
{
    if (!obj) return;
    if (lv_obj_get_style_x(obj, LV_PART_MAIN) != x) {
        lv_obj_set_x(obj, x);
    }
}

static void set_changed_y(lv_obj_t *obj, int32_t y)
{
    if (!obj) return;
    if (lv_obj_get_style_y(obj, LV_PART_MAIN) != y) {
        lv_obj_set_y(obj, y);
    }
}

static void set_changed_width(lv_obj_t *obj, int32_t w)
{
    if (!obj) return;
    if (lv_obj_get_style_width(obj, LV_PART_MAIN) != w) {
        lv_obj_set_width(obj, w);
    }
}

static void set_changed_height(lv_obj_t *obj, int32_t h)
{
    if (!obj) return;
    if (lv_obj_get_style_height(obj, LV_PART_MAIN) != h) {
        lv_obj_set_height(obj, h);
    }
}

static void set_changed_bar_value(lv_obj_t *obj, int32_t val)
{
    if (!obj) return;
    if (lv_bar_get_value(obj) != val) {
        lv_bar_set_value(obj, val, LV_ANIM_OFF);
    }
}

static void set_hidden(lv_obj_t *obj, bool hidden)
{
    if (!obj) return;
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) != hidden) {
        lv_obj_update_flag(obj, LV_OBJ_FLAG_HIDDEN, hidden);
    }
}

static int32_t text_w(const char *txt, const lv_font_t *font)
{
    return (txt && txt[0] != '\0') ? lv_text_get_width(txt, (uint32_t)lv_strlen(txt), font, 0) : 0;
}

/* "A · B" when that fits max_px in ui_font_sm, else the shorter text alone. */
static void join_or_short(char *dst, size_t cap, const char *a, const char *b, const char *short_txt, int32_t max_px)
{
    lv_snprintf(dst, cap, "%s \xC2\xB7 %s", a, b);
    if (text_w(dst, &ui_font_sm) > max_px) {
        lv_snprintf(dst, cap, "%s", short_txt);
    }
}

/* A headline label: ui_font_lg when the text fits the label, else ui_font_md moved down onto the same baseline.
 * pad_lg is the label's pad_top for ui_font_lg in the EEZ layout. */
static void set_headline(lv_obj_t *obj, const char *text, int32_t pad_lg)
{
    if (!obj) return;
    if (!text) text = "";
    bool lg = text_w(text, &ui_font_lg) <= lv_obj_get_style_width(obj, LV_PART_MAIN);
    int32_t pad = lg ? pad_lg
                     : pad_lg + (ui_font_lg.line_height - ui_font_lg.base_line)
                              - (ui_font_md.line_height - ui_font_md.base_line);
    set_changed_text_font(obj, lg ? &ui_font_lg : &ui_font_md);
    if (lv_obj_get_style_pad_top(obj, LV_PART_MAIN) != pad) {
        lv_obj_set_style_pad_top(obj, pad, 0);
    }
    set_changed_text(obj, text);
}

static int32_t status_max_x(const ui_model_t *m, int no_clock, int no_hp)
{
    int32_t x = 139;
    if (!no_clock) {
        char clk[8];
        ui_format_clock(clk, (int)sizeof(clk), m->now.hour, m->now.minute);
        int32_t clk_w = lv_text_get_width(clk, (uint32_t)lv_strlen(clk), &ui_font_sm, 0);
        x -= clk_w + 4;
        if (m->hp_plugged && !no_hp) {
            x -= 11;
        }
    }
    return x - 4;
}

static void bind_status_bar_ex(lv_obj_t *bar, lv_obj_t *ic, lv_obj_t *lbl, lv_obj_t *sub,
                               lv_obj_t *r_lbl, lv_obj_t *hp, lv_obj_t *batt,
                               lv_obj_t *batt_fill, lv_obj_t *batt_nub,
                               const ui_model_t *m, uint16_t bg565, uint16_t fg565,
                               ui_icon_t icon, uint16_t icon565,
                               const char *left_txt, const char *sub_txt,
                               const char *right_txt, int no_clock, int no_hp)
{
    if (!bar) return;
    set_changed_bg_color(bar, ui_color_from_rgb565(bg565));

    int32_t left_start = 3;
    if (ic) {
        if (icon != UI_ICON_NONE) {
            const char *glyph = ui_icon_glyph(icon);
            int32_t ic_w = lv_text_get_width(glyph, (uint32_t)lv_strlen(glyph), &ui_font_sm, 0);
            set_hidden(ic, false);
            set_changed_y(ic, icon == UI_ICON_MUSIC || icon == UI_ICON_BOOK || icon == UI_ICON_FILES ? 0 : -1);
            set_changed_width(ic, ic_w + 2);
            set_changed_text(ic, glyph);
            set_changed_text_color(ic, ui_color_from_rgb565(icon565));
            left_start = 3 + ic_w + 3;
            if (lbl) set_changed_x(lbl, left_start);
        } else {
            set_hidden(ic, true);
            if (lbl) set_changed_x(lbl, left_start);
        }
    }

    int32_t clk_w = 0;
    char clk[8] = "";
    if (!no_clock) {
        ui_format_clock(clk, (int)sizeof(clk), m->now.hour, m->now.minute);
        clk_w = lv_text_get_width(clk, (uint32_t)lv_strlen(clk), &ui_font_sm, 0);
    }

    /* Without a clock the right-hand text (the REC badge "2ch · Clarity") takes the width it needs. */
    int32_t right_w = 0;
    if (no_clock && right_txt && right_txt[0] != '\0') {
        right_w = text_w(right_txt, &ui_font_sm) + 2;
        if (right_w > 96) right_w = 96;
    }

    if (r_lbl) {
        if (no_clock) {
            if (right_w > 0) {
                set_hidden(r_lbl, false);
                set_changed_text(r_lbl, right_txt);
                set_changed_text_color(r_lbl, ui_color_from_rgb565(fg565));
                set_changed_x(r_lbl, 139 - right_w);
                set_changed_width(r_lbl, right_w);
            } else {
                set_hidden(r_lbl, true);
            }
        } else {
            set_hidden(r_lbl, false);
            set_changed_text(r_lbl, clk);
            set_changed_text_color(r_lbl, lv_color_hex(UI_HEX_DIM));
            set_changed_x(r_lbl, 139 - clk_w);
            set_changed_width(r_lbl, clk_w);
        }
    }

    if (hp) {
        bool show_hp = m->hp_plugged && !no_clock && !no_hp;
        set_hidden(hp, !show_hp);
        if (show_hp) {
            set_changed_text(hp, ui_icon_glyph(UI_ICON_HP));
            set_changed_x(hp, 139 - clk_w - 11);
            set_changed_width(hp, 10);
        }
    }

    int32_t max_x = status_max_x(m, no_clock, no_hp);
    if (right_w > 0) {
        max_x = 139 - right_w - 4;
    }

    if (lbl) {
        char l_trunc[64];
        const char *lsrc = left_txt ? left_txt : "";
        if (sub && sub_txt && sub_txt[0] != '\0') {
            char sub_tight[24];
            int32_t sub_w = text_w(sub_txt, &ui_font_sm);
            int32_t avail = max_x - left_start - 4 - sub_w;
            if (text_w(lsrc, &ui_font_sm) > avail) {
                /* "10 / 14" becomes "10/14" before the title is cut */
                int o = 0;
                for (const char *c = sub_txt; *c != '\0' && o < (int)sizeof(sub_tight) - 1; c++) {
                    if (*c == ' ' && (c[1] == '/' || (c > sub_txt && c[-1] == '/'))) continue;
                    sub_tight[o++] = *c;
                }
                sub_tight[o] = '\0';
                sub_txt = sub_tight;
                sub_w = text_w(sub_txt, &ui_font_sm);
                avail = max_x - left_start - 4 - sub_w;
            }
            if (avail < 24) avail = 24;
            trunc_utf8_px(l_trunc, (int)sizeof(l_trunc), lsrc, avail, &ui_font_sm);
            int32_t lw = lv_text_get_width(l_trunc, (uint32_t)lv_strlen(l_trunc), &ui_font_sm, 0);
            set_changed_text(lbl, l_trunc);
            set_changed_text_color(lbl, ui_color_from_rgb565(fg565));
            set_changed_width(lbl, lw + 2);
            set_hidden(sub, false);
            set_changed_text(sub, sub_txt);
            set_changed_text_color(sub, lv_color_hex(UI_HEX_DIM));
            set_changed_x(sub, left_start + lw + 4);
            set_changed_width(sub, sub_w + 2);
        } else {
            int32_t avail = max_x - left_start;
            if (no_clock && (!right_txt || right_txt[0] == '\0')) {
                avail = 139 - left_start;
            }
            if (avail < 24) avail = 24;
            trunc_utf8_px(l_trunc, (int)sizeof(l_trunc), lsrc, avail, &ui_font_sm);
            set_changed_text(lbl, l_trunc);
            set_changed_text_color(lbl, ui_color_from_rgb565(fg565));
            set_changed_width(lbl, avail + 2);
            if (sub) set_hidden(sub, true);
        }
    } else if (sub) {
        set_hidden(sub, true);
    }

    uint8_t pct = (m->batt_pct > 100u) ? 100u : m->batt_pct;
    int32_t fw  = (int32_t)((10u * pct + 50u) / 100u);
    if (pct > 0u && fw < 1) fw = 1;
    lv_color_t bcol = m->charging ? lv_color_hex(UI_HEX_GREEN) :
                      (pct <= 15u ? lv_color_hex(UI_HEX_RED) :
                       (pct <= 30u ? lv_color_hex(UI_HEX_AMBER) : lv_color_hex(UI_HEX_TEXT)));
    lv_color_t ocol = lv_color_hex(UI_HEX_DIM);
    /* Status colours can vanish on the solid REC, Delete, VOR and Saved bars.
     * Their foreground always contrasts with the fill, including while charging. */
    if (fg565 == UI_COL_ON_RED || fg565 == UI_COL_BLACK) {
        bcol = ocol = ui_color_from_rgb565(fg565);
    }
    if (batt)      set_changed_border_color(batt, ocol);
    if (batt_nub)  set_changed_bg_color(batt_nub, ocol);
    if (batt_fill) {
        set_changed_width(batt_fill, fw);
        set_changed_bg_color(batt_fill, bcol);
    }
}

static void bind_status_bar(lv_obj_t *bar, lv_obj_t *ic, lv_obj_t *lbl, lv_obj_t *sub,
                            lv_obj_t *r_lbl, lv_obj_t *hp, lv_obj_t *batt,
                            lv_obj_t *batt_fill, lv_obj_t *batt_nub,
                            const ui_model_t *m, uint16_t bg565, uint16_t fg565,
                            ui_icon_t icon, uint16_t icon565,
                            const char *left_txt, const char *sub_txt,
                            const char *right_txt, int no_clock)
{
    bind_status_bar_ex(bar, ic, lbl, sub, r_lbl, hp, batt, batt_fill, batt_nub,
                       m, bg565, fg565, icon, icon565, left_txt, sub_txt, right_txt, no_clock, 0);
}

OPENFW_UI_FASTFUNC static void bind_vmeter_segs(lv_obj_t *segs[8], uint8_t pct, uint8_t peak_pct, int clip_latch)
{
    if (pct > 100u)      pct = 100u;
    if (peak_pct > 100u) peak_pct = 100u;

    int lit = (int)(((uint32_t)pct * 8u + 50u) / 100u);
    if (pct > 0u && lit == 0) lit = 1;
    if (lit > 8) lit = 8;

    int peak_idx = -1;
    if (peak_pct > 0u) {
        peak_idx = (int)(((uint32_t)peak_pct * 8u + 50u) / 100u) - 1;
        if (peak_idx < 0) peak_idx = 0;
        if (peak_idx > 7) peak_idx = 7;
    }

    for (int i = 0; i < 8; i++) {
        if (!segs[i]) continue;
        uint32_t hex;
        if (i == 7 && clip_latch)      hex = UI_HEX_RED;
        else if (i == peak_idx)        hex = UI_HEX_TEXT;
        else if (i < lit)              hex = (i == 7) ? UI_HEX_RED : (i >= 5 ? UI_HEX_AMBER : UI_HEX_GREEN);
        else                           hex = UI_HEX_OFF;
        set_changed_bg_color(segs[i], lv_color_hex(hex));
    }
}

/* A high-contrast cue at the edge remains visible on a dim LCD even when the pill is hard to see. */
static void bind_row_focus(lv_obj_t *mark, int row)
{
    set_hidden(mark, row < 0);
    if (row >= 0) set_changed_y(mark, 19 + 17 * row);
}

static void bind_scrollbar(lv_obj_t *thumb, int total, int scroll, int visible, int32_t track_h)
{
    if (!thumb) return;
    if (total <= visible || visible <= 0) {
        set_changed_y(thumb, 0);
        set_changed_height(thumb, track_h);
        return;
    }
    int max_scroll = total - visible;
    if (scroll < 0) scroll = 0;
    if (scroll > max_scroll) scroll = max_scroll;
    int32_t th = (track_h * visible) / total;
    if (th < 6) th = 6;
    if (th > track_h) th = track_h;
    int32_t ty = ((track_h - th) * scroll) / max_scroll;
    set_changed_y(thumb, ty);
    set_changed_height(thumb, th);
}

/* =========================================================================
 * Per-Screen Data Binders
 * ========================================================================= */
OPENFW_FASTFUNC static void home_mark_geom_for_tile(uint8_t idx, int32_t *out_x, int32_t *out_w)
{
    uint8_t n = s_home_prev_n;
    if (n == 0u) {
        *out_x = 31;
        *out_w = 14;
        return;
    }
    if (idx >= n) idx = (uint8_t)(n - 1u);
    int32_t tx = (int32_t)s_home_tx[idx];
    int32_t tw = (int32_t)s_home_tw[idx];
    int32_t pad = (tw * 22 + 50) / 100;
    if (pad < 4) pad = 4;
    int32_t w = tw - 2 * pad;
    if (w < 8) w = 8;
    *out_x = tx + pad;
    *out_w = w;
}

/* The footer and underline share one native scroll animation. */
OPENFW_FASTFUNC static void home_scroll_event(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_SCROLL_BEGIN) {
        lv_anim_t *anim = lv_event_get_param(event);
        if (anim) {
            lv_anim_set_duration(anim, 90u);
            lv_anim_set_path_cb(anim, lv_anim_path_ease_in_out);
        }
        return;
    }
    lv_obj_t *view = lv_event_get_target(event);
    int32_t width = lv_obj_get_width(view);
    if (width > 0 && s_home_prev_n > 0u) {
        int32_t sx = lv_obj_get_scroll_x(view);
        if (sx < 0) sx = 0;
        int32_t max_sx = (int32_t)(s_home_prev_n - 1u) * width;
        if (sx > max_sx) sx = max_sx;
        uint8_t i0 = (uint8_t)(sx / width);
        uint8_t i1 = (i0 + 1u < s_home_prev_n) ? (uint8_t)(i0 + 1u) : i0;
        int32_t frac = sx - (int32_t)i0 * width;
        int32_t x0, w0, x1, w1;
        home_mark_geom_for_tile(i0, &x0, &w0);
        home_mark_geom_for_tile(i1, &x1, &w1);
        int32_t mx = x0 + ((x1 - x0) * frac + width / 2) / width;
        int32_t mw = w0 + ((w1 - w0) * frac + width / 2) / width;
        lv_obj_set_x(objects.home_focus_mark, mx);
        lv_obj_set_width(objects.home_focus_mark, mw);
    }
}

/* "1.2 / 7.5 MB" (one unit when both sizes share it), "512 KB / 7.5 MB", or just "12 KB" when the total is unknown. */
static void bt_xfer_sizes(char *dst, int cap, uint32_t done, uint32_t total)
{
    char ds[16], ts[16];
    ui_format_bytes_short(ds, (int)sizeof(ds), done);
    if (total == 0u) {
        lv_snprintf(dst, (uint32_t)cap, "%s", ds);
        return;
    }
    ui_format_bytes_short(ts, (int)sizeof(ts), total);
    int du = 0, tu = 0;                       /* the unit: after the last space */
    for (int i = 0; ds[i] != '\0'; i++) if (ds[i] == ' ') du = i;
    for (int i = 0; ts[i] != '\0'; i++) if (ts[i] == ' ') tu = i;
    if (du > 0 && tu > 0 && lv_strcmp(&ds[du], &ts[tu]) == 0) {
        ds[du] = '\0';
    }
    lv_snprintf(dst, (uint32_t)cap, "%s / %s", ds, ts);
}

static const char *home_tile_icon(ui_home_tile_id_t id)
{
    switch (id) {
    case UI_HOME_TILE_LAST:  return ui_icon_glyph(UI_ICON_PLAY);
    case UI_HOME_TILE_FILES: return ui_icon_glyph(UI_ICON_FILES);
    case UI_HOME_TILE_BOOKS: return ui_icon_glyph(UI_ICON_BOOK);
    case UI_HOME_TILE_MUSIC: return ui_icon_glyph(UI_ICON_MUSIC);
    case UI_HOME_TILE_SETUP: return ui_icon_glyph(UI_ICON_SETUP);
    case UI_HOME_TILE_SYNC:  default: return ui_icon_glyph(UI_ICON_BT);
    }
}

static ui_str_id_t home_tile_label_id(ui_home_tile_id_t id)
{
    switch (id) {
    case UI_HOME_TILE_LAST:  return UI_STR_TILE_LAST;
    case UI_HOME_TILE_FILES: return UI_STR_TILE_FILES;
    case UI_HOME_TILE_BOOKS: return UI_STR_TILE_BOOKS;
    case UI_HOME_TILE_MUSIC: return UI_STR_TILE_MUSIC;
    case UI_HOME_TILE_SETUP: return UI_STR_SETTINGS;      /* the title of the screen the tile opens */
    case UI_HOME_TILE_SYNC:  default: return UI_STR_TILE_SYNC;
    }
}

static void format_detail_title_suffix(char *dst, int cap, const char *title, const char *suffix)
{
    if (!dst || cap <= 0) return;
    const char *sep = " \xC2\xB7 ";
    int32_t sep_w = lv_text_get_width(sep, 4u, &ui_font_sm, 0);
    int32_t suf_w = suffix ? lv_text_get_width(suffix, (uint32_t)lv_strlen(suffix), &ui_font_sm, 0) : 0;
    int32_t avail = 152 - sep_w - suf_w;
    if (avail < 24) avail = 24;
    char tbuf[48];
    trunc_utf8_px(tbuf, (int)sizeof(tbuf), title ? title : "", avail, &ui_font_sm);
    if (suffix && suffix[0] != '\0') {
        lv_snprintf(dst, (size_t)cap, "%s%s%s", tbuf, sep, suffix);
    } else {
        lv_snprintf(dst, (size_t)cap, "%s", tbuf);
    }
}

static void format_count(char *dst, size_t cap, uint8_t lang, ui_noun_t noun, uint32_t count)
{
    lv_snprintf(dst, cap, "%u %s", (unsigned)count, ui_count_word(lang, noun, count));
}

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
/* Use the recorder's own Settings labels. The phone has a separate Auto sync switch. */
static void format_auto_sync_off(char *dst, size_t cap, uint8_t lang)
{
    lv_snprintf(dst, cap, "%s %s", ui_tr_bt_lang(lang, UI_BT_STR_AUTO_SYNC), ui_tr_lang(lang, UI_STR_OFF));
}
#endif

static void format_library_totals(char *dst, size_t cap, uint8_t lang, ui_noun_t item, uint32_t count,
                                  ui_noun_t group, uint32_t groups)
{
    char items[32], grouped[32];
    format_count(items, sizeof(items), lang, item, count);
    format_count(grouped, sizeof(grouped), lang, group, groups);
    join_or_short(dst, cap, items, grouped, items, 154);
}

static void bind_home_detail(const ui_model_t *m, ui_home_tile_id_t tile_id,
                             lv_obj_t *title, lv_obj_t *detail)
{
    uint8_t lang = m->cfg.lang;
    const char *l1 = ui_tr_lang(lang, home_tile_label_id(tile_id));
    char l2[80] = "";
    uint32_t col2 = UI_HEX_DIM;

    if (!m->sd_ok) {
        lv_snprintf(l2, sizeof(l2), "%s", ui_tr_lang(lang, UI_STR_STORAGE_ERR_USB));
        col2 = UI_HEX_RED;
    } else if (tile_id == UI_HOME_TILE_LAST) {
        if (!m->has_last) {
            lv_snprintf(l2, sizeof(l2), "%s", ui_tr_lang(lang, UI_STR_NOTHING_PLAYED));
        } else if (m->last_lib == OPENFW_LIB_BOOKS || m->last_in_books) {
            char ttl[32], res_s[12], ch_s[40];
            if (m->books_resume_title[0] != '\0') {
                lv_snprintf(ttl, sizeof(ttl), "%s", m->books_resume_title);
            } else {
                format_file_title(ttl, (int)sizeof(ttl), lang, &m->now, &m->last_file);
            }
            if (m->last_file.resume_sec > 0u) {
                ui_format_duration(res_s, (int)sizeof(res_s), m->last_file.resume_sec);
                lv_snprintf(ch_s, sizeof(ch_s), "%s %s", ui_tr_lang(lang, UI_STR_RESUME), res_s);
                format_detail_title_suffix(l2, (int)sizeof(l2), ttl, ch_s);
            } else if (m->books_resume_idx > 0u && m->books_resume_total > 0u) {
                lv_snprintf(ch_s, sizeof(ch_s), ui_tr_lang(lang, UI_STR_CH_OF_FMT),
                            (unsigned)m->books_resume_idx, (unsigned)m->books_resume_total);
                format_detail_title_suffix(l2, (int)sizeof(l2), ttl, ch_s);
            } else {
                ui_format_duration(res_s, (int)sizeof(res_s), m->last_file.duration_sec);
                format_detail_title_suffix(l2, (int)sizeof(l2), ttl, res_s);
            }
        } else if (m->last_lib == OPENFW_LIB_MUSIC) {
            if (m->music_resume_shuffle) {
                char trk_s[32];
                if (m->music_tracks > 0u) {
                    format_count(trk_s, sizeof(trk_s), lang, UI_NOUN_TRACK, m->music_tracks);
                    join_or_short(l2, sizeof(l2), ui_tr_lang(lang, UI_STR_SHUFFLE_ALL), trk_s,
                                  ui_tr_lang(lang, UI_STR_SHUFFLE_ALL), 154);
                } else {
                    lv_snprintf(l2, sizeof(l2), "%s", ui_tr_lang(lang, UI_STR_SHUFFLE_ALL));
                }
            } else if (m->music_resume_title[0] != '\0' && m->music_resume_idx > 0u && m->music_resume_total > 0u) {
                char trk_s[32];
                const char *mt = str_eq_ci_local(m->music_resume_title, "Loose tracks")
                               ? ui_tr_lang(lang, UI_STR_LOOSE_TRACKS) : m->music_resume_title;
                lv_snprintf(trk_s, sizeof(trk_s), ui_tr_lang(lang, UI_STR_TRK_OF_FMT),
                            (unsigned)m->music_resume_idx, (unsigned)m->music_resume_total);
                format_detail_title_suffix(l2, (int)sizeof(l2), mt, trk_s);
            } else {
                char dt_s[32], dur_s[12];
                format_file_title(dt_s, (int)sizeof(dt_s), lang, &m->now, &m->last_file);
                ui_format_duration(dur_s, (int)sizeof(dur_s), m->last_file.duration_sec);
                format_detail_title_suffix(l2, (int)sizeof(l2), dt_s, dur_s);
            }
        } else {
            char dt_s[32], dur_s[12], res_s[32];
            format_file_title(dt_s, (int)sizeof(dt_s), lang, &m->now, &m->last_file);
            if (m->last_file.resume_sec > 0u) {
                ui_format_duration(dur_s, (int)sizeof(dur_s), m->last_file.resume_sec);
                lv_snprintf(res_s, sizeof(res_s), "%s %s", ui_tr_lang(lang, UI_STR_RESUME), dur_s);
                format_detail_title_suffix(l2, (int)sizeof(l2), dt_s, res_s);
            } else {
                ui_format_duration(dur_s, (int)sizeof(dur_s), m->last_file.duration_sec);
                format_detail_title_suffix(l2, (int)sizeof(l2), dt_s, dur_s);
            }
        }
    } else if (tile_id == UI_HOME_TILE_FILES) {
        char free_s[20], left_s[32];
        int rc = m->rec_count_valid ? (int)m->rec_count : m->file_count;
        const char *noun = ui_count_word(lang, UI_NOUN_RECORDING, (uint32_t)rc);
        ui_format_free_time(free_s, (int)sizeof(free_s), m->sd_free_sec);
        lv_snprintf(left_s, sizeof(left_s), ui_tr_lang(lang, UI_STR_LEFT_FMT), free_s);
        lv_snprintf(l2, sizeof(l2), "%d %s \xC2\xB7 %s", rc, noun, left_s);
        if (text_w(l2, &ui_font_sm) > 154) {       /* "6 registrazioni · 18h 20m" without "liberi" */
            lv_snprintf(l2, sizeof(l2), "%d %s \xC2\xB7 %s", rc, noun, free_s);
            if (text_w(l2, &ui_font_sm) > 154) {
                lv_snprintf(l2, sizeof(l2), "%d \xC2\xB7 %s", rc, left_s);
            }
        }
    } else if (tile_id == UI_HOME_TILE_BOOKS) {
        if (m->books_resume_idx > 0u && m->books_resume_total > 0u && m->books_resume_title[0] != '\0') {
            char ch_s[32];
            lv_snprintf(ch_s, sizeof(ch_s), ui_tr_lang(lang, UI_STR_CH_OF_FMT),
                        (unsigned)m->books_resume_idx, (unsigned)m->books_resume_total);
            format_detail_title_suffix(l2, (int)sizeof(l2), m->books_resume_title, ch_s);
        } else if (m->books_authors > 0u) {
            format_library_totals(l2, sizeof(l2), lang, UI_NOUN_BOOK, m->books_count,
                                  UI_NOUN_AUTHOR, m->books_authors);
        } else {
            format_count(l2, sizeof(l2), lang, UI_NOUN_AUDIOBOOK, m->books_count);
        }
    } else if (tile_id == UI_HOME_TILE_MUSIC) {
        if (m->music_resume_shuffle) {
            if (m->music_tracks > 0u) {
                char trk_s[32];
                format_count(trk_s, sizeof(trk_s), lang, UI_NOUN_TRACK, m->music_tracks);
                join_or_short(l2, sizeof(l2), ui_tr_lang(lang, UI_STR_SHUFFLE_ALL), trk_s,
                              ui_tr_lang(lang, UI_STR_SHUFFLE_ALL), 154);
            } else {
                lv_snprintf(l2, sizeof(l2), "%s", ui_tr_lang(lang, UI_STR_SHUFFLE_ALL));
            }
        } else if (m->music_resume_idx > 0u && m->music_resume_total > 0u && m->music_resume_title[0] != '\0') {
            char trk_s[32];
            const char *mt = str_eq_ci_local(m->music_resume_title, "Loose tracks")
                           ? ui_tr_lang(lang, UI_STR_LOOSE_TRACKS) : m->music_resume_title;
            lv_snprintf(trk_s, sizeof(trk_s), ui_tr_lang(lang, UI_STR_TRK_OF_FMT),
                        (unsigned)m->music_resume_idx, (unsigned)m->music_resume_total);
            format_detail_title_suffix(l2, (int)sizeof(l2), mt, trk_s);
        } else if (m->music_albums > 0u) {
            format_library_totals(l2, sizeof(l2), lang, UI_NOUN_TRACK, m->music_tracks,
                                  UI_NOUN_ALBUM, m->music_albums);
        } else {
            format_count(l2, sizeof(l2), lang, UI_NOUN_TRACK, m->music_tracks);
        }
    } else if (tile_id == UI_HOME_TILE_SETUP) {
        lv_snprintf(l2, sizeof(l2), "%s \xC2\xB7 %s \xC2\xB7 %s",
                    (m->cfg.channels == 1u) ? "1ch" : "2ch",
                    sound_mode_name(lang, m->cfg.sound_mode),
                    ui_tr_lang(lang, m->cfg.vor_enabled ? UI_STR_ON : UI_STR_OFF));
    } else {
        const char *dev = m->bt_name[0] ? m->bt_name : BOARD_PRODUCT_NAME;
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        if (m->bt_bg_state == UI_BT_BG_XFER) {
            char sz[28], nm[32];
            const char *arr = m->bt_xfer_up ? "\xE2\x96\xB2" : "\xE2\x96\xBC";
            bt_xfer_sizes(sz, (int)sizeof(sz), m->bt_xfer_done, m->bt_xfer_total);
            int32_t sz_w = lv_text_get_width(sz, (uint32_t)lv_strlen(sz), &ui_font_sm, 0);
            int32_t fix_w = lv_text_get_width(arr, (uint32_t)lv_strlen(arr), &ui_font_sm, 0) +
                            lv_text_get_width("  \xC2\xB7 ", 5u, &ui_font_sm, 0) + sz_w;
            int32_t nm_max = 152 - fix_w;
            if (nm_max < 32) nm_max = 32;
            trunc_utf8_px(nm, (int)sizeof(nm), m->bt_xfer_name, nm_max, &ui_font_sm);
            lv_snprintf(l2, sizeof(l2), "%s %s \xC2\xB7 %s", arr, nm, sz);
            col2 = UI_HEX_TEXT;
        } else if (m->bt_bg_state == UI_BT_BG_QUEUE && m->bt_sync_pending > 0u) {
            char qs[32];
            lv_snprintf(qs, sizeof(qs), ui_tr_bt_lang(lang, UI_BT_STR_IN_QUEUE_FMT), (unsigned)m->bt_sync_pending);
            join_or_short(l2, sizeof(l2), ui_tr_bt_lang(lang, UI_BT_STR_TRANSCRIBING), qs, qs, 154);
            col2 = UI_HEX_TEXT;
        } else if (m->bt_bg_state == UI_BT_BG_CONN || m->bt_bg_syncing) {
            lv_snprintf(l2, sizeof(l2), "%s", ui_tr_bt_lang(lang, UI_BT_STR_CONNECTING));
            col2 = UI_HEX_TEXT;
        } else if (m->bt_unsynced_count > 0u) {
            char uns[32], off[32];
            lv_snprintf(uns, sizeof(uns), ui_tr_lang(lang, UI_STR_UNSYNCED_FMT), (unsigned)m->bt_unsynced_count);
            if (m->bt_phone_known && !m->bt_auto_sync) {
                format_auto_sync_off(off, sizeof(off), lang);
                dev = off;
            }
            join_or_short(l2, sizeof(l2), uns, dev, uns, 154);
            col2 = UI_HEX_AMBER;
        } else {
            lv_snprintf(l2, sizeof(l2), ui_tr_lang(lang, UI_STR_DEVICE_NAME_FMT), dev);
        }
#else
        lv_snprintf(l2, sizeof(l2), ui_tr_lang(lang, UI_STR_DEVICE_NAME_FMT), dev);
#endif
    }
    set_changed_text(title, l1);
    set_changed_text_color(title, lv_color_hex(UI_HEX_TEXT));
    set_changed_text(detail, l2);
    set_changed_text_color(detail, lv_color_hex(col2));
}

typedef struct {
    uint16_t bg, ink;
    ui_icon_t icon;
} library_style_t;

static library_style_t library_style(uint8_t lib)
{
    switch (lib) {
    case OPENFW_LIB_MUSIC: return (library_style_t){ UI_COL_MUSIC_BG, UI_COL_MUSIC, UI_ICON_MUSIC };
    case OPENFW_LIB_BOOKS: return (library_style_t){ UI_COL_BOOKS_BG, UI_COL_BOOKS, UI_ICON_BOOK };
    default:               return (library_style_t){ UI_COL_FILES_BG, UI_COL_FILES, UI_ICON_FILES };
    }
}

static void bind_home(const ui_model_t *m, bool entering)
{
    uint8_t lang = m->cfg.lang;
    char date_str[28];
    lv_snprintf(date_str, sizeof(date_str), "%s %u %s",
                ui_weekday_name_lang(lang, m->now.year, m->now.month, m->now.day),
                (unsigned)m->now.day, ui_month_name_lang(lang, m->now.month));
    bind_status_bar(objects.home_bar, objects.home_bar_ic, objects.home_bar_l, objects.home_bar_sub,
                    objects.home_bar_r, objects.home_bar_hp, objects.home_batt,
                    objects.home_batt_fill, objects.home_batt_nub,
                    m, UI_COL_BAR, UI_COL_DIM, UI_ICON_NONE, UI_COL_TEXT, date_str, NULL, NULL, 0);

    lv_obj_t *tiles[UI_HOME_MAX_TILES] = {
        objects.home_tile_0, objects.home_tile_1, objects.home_tile_2,
        objects.home_tile_3, objects.home_tile_4, objects.home_tile_5
    };
    lv_obj_t *ics[UI_HOME_MAX_TILES] = {
        objects.home_tile_ic_0, objects.home_tile_ic_1, objects.home_tile_ic_2,
        objects.home_tile_ic_3, objects.home_tile_ic_4, objects.home_tile_ic_5
    };
    lv_obj_t *lbls[UI_HOME_MAX_TILES] = {
        objects.home_tile_lbl_0, objects.home_tile_lbl_1, objects.home_tile_lbl_2,
        objects.home_tile_lbl_3, objects.home_tile_lbl_4, objects.home_tile_lbl_5
    };
    lv_obj_t *titles[UI_HOME_MAX_TILES] = {
        objects.home_detail_0_0, objects.home_detail_1_0, objects.home_detail_2_0,
        objects.home_detail_3_0, objects.home_detail_4_0, objects.home_detail_5_0
    };
    lv_obj_t *details[UI_HOME_MAX_TILES] = {
        objects.home_detail_0_1, objects.home_detail_1_1, objects.home_detail_2_1,
        objects.home_detail_3_1, objects.home_detail_4_1, objects.home_detail_5_1
    };

    uint8_t tile_ids[UI_HOME_MAX_TILES];
    uint8_t n_tiles = ui_home_build_tiles(m, tile_ids);
    uint8_t focus   = (m->home_focus < n_tiles) ? m->home_focus : (uint8_t)(n_tiles - 1u);

    bool layout_changed = entering || (n_tiles != s_home_prev_n);
    for (uint8_t i = 0u; !layout_changed && i < n_tiles; i++) {
        if (tile_ids[i] != s_home_prev_tiles[i]) {
            layout_changed = true;
        }
    }

    int32_t gap = 2;
    int32_t total_gap = gap * (int32_t)(n_tiles - 1u);
    int32_t base_w = (154 - total_gap) / (int32_t)n_tiles;
    int32_t rem = (154 - total_gap) - base_w * (int32_t)n_tiles;
    int32_t cur_x = 0;
    for (uint8_t i = 0u; i < n_tiles; i++) {
        int32_t tw = base_w + ((int32_t)i < rem ? 1 : 0);
        s_home_tx[i] = (uint8_t)cur_x;
        s_home_tw[i] = (uint8_t)tw;
        cur_x += tw + gap;
    }

    for (uint8_t i = 0u; i < UI_HOME_MAX_TILES; i++) {
        bool hidden = (i >= n_tiles);
        set_hidden(tiles[i], hidden);
        set_hidden(titles[i], hidden);
        set_hidden(details[i], hidden);
        set_hidden(lbls[i], true);
        if (!hidden) {
            ui_home_tile_id_t tid = (ui_home_tile_id_t)tile_ids[i];
            set_changed_x(tiles[i], (int32_t)s_home_tx[i]);
            set_changed_y(tiles[i], 0);
            set_changed_width(tiles[i], (int32_t)s_home_tw[i]);
            set_changed_height(tiles[i], 30);
            set_changed_x(ics[i], 0);
            set_changed_width(ics[i], (int32_t)s_home_tw[i]);
            set_changed_height(ics[i], 16);
            if (tid != UI_HOME_TILE_SYNC) {
                set_changed_y(ics[i], 7);
            }
            set_changed_text(lbls[i], ui_tr_lang(lang, home_tile_label_id(tid)));
            set_changed_text(ics[i], home_tile_icon(tid));
        }
    }

    if (entering || layout_changed || focus != s_home_prev_focus) {
        /* Tile identity is stable even when an empty library drops out of the strip. */
        static const uint32_t fills[] = { UI_HEX_TILE, UI_HEX_FILES_BG, UI_HEX_BOOKS_BG,
                                          UI_HEX_MUSIC_BG, UI_HEX_TILE, UI_HEX_BT_BG };
        static const uint32_t inks[] = { UI_HEX_TEXT, UI_HEX_FILES, UI_HEX_BOOKS,
                                         UI_HEX_MUSIC, UI_HEX_DIM, UI_HEX_BT };
        for (uint8_t i = 0u; i < n_tiles; i++) {
            uint8_t id = tile_ids[i];
            set_changed_bg_color(tiles[i], lv_color_hex(fills[id]));
            set_changed_text_color(ics[i], lv_color_hex(inks[id]));
            lv_obj_set_style_outline_color(tiles[i], lv_color_hex(UI_HEX_FOCUS), 0);
            lv_obj_set_style_outline_pad(tiles[i], -1, 0);
            lv_obj_set_style_outline_width(tiles[i], i == focus ? 1 : 0, 0);
        }

        lv_obj_t *strip = objects.home_strip;
        lv_obj_t *view  = objects.home_details;
        if (strip != s_home_bound_strip) {
            s_home_bound_strip = strip;
            lv_obj_set_scrollbar_mode(strip, LV_SCROLLBAR_MODE_OFF);
        }
        if (view != s_home_bound_view) {
            s_home_bound_view = view;
            lv_obj_set_scrollbar_mode(view, LV_SCROLLBAR_MODE_OFF);
            lv_obj_add_event_cb(view, home_scroll_event, LV_EVENT_SCROLL_BEGIN, NULL);
            lv_obj_add_event_cb(view, home_scroll_event, LV_EVENT_SCROLL, NULL);
        }

        s_home_prev_n = n_tiles;
        for (uint8_t i = 0u; i < UI_HOME_MAX_TILES; i++) {
            s_home_prev_tiles[i] = (i < n_tiles) ? tile_ids[i] : 0xFFu;
        }
        s_home_prev_focus = focus;

        if (entering || layout_changed) {
            int32_t mx, mw;
            home_mark_geom_for_tile(focus, &mx, &mw);
            set_changed_x(objects.home_focus_mark, mx);
            set_changed_width(objects.home_focus_mark, mw);
            lv_obj_update_layout(strip);
            lv_obj_update_layout(view);
        }
        lv_obj_scroll_to_x(strip, 0, LV_ANIM_OFF);
        lv_obj_scroll_to_x(view, (int32_t)focus * lv_obj_get_style_width(view, LV_PART_MAIN),
                           (entering || layout_changed) ? LV_ANIM_OFF : LV_ANIM_ON);
    }

    {
        uint8_t sync_idx = (uint8_t)(n_tiles - 1u);
        int32_t sync_x = (int32_t)s_home_tx[sync_idx];
        int32_t sync_w = (int32_t)s_home_tw[sync_idx];
        bool sync_sel = (focus == sync_idx);
        uint32_t ic_col = UI_HEX_BT;
        int32_t ic_y = 7;
        bool show_bar = false;
        bool show_pip = false;
        uint32_t pip_col = UI_HEX_TEXT;
        int32_t bar_pct = 0;

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        if (m->bt_bg_state == UI_BT_BG_XFER && m->bt_xfer_total > 0u) {
            ic_col = UI_HEX_TEXT;
            ic_y = 3;
            show_bar = true;
            bar_pct = (int32_t)(m->bt_pct > 100u ? 100u : m->bt_pct);
        } else if (m->bt_bg_state == UI_BT_BG_XFER ||
                   (m->bt_bg_state == UI_BT_BG_QUEUE && m->bt_sync_pending > 0u) ||
                   m->bt_bg_state == UI_BT_BG_CONN || m->bt_bg_syncing) {
            /* An unknown-size transfer has activity but no percentage to show. */
            ic_col = UI_HEX_TEXT;
            show_pip = true;
        } else if (m->bt_unsynced_count > 0u) {
            if (!sync_sel) ic_col = UI_HEX_AMBER;
            show_pip = true;
            pip_col = UI_HEX_AMBER;
        }
#endif
        set_changed_text(ics[sync_idx], ui_icon_glyph(UI_ICON_BT));
        set_changed_y(ics[sync_idx], ic_y);
        set_changed_text_color(ics[sync_idx], lv_color_hex(ic_col));

        set_hidden(objects.home_sync_bar, !show_bar);
        if (show_bar) {
            set_changed_x(objects.home_sync_bar, sync_x + 4);
            set_changed_y(objects.home_sync_bar, sync_sel ? 21 : 23);
            set_changed_width(objects.home_sync_bar, sync_w - 8);
            set_changed_height(objects.home_sync_bar, 2);
            set_changed_bar_value(objects.home_sync_bar, bar_pct);
        }

        set_hidden(objects.home_sync_pip, !show_pip);
        if (show_pip) {
            set_changed_x(objects.home_sync_pip, sync_x + sync_w - 6);
            set_changed_y(objects.home_sync_pip, 2);
            set_changed_bg_color(objects.home_sync_pip, lv_color_hex(pip_col));
        }
    }

    for (uint8_t page = 0u; page < n_tiles; page++) {
        bind_home_detail(m, (ui_home_tile_id_t)tile_ids[page], titles[page], details[page]);
    }
}

static void bind_rec(const ui_model_t *m, bool entering)
{
    uint8_t lang = m->cfg.lang;
    char badge[24];
    lv_snprintf(badge, sizeof(badge), "%s \xC2\xB7 %s",
                (m->cfg.channels == 1u) ? "1ch" : "2ch", sound_mode_name(lang, m->cfg.sound_mode));

    if (m->rec_vor_wait) {
        bind_status_bar(objects.rec_bar, objects.rec_bar_ic, objects.rec_bar_l, objects.rec_bar_sub,
                        objects.rec_bar_r, objects.rec_bar_hp, objects.rec_batt,
                        objects.rec_batt_fill, objects.rec_batt_nub,
                        m, UI_COL_AMBER, UI_COL_BLACK, UI_ICON_PAUSE, UI_COL_BLACK,
                        ui_tr_lang(lang, UI_STR_WAITING_VOICE), NULL, NULL, 1);
    } else {
        bind_status_bar(objects.rec_bar, objects.rec_bar_ic, objects.rec_bar_l, objects.rec_bar_sub,
                        objects.rec_bar_r, objects.rec_bar_hp, objects.rec_batt,
                        objects.rec_batt_fill, objects.rec_batt_nub,
                        m, UI_COL_RED_BAR, UI_COL_ON_RED, UI_ICON_DOT,
                        m->rec_blink ? UI_COL_ON_RED : UI_COL_REC_DIM, "REC", NULL, badge, 1);
    }

    char tbuf[16], free_s[24], ftxt[40];
    ui_format_duration(tbuf, (int)sizeof(tbuf), m->rec_sec);
    set_changed_text(objects.rec_timer, tbuf);
    set_changed_text_color(objects.rec_timer,
                           lv_color_hex(m->rec_vor_wait ? UI_HEX_MUTE : UI_HEX_TEXT));

    set_hidden(objects.rec_gain_pill, true);

    /* "18h 20m left", right-aligned in what the timer leaves free; without the word when that is too narrow */
    int32_t free_x = 3 + text_w(tbuf, &ui_font_lg) + 5;
    ui_format_free_time(free_s, (int)sizeof(free_s), m->sd_free_sec);
    lv_snprintf(ftxt, sizeof(ftxt), ui_tr_lang(lang, UI_STR_LEFT_FMT), free_s);
    if (text_w(ftxt, &ui_font_sm) > 156 - free_x) {
        lv_snprintf(ftxt, sizeof(ftxt), "%s", free_s);
    }
    set_changed_x(objects.rec_free_lbl, free_x);
    set_changed_width(objects.rec_free_lbl, 156 - free_x);
    set_changed_text(objects.rec_free_lbl, ftxt);
    set_changed_text_color(objects.rec_free_lbl,
                           lv_color_hex((m->sd_free_sec < 600u) ? UI_HEX_AMBER : UI_HEX_DIM));

    if (m->spec) {
        uint32_t sig = spec_signature(m->spec);
        bool need_src = entering ||
                        s_spec_dsc.data != (const uint8_t *)m->spec->pixels ||
                        lv_image_get_src(objects.rec_spec_img) != &s_spec_dsc;
        if (need_src) {
            s_spec_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
            s_spec_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
            s_spec_dsc.header.w      = UI_SPEC_W;
            s_spec_dsc.header.h      = UI_SPEC_H;
            s_spec_dsc.header.stride = UI_SPEC_W * 2u;
            s_spec_dsc.data_size     = sizeof(m->spec->pixels);
            s_spec_dsc.data          = (const uint8_t *)m->spec->pixels;
            lv_image_set_src(objects.rec_spec_img, &s_spec_dsc);
            s_last_spec_ptr = m->spec;
            s_last_spec_sig = sig;
        } else if (m->spec != s_last_spec_ptr || sig != s_last_spec_sig) {
            lv_obj_invalidate(objects.rec_spec_img);
            s_last_spec_ptr = m->spec;
            s_last_spec_sig = sig;
        }
    }

    lv_obj_t *vml[8] = { objects.rec_vml_0, objects.rec_vml_1, objects.rec_vml_2, objects.rec_vml_3,
                         objects.rec_vml_4, objects.rec_vml_5, objects.rec_vml_6, objects.rec_vml_7 };
    lv_obj_t *vmr[8] = { objects.rec_vmr_0, objects.rec_vmr_1, objects.rec_vmr_2, objects.rec_vmr_3,
                         objects.rec_vmr_4, objects.rec_vmr_5, objects.rec_vmr_6, objects.rec_vmr_7 };
    bind_vmeter_segs(vml, m->rec_vu_l, m->rec_peak_l, m->rec_clip_l);
    bind_vmeter_segs(vmr,
                     (m->cfg.channels == 1u) ? m->rec_vu_l : m->rec_vu_r,
                     (m->cfg.channels == 1u) ? m->rec_peak_l : m->rec_peak_r,
                     (m->cfg.channels == 1u) ? m->rec_clip_l : m->rec_clip_r);

    if (m->rec_warn[0] != '\0') {
        /* a red warning carries white text: the bar red, not the brighter red of text and marks */
        set_changed_bg_color(objects.rec_foot_box,
                             ui_color_from_rgb565(m->rec_warn_col == UI_COL_RED ? UI_COL_RED_BAR
                                                  : m->rec_warn_col ? m->rec_warn_col : UI_COL_AMBER));
        set_changed_bg_opa(objects.rec_foot_box, LV_OPA_COVER);
        set_hidden(objects.rec_foot_bar, true);
        set_hidden(objects.rec_foot_right, true);
        set_hidden(objects.rec_foot_left, false);
        set_changed_text(objects.rec_foot_left, m->rec_warn);
        set_changed_text_color(objects.rec_foot_left,
                               lv_color_hex((m->rec_warn_col == UI_COL_RED) ? UI_HEX_ON_RED : UI_HEX_BLACK));
        set_changed_text_align(objects.rec_foot_left, LV_TEXT_ALIGN_CENTER);
        set_changed_width(objects.rec_foot_left, 152);
    } else if (m->rec_vor_wait) {
        set_changed_bg_opa(objects.rec_foot_box, LV_OPA_TRANSP);
        set_hidden(objects.rec_foot_bar, true);
        set_hidden(objects.rec_foot_right, true);
        set_hidden(objects.rec_foot_left, false);
        set_changed_text(objects.rec_foot_left, ui_tr_lang(lang, UI_STR_RESUMES_SPEAK));
        set_changed_text_color(objects.rec_foot_left, lv_color_hex(UI_HEX_DIM));
        set_changed_text_align(objects.rec_foot_left, LV_TEXT_ALIGN_CENTER);
        set_changed_width(objects.rec_foot_left, 152);
    } else {
        set_changed_bg_opa(objects.rec_foot_box, LV_OPA_TRANSP);
        set_hidden(objects.rec_foot_bar, true);
        set_hidden(objects.rec_foot_left, false);
        set_hidden(objects.rec_foot_right, false);
        set_changed_text(objects.rec_foot_left, m->rec_filename);
        set_changed_text_color(objects.rec_foot_left, lv_color_hex(UI_HEX_MUTE));
        set_changed_text_align(objects.rec_foot_left, LV_TEXT_ALIGN_LEFT);
        char mb[16];
        const char *rtxt = ui_tr_lang(lang, UI_STR_OK_MARK);
        if (m->rec_markers > 0u) {
            lv_snprintf(mb, sizeof(mb), "# %u", (unsigned)m->rec_markers);
            rtxt = mb;
        }
        /* the hint on the right takes its text width (50 px in the eez layout), the file name the rest */
        int32_t rw = text_w(rtxt, &ui_font_sm) + 2;
        if (rw < 50) rw = 50;
        if (rw > 90) rw = 90;
        set_changed_x(objects.rec_foot_right, 154 - rw);
        set_changed_width(objects.rec_foot_right, rw);
        set_changed_width(objects.rec_foot_left, 154 - rw + 4);
        set_changed_text(objects.rec_foot_right, rtxt);
        set_changed_text_color(objects.rec_foot_right,
                               lv_color_hex(m->rec_markers > 0u ? UI_HEX_TEXT : UI_HEX_DIM));
    }
}

OPENFW_UI_FASTFUNC void ui_rec_update_live_sync(const ui_model_t *m)
{
    if (!m || s_active_eez_scr != SCREEN_ID_REC) return;
    if (m->spec && objects.rec_spec_img) {
        lv_obj_invalidate(objects.rec_spec_img);
        s_last_spec_ptr = m->spec;
        s_last_spec_sig = spec_signature(m->spec);
    }
    lv_obj_t *vml[8] = { objects.rec_vml_0, objects.rec_vml_1, objects.rec_vml_2, objects.rec_vml_3,
                         objects.rec_vml_4, objects.rec_vml_5, objects.rec_vml_6, objects.rec_vml_7 };
    lv_obj_t *vmr[8] = { objects.rec_vmr_0, objects.rec_vmr_1, objects.rec_vmr_2, objects.rec_vmr_3,
                         objects.rec_vmr_4, objects.rec_vmr_5, objects.rec_vmr_6, objects.rec_vmr_7 };
    bind_vmeter_segs(vml, m->rec_vu_l, m->rec_peak_l, m->rec_clip_l);
    bind_vmeter_segs(vmr,
                     (m->cfg.channels == 1u) ? m->rec_vu_l : m->rec_vu_r,
                     (m->cfg.channels == 1u) ? m->rec_peak_l : m->rec_peak_r,
                     (m->cfg.channels == 1u) ? m->rec_clip_l : m->rec_clip_r);
    ui_port_render_now();
}

#define REC_ERR_TITLE_PAD (-3)   /* eez layout: pad_top of rec_err_title, usb_title, bt_name_lbl */
#define USB_TITLE_PAD     (-1)
#define BT_NAME_PAD       (-1)

static void bind_rec_err(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    if (!m->sd_ok) {
        bind_status_bar(objects.rec_err_bar, objects.rec_err_bar_ic, objects.rec_err_bar_l, objects.rec_err_bar_sub,
                        objects.rec_err_bar_r, objects.rec_err_bar_hp, objects.rec_err_batt,
                        objects.rec_err_batt_fill, objects.rec_err_batt_nub,
                        m, UI_COL_DRED, UI_COL_TEXT, UI_ICON_STOP, UI_COL_TEXT, ui_tr_lang(lang, UI_STR_NOT_RECORDING), NULL, NULL, 1);
        set_headline(objects.rec_err_title, ui_tr_lang(lang, UI_STR_STORAGE_ERROR), REC_ERR_TITLE_PAD);
        set_changed_text_color(objects.rec_err_title, lv_color_hex(UI_HEX_RED));
        set_changed_text(objects.rec_err_l1, ui_tr_lang(lang, UI_STR_NOTHING_RECORDED));
        set_changed_text(objects.rec_err_l2, ui_tr_lang(lang, UI_STR_SLIDE_REC_OFF_USB));
        set_changed_text(objects.rec_err_l3, ui_tr_lang(lang, UI_STR_USB_CHECK_STORAGE));
    } else {
        bind_status_bar(objects.rec_err_bar, objects.rec_err_bar_ic, objects.rec_err_bar_l, objects.rec_err_bar_sub,
                        objects.rec_err_bar_r, objects.rec_err_bar_hp, objects.rec_err_batt,
                        objects.rec_err_batt_fill, objects.rec_err_batt_nub,
                        m, UI_COL_BAR, UI_COL_TEXT, UI_ICON_STOP, UI_COL_TEXT, ui_tr_lang(lang, UI_STR_STOPPED), NULL, NULL, 1);
        set_headline(objects.rec_err_title,
                     m->rec_stop_reason[0] ? m->rec_stop_reason : ui_tr_lang(lang, UI_STR_STORAGE_FULL), REC_ERR_TITLE_PAD);
        set_changed_text_color(objects.rec_err_title, lv_color_hex(UI_HEX_AMBER));
        if (m->rec_filename[0] != '\0') {
            char l1[56], dur[16], l2[40];
            lv_snprintf(l1, sizeof(l1), ui_tr_lang(lang, UI_STR_SAVED_FILE_FMT), m->rec_filename);
            ui_format_duration(dur, (int)sizeof(dur), m->rec_sec);
            lv_snprintf(l2, sizeof(l2), ui_tr_lang(lang, UI_STR_RECORDED_FMT), dur);
            set_changed_text(objects.rec_err_l1, l1);
            set_changed_text(objects.rec_err_l2, l2);
        } else {
            set_changed_text(objects.rec_err_l1, ui_tr_lang(lang, UI_STR_NOTHING_RECORDED));
            set_changed_text(objects.rec_err_l2, "");
        }
        set_changed_text(objects.rec_err_l3, ui_tr_lang(lang, UI_STR_SLIDE_REC_CONT));
    }
}

static void bind_saved(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    bind_status_bar(objects.saved_bar, objects.saved_bar_ic, objects.saved_bar_l, objects.saved_bar_sub,
                    objects.saved_bar_r, objects.saved_bar_hp, objects.saved_batt,
                    objects.saved_batt_fill, objects.saved_batt_nub,
                    m, UI_COL_GREEN, UI_COL_BLACK, UI_ICON_CHECK, UI_COL_BLACK, ui_tr_lang(lang, UI_STR_SAVED), NULL, NULL, 1);
    char dur[16], dt_s[32], meta[48];
    ui_format_duration(dur, (int)sizeof(dur), m->saved_sec);
    ui_format_date_label_lang(dt_s, (int)sizeof(dt_s), &m->now, &m->saved_dt, lang);
    lv_snprintf(meta, sizeof(meta), "%s \xC2\xB7 %s", dt_s, (m->saved_channels == 1u) ? "1ch" : "2ch");
    set_changed_text(objects.saved_dur, dur);
    set_changed_text(objects.saved_meta, meta);
    set_changed_text(objects.saved_file, m->saved_filename);
    set_changed_text(objects.saved_footer, ui_tr_lang(lang, UI_STR_SAVED_FOOTER));
    set_changed_bar_value(objects.saved_prog, (int32_t)m->saved_frac_pct);
}

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
static int same_stem_ci(const char *a, const char *b)
{
    if (!a || !b || a[0] == '\0' || b[0] == '\0') return 0;
    while (*a != '\0' && *a != '.' && *b != '\0' && *b != '.') {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return (*a == '\0' || *a == '.') && (*b == '\0' || *b == '.');
}
#endif

/* eez layout of a 16 px list row: the name's ui_font_md line box starts 2 rows above the row (capitals on rows
 * 3..12, the same baseline as the ui_font_sm duration and value); a group header is one ui_font_sm line. */
#define ROW_NAME_Y  (-2)
#define ROW_NAME_H  20
#define ROW_HDR_Y   1
#define ROW_HDR_H   16

static const ui_file_entry_t *focused_cover(const ui_model_t *m)
{
    if (!m->cover_page || !m->files_is_grouped ||
        (m->files_lib != OPENFW_LIB_MUSIC && m->files_lib != OPENFW_LIB_BOOKS) ||
        !m->files || m->file_sel < 0 || m->file_sel >= m->file_count) return NULL;
    int rel = m->file_sel - m->files_offset;
    if (rel < 0 || (m->files_cap > 0 && rel >= m->files_cap)) return NULL;
    const ui_file_entry_t *e = &m->files[rel];
    return e->is_dir && (!e->loose_root || m->books_level == BOOKS_AUTHORS) && !e->is_header && e->mark != UI_MARK_SHUFFLE ? e : NULL;
}

static void bind_cover(uint8_t page)
{
    bool ready = page > 0 && page <= CWR_DISPLAY;
    set_hidden(objects.album_note, ready);
    set_hidden(objects.album_cover, !ready);
    if (!ready) return;

    /* A later LVGL refresh can outlive the IPC slot and even the CPU0
     * producer. The display copy belongs exclusively to this screen. */
    static lv_image_dsc_t image = {
        .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                    .w = UI_COVER_SIDE, .h = UI_COVER_SIDE, .stride = UI_COVER_SIDE * 2 },
        .data_size = UI_COVER_BYTES
    };
    const uint8_t *src = cwr_page(page - 1);
    uint8_t *dst = cwr_page(CWR_DISPLAY);
    if (lv_memcmp(dst, src, UI_COVER_BYTES)) {
        lv_memcpy(dst, src, UI_COVER_BYTES);
        lv_obj_invalidate(objects.album_cover);
    }
    if (lv_image_get_src(objects.album_cover) != &image) {
        image.data = dst;
        lv_image_set_src(objects.album_cover, &image);
    }
}

/* The md line box is 20 px high. The letters fit a 17 px baseline pitch,
 * just as in the three-row list. Break at spaces or a whole UTF-8 character. */
static void bind_album_title(const char *title)
{
    lv_obj_t *lines[] = { objects.album_line_0, objects.album_line_1, objects.album_line_2 };
    int width = lv_obj_get_style_width(lines[0], LV_PART_MAIN);
    int count = 0;
    while (*title && count < 3) {
        char line[68];
        int n = 0, space = 0;
        while (title[n]) {
            int next = n + utf8_char_bytes(title + n);
            if (lv_text_get_width(title, (uint32_t)next, &ui_font_md, 0) > width) break;
            if (title[n] == ' ') space = n;
            n = next;
        }
        if (count == 2 || !n) {
            trunc_utf8_px(line, sizeof(line), title, width, &ui_font_md);
            set_changed_text(lines[count++], line);
            break;
        }
        if (title[n] && title[n] != ' ' && space) n = space;
        lv_memcpy(line, title, (size_t)n);
        line[n] = '\0';
        set_changed_text(lines[count++], line);
        title += n;
        while (*title == ' ') title++;
    }
    for (int i = 0; i < 3; i++) {
        set_hidden(lines[i], i >= count);
        if (i < count) set_changed_y(lines[i], 13 + (3 - count) * 8 + i * 17);
    }
}

static void format_folder_footer(char *foot, size_t cap, uint8_t lang, uint8_t lib,
                                 const ui_file_entry_t *sf)
{
    if (sf->mark == UI_MARK_DONE) {
        lv_snprintf(foot, cap, "OK %s \xC2\xB7 %s",
                    ui_tr_lang(lang, UI_STR_OPEN), ui_tr_lang(lang, UI_STR_FINISHED));
        if (lv_text_get_width(foot, (uint32_t)lv_strlen(foot), &ui_font_sm, 0) > 152) {
            lv_snprintf(foot, cap, "OK \xE2\x96\xB6 %s", ui_tr_lang(lang, UI_STR_FINISHED));
        }
    } else if (sf->mark == UI_MARK_PLAY && sf->resume_sec > 0u && sf->duration_sec > 0u) {
        char ch_s[32];
        lv_snprintf(ch_s, sizeof(ch_s), ui_tr_lang(lang, UI_STR_CH_OF_FMT),
                    (unsigned)sf->resume_sec, (unsigned)sf->duration_sec);
        lv_snprintf(foot, cap, "OK %s \xC2\xB7 %s", ui_tr_lang(lang, UI_STR_OPEN), ch_s);
        if (lv_text_get_width(foot, (uint32_t)lv_strlen(foot), &ui_font_sm, 0) > 152) {
            lv_snprintf(foot, cap, "OK \xE2\x96\xB6 %u/%u",
                        (unsigned)sf->resume_sec, (unsigned)sf->duration_sec);
        }
    } else if (sf->duration_sec > 0u) {
        char cnt_s[32];
        format_count(cnt_s, sizeof(cnt_s), lang, lib == OPENFW_LIB_BOOKS ? UI_NOUN_CHAPTER : UI_NOUN_TRACK,
                     sf->duration_sec);
        lv_snprintf(foot, cap, "OK %s \xC2\xB7 %s", ui_tr_lang(lang, UI_STR_OPEN), cnt_s);
        if (lv_text_get_width(foot, (uint32_t)lv_strlen(foot), &ui_font_sm, 0) > 152) {
            lv_snprintf(foot, cap, "OK \xE2\x96\xB6 %u", (unsigned)sf->duration_sec);
        }
    } else {
        lv_snprintf(foot, cap, "OK %s", ui_tr_lang(lang, UI_STR_OPEN));
    }
}

static void format_author_footer(char *foot, size_t cap, uint8_t lang, uint32_t books)
{
    char count[32];
    format_count(count, sizeof(count), lang, UI_NOUN_BOOK, books);
    lv_snprintf(foot, cap, "OK %s · %s", ui_tr_lang(lang, UI_STR_OPEN), count);
    if (text_w(foot, &ui_font_sm) > 152) lv_snprintf(foot, cap, "OK · %s", count);
}

static void bind_album(const ui_model_t *m)
{
    const ui_file_entry_t *e = focused_cover(m);
    uint8_t lang = m->cfg.lang;
    char pos[16], title[64], count[32], foot[80];
    lv_snprintf(pos, sizeof(pos), "%u/%u", (unsigned)m->file_sel_ord, (unsigned)m->file_sel_total);
    int hide_clock = !m->hp_plugged &&
                     text_w(m->files_title, &ui_font_sm) + text_w(pos, &ui_font_sm) + 22 > status_max_x(m, 0, 0);
    library_style_t style = library_style(m->files_lib);
    bind_status_bar(objects.album_bar, objects.album_bar_ic, objects.album_bar_l, objects.album_bar_sub,
                    objects.album_bar_r, objects.album_bar_hp, objects.album_batt,
                    objects.album_batt_fill, objects.album_batt_nub, m, style.bg, UI_COL_TEXT,
                    e->mark == UI_MARK_PLAY ? UI_ICON_PLAY : style.icon, style.ink,
                    m->files_title, pos, NULL, hide_clock);
    set_changed_text(objects.album_note, ui_icon_glyph(style.icon));
    set_changed_text_color(objects.album_note, ui_color_from_rgb565(style.ink));
    set_changed_bg_color(objects.album_note, ui_color_from_rgb565(style.bg));
    bind_cover(m->cover_page);
    bool book = m->files_lib == OPENFW_LIB_BOOKS;
    const char *name = m->books_level == BOOKS_AUTHORS && e->loose_root ? ui_tr_lang(lang, UI_STR_OTHER_GROUP) :
                       book ? e->filename : openfw_album_title(e->filename);
    clean_copy_name(title, sizeof(title), name, (int)lv_strlen(name));
    bind_album_title(title[0] ? title : name);

    if (book) {
        if (m->books_level == BOOKS_AUTHORS) format_author_footer(foot, sizeof(foot), lang, e->duration_sec);
        else format_folder_footer(foot, sizeof(foot), lang, m->files_lib, e);
        set_changed_text(objects.album_footer, foot);
        return;
    }
    char year[10] = "";
    if (name != e->filename) lv_snprintf(year, sizeof(year), "%.4s · ", e->filename);
    const char *open = ui_tr_lang(lang, UI_STR_OPEN);
    if (e->duration_sec) {
        format_count(count, sizeof(count), lang, UI_NOUN_TRACK, e->duration_sec);
        lv_snprintf(foot, sizeof(foot), "%s%s · OK %s", year, count, open);
        if (text_w(foot, &ui_font_sm) > 154)
            lv_snprintf(foot, sizeof(foot), "%s%s · OK", year, count);
        if (text_w(foot, &ui_font_sm) > 154)
            lv_snprintf(foot, sizeof(foot), "%s%u · OK", year, (unsigned)e->duration_sec);
    } else {
        lv_snprintf(foot, sizeof(foot), "%sOK %s", year, open);
    }
    set_changed_text(objects.album_footer, foot);
}

/* Prefer the song over a repeated artist credit. For multiple takes keep
 * the last word of the version visible even when the middle has to go. */
static void fit_music_title(char *title, int cap, const ui_file_entry_t *f, int width, const lv_font_t *font)
{
    if ((!f->shared_credit && !f->has_versions) || text_w(title, font) <= width) return;
    for (int i = 1; title[i]; i++) {
        if (title[i] != ' ') continue;
        if (f->shared_credit && title[i + 1] == '-' && title[i + 2] == ' ' && title[i + 3]) {
            lv_memmove(title, title + i + 3, lv_strlen(title + i + 3) + 1);
            return;
        }
        if (!f->has_versions || title[i + 1] != '(') continue;
        int end = (int)lv_strlen(title);
        if (title[end - 1] != ')') return;
        int last = end - 1;
        while (last > i + 2 && title[last - 1] != ' ') last--;
        int len = end - 1 - last;
        if (!len || len + 5 >= cap) return;
        char tail[64];
        lv_snprintf(tail, sizeof(tail), "%.*s", len, title + last);
        int avail = width - text_w(tail, font) - text_w(" ", font);
        if (avail < 48) return;
        title[i] = '\0';
        char head[64];
        trunc_utf8_px(head, cap - len - 1, title, avail, font);
        const char *sep = text_w(head, font) + text_w("· ", font) <= avail &&
                          (int)lv_strlen(head) + 5 + len <= cap ? " · " : " ";
        lv_snprintf(title, cap, "%s%s%s", head, sep, tail);
        return;
    }
}

static void bind_files(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    int sel_disp = m->file_sel;
    if (sel_disp < 0) sel_disp = 0;
    if (m->file_count > 0 && sel_disp >= m->file_count) sel_disp = m->file_count - 1;

    bool is_grouped_root = (m->files_is_grouped != 0u);
    bool is_library      = (is_grouped_root || m->files_title[0] != '\0');
    library_style_t style = library_style(m->files_lib);

    int sel_n = sel_disp + 1;
    int total = m->file_count;
    if (is_grouped_root && m->file_sel_total > 0u) {
        total = (int)m->file_sel_total;
        sel_n = (m->file_sel_ord > 0u) ? (int)m->file_sel_ord : 1;
    } else if (is_grouped_root && m->files && m->files_offset == 0 &&
               (m->files_cap <= 0 || m->files_cap >= m->file_count)) {
        int n_sel = 0;
        int cur_n = 0;
        for (int i = 0; i < m->file_count; i++) {
            if (!m->files[i].is_header) {
                n_sel++;
                if (i <= sel_disp) cur_n = n_sel;
            }
        }
        if (n_sel > 0) {
            total = n_sel;
            sel_n = (cur_n > 0) ? cur_n : 1;
        }
    }

    const char *bar_title = m->files_title[0]
                          ? (str_eq_ci_local(m->files_title, "Loose tracks")
                                 ? ui_tr_lang(lang, UI_STR_LOOSE_TRACKS)
                                 : m->files_title)
                          : ui_tr_lang(lang, UI_STR_FILES);
    char sub[24];
    lv_snprintf(sub, sizeof(sub), (total >= 100) ? "%d/%d" : "%d / %d", sel_n, total);
    int music = m->files_lib == OPENFW_LIB_MUSIC;
    int hide_clock = music && !m->hp_plugged &&
                     text_w(bar_title, &ui_font_sm) + text_w(sub, &ui_font_sm) + 22 > status_max_x(m, 0, 0);
    bind_status_bar(objects.files_bar, objects.files_bar_ic, objects.files_bar_l, objects.files_bar_sub,
                    objects.files_bar_r, objects.files_bar_hp, objects.files_batt,
                    objects.files_batt_fill, objects.files_batt_nub,
                    m, style.bg, UI_COL_TEXT, style.icon, style.ink, bar_title, sub, NULL, hide_clock);

    if (!is_library) {
        set_changed_text(objects.files_footer, ui_tr_lang(lang, UI_STR_FILES_FOOTER));
    } else {
        char foot[80] = "";
        int sel_rel = m->file_sel - m->files_offset;
        if (!m->files || m->file_sel < 0 || m->file_sel >= m->file_count || sel_rel < 0 ||
            (m->files_cap > 0 && sel_rel >= m->files_cap)) {
            lv_snprintf(foot, sizeof(foot), "OK %s", ui_tr_lang(lang, UI_STR_OPEN));
        } else {
            const ui_file_entry_t *sf = &m->files[sel_rel];
            if (sf->is_header) {
                foot[0] = '\0';
            } else if (sf->mark == UI_MARK_SHUFFLE) {
                if (sf->duration_sec > 0u) {
                    char trk_s[32];
                    format_count(trk_s, sizeof(trk_s), lang, UI_NOUN_TRACK, sf->duration_sec);
                    lv_snprintf(foot, sizeof(foot), "OK %s \xC2\xB7 %s", ui_tr_lang(lang, UI_STR_PLAY), trk_s);
                    if (lv_text_get_width(foot, (uint32_t)lv_strlen(foot), &ui_font_sm, 0) > 152) {
                        lv_snprintf(foot, sizeof(foot), "OK \xE2\x96\xB6 %s", trk_s);
                    }
                } else {
                    lv_snprintf(foot, sizeof(foot), "OK %s", ui_tr_lang(lang, UI_STR_SHUFFLE_ALL));
                }
            } else if (m->books_level == BOOKS_AUTHORS) {
                format_author_footer(foot, sizeof(foot), lang, sf->duration_sec);
            } else if (sf->is_dir) {
                format_folder_footer(foot, sizeof(foot), lang, m->files_lib, sf);
            } else {
                char pos_s[16], dur_s[16];
                if (sf->resume_sec > 0u) {
                    ui_format_duration(pos_s, (int)sizeof(pos_s), sf->resume_sec);
                    if (sf->duration_sec > 0u) {
                        ui_format_duration(dur_s, (int)sizeof(dur_s), sf->duration_sec);
                        lv_snprintf(foot, sizeof(foot), "OK %s %s / %s",
                                    ui_tr_lang(lang, UI_STR_RESUME), pos_s, dur_s);
                        if (lv_text_get_width(foot, (uint32_t)lv_strlen(foot), &ui_font_sm, 0) > 152) {
                            lv_snprintf(foot, sizeof(foot), "OK \xE2\x96\xB6 %s / %s", pos_s, dur_s);
                        }
                    } else {
                        lv_snprintf(foot, sizeof(foot), "OK %s %s", ui_tr_lang(lang, UI_STR_RESUME), pos_s);
                        if (lv_text_get_width(foot, (uint32_t)lv_strlen(foot), &ui_font_sm, 0) > 152) {
                            lv_snprintf(foot, sizeof(foot), "OK \xE2\x96\xB6 %s", pos_s);
                        }
                    }
                } else if (sf->duration_sec > 0u) {
                    ui_format_duration(dur_s, (int)sizeof(dur_s), sf->duration_sec);
                    lv_snprintf(foot, sizeof(foot), "OK %s \xC2\xB7 %s", ui_tr_lang(lang, UI_STR_PLAY), dur_s);
                    if (lv_text_get_width(foot, (uint32_t)lv_strlen(foot), &ui_font_sm, 0) > 152) {
                        lv_snprintf(foot, sizeof(foot), "OK \xE2\x96\xB6 %s", dur_s);
                    }
                } else {
                    lv_snprintf(foot, sizeof(foot), "OK %s", ui_tr_lang(lang, UI_STR_PLAY));
                }
            }
        }
        set_changed_text(objects.files_footer, foot);
    }

    lv_obj_t *rows[3]   = { objects.files_row_0, objects.files_row_1, objects.files_row_2 };
    lv_obj_t *dots[3]   = { objects.files_dot_0, objects.files_dot_1, objects.files_dot_2 };
    lv_obj_t *marks[3]  = { objects.files_mark_0, objects.files_mark_1, objects.files_mark_2 };
    lv_obj_t *rules[3]  = { objects.files_hdr_rule_0, objects.files_hdr_rule_1, objects.files_hdr_rule_2 };
    lv_obj_t *names[3]  = { objects.files_name_0, objects.files_name_1, objects.files_name_2 };
    lv_obj_t *badges[3] = { objects.files_badge_0, objects.files_badge_1, objects.files_badge_2 };
    lv_obj_t *durs[3]   = { objects.files_dur_0, objects.files_dur_1, objects.files_dur_2 };

    int focused = -1;
    for (int r = 0; r < 3; r++) {
        int idx = m->file_scroll + r;
        int rel = idx - m->files_offset;
        if (!m->files || idx < 0 || idx >= m->file_count || rel < 0 ||
            (m->files_cap > 0 && rel >= m->files_cap)) {
            set_hidden(rows[r], true);
            continue;
        }
        set_hidden(rows[r], false);
        const ui_file_entry_t *f = &m->files[rel];

        if (f->is_header) {
            char raw_hdr[64], up_hdr[80], hdr_lbl[80];
            format_file_title(raw_hdr, (int)sizeof(raw_hdr), lang, &m->now, f);
            utf8_to_upper(up_hdr, (int)sizeof(up_hdr), raw_hdr);
            trunc_utf8_px(hdr_lbl, (int)sizeof(hdr_lbl), up_hdr, 132, &ui_font_sm);

            set_changed_bg_opa(rows[r], LV_OPA_TRANSP);
            set_hidden(dots[r], true);
            set_hidden(marks[r], true);
            set_hidden(badges[r], true);
            set_hidden(durs[r], true);

            set_changed_text_font(names[r], &ui_font_sm);
            set_changed_x(names[r], 3);
            set_changed_y(names[r], ROW_HDR_Y);
            set_changed_width(names[r], 134);
            set_changed_height(names[r], ROW_HDR_H);
            set_changed_text(names[r], hdr_lbl);
            set_changed_text_color(names[r], ui_color_from_rgb565(style.ink));

            int32_t hw = lv_text_get_width(hdr_lbl, (uint32_t)lv_strlen(hdr_lbl), &ui_font_sm, 0);
            int32_t rx = 3 + hw + 5;
            int32_t rw = 149 - rx;
            if (rw >= 6) {
                set_hidden(rules[r], false);
                set_changed_x(rules[r], rx);
                set_changed_y(rules[r], 8);
                set_changed_width(rules[r], rw);
                set_changed_height(rules[r], 1);
                set_changed_bg_color(rules[r], lv_color_hex(UI_HEX_OFF));
            } else {
                set_hidden(rules[r], true);
            }
            continue;
        }

        int sel = (idx == m->file_sel);
        if (sel) focused = r;
        set_changed_bg_opa(rows[r], sel ? LV_OPA_COVER : LV_OPA_TRANSP);
        set_hidden(rules[r], true);
        set_changed_text_font(names[r], &ui_font_md);
        set_changed_y(names[r], ROW_NAME_Y);
        set_changed_height(names[r], ROW_NAME_H);

        char dt_lbl[64];
        format_file_title(dt_lbl, (int)sizeof(dt_lbl), lang, &m->now, f);

        if (is_library) {
            set_hidden(dots[r], true);
            set_hidden(badges[r], true);
            set_hidden(durs[r], true);

            set_hidden(marks[r], f->mark == UI_MARK_NONE);
            if (f->mark != UI_MARK_NONE) {
                ui_icon_t mark = f->mark == UI_MARK_PLAY ? UI_ICON_PLAY :
                                 f->mark == UI_MARK_DONE ? UI_ICON_CHECK : UI_ICON_SHUFFLE;
                set_changed_text(marks[r], ui_icon_glyph(mark));
                set_changed_text_color(marks[r], sel ? lv_color_hex(UI_HEX_BLACK) : ui_color_from_rgb565(style.ink));
            }

            if (m->books_level == BOOKS_AUTHORS) {
                char count[12];
                lv_snprintf(count, sizeof(count), "%u", (unsigned)f->duration_sec);
                int width = text_w(count, &ui_font_sm) + 2;
                set_hidden(durs[r], false);
                set_changed_x(durs[r], 149 - width);
                set_changed_width(durs[r], width);
                set_changed_text(durs[r], count);
                set_changed_text_color(durs[r], sel ? lv_color_hex(UI_HEX_BLACK) : ui_color_from_rgb565(style.ink));
                set_changed_x(names[r], 5);
                set_changed_width(names[r], 140 - width);
                set_changed_text(names[r], f->loose_root ? ui_tr_lang(lang, UI_STR_OTHER_GROUP) : dt_lbl);
                set_changed_text_color(names[r], lv_color_hex(sel ? UI_HEX_BLACK : UI_HEX_TEXT));
                continue;
            }
            bool wide = music && f->mark == UI_MARK_NONE;
            set_changed_x(names[r], wide ? 5 : 12);
            set_changed_width(names[r], wide ? 143 : 134);
            if (music) fit_music_title(dt_lbl, sizeof(dt_lbl), f, wide ? 143 : 134, &ui_font_md);
            set_changed_text(names[r], dt_lbl);
            set_changed_text_color(names[r], lv_color_hex(sel ? UI_HEX_BLACK :
                                   (music || f->mark == UI_MARK_DONE) ? UI_HEX_DIM : UI_HEX_TEXT));
            continue;
        }

        set_hidden(marks[r], true);
        set_hidden(dots[r], false);
        set_hidden(durs[r], false);
        set_changed_x(names[r], 12);
        set_changed_text_color(names[r], lv_color_hex(sel ? UI_HEX_BLACK : UI_HEX_TEXT));

        /* Folders already have a direction arrow. The dot means unplayed audio. */
        set_changed_bg_opa(dots[r], !f->is_dir && f->unplayed ? LV_OPA_COVER : LV_OPA_TRANSP);
        set_changed_bg_color(dots[r], lv_color_hex(sel ? UI_HEX_BLACK : UI_HEX_FILES));

        char dur[16];
        if (f->is_dir) {
            if (f->duration_sec > 0u) {
                lv_snprintf(dur, sizeof(dur), "%u \xE2\x96\xB6", (unsigned)f->duration_sec);
            } else {
                lv_snprintf(dur, sizeof(dur), "DIR \xE2\x96\xB6");
            }
        } else {
            ui_format_duration(dur, (int)sizeof(dur), f->duration_sec);
        }

        bool show_badge = false;
        if (!f->is_dir && f->has_transcript) {
            show_badge = true;
            set_hidden(badges[r], false);
            set_changed_text(badges[r], "T");
            set_changed_bg_color(badges[r], lv_color_hex(UI_HEX_FILES_BG));
            set_changed_text_color(badges[r], lv_color_hex(UI_HEX_TEXT));
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        } else if (!f->is_dir && f->in_record_dir && is_generic_recording_name(f->filename)) {
            if (m->bt_bg_state == UI_BT_BG_XFER && same_stem_ci(f->filename, m->bt_xfer_name)) {
                show_badge = true;
                set_hidden(badges[r], false);
                set_changed_text(badges[r], m->bt_xfer_up ? "\xE2\x96\xB2" : "\xE2\x96\xBC");
                set_changed_bg_color(badges[r], lv_color_hex(UI_HEX_BT_BG));
                set_changed_text_color(badges[r], lv_color_hex(UI_HEX_TEXT));
            } else if (m->bt_auto_sync && (m->bt_bg_state != UI_BT_BG_OFF || m->bt_unsynced_count > 0u)) {
                int live = m->bt_bg_state != UI_BT_BG_OFF;
                show_badge = true;
                set_hidden(badges[r], false);
                set_changed_text(badges[r], "\xE2\x80\xA6");
                set_changed_bg_color(badges[r], lv_color_hex(UI_HEX_PILL));
                set_changed_text_color(badges[r], lv_color_hex(live ? UI_HEX_TEXT : UI_HEX_AMBER));
            } else {
                set_hidden(badges[r], true);
            }
#endif
        } else {
            set_hidden(badges[r], true);
        }

        /* duration right-aligned (wider for h:mm:ss), the badge left of it, the name takes the rest */
        int32_t dur_tw  = lv_text_get_width(dur, (uint32_t)lv_strlen(dur), &ui_font_sm, 0);
        int32_t dur_w   = 29;
        if (dur_tw > 29) {
            dur_w = dur_tw + 2;
            if (dur_w > 48) dur_w = 48;
        }
        int32_t dur_x   = 147 - dur_w;
        int32_t badge_x = dur_x - 12;
        int32_t name_w  = (show_badge ? badge_x : dur_x) - 14;
        if (name_w < 48) name_w = 48;
        set_changed_width(names[r], name_w);
        set_changed_x(badges[r], badge_x);
        set_changed_x(durs[r], dur_x);
        set_changed_width(durs[r], dur_w);
        set_changed_text(names[r], dt_lbl);
        set_changed_text(durs[r], dur);
        set_changed_text_color(durs[r], lv_color_hex(sel ? UI_HEX_BLACK : UI_HEX_DIM));
    }
    bind_row_focus(objects.files_focus_mark, focused);
    bind_scrollbar(objects.files_scroll_thumb, m->file_count, m->file_scroll, 3, 50);
}

static lv_color_t tr_speaker_lv_color(uint8_t idx, uint16_t rgb565)
{
    static const uint32_t fallback[] = {
        UI_HEX_SPEAKER_1, UI_HEX_SPEAKER_2, UI_HEX_SPEAKER_3,
        UI_HEX_SPEAKER_4, UI_HEX_SPEAKER_5, UI_HEX_SPEAKER_6
    };
    if (rgb565 != 0u && rgb565 != 0xFFFFu) {
        return ui_color_from_rgb565(rgb565);
    }
    return lv_color_hex(fallback[idx % (sizeof(fallback) / sizeof(fallback[0]))]);
}

/* The volume overlay: the output (BT, wired headphones, speaker) and the volume as 0%..100% in steps of 10. */
static void format_model_vol(char *dst, size_t cap, const ui_model_t *m)
{
    const char *tag = m->play_bt_audio ? "BT"
                    : (m->hp_plugged ? ui_icon_glyph(UI_ICON_HP) : ui_icon_glyph(UI_ICON_SPK));
    uint8_t     vol = m->play_bt_audio ? m->play_bt_vol : (m->hp_plugged ? m->cfg.hp_vol : m->cfg.spk_vol);
    lv_snprintf(dst, cap, "%s %u%%", tag, ui_vol_pct(vol));
}

static void player_format_tag(const ui_model_t *m, char *tag, size_t cap)
{
    if (!tag || cap == 0u) return;
    if (m->play_is_shuffle) {
        lv_snprintf(tag, cap, "%s", ui_icon_glyph(UI_ICON_SHUFFLE));
    } else if (m->play_ctx_tag[0] != '\0') {
        if (lv_strcmp(m->play_ctx_tag, "\xF0\x9F\x94\x80") == 0) {
            lv_snprintf(tag, cap, "%s", ui_icon_glyph(UI_ICON_SHUFFLE));
        } else {
            lv_snprintf(tag, cap, "%s", m->play_ctx_tag);
        }
    } else if (m->play_item_idx > 0u && m->play_item_total > 0u) {
        lv_snprintf(tag, cap, "%u/%u", (unsigned)m->play_item_idx, (unsigned)m->play_item_total);
    } else {
        tag[0] = '\0';
    }
}

/* "2×", "−4×" (U+2212 minus) */
static void format_speed(char *dst, size_t cap, int speed)
{
    lv_snprintf(dst, cap, "%s%d\xC3\x97", speed < 0 ? "\xE2\x88\x92" : "", speed < 0 ? -speed : speed);
}

/* Seconds shown by the time readout. While the model holds the text (play_text_hold: the dial at UI_SPEED_CALM and
 * faster) it keeps the value of the last turn; the progress bars always follow the live position. A turn is a frame
 * with hold 0 or with a play_text_seq this code has not seen: the hand-off to CPU1 keeps only the newest snapshot,
 * so the turn's own frame can be overwritten by a held one before CPU1 reads it. */
static uint32_t s_play_text_sec;
static uint8_t  s_play_text_seq;

static uint32_t player_text_pos(const ui_model_t *m, uint32_t pos, uint32_t dur, bool entering)
{
    if (entering || !m->play_text_hold || m->play_text_seq != s_play_text_seq) {
        s_play_text_sec = pos;
        s_play_text_seq = m->play_text_seq;
    }
    return (s_play_text_sec <= dur) ? s_play_text_sec : dur;
}

/* Each label draws five 30x16 tiles through LVGL's normal A8 glyph buffer.
 * This keeps clipping, overlays and animations in LVGL, with no full A8 line
 * allocation. Only the active row needs a second (upcoming ink) pass. */
static const uint8_t *s_cwr_display;
static int s_cwr_active = -1;
static uint8_t s_cwr_spoken[150];

OPENFW_UI_FASTFUNC static bool tile_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *d,
                                        uint32_t letter, uint32_t next)
{
    (void)font;
    (void)next;
    if (letter < 'A' || letter >= 'A' + 35) return false;
    d->adv_w = d->box_w = 30;
    d->box_h = 16;
    d->ofs_x = 0;
    d->ofs_y = -3; /* viewport clips first three pixels of each 20px label at rest */
    d->format = LV_FONT_GLYPH_FORMAT_A8;
    d->gid.index = letter - 'A';
    return true;
}

OPENFW_UI_FASTFUNC static const void *tile_bitmap(lv_font_glyph_dsc_t *d, lv_draw_buf_t *buf)
{
    unsigned tile = d->gid.index;
    unsigned row = tile / 5;
    int upcoming = row == CWX_TR_VIEW_LINES;
    if (upcoming) {
        if (s_cwr_active < 0) return NULL;
        row = (unsigned)s_cwr_active;
    }
    const uint8_t *src = s_cwr_display + row * CWR_ROW_BYTES;
    unsigned left = tile % 5 * 30;
    for (unsigned y = 0; y < 16; y++) {
        uint8_t *dst = buf->data + y * buf->header.stride;
        for (unsigned x = 0; x < 30; x++) {
            unsigned i = y * 150 + left + x;
            unsigned a = (src[i / 4] >> (6 - 2 * (i % 4))) & 3;
            if ((int)row == s_cwr_active && s_cwr_spoken[left + x] == upcoming) a = 0;
            dst[x] = (uint8_t)(a * 85);
        }
    }
    return buf;
}

static const lv_font_t tile_font = {
    .get_glyph_dsc = tile_dsc, .get_glyph_bitmap = tile_bitmap, .line_height = 16
};

static void bind_masks(const ui_model_t *m, lv_obj_t **lines)
{
    char label[6] = {0};
    const uint8_t *page = cwr_page(m->tr_page - 1);
    uint8_t *display = cwr_page(CWR_DISPLAY);
    s_cwr_display = display;
    int slot = m->tr_active_slot;
    const cwx_tr_slot_t *active = &m->tr_lines[slot];
    int row = active->line_id % (int)CWX_TR_VIEW_LINES;
    int changed = row != s_cwr_active;
    s_cwr_active = row;
    for (unsigned x = 0; x < 150; x++) {
        uint8_t spoken = 0;
        for (unsigned i = 0; i < m->tr_spoken_len; i++) {
            const uint8_t *span = active->geometry.spans[i];
            if (x >= span[0] && x < span[1]) spoken = 1;
        }
        changed |= s_cwr_spoken[x] != spoken;
        s_cwr_spoken[x] = spoken;
    }
    for (int i = 0; i < (int)CWX_TR_VIEW_LINES; i++) {
        if (m->tr_lines[i].line_id < 0) continue;
        unsigned r = (unsigned)m->tr_lines[i].line_id % CWX_TR_VIEW_LINES;
        unsigned off = r * CWR_ROW_BYTES;
        if (lv_memcmp(display + off, page + off, CWR_ROW_BYTES)) {
            lv_memcpy(display + off, page + off, CWR_ROW_BYTES);
            lv_obj_invalidate(lines[i]);
            if (i == slot) changed = 1;
        }
        for (unsigned j = 0; j < 5; j++) label[j] = (char)('A' + r * 5 + j);
        set_changed_text(lines[i], label);
        if (i == slot && changed) lv_obj_invalidate(lines[i]);
    }
    lv_obj_t *next = objects.ptr_curr_upcoming;
    for (unsigned j = 0; j < 5; j++) label[j] = (char)('A' + CWX_TR_VIEW_LINES * 5 + j);
    set_changed_text(next, label);
    set_changed_x(next, 6);
    set_changed_y(next, slot * TR_ROW_H);
    set_changed_width(next, 152);
    set_hidden(next, false);
    if (changed) lv_obj_invalidate(next);
}

static void bind_player_tr(const ui_model_t *m, bool entering, uint32_t text_pos)
{
    uint32_t dur = m->play_file.duration_sec ? m->play_file.duration_sec : 1u;
    uint32_t pos = (m->play_pos_sec <= dur) ? m->play_pos_sec : dur;

    /* 1. Compact Top Status Bar: icon + elapsed time + title/speaker/vol/scrub + battery */
    ui_icon_t ic;
    uint32_t  ic_hex;
    if (m->play_scrub_speed != 0) {
        ic     = (m->play_scrub_speed > 0) ? UI_ICON_RIGHT : UI_ICON_LEFT;
        ic_hex = UI_HEX_AMBER;
    } else if (m->play_state == 0u) {
        ic     = UI_ICON_PLAY;
        ic_hex = UI_HEX_TEXT;
    } else if (m->play_state == 1u) {
        ic     = UI_ICON_PAUSE;
        ic_hex = UI_HEX_AMBER;
    } else {
        ic     = UI_ICON_STOP;
        ic_hex = UI_HEX_DIM;
    }
    const char *ic_txt = ui_icon_glyph(ic);
    int32_t ic_w = lv_text_get_width(ic_txt, (uint32_t)lv_strlen(ic_txt), &ui_font_sm, 0);
    set_changed_width(objects.ptr_bar_ic, ic_w + 2);
    set_changed_text(objects.ptr_bar_ic, ic_txt);
    set_changed_text_color(objects.ptr_bar_ic, lv_color_hex(ic_hex));

    char pos_s[12];
    ui_format_duration(pos_s, (int)sizeof(pos_s), text_pos);
    int32_t pos_x = 2 + ic_w + 2;
    int32_t pos_w = lv_text_get_width(pos_s, (uint32_t)lv_strlen(pos_s), &ui_font_sm, 0);
    set_changed_x(objects.ptr_bar_l, pos_x);
    set_changed_width(objects.ptr_bar_l, pos_w + 2);
    set_changed_text(objects.ptr_bar_l, pos_s);
    set_changed_text_color(objects.ptr_bar_l,
                           lv_color_hex((m->play_state == 2u) ? UI_HEX_MUTE : UI_HEX_TEXT));

    int32_t dot_x = pos_x + pos_w + 3;
    if (m->play_vol_hi) {
        char vbuf[16];
        format_model_vol(vbuf, sizeof(vbuf), m);
        int32_t vw = text_w(vbuf, &ui_font_sm) + 10;
        set_hidden(objects.ptr_spk_dot, true);
        set_hidden(objects.ptr_bar_sub, true);
        set_hidden(objects.ptr_vol_pill, false);
        set_changed_x(objects.ptr_vol_pill, 138 - vw);
        set_changed_width(objects.ptr_vol_pill, vw);
        set_changed_width(objects.ptr_vol_lbl, vw);
        set_changed_text(objects.ptr_vol_lbl, vbuf);
    } else if (m->play_scrub_speed != 0) {
        char sbuf[24], spd[12];
        format_speed(spd, sizeof(spd), m->play_scrub_speed < 0 ? -m->play_scrub_speed : m->play_scrub_speed);
        lv_snprintf(sbuf, sizeof(sbuf), "%s %s",
                    (m->play_scrub_speed > 0) ? "\xE2\x96\xB6\xE2\x96\xB6" : "\xE2\x97\x80\xE2\x97\x80", spd);
        int32_t sub_w = 139 - dot_x;
        if (sub_w < 16) sub_w = 16;
        set_hidden(objects.ptr_vol_pill, true);
        set_hidden(objects.ptr_spk_dot, true);
        set_hidden(objects.ptr_bar_sub, false);
        set_changed_x(objects.ptr_bar_sub, dot_x);
        set_changed_width(objects.ptr_bar_sub, sub_w);
        set_changed_text(objects.ptr_bar_sub, sbuf);
        set_changed_text_color(objects.ptr_bar_sub, lv_color_hex(UI_HEX_AMBER));
    } else if (m->play_jump != 0) {
        /* a jump: "◀◀ 10s" / "▶▶ 10s" for a second, where the dial shows its speed */
        char jbuf[24];
        lv_snprintf(jbuf, sizeof(jbuf), "%s %ds",
                    (m->play_jump > 0) ? "\xE2\x96\xB6\xE2\x96\xB6" : "\xE2\x97\x80\xE2\x97\x80", UI_JUMP_SEC);
        int32_t sub_w = 139 - dot_x;
        if (sub_w < 16) sub_w = 16;
        set_hidden(objects.ptr_vol_pill, true);
        set_hidden(objects.ptr_spk_dot, true);
        set_hidden(objects.ptr_bar_sub, false);
        set_changed_x(objects.ptr_bar_sub, dot_x);
        set_changed_width(objects.ptr_bar_sub, sub_w);
        set_changed_text(objects.ptr_bar_sub, jbuf);
        set_changed_text_color(objects.ptr_bar_sub, lv_color_hex(UI_HEX_TEXT));
    } else {
        char tag[16];
        player_format_tag(m, tag, sizeof(tag));
        bool lyrics = m->play_lib == OPENFW_LIB_MUSIC && m->play_has_transcript == 1 && m->play_file.filename[0];
        bool speaker = !lyrics && m->tr_speaker_name[0];
        int32_t sub_x = dot_x + (speaker ? 7 : 0);
        int32_t sub_w = 139 - sub_x;
        if (sub_w < 16) sub_w = 16;
        set_hidden(objects.ptr_vol_pill, true);
        set_hidden(objects.ptr_spk_dot, !speaker);
        set_hidden(objects.ptr_bar_sub, false);
        set_changed_x(objects.ptr_bar_sub, sub_x);
        set_changed_width(objects.ptr_bar_sub, sub_w);

        if (lyrics) {
            /* Music sidecars use "Lyrics" as the speaker. Give the song title
             * the full space and append the track or shuffle tag when it fits. */
            char title[sizeof(m->play_file.filename)], tagged[sizeof(title) + sizeof(tag) + 4];
            format_file_title(title, sizeof(title), m->cfg.lang, &m->now, &m->play_file);
            fit_music_title(title, sizeof(title), &m->play_file, sub_w, &ui_font_sm);
            if (tag[0]) join_or_short(tagged, sizeof(tagged), title, tag, title, sub_w);
            set_changed_text(objects.ptr_bar_sub, tag[0] ? tagged : title);
            set_changed_text_color(objects.ptr_bar_sub, lv_color_hex(UI_HEX_TEXT));
        } else if (speaker) {
            char tag_s[20], spk_t[24], sub_buf[40];
            if (tag[0] != '\0') {
                lv_snprintf(tag_s, sizeof(tag_s), " \xC2\xB7 %s", tag);
                int32_t tag_w = lv_text_get_width(tag_s, (uint32_t)lv_strlen(tag_s), &ui_font_sm, 0);
                int32_t spk_max = sub_w - tag_w;
                if (spk_max >= 16) {
                    trunc_utf8_px(spk_t, (int)sizeof(spk_t), m->tr_speaker_name, spk_max, &ui_font_sm);
                    lv_snprintf(sub_buf, sizeof(sub_buf), "%s%s", spk_t, tag_s);
                } else {
                    lv_snprintf(sub_buf, sizeof(sub_buf), "%s", tag);
                }
            } else {
                trunc_utf8_px(sub_buf, (int)sizeof(sub_buf), m->tr_speaker_name, sub_w, &ui_font_sm);
            }
            lv_color_t spk_col = tr_speaker_lv_color(m->tr_speaker, m->tr_speaker_color);
            set_changed_x(objects.ptr_spk_dot, dot_x);
            set_changed_bg_color(objects.ptr_spk_dot, spk_col);
            set_changed_text(objects.ptr_bar_sub, sub_buf);
            set_changed_text_color(objects.ptr_bar_sub, spk_col);
        } else {
            char tmp[12], dur_s[36];
            ui_format_duration(tmp, (int)sizeof(tmp), dur);
            if (tag[0] != '\0') {
                lv_snprintf(dur_s, sizeof(dur_s), "/ %s \xC2\xB7 %s", tmp, tag);
                if (lv_text_get_width(dur_s, (uint32_t)lv_strlen(dur_s), &ui_font_sm, 0) > sub_w) {
                    lv_snprintf(dur_s, sizeof(dur_s), "/%s \xC2\xB7 %s", tmp, tag);
                    if (lv_text_get_width(dur_s, (uint32_t)lv_strlen(dur_s), &ui_font_sm, 0) > sub_w) {
                        lv_snprintf(dur_s, sizeof(dur_s), "/%s\xC2\xB7%s", tmp, tag);
                        if (lv_text_get_width(dur_s, (uint32_t)lv_strlen(dur_s), &ui_font_sm, 0) > sub_w) {
                            lv_snprintf(dur_s, sizeof(dur_s), "\xC2\xB7 %s", tag);
                        }
                    }
                }
                set_changed_text_color(objects.ptr_bar_sub, lv_color_hex(UI_HEX_TEXT));
            } else {
                lv_snprintf(dur_s, sizeof(dur_s), "/ %s", tmp);
                if (lv_text_get_width(dur_s, (uint32_t)lv_strlen(dur_s), &ui_font_sm, 0) > sub_w) {
                    lv_snprintf(dur_s, sizeof(dur_s), "/%s", tmp);
                }
                set_changed_text_color(objects.ptr_bar_sub, lv_color_hex(UI_HEX_DIM));
            }
            set_changed_text(objects.ptr_bar_sub, dur_s);
        }
    }

    uint8_t pct = (m->batt_pct > 100u) ? 100u : m->batt_pct;
    int32_t fw  = (int32_t)((10u * pct + 50u) / 100u);
    if (pct > 0u && fw < 1) fw = 1;
    lv_color_t bcol = m->charging ? lv_color_hex(UI_HEX_GREEN) :
                      (pct <= 15u ? lv_color_hex(UI_HEX_RED) :
                       (pct <= 30u ? lv_color_hex(UI_HEX_AMBER) : lv_color_hex(UI_HEX_TEXT)));
    if (objects.ptr_batt_fill) {
        set_changed_width(objects.ptr_batt_fill, fw);
        set_changed_bg_color(objects.ptr_batt_fill, bcol);
    }

    /* 2. Full-width 2px smooth progress bar (0..1000) */
    int32_t prog_val;
    if (m->play_dur_ms > 0u) {
        uint32_t pms = (m->play_pos_ms <= m->play_dur_ms) ? m->play_pos_ms : m->play_dur_ms;
        prog_val = (int32_t)(((uint64_t)pms * 1000ull) / (uint64_t)m->play_dur_ms);
    } else {
        prog_val = (int32_t)((pos * 1000u) / dur);
    }
    set_changed_bar_value(objects.ptr_prog, prog_val);
    set_changed_ind_bg_color(objects.ptr_prog,
                             lv_color_hex((m->play_scrub_speed != 0 || m->play_state == 1u)
                                              ? UI_HEX_AMBER
                                              : (m->play_state == 2u ? UI_HEX_MUTE : UI_HEX_TEXT)));

    /* 3. Smooth vertical scroll animation on ptr_track */
    if (entering) {
        s_tr_top_line_id   = m->tr_top_line_id;
        s_tr_active_line   = -1;
        s_tr_pill_target_x = -1;
        s_tr_pill_target_y = -1;
        s_tr_pill_target_w = -1;
        s_tr_pill_visible  = 0;
        lv_anim_delete(objects.ptr_track, anim_set_y_cb);
        lv_anim_delete(objects.ptr_word_pill, NULL);
        set_changed_y(objects.ptr_track, TR_TRACK_REST_Y);
    }

    if (!entering && m->tr_top_line_id != s_tr_top_line_id) {
        int32_t delta = (s_tr_top_line_id >= 0 && m->tr_top_line_id >= 0)
                      ? (m->tr_top_line_id - s_tr_top_line_id)
                      : 0;
        if (!m->play_bt_audio && (delta == 1 || delta == -1)) {
            int32_t cur_y   = lv_obj_get_style_y(objects.ptr_track, LV_PART_MAIN);
            int32_t start_y = cur_y + delta * TR_ROW_H;
            if (start_y > TR_TRACK_REST_Y + 24) start_y = TR_TRACK_REST_Y + 24;
            if (start_y < TR_TRACK_REST_Y - 24) start_y = TR_TRACK_REST_Y - 24;
            lv_obj_set_y(objects.ptr_track, start_y);
            start_ease_out_anim(objects.ptr_track, anim_set_y_cb,
                                start_y, TR_TRACK_REST_Y, 190u);
        } else {
            lv_anim_delete(objects.ptr_track, anim_set_y_cb);
            set_changed_y(objects.ptr_track, TR_TRACK_REST_Y);
        }
        s_tr_top_line_id = m->tr_top_line_id;
    }

    /* 4. Bind 6-slot scrolling transcript rows (4 visible + 1 above + 1 below) */
    lv_obj_t *bars[CWX_TR_VIEW_LINES] = {
        objects.ptr_bar_0, objects.ptr_bar_1, objects.ptr_bar_2,
        objects.ptr_bar_3, objects.ptr_bar_4, objects.ptr_bar_5,
    };
    lv_obj_t *lines[CWX_TR_VIEW_LINES] = {
        objects.ptr_line_0, objects.ptr_line_1, objects.ptr_line_2,
        objects.ptr_line_3, objects.ptr_line_4, objects.ptr_line_5,
    };

    int prepared = m->play_has_transcript == 1 && m->tr_page && m->tr_page <= CWR_DISPLAY &&
                   m->tr_active_slot >= 1 && m->tr_active_slot <= 4 &&
                   m->tr_lines[m->tr_active_slot].line_id >= 0 && m->tr_spoken_len <= CWX_TR_MAX_WPL;
    /* A single timed syllable can exceed a line. Keep its highlight and both
     * halves of its text on the same baseline. All other words stay full size. */
    const lv_font_t *active_font = &ui_font_md;
    for (int i = 0; i < (int)CWX_TR_VIEW_LINES; i++) {
        bool small = !prepared && m->play_has_transcript == 1 && m->tr_lines[i].overwide;
        const lv_font_t *font = prepared ? &tile_font : small ? &ui_font_sm : &ui_font_md;
        set_changed_text_font(lines[i], font);
        set_changed_y(lines[i], i * TR_ROW_H + (small ? 2 : 0));
        if (i == m->tr_active_slot) active_font = font;
    }
    set_changed_text_font(objects.ptr_curr_upcoming, active_font);
    if (prepared) bind_masks(m, lines);
    if (m->play_has_transcript == 2) {
        for (int i = 0; i < (int)CWX_TR_VIEW_LINES; i++) {
            set_hidden(bars[i], true);
            if (i == 2) {
                set_hidden(lines[i], false);
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
                set_changed_text(lines[i], ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_NO_SPEECH));
#else
                set_changed_text(lines[i], "No speech");
#endif
                set_changed_text_color(lines[i], lv_color_hex(UI_HEX_MUTE));
            } else {
                set_hidden(lines[i], true);
            }
        }
        if (objects.ptr_curr_upcoming) {
            set_hidden(objects.ptr_curr_upcoming, true);
        }
        if (objects.ptr_word_pill) {
            lv_anim_delete(objects.ptr_word_pill, NULL);
            set_hidden(objects.ptr_word_pill, true);
            s_tr_pill_visible = 0;
        }
        return;
    }

    lv_color_t bg_col = lv_color_hex(UI_HEX_BG);
    int have_active_upcoming = prepared;

    for (int i = 0; i < (int)CWX_TR_VIEW_LINES; i++) {
        const cwx_tr_slot_t *sl = &m->tr_lines[i];
        if (sl->line_id < 0 || (!prepared && sl->text[0] == '\0')) {
            set_hidden(bars[i], true);
            set_hidden(lines[i], true);
            continue;
        }

        int is_active = (i == (int)m->tr_active_slot);
        set_hidden(bars[i], false);
        set_hidden(lines[i], false);

        lv_color_t spk_col = tr_speaker_lv_color(sl->speaker_idx, sl->speaker_color);
        lv_color_t bar_col = is_active ? spk_col : lv_color_mix(spk_col, bg_col, 130u);
        set_changed_bg_color(bars[i], bar_col);

        /* Continuous vertical speaker stripe within a turn; clean gap at turn start */
        int same_prev = (!sl->turn_start && i > 0 &&
                         m->tr_lines[i - 1].line_id >= 0 &&
                         m->tr_lines[i - 1].speaker_idx == sl->speaker_idx);
        set_changed_y(bars[i], i * TR_ROW_H + (same_prev ? 1 : 4));
        set_changed_height(bars[i], same_prev ? 15 : 12);

        if (prepared) {
            uint32_t color = is_active ? UI_HEX_TEXT : (i == m->tr_active_slot + 1 ? UI_HEX_DIM : UI_HEX_MUTE);
            set_changed_text_color(lines[i], lv_color_hex(color));
        } else if (is_active) {
            size_t tlen  = lv_strlen(sl->text);
            size_t split = (m->tr_spoken_len <= tlen) ? (size_t)m->tr_spoken_len : tlen;
            char spoken_buf[CWX_TR_LINE_CAP];
            if (split > 0u) {
                lv_memcpy(spoken_buf, sl->text, split);
            }
            spoken_buf[split] = '\0';

            set_changed_text(lines[i], spoken_buf);
            set_changed_text_color(lines[i], lv_color_hex(UI_HEX_TEXT));

            if (split < tlen && objects.ptr_curr_upcoming) {
                int32_t spoken_w = (split > 0u)
                    ? lv_text_get_width(spoken_buf, (uint32_t)split, active_font, 0)
                    : 0;
                if (spoken_w < 152) {
                    set_changed_x(objects.ptr_curr_upcoming, 6 + spoken_w);
                    set_changed_y(objects.ptr_curr_upcoming, i * TR_ROW_H + (active_font == &ui_font_sm ? 2 : 0));
                    set_changed_width(objects.ptr_curr_upcoming, 152 - spoken_w);
                    set_changed_text(objects.ptr_curr_upcoming, sl->text + split);
                    set_hidden(objects.ptr_curr_upcoming, false);
                    have_active_upcoming = 1;
                }
            }
        } else {
            uint32_t lcol = (m->tr_active_slot >= 1 && i == (int)m->tr_active_slot + 1)
                          ? UI_HEX_DIM
                          : UI_HEX_MUTE;
            set_changed_text(lines[i], sl->text);
            set_changed_text_color(lines[i], lv_color_hex(lcol));
        }
    }

    if (!have_active_upcoming && objects.ptr_curr_upcoming) {
        set_hidden(objects.ptr_curr_upcoming, true);
    }

    /* 5. The word uses the neutral EEZ highlight. Only the name, dot and turn stripe carry speaker colour. */
    int aslot = (int)m->tr_active_slot;
    if (objects.ptr_word_pill && aslot >= 1 && aslot <= 4 &&
        m->tr_lines[aslot].line_id >= 0 && m->tr_word_len > 0u) {
        const cwx_tr_slot_t *asl = &m->tr_lines[aslot];
        size_t tlen = prepared ? 150u : lv_strlen(asl->text);
        size_t ws   = (m->tr_word_start < tlen) ? (size_t)m->tr_word_start : tlen;
        size_t wl   = m->tr_word_len;
        if (ws + wl > tlen) wl = tlen - ws;

        if (wl > 0u) {
            int32_t wx = prepared ? (int32_t)ws : (ws > 0u)
                       ? lv_text_get_width(asl->text, (uint32_t)ws, active_font, 0)
                       : 0;
            int32_t ww = prepared ? (int32_t)wl : lv_text_get_width(asl->text + ws, (uint32_t)wl, active_font, 0);
            int32_t tx = 6 + wx - 2;
            if (tx < 4) tx = 4;
            int32_t tw = ww + 4;
            if (tx + tw > 159) tw = 159 - tx;
            if (tw < 6) tw = 6;
            int32_t ty = aslot * TR_ROW_H + 3;

            /* Snap word highlight directly: 62.5 Hz per-word LVGL animations contend with CPU0 on XIP flash */
            lv_anim_delete(objects.ptr_word_pill, NULL);
            set_changed_x(objects.ptr_word_pill, tx);
            set_changed_y(objects.ptr_word_pill, ty);
            set_changed_width(objects.ptr_word_pill, tw);
            set_hidden(objects.ptr_word_pill, false);
            s_tr_pill_target_x = tx;
            s_tr_pill_target_y = ty;
            s_tr_pill_target_w = tw;
            s_tr_pill_visible  = 1;
            s_tr_active_line   = asl->line_id;
        } else {
            lv_anim_delete(objects.ptr_word_pill, NULL);
            set_hidden(objects.ptr_word_pill, true);
            s_tr_pill_visible = 0;
        }
    } else if (objects.ptr_word_pill) {
        lv_anim_delete(objects.ptr_word_pill, NULL);
        set_hidden(objects.ptr_word_pill, true);
        s_tr_pill_visible = 0;
    }
}

static void bind_player(const ui_model_t *m, bool entering)
{
    uint8_t lang = m->cfg.lang;
    uint32_t dur = m->play_file.duration_sec ? m->play_file.duration_sec : 1u;
    uint32_t pos = (m->play_pos_sec <= dur) ? m->play_pos_sec : dur;
    int32_t  pct = (int32_t)((pos * 100u) / dur);
    uint32_t text_pos = player_text_pos(m, pos, dur, entering);

    if (m->play_has_transcript && !m->player_hide_cwx) {
        bind_player_tr(m, entering, text_pos);
        return;
    }

    char tag[16];
    player_format_tag(m, tag, sizeof(tag));

    const char *ctx = "";
    if (m->play_ctx_title[0] != '\0') {
        if (m->play_file.loose_root && str_eq_ci_local(m->play_ctx_title, "Loose tracks")) {
            ctx = ui_tr_lang(lang, UI_STR_LOOSE_TRACKS);
        } else if (tag[0] != '\0' ||
                   (!str_eq_ci_local(m->play_ctx_title, "record") &&
                    !str_eq_ci_local(m->play_ctx_title, "record-ns"))) {
            ctx = m->play_ctx_title;
        }
    }

    int speed  = m->play_scrub_speed;                 /* 0 = 1x */
    int silent = speed >= UI_SPEED_SILENT || speed <= -UI_SPEED_SILENT;
    ui_icon_t st_ic;
    uint16_t  st_c;
    char      left_txt[64];
    int32_t   max_x = status_max_x(m, 0, 0);

    if (speed != 0) {
        st_ic = (speed > 0) ? UI_ICON_FFW : UI_ICON_REW;
        st_c  = UI_COL_AMBER;
        const char *sw = ui_tr_lang(lang, silent ? UI_STR_SEEKING : (speed > 0 ? UI_STR_FAST : UI_STR_REVERSE));
        if (tag[0] != '\0') {
            lv_snprintf(left_txt, sizeof(left_txt), "%s %s", sw, tag);
        } else {
            lv_snprintf(left_txt, sizeof(left_txt), "%s", sw);
        }
    } else if (m->play_state == 2u) {
        st_ic = UI_ICON_STOP;
        st_c  = UI_COL_DIM;
        if (tag[0] != '\0') {
            lv_snprintf(left_txt, sizeof(left_txt), "%s %s", ui_tr_lang(lang, UI_STR_END), tag);
        } else {
            lv_snprintf(left_txt, sizeof(left_txt), "%s", ui_tr_lang(lang, UI_STR_END));
        }
    } else {
        st_ic = (m->play_state == 0u) ? UI_ICON_PLAY : UI_ICON_PAUSE;
        st_c  = (m->play_state == 0u) ? UI_COL_TEXT : UI_COL_AMBER;
        const char *ic_g = ui_icon_glyph(st_ic);
        int32_t left_start = 3 + lv_text_get_width(ic_g, (uint32_t)lv_strlen(ic_g), &ui_font_sm, 0) + 3;
        int32_t sep_w = lv_text_get_width(" \xC2\xB7 ", 4u, &ui_font_sm, 0);
        if (tag[0] != '\0') {
            int32_t tag_w = lv_text_get_width(tag, (uint32_t)lv_strlen(tag), &ui_font_sm, 0);
            int32_t avail = max_x - left_start - tag_w - sep_w;
            if (ctx[0] != '\0' && avail >= 24) {
                lv_snprintf(left_txt, sizeof(left_txt), "%s \xC2\xB7 %s", tag, ctx);
            } else {
                lv_snprintf(left_txt, sizeof(left_txt), "%s", tag);
            }
        } else if (ctx[0] != '\0') {
            const char *st_t = ui_tr_lang(lang, m->play_state == 0u ? UI_STR_PLAYING : UI_STR_PAUSED);
            int32_t st_w  = lv_text_get_width(st_t, (uint32_t)lv_strlen(st_t), &ui_font_sm, 0);
            int32_t avail = max_x - left_start - st_w - sep_w;
            if (avail >= 24) {
                lv_snprintf(left_txt, sizeof(left_txt), "%s \xC2\xB7 %s", st_t, ctx);
            } else {
                lv_snprintf(left_txt, sizeof(left_txt), "%s", st_t);
            }
        } else {
            lv_snprintf(left_txt, sizeof(left_txt), "%s",
                        ui_tr_lang(lang, m->play_state == 0u ? UI_STR_PLAYING : UI_STR_PAUSED));
        }
    }

    library_style_t style = library_style(m->play_lib);
    bool music = m->play_lib == OPENFW_LIB_MUSIC;
    bool playing = !speed && !m->play_state;
    uint16_t bar = st_c == UI_COL_AMBER ? UI_COL_PAUSE_BG : style.bg;
    int hide_clock = music && !m->hp_plugged && !speed && text_w(left_txt, &ui_font_sm) + 18 > max_x;
    bind_status_bar_ex(objects.play_bar, objects.play_bar_ic, objects.play_bar_l, objects.play_bar_sub,
                       objects.play_bar_r, objects.play_bar_hp, objects.play_batt,
                       objects.play_batt_fill, objects.play_batt_nub,
                       m, bar, st_c, st_ic, playing ? style.ink : st_c, left_txt, NULL, NULL, hide_clock, 0);

    /* The pill at the right of the title line is an overlay: the volume while it changes and for 1.5 s after
     * (inverse), the speed in the dial (amber when seeking silently), "−10s" / "+10s" for a second after a jump.
     * With no pill the title has the whole line. */
    char dt_s[64], vbuf[20], pos_s[14], tmp[12], tot_s[16], ftxt[64];
    int32_t title_w = 152;
    vbuf[0] = '\0';
    if (m->play_vol_hi) {
        format_model_vol(vbuf, sizeof(vbuf), m);
        set_changed_bg_color(objects.player_vol_pill, lv_color_hex(UI_HEX_TEXT));
        set_changed_text_color(objects.player_vol_lbl, lv_color_hex(UI_HEX_BLACK));
    } else if (speed != 0) {
        format_speed(vbuf, sizeof(vbuf), speed);
        set_changed_bg_color(objects.player_vol_pill, lv_color_hex(silent ? UI_HEX_AMBER : UI_HEX_TILE));
        set_changed_text_color(objects.player_vol_lbl, lv_color_hex(silent ? UI_HEX_BLACK : UI_HEX_AMBER));
    } else if (m->play_jump != 0) {
        lv_snprintf(vbuf, sizeof(vbuf), "%s%ds", (m->play_jump < 0) ? "\xE2\x88\x92" : "+", UI_JUMP_SEC);
        set_changed_bg_color(objects.player_vol_pill, lv_color_hex(UI_HEX_TILE));
        set_changed_text_color(objects.player_vol_lbl, lv_color_hex(UI_HEX_TEXT));
    }
    if (vbuf[0] != '\0') {
        int32_t vw = text_w(vbuf, &ui_font_sm) + 12;
        if (vw < 34) vw = 34;
        set_changed_x(objects.player_vol_pill, 156 - vw);
        set_changed_width(objects.player_vol_pill, vw);
        set_changed_width(objects.player_vol_lbl, vw);
        set_changed_text(objects.player_vol_lbl, vbuf);
        title_w = 156 - vw - 8;
    }
    set_hidden(objects.player_vol_pill, vbuf[0] == '\0');

    format_file_title(dt_s, (int)sizeof(dt_s), lang, &m->now, &m->play_file);
    if (music) fit_music_title(dt_s, sizeof(dt_s), &m->play_file, title_w, &ui_font_md);
    set_changed_text_font(objects.player_date, music ? &ui_font_md : &ui_font_sm);
    set_changed_y(objects.player_date, music ? 13 : 14);
    set_changed_height(objects.player_date, music ? 20 : 16);
    set_changed_width(objects.player_date, title_w);
    set_changed_text(objects.player_date, dt_s);

    ui_format_duration(pos_s, (int)sizeof(pos_s), text_pos);
    ui_format_duration(tmp, (int)sizeof(tmp), dur);
    lv_snprintf(tot_s, sizeof(tot_s), "/ %s", tmp);
    /* "02:00 / 03:12" keeps the eez layout. An h:mm:ss position is wider: the total follows it and the level
     * meters take what is left of the line (none past 10 h). */
    int32_t pos_w = text_w(pos_s, &ui_font_lg) + 5;
    if (pos_w < 64) pos_w = 64;
    int32_t tot_x = 3 + pos_w - 1;
    if (tot_x + text_w(tot_s, &ui_font_sm) > 156) {
        lv_snprintf(tot_s, sizeof(tot_s), "/%s", tmp);
    }
    int32_t vu_x = tot_x + text_w(tot_s, &ui_font_sm) + 6;
    if (vu_x < 122) vu_x = 122;
    bool vu_fits = (156 - vu_x) >= 12;
    set_changed_width(objects.player_pos, pos_w);
    set_changed_text(objects.player_pos, pos_s);
    set_changed_text_color(objects.player_pos, lv_color_hex((m->play_state == 2u) ? UI_HEX_MUTE
                                                            : (silent ? UI_HEX_AMBER : UI_HEX_TEXT)));
    set_changed_x(objects.player_tot, tot_x);
    set_changed_width(objects.player_tot, 157 - tot_x);
    set_changed_text(objects.player_tot, tot_s);
    set_hidden(objects.player_vu_l, !vu_fits);
    set_hidden(objects.player_vu_r, !vu_fits);
    if (vu_fits) {
        set_changed_x(objects.player_vu_l, vu_x);
        set_changed_x(objects.player_vu_r, vu_x);
        set_changed_width(objects.player_vu_l, 156 - vu_x);
        set_changed_width(objects.player_vu_r, 156 - vu_x);
    }
    set_changed_bar_value(objects.player_vu_l, (int32_t)m->play_vu_l);
    set_changed_bar_value(objects.player_vu_r, (int32_t)m->play_vu_r);
    set_changed_bar_value(objects.player_prog, pct);

    if (m->play_state == 2u) {
        set_changed_text(objects.player_footer, ui_tr_lang(lang, m->play_has_next ? UI_STR_OK_REPLAY_NEXT : UI_STR_OK_REPLAY));
    } else {
        if (speed == 0 && (music || m->player_track_first || m->cfg.skip_mode == UI_SKIP_TRACK)) {
            lv_snprintf(ftxt, sizeof(ftxt), "\xE2\x97\x80 %s \xC2\xB7 OK %s \xC2\xB7 \xE2\x96\xB6 %s",
                        ui_tr_lang(lang, UI_STR_PREV), ui_tr_lang(lang, (m->play_state == 0u) ? UI_STR_PAUSE : UI_STR_PLAY),
                        ui_tr_lang(lang, UI_STR_NEXT));
        } else {
            /* At 1x a tap jumps: "◀ 10s · OK Pause · 10s ▶" (holding the key enters the dial). In the dial
             * the sides are the next speeds, "◀ 2× · OK 1× · 8× ▶", and a side at the end of the dial is
             * left out. */
            int cur = speed ? speed : 1;
            int lo = ui_speed_step(cur, -1), hi = ui_speed_step(cur, 1);
            char ls[28] = "", rs[28] = "", ok[32];
            if (speed == 0) {
                lv_snprintf(ls, sizeof(ls), "\xE2\x97\x80 %ds \xC2\xB7 ", UI_JUMP_SEC);
                lv_snprintf(rs, sizeof(rs), " \xC2\xB7 %ds \xE2\x96\xB6", UI_JUMP_SEC);
            } else {
                if (lo != cur) {
                    format_speed(tmp, sizeof(tmp), lo);
                    lv_snprintf(ls, sizeof(ls), "\xE2\x97\x80 %s \xC2\xB7 ", tmp);
                }
                if (hi != cur) {
                    format_speed(tmp, sizeof(tmp), hi);
                    lv_snprintf(rs, sizeof(rs), " \xC2\xB7 %s \xE2\x96\xB6", tmp);
                }
            }
            if (speed != 0) lv_snprintf(ok, sizeof(ok), "OK 1\xC3\x97");
            else lv_snprintf(ok, sizeof(ok), "OK %s", ui_tr_lang(lang, (m->play_state == 0u) ? UI_STR_PAUSE : UI_STR_PLAY));
            lv_snprintf(ftxt, sizeof(ftxt), "%s%s%s", ls, ok, rs);
        }
        set_changed_text(objects.player_footer, ftxt);
    }
}

static void bind_delete(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    bind_status_bar(objects.del_bar, objects.del_bar_ic, objects.del_bar_l, objects.del_bar_sub,
                    objects.del_bar_r, objects.del_bar_hp, objects.del_batt,
                    objects.del_batt_fill, objects.del_batt_nub,
                    m, UI_COL_RED_BAR, UI_COL_ON_RED, UI_ICON_NONE, UI_COL_ON_RED, ui_tr_lang(lang, UI_STR_DELETE_Q), NULL, NULL, 1);
    const ui_file_entry_t *f = &m->play_file;
    int rel = m->file_sel - m->files_offset;
    if (m->files && m->file_sel >= 0 && m->file_sel < m->file_count && rel >= 0 &&
        (m->files_cap <= 0 || rel < m->files_cap)) {
        f = &m->files[rel];
    }
    char dt_s[32], dur_s[12], sub[52];
    format_file_title(dt_s, (int)sizeof(dt_s), lang, &m->now, f);
    ui_format_duration(dur_s, (int)sizeof(dur_s), f->duration_sec);
    lv_snprintf(sub, sizeof(sub), "%s \xC2\xB7 %s", dur_s, f->filename);
    set_changed_text(objects.del_date, dt_s);
    set_changed_text(objects.del_sub, sub);
    set_changed_bar_value(objects.del_hold_bar, (int32_t)m->del_hold_pct);
    set_changed_text(objects.del_footer, ui_tr_lang(lang, m->del_holding ? UI_STR_KEEP_HOLD_OK : UI_STR_DEL_FOOTER));
    set_changed_text_color(objects.del_footer, lv_color_hex(m->del_holding ? UI_HEX_TEXT : UI_HEX_DIM));
}

static void format_setting_val(const ui_model_t *m, int idx, char *val, int vcap, int *adj)
{
    uint8_t lang = m->cfg.lang;
    static const uint8_t brt_pct[5] = { 20u, 40u, 60u, 80u, 100u };
    *adj = 1;
    switch (idx) {
    case 0: lv_snprintf(val, (size_t)vcap, "%s", sound_mode_name(lang, m->cfg.sound_mode)); break;
    case 1: lv_snprintf(val, (size_t)vcap, "%s", (m->cfg.channels == 1u) ? "1ch" : "2ch"); break;
    case 2: lv_snprintf(val, (size_t)vcap, "%s", ui_tr_lang(lang, m->cfg.vor_enabled ? UI_STR_ON : UI_STR_OFF)); break;
    case 3: lv_snprintf(val, (size_t)vcap, "%u%%", (unsigned)brt_pct[m->cfg.brightness_idx < 5u ? m->cfg.brightness_idx : 3u]); break;
    case 4: lv_snprintf(val, (size_t)vcap, "%s", screen_off_name(lang, m->cfg.screen_off_idx)); break;
    case 5: ui_format_clock(val, vcap, m->now.hour, m->now.minute); *adj = 0; break;
    case 6: lv_snprintf(val, (size_t)vcap, "%s", skip_mode_name(lang, m->cfg.skip_mode)); break;
    case 7: lv_snprintf(val, (size_t)vcap, "%s", ui_lang_native_name(m->cfg.lang)); break;
    case 8: lv_snprintf(val, (size_t)vcap, "%s", ui_tr_lang(lang, m->vbus_present ? UI_STR_CONNECT : UI_STR_UNPLUGGED)); *adj = 0; break;
#ifdef UI_SET_ROW_AOUT
    case UI_SET_ROW_AOUT:
        lv_snprintf(val, (size_t)vcap, "%s", ui_tr_bt_lang(lang, m->bt_out_mode == 1u ? UI_BT_STR_OUT_BT
                                                                : m->bt_out_mode == 2u ? UI_BT_STR_OUT_BOTH : UI_BT_STR_OUT_SPEAKER));
        break;
    case UI_SET_ROW_AUTO_SYNC:
        lv_snprintf(val, (size_t)vcap, "%s", ui_tr_lang(lang, m->bt_auto_sync ? UI_STR_ON : UI_STR_OFF));
        break;
    case UI_SET_ROW_AUTO_OFF:
        lv_snprintf(val, (size_t)vcap, "%s", m->bt_auto_off == 0u ? ui_tr_lang(lang, UI_STR_OFF)
                                             : m->bt_auto_off == 1u ? "2m"
                                             : m->bt_auto_off == 3u ? "15m" : "5m");
        break;
#endif
#ifdef UI_SET_HSPROBE
    case UI_SET_DEBUG:
    case UI_SET_HSPROBE: lv_snprintf(val, (size_t)vcap, "%s", "OK"); *adj = 0; break; /* the key's name */
#endif
    default: lv_snprintf(val, (size_t)vcap, "%s", BOARD_FW_VERSION_STR); *adj = 0; break;
    }
}

static void bind_settings(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    static const struct {
        ui_icon_t icon;
        ui_str_id_t label;
    } settings[] = {
        { UI_ICON_EQUALIZER, UI_STR_SET_SOUND },
        { UI_ICON_SET_MIC, UI_STR_SET_MICS },
        { UI_ICON_VOICE, UI_STR_SET_VOR },
        { UI_ICON_SUN, UI_STR_SET_BRIGHTNESS },
        { UI_ICON_MOON, UI_STR_SET_SCREEN_OFF },
        { UI_ICON_CLOCK, UI_STR_SET_CLOCK },
        { UI_ICON_SKIP, UI_STR_SET_SKIP },
        { UI_ICON_GLOBE, UI_STR_SET_LANGUAGE },
        { UI_ICON_SET_USB, UI_STR_SET_USB_DISK },
#ifdef UI_SET_ROW_AOUT
        [UI_SET_ROW_AOUT] = { UI_ICON_OUTPUT, 0 },
        [UI_SET_ROW_AUTO_SYNC] = { UI_ICON_SYNC, 0 },
        [UI_SET_ROW_AUTO_OFF] = { UI_ICON_POWER, 0 },
#endif
        [UI_SET_ROW_ABOUT] = { UI_ICON_PINECONE, UI_STR_SET_ABOUT },
#ifdef UI_SET_HSPROBE
        [UI_SET_HSPROBE] = { UI_ICON_SET_HP, UI_STR_SET_HSPROBE },
        [UI_SET_DEBUG] = { UI_ICON_DIAGNOSTICS, UI_STR_SET_DEBUG },
#endif
    };
    _Static_assert(sizeof(settings) / sizeof(settings[0]) == UI_SET_COUNT, "Settings row table");
    int sel_disp = m->set_sel;
    if (sel_disp < 0) sel_disp = 0;
    if (sel_disp > UI_SET_COUNT - 1) sel_disp = UI_SET_COUNT - 1;

    /* "Settings 10 / 14" (the bar tightens it to "10/14"); where even that would cut the title (German, or
     * Italian with headphones plugged) the row number alone */
    char sub[12];
    const char *set_title = ui_tr_lang(lang, UI_STR_SETTINGS);
    lv_snprintf(sub, sizeof(sub), "%d/%d", sel_disp + 1, UI_SET_COUNT);
    if (text_w(set_title, &ui_font_sm) + 4 + text_w(sub, &ui_font_sm) > status_max_x(m, 0, 0) - 3) {
        lv_snprintf(sub, sizeof(sub), "%d", sel_disp + 1);
    } else {
        lv_snprintf(sub, sizeof(sub), "%d / %d", sel_disp + 1, UI_SET_COUNT);
    }
    bind_status_bar(objects.set_bar, objects.set_bar_ic, objects.set_bar_l, objects.set_bar_sub,
                    objects.set_bar_r, objects.set_bar_hp, objects.set_batt,
                    objects.set_batt_fill, objects.set_batt_nub,
                    m, UI_COL_BAR, UI_COL_TEXT, UI_ICON_NONE, UI_COL_TEXT, set_title, sub, NULL, 0);

    lv_obj_t *rows[3] = { objects.set_row_0, objects.set_row_1, objects.set_row_2 };
    lv_obj_t *lbls[3] = { objects.set_lbl_0, objects.set_lbl_1, objects.set_lbl_2 };
    lv_obj_t *vals[3] = { objects.set_val_0, objects.set_val_1, objects.set_val_2 };

    int focused = -1;
    for (int r = 0; r < 3; r++) {
        int idx = m->set_scroll + r;
        if (idx < 0 || idx >= UI_SET_COUNT) { set_hidden(rows[r], true); continue; }
        set_hidden(rows[r], false);
        int sel = (idx == m->set_sel);
        if (sel) focused = r;
        set_changed_bg_opa(rows[r], sel ? LV_OPA_COVER : LV_OPA_TRANSP);
        set_changed_text_color(lbls[r], lv_color_hex(sel ? UI_HEX_BLACK : UI_HEX_TEXT));
        set_changed_text_color(vals[r], lv_color_hex(sel ? UI_HEX_BLACK : UI_HEX_DIM));
        if (lv_label_get_long_mode(lbls[r]) != LV_LABEL_LONG_DOT) {
            lv_label_set_long_mode(lbls[r], LV_LABEL_LONG_DOT);
        }
        if (lv_label_get_long_mode(vals[r]) != LV_LABEL_LONG_CLIP) {
            lv_label_set_long_mode(vals[r], LV_LABEL_LONG_CLIP);
        }
        const char *label;
#ifdef UI_SET_ROW_AOUT
        if (idx == UI_SET_ROW_AOUT) label = ui_tr_bt_lang(lang, UI_BT_STR_AUDIO_OUTPUT);
        else if (idx == UI_SET_ROW_AUTO_SYNC) label = ui_tr_bt_lang(lang, UI_BT_STR_AUTO_SYNC);
        else if (idx == UI_SET_ROW_AUTO_OFF) label = ui_tr_bt_lang(lang, UI_BT_STR_AUTO_OFF);
        else
#endif
            label = ui_tr_lang(lang, settings[idx].label);
        char caption[64];
        lv_snprintf(caption, sizeof(caption), "%s %s", ui_icon_glyph(settings[idx].icon), label);

        char val_buf[32];
        if (idx == 5 && sel && m->set_edit_clock != 0u) {
            lv_snprintf(val_buf, sizeof(val_buf), (m->set_edit_clock == 1u) ? "[%02u]:%02u" : "%02u:[%02u]",
                        (unsigned)m->set_edit_h, (unsigned)m->set_edit_m);
        } else {
            char val[24];
            int adj = 0;
            format_setting_val(m, idx, val, (int)sizeof(val), &adj);
            lv_snprintf(val_buf, sizeof(val_buf), sel && adj ? "- %s +" : "%s", val);
        }
        set_changed_text(vals[r], val_buf);
        /* the value takes its text width, the label the rest of the row ("Voice trigger" next to "Off") */
        int32_t vw = text_w(val_buf, &ui_font_sm) + 2;
        if (vw > 96) vw = 96;
        int32_t vx = 146 - vw;
        int32_t lw = vx - 8;
        if (lw < 36) lw = 36;
        bool compact = text_w(caption, &ui_font_md) > lw;
        set_changed_text_font(lbls[r], compact ? &ui_font_sm : &ui_font_md);
        set_changed_y(lbls[r], compact ? 1 : -2);
        set_changed_text(lbls[r], caption);
        set_changed_width(lbls[r], lw);
        set_changed_x(vals[r], vx);
        set_changed_width(vals[r], vw);
    }
    bind_row_focus(objects.set_focus_mark, focused);
    bind_scrollbar(objects.set_scroll_thumb, UI_SET_COUNT, m->set_scroll, 3, 50);

    set_hidden(objects.set_foot_vu_box, true);
    set_hidden(objects.set_foot_desc, false);
    if (m->set_edit_clock != 0u) {
        set_changed_text(objects.set_foot_desc, ui_tr_lang(lang, UI_STR_CLOCK_EDIT_FOOT));
    } else {
        const char *desc = ui_tr_lang(lang, UI_STR_DESC_ABOUT);
        switch (m->set_sel) {
        case 0: desc = ui_tr_lang(lang, (m->cfg.sound_mode == 0u) ? UI_STR_DESC_SND_RAW :
                                        (m->cfg.sound_mode == 1u ? UI_STR_DESC_SND_CLARITY : UI_STR_DESC_SND_BYPASS)); break;
        case 1: desc = ui_tr_lang(lang, (m->cfg.channels == 1u) ? UI_STR_DESC_MIC_1CH : UI_STR_DESC_MIC_2CH); break;
        case 2: desc = ui_tr_lang(lang, UI_STR_DESC_VOR); break;
        case 3: desc = ui_tr_lang(lang, UI_STR_DESC_BRIGHTNESS); break;
        case 4: desc = ui_tr_lang(lang, UI_STR_DESC_SCREEN_OFF); break;
        case 5: desc = ui_tr_lang(lang, UI_STR_DESC_CLOCK); break;
        case 6: desc = ui_tr_lang(lang, UI_STR_DESC_SKIP); break;
        case 7: desc = ui_tr_lang(lang, UI_STR_DESC_LANGUAGE); break;
        case 8: desc = ui_tr_lang(lang, m->vbus_present ? UI_STR_DESC_USB_MOUNT : UI_STR_DESC_USB_PLUG); break;
#ifdef UI_SET_ROW_AOUT
        case UI_SET_ROW_AOUT: desc = ui_tr_bt_lang(lang, UI_BT_STR_DESC_AUDIO_OUTPUT); break;
        case UI_SET_ROW_AUTO_SYNC: desc = ui_tr_bt_lang(lang, UI_BT_STR_DESC_AUTO_SYNC); break;
        case UI_SET_ROW_AUTO_OFF: desc = ui_tr_bt_lang(lang, UI_BT_STR_DESC_AUTO_OFF); break;
#endif
#ifdef UI_SET_HSPROBE
        case UI_SET_DEBUG: desc = "PD0 · ADC · VBAT"; break;
        case UI_SET_HSPROBE: desc = ui_tr_lang(lang, UI_STR_DESC_HSPROBE); break;
#endif
        default: break;
        }
        set_changed_text(objects.set_foot_desc, desc);
    }
}

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
/* BT=1 generic list (UI_SCR_LIST) on the Settings layout: title, 3 visible rows of label + value, footer text. The
 * strings come from main.c (openfw_i18n_bt.h). */
static void bind_list(const ui_model_t *m)
{
    bind_status_bar(objects.set_bar, objects.set_bar_ic, objects.set_bar_l, objects.set_bar_sub,
                    objects.set_bar_r, objects.set_bar_hp, objects.set_batt,
                    objects.set_batt_fill, objects.set_batt_nub,
                    m, UI_COL_BT_BG, UI_COL_TEXT, UI_ICON_NONE, UI_COL_TEXT, m->list_title, m->list_sub, NULL, 0);
    lv_obj_t *rows[3] = { objects.set_row_0, objects.set_row_1, objects.set_row_2 };
    lv_obj_t *lbls[3] = { objects.set_lbl_0, objects.set_lbl_1, objects.set_lbl_2 };
    lv_obj_t *vals[3] = { objects.set_val_0, objects.set_val_1, objects.set_val_2 };
    static const uint32_t cols[4] = { UI_HEX_DIM, UI_HEX_TEXT, UI_HEX_GREEN, UI_HEX_AMBER };
    int n = m->list_n > UI_LIST_ROWS ? UI_LIST_ROWS : m->list_n;
    int focused = -1;
    for (int r = 0; r < 3; r++) {
        int idx = m->list_scroll + r;
        if (idx < 0 || idx >= n) { set_hidden(rows[r], true); continue; }
        set_hidden(rows[r], false);
        set_changed_bg_opa(rows[r], idx == m->list_sel ? LV_OPA_COVER : LV_OPA_TRANSP);
        if (idx == m->list_sel) focused = r;
        if (lv_label_get_long_mode(lbls[r]) != LV_LABEL_LONG_DOT) {
            lv_label_set_long_mode(lbls[r], LV_LABEL_LONG_DOT);
        }
        if (lv_label_get_long_mode(vals[r]) != LV_LABEL_LONG_CLIP) {
            lv_label_set_long_mode(vals[r], LV_LABEL_LONG_CLIP);
        }
        set_changed_text_font(lbls[r], &ui_font_md);
        set_changed_y(lbls[r], -2);
        set_changed_text(lbls[r], m->list_lbl[idx]);
        set_changed_text(vals[r], m->list_val[idx]);
        uint32_t vcol = cols[m->list_val_col[idx] & 3u];
        set_changed_text_color(lbls[r], lv_color_hex(idx == m->list_sel ? UI_HEX_BLACK : UI_HEX_TEXT));
        set_changed_text_color(vals[r], lv_color_hex(idx == m->list_sel ? UI_HEX_BLACK : vcol));
        const char *v = m->list_val[idx];
        int32_t vw = v[0] ? lv_text_get_width(v, (uint32_t)lv_strlen(v), &ui_font_sm, 0) + 2 : 0;
        if (vw > 70) vw = 70;
        int32_t vx = 146 - vw;
        int32_t lw = vx - 8;
        if (lw < 36) lw = 36;
        set_changed_width(lbls[r], lw);
        set_changed_x(vals[r], vx);
        set_changed_width(vals[r], vw > 0 ? vw : 1);
    }
    bind_row_focus(objects.set_focus_mark, focused);
    bind_scrollbar(objects.set_scroll_thumb, n, m->list_scroll, 3, 50);
    set_hidden(objects.set_foot_vu_box, true);
    set_hidden(objects.set_foot_desc, false);
    set_changed_text(objects.set_foot_desc, m->list_foot);
}
#endif

static void bind_about(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    bind_status_bar(objects.about_bar, objects.about_bar_ic, objects.about_bar_l, objects.about_bar_sub,
                    objects.about_bar_r, objects.about_bar_hp, objects.about_batt,
                    objects.about_batt_fill, objects.about_batt_nub,
                    m, UI_COL_BAR, UI_COL_TEXT, UI_ICON_PINECONE, UI_COL_TEXT, ui_tr_lang(lang, UI_STR_SET_ABOUT), NULL, NULL, 0);
    set_changed_text(objects.about_title, BOARD_FW_TITLE_STR);
    set_changed_text_color(objects.about_title, lv_color_hex(UI_HEX_TEXT));
    if (lv_label_get_long_mode(objects.about_storage) != LV_LABEL_LONG_WRAP) {
        lv_obj_set_user_data(objects.about_storage, NULL);
        lv_label_set_long_mode(objects.about_storage, LV_LABEL_LONG_WRAP);
    }
    char st[52], bt[52];
    if (m->sd_ok) {
        char size[20], remaining[16];
        ui_format_bytes_short(size, (int)sizeof(size), (uint64_t)m->sd_total_mb << 20);
        if (m->sd_free_sec < 3600u) {
            ui_format_free_time(remaining, (int)sizeof(remaining), m->sd_free_sec);
        } else {
            lv_snprintf(remaining, sizeof(remaining), "%uh", (unsigned)(m->sd_free_sec / 3600u));
        }
        lv_snprintf(st, sizeof(st), ui_tr_lang(lang, UI_STR_ABOUT_STORAGE_FMT), size, remaining);
        if (text_w(st, &ui_font_sm) > 152) {
            char left[32];
            lv_snprintf(left, sizeof(left), ui_tr_lang(lang, UI_STR_LEFT_FMT), remaining);
            lv_snprintf(st, sizeof(st), "%s \xC2\xB7 %s", size, left);
        }
    } else {
        lv_snprintf(st, sizeof(st), "%s", ui_tr_lang(lang, UI_STR_STORAGE_ERROR));
    }
    lv_snprintf(bt, sizeof(bt), ui_tr_lang(lang, UI_STR_ABOUT_BATT_FMT),
                (unsigned)(m->batt_mv / 1000u), (unsigned)((m->batt_mv % 1000u) / 10u), (unsigned)m->batt_pct);
    set_changed_text(objects.about_storage, st);
    set_changed_text(objects.about_batt_lbl, bt);
    set_changed_text(objects.about_footer, ui_tr_lang(lang, UI_STR_ABOUT_FOOTER));
}

#if OPENFW_LOGS
/* CPU0 supplies a single coherent sample. Vref is board-dependent, so
 * report the measured fraction rather than assuming a supply voltage. */
static void bind_debug(const ui_model_t *m)
{
    static const char *const keys[] = {
        [KEY_NONE] = "-", [KEY_LEFT] = "PREV", [KEY_RIGHT] = "NEXT",
        [KEY_VOL_UP] = "VOL+", [KEY_VOL_DOWN] = "VOL-", [KEY_BACK] = "BACK",
        [KEY_ENTER] = "OK", [KEY_UNKNOWN] = "?"
    };
    bind_status_bar(objects.about_bar, objects.about_bar_ic, objects.about_bar_l, objects.about_bar_sub,
                    objects.about_bar_r, objects.about_bar_hp, objects.about_batt,
                    objects.about_batt_fill, objects.about_batt_nub, m, UI_COL_BAR, UI_COL_TEXT,
                    UI_ICON_NONE, UI_COL_TEXT, ui_tr_lang(m->cfg.lang, UI_STR_SET_DEBUG), "PD0", NULL, 0);
    unsigned adc = m->debug_adc;
    unsigned pct10 = (adc * 1000u + 2047u) / 4095u;
    char line[40];
    lv_snprintf(line, sizeof(line), "%s   %u / 4095", keys[m->debug_key <= KEY_UNKNOWN ? m->debug_key : KEY_UNKNOWN], adc);
    set_changed_text(objects.about_title, line);
    set_changed_text_color(objects.about_title, lv_color_hex(m->debug_key ? UI_HEX_AMBER : UI_HEX_TEXT));
    lv_snprintf(line, sizeof(line), "ADC   %u.%u%% Vref", pct10 / 10u, pct10 % 10u);
    set_changed_text(objects.about_storage, line);
    lv_snprintf(line, sizeof(line), "VBAT   %u mV", (unsigned)m->batt_mv);
    set_changed_text(objects.about_batt_lbl, line);
    lv_snprintf(line, sizeof(line), "BACK · %s", ui_tr_lang(m->cfg.lang, UI_STR_SETTINGS));
    set_changed_text(objects.about_footer, line);
}

/* Headset button probe: reuses the About screen objects (title, 2 text rows, footer). */
static void bind_hsprobe(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    char sub[8];
    lv_snprintf(sub, sizeof(sub), "%us", (unsigned)m->hsp_secs_left);
    bind_status_bar(objects.about_bar, objects.about_bar_ic, objects.about_bar_l, objects.about_bar_sub,
                    objects.about_bar_r, objects.about_bar_hp, objects.about_batt,
                    objects.about_batt_fill, objects.about_batt_nub,
                    m, UI_COL_BAR, UI_COL_TEXT, UI_ICON_NONE, UI_COL_TEXT, ui_tr_lang(lang, UI_STR_SET_HSPROBE), sub, NULL, 0);
    char t1[48], t2[48];
    if (m->hsp_prompt != 0u) {
        lv_snprintf(t1, sizeof(t1), ui_tr_lang(lang, UI_STR_HSP_PRESS_FMT), (unsigned)m->hsp_prompt);
        set_changed_text_color(objects.about_title, lv_color_hex(UI_HEX_AMBER));
    } else {
        lv_snprintf(t1, sizeof(t1), ui_tr_lang(lang, UI_STR_HSP_WAIT_FMT), (unsigned)m->hsp_secs_left);
        set_changed_text_color(objects.about_title, lv_color_hex(UI_HEX_TEXT));
    }
    set_changed_text(objects.about_title, t1);
    if (lv_label_get_long_mode(objects.about_storage) != LV_LABEL_LONG_DOT) {
        lv_obj_set_user_data(objects.about_storage, NULL);
        lv_label_set_long_mode(objects.about_storage, LV_LABEL_LONG_DOT);
    }
    set_changed_text(objects.about_storage, ui_tr_lang(lang, UI_STR_HSP_HINT));
    const char *plug = (m->hsp_plug > 0) ? ui_tr_lang(lang, UI_STR_HSP_PLUG_YES)
                     : (m->hsp_plug == 0) ? ui_tr_lang(lang, UI_STR_HSP_PLUG_NO) : "?";
    lv_snprintf(t2, sizeof(t2), ui_tr_lang(lang, UI_STR_HSP_PLUG_FMT), plug, (unsigned)m->hsp_phase);
    set_changed_text(objects.about_batt_lbl, t2);
    set_changed_text(objects.about_footer, ui_tr_lang(lang, UI_STR_HSP_FOOTER));
}
#endif

static void bind_usb(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    bind_status_bar(objects.usb_bar, objects.usb_bar_ic, objects.usb_bar_l, objects.usb_bar_sub,
                    objects.usb_bar_r, objects.usb_bar_hp, objects.usb_batt,
                    objects.usb_batt_fill, objects.usb_batt_nub,
                    m, UI_COL_BAR, UI_COL_TEXT, UI_ICON_NONE, UI_COL_TEXT, "USB", NULL, NULL, 1);
    set_headline(objects.usb_title, ui_tr_lang(lang, UI_STR_SET_USB_DISK), USB_TITLE_PAD);
    const char *eject = ui_tr_lang(lang, UI_STR_USB_EJECT);
    int32_t ej_w = text_w(eject, &ui_font_sm) + 2;
    if (ej_w < 112) ej_w = 112;                 /* eez layout: x 44, w 112 */
    if (ej_w > 152) ej_w = 152;
    set_changed_x(objects.usb_eject_lbl, 156 - ej_w);
    set_changed_width(objects.usb_eject_lbl, ej_w);
    set_changed_text(objects.usb_eject_lbl, eject);
    char tx_s[16], rx_s[16], tx_f[24], rx_f[24], bp[12];
    ui_format_bytes_short(tx_s, (int)sizeof(tx_s), m->usb_tx_bytes);
    ui_format_bytes_short(rx_s, (int)sizeof(rx_s), m->usb_rx_bytes);
    /* Physical USB port is at the bottom: TX (device -> host) points down,
     * RX (host -> device) points up into the device. */
    lv_snprintf(tx_f, sizeof(tx_f), "\xE2\x96\xBC %s", tx_s);
    lv_snprintf(rx_f, sizeof(rx_f), "\xE2\x96\xB2 %s", rx_s);
    lv_snprintf(bp, sizeof(bp), "+ %u%%", (unsigned)m->batt_pct);
    set_changed_text(objects.usb_tx_lbl, tx_f);
    set_changed_text_color(objects.usb_tx_lbl, lv_color_hex(m->usb_read_act ? UI_HEX_TEXT : UI_HEX_DIM));
    set_changed_text(objects.usb_rx_lbl, rx_f);
    set_changed_text_color(objects.usb_rx_lbl, lv_color_hex(m->usb_write_act ? UI_HEX_TEXT : UI_HEX_DIM));
    /* "+ 72%" sits left of the eject hint; a long hint (Dutch, Russian) leaves no room and the status bar's
     * battery icon carries the charge alone */
    set_hidden(objects.usb_batt_lbl, text_w(bp, &ui_font_sm) > 156 - ej_w - 4 - 4);
    set_changed_text(objects.usb_batt_lbl, bp);
}

/* eez layout, label y = top of the ui_font_sm line box (capitals 4 rows lower): line 1 y 39, line 2 y 52 (bt_prog
 * is only shown in the transfer view). The transfer view packs name, bar and sizes into the same rows: name y 38
 * (2 rows clear of the underscore in "Zirmeto_1D"), bar rows 53..55, sizes y 55 (capitals 59..66, the footer's start
 * at row 69). */
#define BT_L1_Y        39
#define BT_L2_Y        52
#define BT_L1_XFER_Y   38
#define BT_BAR_XFER_Y  53
#define BT_BAR_XFER_H  3
#define BT_L2_XFER_Y   55

static void bind_bt(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    bind_status_bar(objects.bt_bar, objects.bt_bar_ic, objects.bt_bar_l, objects.bt_bar_sub,
                    objects.bt_bar_r, objects.bt_bar_hp, objects.bt_batt,
                    objects.bt_batt_fill, objects.bt_batt_nub,
                    m, UI_COL_BT_BG, UI_COL_TEXT, UI_ICON_NONE, UI_COL_TEXT, ui_tr_lang(lang, UI_STR_BT_SYNC), NULL, NULL, 0);
    int xfer_view = (m->bt_state == 2u);
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    if (m->bt_prompt) {
        xfer_view = 0;
    }
#endif
    set_changed_y(objects.bt_l1_lbl, xfer_view ? BT_L1_XFER_Y : BT_L1_Y);
    set_changed_y(objects.bt_l2_lbl, xfer_view ? BT_L2_XFER_Y : BT_L2_Y);
    set_changed_y(objects.bt_prog, BT_BAR_XFER_Y);
    set_changed_height(objects.bt_prog, BT_BAR_XFER_H);
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    /* SSP numeric comparison waiting for the local user (plan M4): value in the name's place, peer, countdown, keys.
     * Each label is set once per bind with its final text and colour (a re-render of the same model draws nothing). */
    if (objects.bt_l1_lbl != NULL && lv_label_get_long_mode(objects.bt_l1_lbl) != LV_LABEL_LONG_DOT) {
        /* a long remote name ("Connected · <name>", the prompt's peer) ends in "..." instead of wrapping into the
         * clipped second line (the label is 120 x 12 px); set_changed_text() handles DOT labels */
        lv_label_set_long_mode(objects.bt_l1_lbl, LV_LABEL_LONG_DOT);
    }
    char l2s[32];
    const char *l2 = ui_tr_lang(lang, UI_STR_BT_OPEN_APP);
    uint32_t l2_col = UI_HEX_MUTE;
    if (m->bt_prompt) {
        lv_snprintf(l2s, sizeof(l2s), ui_tr_bt_lang(lang, UI_BT_STR_PAIR_Q_FMT), (unsigned)m->bt_prompt_s);
        set_headline(objects.bt_name_lbl, m->bt_digits, BT_NAME_PAD);
        set_changed_text(objects.bt_l1_lbl, m->bt_peer);
        set_changed_text_color(objects.bt_l1_lbl, lv_color_hex(UI_HEX_TEXT));
        set_changed_text(objects.bt_l2_lbl, l2s);
        set_changed_text_color(objects.bt_l2_lbl, lv_color_hex(UI_HEX_AMBER));
        set_changed_text(objects.bt_footer, ui_tr_bt_lang(lang, UI_BT_STR_PAIR_KEYS));
        set_hidden(objects.bt_l2_lbl, false);
        set_hidden(objects.bt_prog, true);
        return;
    }
    set_headline(objects.bt_name_lbl, m->bt_name[0] ? m->bt_name : BOARD_PRODUCT_NAME, BT_NAME_PAD);
    set_changed_text(objects.bt_footer, ui_tr_lang(lang, UI_STR_BT_FOOTER));
    /* A pending transcription uses the same neutral status in either link
     * state. Bind the final labels once so polling an idle queue costs no blit. */
    if (m->bt_sync_pending > 0u &&
        (m->bt_state == 1u || (m->bt_state == 0u && m->bt_window_s == 0u))) {
        lv_snprintf(l2s, sizeof(l2s), ui_tr_bt_lang(lang, UI_BT_STR_IN_QUEUE_FMT), (unsigned)m->bt_sync_pending);
        set_changed_text(objects.bt_l1_lbl, ui_tr_bt_lang(lang, UI_BT_STR_TRANSCRIBING));
        set_changed_text_color(objects.bt_l1_lbl, lv_color_hex(UI_HEX_TEXT));
        set_changed_text(objects.bt_l2_lbl, l2s);
        set_changed_text_color(objects.bt_l2_lbl, lv_color_hex(UI_HEX_DIM));
        set_hidden(objects.bt_l2_lbl, false);
        set_hidden(objects.bt_prog, true);
        return;
    }
    if (m->bt_state == 0u && m->bt_window_s > 0u) {
        lv_snprintf(l2s, sizeof(l2s), ui_tr_bt_lang(lang, UI_BT_STR_PAIR_OPEN_FMT), (unsigned)m->bt_window_s);
        l2 = l2s;
        l2_col = UI_HEX_TEXT;
    } else if (!xfer_view && !m->bt_window_s && m->bt_phone_known && !m->bt_auto_sync) {
        format_auto_sync_off(l2s, sizeof(l2s), lang);
        l2 = l2s;
        l2_col = UI_HEX_AMBER;
    } else if (m->bt_state == 1u && m->bt_bonded) {
        l2 = ui_tr_bt_lang(lang, UI_BT_STR_BONDED);
        l2_col = UI_HEX_GREEN;
    }
    if (!xfer_view) {               /* the transfer view sets its own line 2 (one text per bind: no redraw) */
        set_changed_text(objects.bt_l2_lbl, l2);
        set_changed_text_color(objects.bt_l2_lbl, lv_color_hex(l2_col));
    }
#else
    set_headline(objects.bt_name_lbl, m->bt_name[0] ? m->bt_name : BOARD_PRODUCT_NAME, BT_NAME_PAD);
    if (!xfer_view) {
        set_changed_text(objects.bt_l2_lbl, ui_tr_lang(lang, UI_STR_BT_OPEN_APP));
        set_changed_text_color(objects.bt_l2_lbl, lv_color_hex(UI_HEX_MUTE));   /* after a transfer's sizes */
    }
    set_changed_text(objects.bt_footer, ui_tr_lang(lang, UI_STR_BT_FOOTER));
#endif
    if (m->bt_state == 0u) {
        set_changed_text(objects.bt_l1_lbl, ui_tr_lang(lang, UI_STR_BT_WAITING));
        set_changed_text_color(objects.bt_l1_lbl, lv_color_hex(UI_HEX_DIM));
        set_hidden(objects.bt_l2_lbl, false);
        set_hidden(objects.bt_prog, true);
    } else if (m->bt_state == 1u) {
        char cs[52];
        lv_snprintf(cs, sizeof(cs), ui_tr_lang(lang, UI_STR_BT_CONNECTED_FMT), m->bt_peer[0] ? m->bt_peer : ui_tr_lang(lang, UI_STR_PHONE));
        if (m->bt_peer[0] == '\0' && text_w(cs, &ui_font_sm) > lv_obj_get_style_width(objects.bt_l1_lbl, LV_PART_MAIN)) {
            /* no peer name and "Connected · Phone" does not fit (French, Dutch): "Connected" says it all */
            for (int i = 0; cs[i] != '\0'; i++) {
                if ((uint8_t)cs[i] == 0xC2u && (uint8_t)cs[i + 1] == 0xB7u) {
                    while (i > 0 && cs[i - 1] == ' ') i--;
                    cs[i] = '\0';
                    break;
                }
            }
        }
        set_changed_text(objects.bt_l1_lbl, cs);
        set_changed_text_color(objects.bt_l1_lbl, lv_color_hex(UI_HEX_GREEN));
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        set_hidden(objects.bt_l2_lbl, !m->bt_bonded);   /* "Bonded" */
#else
        set_hidden(objects.bt_l2_lbl, true);
#endif
        set_hidden(objects.bt_prog, true);
    } else {
        /* File transfer (bt_status_t.xfer_*): direction arrow and the file's name, the sizes, the real percent.
         * Arrows as on the USB screen: down = out of the recorder (to the phone), up = into it. */
        if (lv_label_get_long_mode(objects.bt_l1_lbl) != LV_LABEL_LONG_DOT) {
            lv_label_set_long_mode(objects.bt_l1_lbl, LV_LABEL_LONG_DOT);   /* a long name ends in "..." */
        }
        char ns[32], sz[36];
        lv_snprintf(ns, sizeof(ns), "%s %s", m->bt_xfer_up ? "\xE2\x96\xB2" : "\xE2\x96\xBC", m->bt_xfer_name);
        set_changed_text(objects.bt_l1_lbl, ns);
        set_changed_text_color(objects.bt_l1_lbl, lv_color_hex(UI_HEX_TEXT));
        bt_xfer_sizes(sz, (int)sizeof(sz), m->bt_xfer_done, m->bt_xfer_total);
        set_changed_text(objects.bt_l2_lbl, sz);
        set_changed_text_color(objects.bt_l2_lbl, lv_color_hex(UI_HEX_TEXT));
        set_hidden(objects.bt_l2_lbl, false);
        set_hidden(objects.bt_prog, m->bt_xfer_total == 0u);   /* upload: size unknown, no bar */
        set_changed_bar_value(objects.bt_prog, (int32_t)(m->bt_pct > 100u ? 100u : m->bt_pct));
    }
}

static void bind_charge(const ui_model_t *m)
{
    uint8_t lang = m->cfg.lang;
    bind_status_bar(objects.chg_bar, objects.chg_bar_ic, objects.chg_bar_l, objects.chg_bar_sub,
                    objects.chg_bar_r, objects.chg_bar_hp, objects.chg_batt,
                    objects.chg_batt_fill, objects.chg_batt_nub,
                    m, UI_COL_BAR, UI_COL_GREEN, UI_ICON_NONE, UI_COL_TEXT, ui_tr_lang(lang, UI_STR_CHARGING), NULL, NULL, 0);
    char bp[16];
    lv_snprintf(bp, sizeof(bp), "+ %u%%", (unsigned)m->batt_pct);
    set_changed_text(objects.chg_pct_lbl, bp);
    set_changed_text(objects.chg_footer, ui_tr_lang(lang, UI_STR_CHARGE_FOOTER));
}

/* =========================================================================
 * Public Screen Render Entrypoint
 * ========================================================================= */
static enum ScreensEnum map_eez_screen(ui_screen_id_t scr, const ui_model_t *m)
{
    switch (scr) {
    case UI_SCR_HOME:     return SCREEN_ID_HOME;
    case UI_SCR_REC:      return (!m->sd_ok || m->rec_stopped) ? SCREEN_ID_REC_ERR : SCREEN_ID_REC;
    case UI_SCR_SAVED:    return SCREEN_ID_SAVED;
    case UI_SCR_FILES:    return (m->file_count <= 0 || !m->files) ? SCREEN_ID_FILES_EMPTY :
                                 focused_cover(m) ? SCREEN_ID_ALBUM : SCREEN_ID_FILES;
    case UI_SCR_PLAYER:   return (m->play_has_transcript && !m->player_hide_cwx) ? SCREEN_ID_PLAYER_TR : SCREEN_ID_PLAYER;
    case UI_SCR_DELETE:   return SCREEN_ID_DELETE_CONFIRM;
    case UI_SCR_SETTINGS: return SCREEN_ID_SETTINGS;
    case UI_SCR_ABOUT:    return SCREEN_ID_ABOUT;
    case UI_SCR_USB:      return SCREEN_ID_USB;
    case UI_SCR_BT:       return SCREEN_ID_BT;
    case UI_SCR_CHARGE:   return SCREEN_ID_CHARGE;
    case UI_SCR_POWER:    return SCREEN_ID_POWER;
#if OPENFW_LOGS
    case UI_SCR_DEBUG:
    case UI_SCR_HSPROBE:  return SCREEN_ID_ABOUT;
#endif
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    case UI_SCR_LIST:     return SCREEN_ID_SETTINGS;
#endif
    case UI_SCR_OFF:
    default:              return SCREEN_ID_OFF;
    }
}

/* Navigation depth: entering a deeper screen pushes FORWARD, a shallower one
 * BACK. Event screens (REC, SAVED, USB, BT) sit deepest so they always slide
 * in from the right and slide back out. -1 = never animated (boot, screen
 * off/wake, power-off hold, charge). */
static int nav_depth(enum ScreensEnum id)
{
    switch (id) {
    case SCREEN_ID_HOME:           return 0;
    case SCREEN_ID_ALBUM:
    case SCREEN_ID_FILES:
    case SCREEN_ID_FILES_EMPTY:
    case SCREEN_ID_SETTINGS:       return 1;
    case SCREEN_ID_PLAYER:
    case SCREEN_ID_PLAYER_TR:
    case SCREEN_ID_ABOUT:          return 2;
    case SCREEN_ID_DELETE_CONFIRM: return 3;
    case SCREEN_ID_REC:
    case SCREEN_ID_REC_ERR:        return 4;
    case SCREEN_ID_SAVED:          return 5;
    case SCREEN_ID_USB:
    case SCREEN_ID_BT:             return 6;
    default:                       return -1;
    }
}

/* Variants of one page swap in place (list <-> empty list, rec <-> rec error,
 * player <-> player with transcript). */
static enum ScreensEnum nav_family(enum ScreensEnum id)
{
    switch (id) {
    case SCREEN_ID_ALBUM:
    case SCREEN_ID_FILES_EMPTY: return SCREEN_ID_FILES;
    case SCREEN_ID_PLAYER_TR:   return SCREEN_ID_PLAYER;
    case SCREEN_ID_REC_ERR:     return SCREEN_ID_REC;
    default:                    return id;
    }
}

_Static_assert(UI_NAV_FORWARD == UI_TRANSITION_FORWARD && UI_NAV_BACK == UI_TRANSITION_BACK,
               "UI_NAV_* must match ui_transition_t");
static uint8_t s_nav_seq_seen;

static ui_transition_t nav_transition(enum ScreensEnum from, enum ScreensEnum to)
{
    int d_from = nav_depth(from);
    int d_to = nav_depth(to);
    if (d_from < 0 || d_to < 0 || nav_family(from) == nav_family(to)) {
        return UI_TRANSITION_NONE;
    }
    return d_to < d_from ? UI_TRANSITION_BACK : UI_TRANSITION_FORWARD;
}

void ui_render_screen_sync(ui_screen_id_t scr, const ui_model_t *m)
{
    if (!m) return;
    uint8_t lang = m->cfg.lang;
    ui_port_init();
#ifndef OPENFW_HOST_MMIO
    uint64_t t_start = us_timer_now();
    g_ui_last_blit_us = 0u;
#endif

    enum ScreensEnum target = map_eez_screen(scr, m);
    bool entering = target != s_active_eez_scr;
    /* A new nav_seq (folder enter/leave) pushes even within one page family;
     * plain refreshes, cursor moves and reloads keep nav_seq and never animate. */
    bool nav = m->nav_seq != s_nav_seq_seen;
    s_nav_seq_seen = m->nav_seq;
    if (nav && (m->nav_dir == UI_NAV_FORWARD || m->nav_dir == UI_NAV_BACK) &&
        (!entering || nav_family(s_active_eez_scr) == nav_family(target))) {
        ui_transition((ui_transition_t)m->nav_dir);
        /* Force a flush even if nothing changed, so the push starts now. */
        if (!entering && lv_screen_active()) lv_obj_invalidate(lv_screen_active());
    } else if (entering) {
        ui_transition(nav_transition(s_active_eez_scr, target));
    }
    if (entering) {
        /* loadScreen() frees the previous screen; clear cached pointers in case TLSF reuses the address. */
        s_home_bound_view  = NULL;
        s_home_bound_strip = NULL;
    }
    loadScreen(target);
    s_active_eez_scr = target;

    switch (target) {
    case SCREEN_ID_HOME:           bind_home(m, entering); break;
    case SCREEN_ID_REC:            bind_rec(m, entering); break;
    case SCREEN_ID_REC_ERR:        bind_rec_err(m); break;
    case SCREEN_ID_SAVED:          bind_saved(m); break;
    case SCREEN_ID_ALBUM:          bind_album(m); break;
    case SCREEN_ID_FILES:          bind_files(m); break;
    case SCREEN_ID_FILES_EMPTY:
        bind_status_bar(objects.files_e_bar, objects.files_e_bar_ic, objects.files_e_bar_l, objects.files_e_bar_sub,
                        objects.files_e_bar_r, objects.files_e_bar_hp, objects.files_e_batt,
                        objects.files_e_batt_fill, objects.files_e_batt_nub,
                        m, UI_COL_FILES_BG, UI_COL_TEXT, UI_ICON_FILES, UI_COL_FILES, ui_tr_lang(lang, UI_STR_FILES), NULL, NULL, 0);
        set_changed_text(objects.files_empty_title, ui_tr_lang(lang, UI_STR_NO_RECORDINGS));
        set_changed_text(objects.files_empty_foot, ui_tr_lang(lang, UI_STR_SLIDE_REC_RECORD));
        break;
    case SCREEN_ID_PLAYER:
    case SCREEN_ID_PLAYER_TR:      bind_player(m, entering); break;
    case SCREEN_ID_DELETE_CONFIRM: bind_delete(m); break;
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    case SCREEN_ID_SETTINGS:       if (scr == UI_SCR_LIST) bind_list(m); else bind_settings(m); break;
#else
    case SCREEN_ID_SETTINGS:       bind_settings(m); break;
#endif
    case SCREEN_ID_ABOUT:
#if OPENFW_LOGS
        if (scr == UI_SCR_DEBUG) bind_debug(m);
        else if (scr == UI_SCR_HSPROBE) bind_hsprobe(m);
        else
#endif
        bind_about(m);
        break;
    case SCREEN_ID_USB:            bind_usb(m); break;
    case SCREEN_ID_BT:             bind_bt(m); break;
    case SCREEN_ID_CHARGE:         bind_charge(m); break;
    case SCREEN_ID_POWER:
        set_changed_text_static(objects.pwr_title, ui_tr_lang(lang, UI_STR_POWER_OFF));
        set_changed_text_static(objects.pwr_sub,
                                ui_tr_lang(lang, m->power_hold_pct == 100u ? UI_STR_POWERING_OFF : UI_STR_KEEP_HOLD_PWR));
        set_changed_bar_value(objects.pwr_hold_bar, (int32_t)m->power_hold_pct);
        ui_toast_update(NULL, 0u);
        ui_port_render_now();
        return;
    case SCREEN_ID_OFF:
    default:
        ui_toast_update(NULL, 0u);
        ui_port_render_now();
        return;
    }

    ui_toast_update(m->toast_msg, m->toast_col);
#ifndef OPENFW_HOST_MMIO
    uint64_t t_mid = us_timer_now();
    g_ui_last_load_us = (uint32_t)(t_mid - t_start);
#endif
    ui_port_render_now();
#ifndef OPENFW_HOST_MMIO
    g_ui_last_draw_us = (uint32_t)(us_timer_now() - t_mid);
    if (g_ui_frames == 0u) {
        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);
        g_ui_heap_used = (uint32_t)(mon.total_size - mon.free_size);
    }
#endif
    if (ui_port_is_animating()) ui_port_task_handler();
}
