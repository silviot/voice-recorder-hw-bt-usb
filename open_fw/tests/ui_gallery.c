/*
 * UI gallery and text-fit audit for the Zirmeto OpenFW 160x80 UI (host program).
 *
 * Renders UI states in every language with the real firmware UI code (ui_screens.c, ui_theme.c, the EEZ
 * screens, lcd_st7735s.c behind the LCD mock) and, for every state:
 *   - optionally writes the panel as a 160x80 PPM (tools/ui_gallery_sheets.py turns them into contact sheets);
 *   - walks the LVGL object tree and reports every visible label whose text does not fit (see audit_label()).
 *
 *   ui_gallery <out_dir> [--langs EN,IT,...|all|none] [--check]
 *
 * --langs picks the languages that get screenshots (default EN); the audit always covers all 18 languages and is
 * written to <out_dir>/audit.tsv, with every text / background colour pair and its contrast ratio in
 * <out_dir>/contrast.tsv. --check makes the exit status 1 when the audit has findings.
 *
 * State tags that end in "_long" hold deliberately long user data (file, book and device names). Truncation with
 * "..." is the expected result there, so DOT / ELLIPSIS are not findings in those states; everything else is.
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board_config.h"
#include "openfw.h"
#include "openfw_ui.h"
#include "openfw_i18n.h"
#include "openfw_i18n_bt.h"
#include "ui_port.h"
#include "ui_theme.h"
#include "eez/screens.h"
#include "src/widgets/label/lv_label_private.h"
#include "src/misc/lv_text_private.h"
#include "src/misc/lv_area_private.h"

#define LABEL_DOT_END_INV 0xFFFFFFFFu   /* lv_label.c: LV_LABEL_DOT_END_INV (not exported) */

#if !(defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID)
#error "ui_gallery.c renders the BT=1 UI: build with -DOPENFW_BT_BLUEDROID=1"
#endif

#include "ui_lcd_mock.h"

static const char *const k_lang_tag[UI_LANG_COUNT] = {
    "EN", "IT", "FR", "ES", "DE", "NL", "DA", "PL", "SK", "SL", "SV", "FI", "CS", "ET", "HU", "BG", "RO", "RU"
};

static const char *g_out_dir = ".";
static FILE       *g_audit;
static int         g_shot_no;
static unsigned    g_states;
static unsigned    g_findings;       /* unique (language, kind, text) */

/* ---------------------------------------------------------------------------------------------------------------
 * Screenshots
 * ------------------------------------------------------------------------------------------------------------- */
static void settle(void)
{
    for (int frame = 0; frame < 30; frame++) {      /* past the 160 ms screen push and the Home scroll */
        s_now += 16u;
        ui_port_task_handler();
    }
    ui_port_render_now();
}

static void write_shot(const char *lang, const char *tag)
{
    char path[640];
    snprintf(path, sizeof(path), "%s/%03d_%s_%s.ppm", g_out_dir, g_shot_no++, lang, tag);
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        perror(path);
        exit(2);
    }
    fprintf(fp, "P6\n160 80\n255\n");
    for (int y = 0; y < 80; y++) {
        for (int x = 0; x < 160; x++) {
            uint8_t rgb[3];
            rgb565_to_rgb888(g_fb[y][x], &rgb[0], &rgb[1], &rgb[2]);
            fwrite(rgb, 1, 3, fp);
        }
    }
    fclose(fp);
}

/* ---------------------------------------------------------------------------------------------------------------
 * Audit
 * ------------------------------------------------------------------------------------------------------------- */
#define SEEN_CAP 8192u
static uint32_t g_seen[SEEN_CAP];

static int seen_before(const char *lang, const char *kind, const char *txt)
{
    uint32_t h = 2166136261u;
    for (const char *s = lang; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    for (const char *s = kind; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    for (const char *s = txt; *s; s++)  h = (h ^ (uint8_t)*s) * 16777619u;
    if (h == 0u) h = 1u;
    for (uint32_t i = h % SEEN_CAP, n = 0u; n < SEEN_CAP; i = (i + 1u) % SEEN_CAP, n++) {
        if (g_seen[i] == h) return 1;
        if (g_seen[i] == 0u) {
            g_seen[i] = h;
            return 0;
        }
    }
    return 0;
}

static void finding(const char *lang, const char *tag, const char *kind, const char *detail, const char *txt)
{
    fprintf(g_audit, "%s\t%s\t%s\t%s\t%s\n", lang, tag, kind, detail, txt);
    if (!seen_before(lang, kind, txt)) {
        g_findings++;
        printf("  %-3s %-9s %-26s %-22s \"%s\"\n", lang, kind, tag, detail, txt);
    }
}

static int has_suffix(const char *s, const char *suffix)
{
    size_t n = strlen(s), k = strlen(suffix);
    return n >= k && strcmp(s + n - k, suffix) == 0;
}

/* The text is a whole firmware string (so a trailing "..." is the string's own, not a truncation). */
static int is_whole_i18n_string(uint8_t lang, const char *txt)
{
    for (int id = 0; id < (int)UI_STR_COUNT; id++) {
        if (strcmp(ui_tr_lang(lang, (ui_str_id_t)id), txt) == 0) return 1;
    }
    for (int id = 0; id < (int)UI_BT_STR_COUNT; id++) {
        if (strcmp(ui_tr_bt_lang(lang, (ui_bt_str_id_t)id), txt) == 0) return 1;
    }
    return 0;
}

static int under(lv_obj_t *o, lv_obj_t *ancestor)
{
    if (!ancestor) return 0;
    for (lv_obj_t *p = o; p; p = lv_obj_get_parent(p)) {
        if (p == ancestor) return 1;
    }
    return 0;
}

/* Text contrast: every (text colour, colour behind it, font) pair the UI shows, with the WCAG 2 contrast ratio.
 * The colour behind a text is read back from the rendered panel: the most frequent pixel in the text's ink box
 * that is not the text colour itself. */
typedef struct {
    uint16_t fg, bg;
    uint8_t  font;                  /* 0 sm, 1 md, 2 lg */
    uint32_t count;
    char     lang[4], tag[40], txt[48];
} contrast_pair_t;
#define CONTRAST_CAP 256
/* WCAG 2 AA: 4.5:1 for text, 3:1 for large text (ui_font_lg, 22 px bold). Computed from the palette's sRGB values:
 * a floor for legibility, not a measurement of the TFT. */
#ifndef CONTRAST_MIN
#define CONTRAST_MIN        4.5
#endif
#ifndef CONTRAST_MIN_LARGE
#define CONTRAST_MIN_LARGE  3.0
#endif
static contrast_pair_t g_contrast[CONTRAST_CAP];
static int             g_contrast_n;

static double srgb_lin(unsigned c8)
{
    double c = (double)c8 / 255.0;
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static double rel_luminance(uint16_t c565)
{
    uint8_t r, g, b;
    rgb565_to_rgb888(c565, &r, &g, &b);
    return 0.2126 * srgb_lin(r) + 0.7152 * srgb_lin(g) + 0.0722 * srgb_lin(b);
}

static double contrast_ratio(uint16_t a, uint16_t b)
{
    double la = rel_luminance(a), lb = rel_luminance(b);
    return la > lb ? (la + 0.05) / (lb + 0.05) : (lb + 0.05) / (la + 0.05);
}

static void note_contrast(lv_obj_t *o, const lv_font_t *font, const lv_area_t *ink, const char *lang, const char *tag,
                          const char *txt)
{
    struct { uint16_t c; uint32_t n; } hist[96];
    int hn = 0;
    for (int y = ink->y1; y <= ink->y2; y++) {
        for (int x = ink->x1; x <= ink->x2; x++) {
            uint16_t c = g_fb[y][x];
            int k = 0;
            while (k < hn && hist[k].c != c) k++;
            if (k == hn) {
                if (hn == 96) continue;
                hist[hn].c = c;
                hist[hn].n = 0u;
                hn++;
            }
            hist[k].n++;
        }
    }
    uint16_t fg = lv_color_to_u16(lv_obj_get_style_text_color(o, LV_PART_MAIN));
    int best = -1;
    for (int k = 0; k < hn; k++) {
        if (hist[k].c != fg && (best < 0 || hist[k].n > hist[best].n)) best = k;
    }
    if (best < 0) return;
    uint16_t bg = hist[best].c;
    uint8_t fid = (font == &ui_font_lg) ? 2u : (font == &ui_font_md) ? 1u : 0u;
    int i = 0;
    while (i < g_contrast_n && !(g_contrast[i].fg == fg && g_contrast[i].bg == bg && g_contrast[i].font == fid)) i++;
    if (i == g_contrast_n) {
        if (g_contrast_n == CONTRAST_CAP) return;
        contrast_pair_t *cp = &g_contrast[g_contrast_n++];
        memset(cp, 0, sizeof(*cp));
        cp->fg = fg;
        cp->bg = bg;
        cp->font = fid;
        snprintf(cp->lang, sizeof(cp->lang), "%s", lang);
        snprintf(cp->tag, sizeof(cp->tag), "%s", tag);
        snprintf(cp->txt, sizeof(cp->txt), "%.40s", txt);
    }
    g_contrast[i].count++;
}

/* Glyph ink boxes of the labels on the screen, for the OVERLAP check. */
typedef struct {
    const char *txt;
    int         first, count;    /* g_glyph[first .. first + count) */
} ink_label_t;
#define INK_LABEL_CAP 64
#define INK_GLYPH_CAP 4096
static ink_label_t g_ink[INK_LABEL_CAP];
static int         g_ink_n;
static lv_area_t   g_glyph[INK_GLYPH_CAP];
static int         g_glyph_n;

/* One visible label. Findings:
 *   MISSING    a character has no glyph in the label's font
 *   CLIP       LONG_CLIP label, text wider than the label: cut at the edge with no "..."
 *   DOT        LVGL dotted the text (LONG_DOT)                           } not in "_long" states
 *   ELLIPSIS   the presenter cut the text (trunc_utf8_px) with "..."     }
 *   WRAPCUT    LONG_WRAP label, the text wraps to more lines than the label shows
 *   PARENTCUT  the text is inside its label but an ancestor (or the panel edge) cuts it
 *   VCUT       rows of glyph ink lost above/below: top=, bot=, and base= rows lost from letters without descender
 *   OVERLAP    glyphs of two labels on the screen touch the same pixels
 *   TOOLONG    a toast text longer than ui_model_t.toast_msg (set_toast())
 *   CONTRAST   a text colour too close to the colour behind it (contrast.tsv lists every pair)
 */
static void audit_label(lv_obj_t *o, uint8_t lang, const char *tag, int on_screen)
{
    const char *L = k_lang_tag[lang];
    lv_label_t *lb = (lv_label_t *)o;
    const char *txt = lv_label_get_text(o);
    if (!txt || txt[0] == '\0') return;

    const lv_font_t *font = lv_obj_get_style_text_font(o, LV_PART_MAIN);
    int32_t ls  = lv_obj_get_style_text_letter_space(o, LV_PART_MAIN);
    int32_t lsp = lv_obj_get_style_text_line_space(o, LV_PART_MAIN);
    int32_t lh  = lv_font_get_line_height(font);
    lv_area_t a;
    lv_obj_get_content_coords(o, &a);
    int32_t cw = lv_area_get_width(&a), ch = lv_area_get_height(&a);

    /* What is left of the label after its ancestors and the panel clipped it. */
    lv_area_t clip = { 0, 0, 159, 79 };
    lv_area_t own;
    lv_obj_get_coords(o, &own);
    if (!_lv_area_intersect(&clip, &clip, &own)) return;
    for (lv_obj_t *p = lv_obj_get_parent(o); p; p = lv_obj_get_parent(p)) {
        if (lv_obj_has_flag(p, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) continue;
        lv_area_t pa;
        lv_obj_get_coords(p, &pa);
        if (!_lv_area_intersect(&clip, &clip, &pa)) return;      /* scrolled or laid out of view */
    }

    lv_point_t one, wrapped;
    lv_text_get_size(&one, txt, font, ls, lsp, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&wrapped, txt, font, ls, lsp, cw, LV_TEXT_FLAG_NONE);
    lv_label_long_mode_t mode = lv_label_get_long_mode(o);
    int long_state = has_suffix(tag, "_long");
    char detail[64];

    snprintf(detail, sizeof(detail), "%d px in %d", (int)one.x, (int)cw);
    if (mode == LV_LABEL_LONG_DOT && lb->dot_end != LABEL_DOT_END_INV) {
        if (!long_state) finding(L, tag, "DOT", detail, txt);
    } else if (mode == LV_LABEL_LONG_CLIP && one.x > cw) {
        finding(L, tag, "CLIP", detail, txt);
    } else if (mode == LV_LABEL_LONG_WRAP && wrapped.y > lh && wrapped.y > ch) {
        finding(L, tag, "WRAPCUT", detail, txt);
    } else if (!long_state && has_suffix(txt, "...") && !is_whole_i18n_string(lang, txt)) {
        finding(L, tag, "ELLIPSIS", detail, txt);
    }

    /* Glyph ink of the first line. */
    int32_t tw = one.x < cw ? one.x : cw;
    int32_t tx1 = a.x1;
    lv_text_align_t al = lv_obj_get_style_text_align(o, LV_PART_MAIN);
    if (mode != LV_LABEL_LONG_WRAP || wrapped.y <= lh) {
        if (al == LV_TEXT_ALIGN_CENTER)     tx1 = a.x1 + (cw - tw) / 2;
        else if (al == LV_TEXT_ALIGN_RIGHT) tx1 = a.x2 - tw + 1;
    }
    int32_t tx2 = tx1 + tw - 1;
    int32_t base_row = a.y1 + lh - font->base_line;   /* first row below the baseline */
    int32_t ink_top = INT32_MAX, ink_bot = INT32_MIN, base_bot = INT32_MIN;
    int     glyph_first = g_glyph_n;
    int32_t pen_x = tx1;
    for (uint32_t i = 0u; txt[i] != '\0' && txt[i] != '\n';) {
        uint32_t cp = lv_text_encoded_next(txt, &i);
        uint32_t i_next = i;
        uint32_t cp_next = (txt[i] != '\0' && txt[i] != '\n') ? lv_text_encoded_next(txt, &i_next) : 0u;
        lv_font_glyph_dsc_t gd;
        if (!lv_font_get_glyph_dsc(font, &gd, cp, cp_next)) {
            snprintf(detail, sizeof(detail), "U+%04X", (unsigned)cp);
            finding(L, tag, "MISSING", detail, txt);
            continue;
        }
        int32_t gx = pen_x + gd.ofs_x;
        pen_x += (int32_t)gd.adv_w + ls;
        if (gd.box_h == 0u || gd.box_w == 0u) continue;
        int32_t top = base_row - gd.ofs_y - (int32_t)gd.box_h, bot = base_row - gd.ofs_y - 1;
        if (top < ink_top) ink_top = top;
        if (bot > ink_bot) ink_bot = bot;
        if (gd.ofs_y >= 0 && base_row - 1 > base_bot) base_bot = base_row - 1;
        if (on_screen && g_glyph_n < INK_GLYPH_CAP && gx <= tx2) {
            g_glyph[g_glyph_n++] = (lv_area_t){ gx, top, gx + (int32_t)gd.box_w - 1, bot };
        }
    }
    if (ink_bot == INT32_MIN) return;

    if (tx1 < clip.x1 || tx2 > clip.x2) {
        snprintf(detail, sizeof(detail), "x %d..%d in %d..%d", (int)tx1, (int)tx2, (int)clip.x1, (int)clip.x2);
        finding(L, tag, "PARENTCUT", detail, txt);
    }
    /* A toast covers part of the screen under it: only the toast's own text is measured in those states. */
    if (!(on_screen && strncmp(tag, "toast_", 6) == 0)) {
        /* one pixel around the ink too: a solid icon glyph leaves little background inside its own box */
        lv_area_t vis = { tx1 - 1, ink_top - 1, tx2 + 1, ink_bot + 1 };
        lv_area_t panel = { 0, 0, 159, 79 };
        const lv_area_t *limit = under(o, objects.ptr_viewport) ? &clip : &panel;
        if (_lv_area_intersect(&vis, &vis, limit)) note_contrast(o, font, &vis, L, tag, txt);
    }
    /* The transcript lines scroll under their viewport on purpose. */
    if (!under(o, objects.ptr_viewport)) {
        int cut_top = ink_top < clip.y1 ? (int)(clip.y1 - ink_top) : 0;
        int cut_bot = ink_bot > clip.y2 ? (int)(ink_bot - clip.y2) : 0;
        int cut_base = base_bot > clip.y2 ? (int)(base_bot - clip.y2) : 0;
        if (cut_top || cut_bot) {
            snprintf(detail, sizeof(detail), "top=%d bot=%d base=%d", cut_top, cut_bot, cut_base);
            finding(L, tag, "VCUT", detail, txt);
        }
        if (on_screen && g_ink_n < INK_LABEL_CAP) {
            g_ink[g_ink_n++] = (ink_label_t){ txt, glyph_first, g_glyph_n - glyph_first };
        }
    }
}

static int labels_touch(const ink_label_t *p, const ink_label_t *q)
{
    for (int i = 0; i < p->count; i++) {
        for (int j = 0; j < q->count; j++) {
            lv_area_t x;
            if (_lv_area_intersect(&x, &g_glyph[p->first + i], &g_glyph[q->first + j])) return 1;
        }
    }
    return 0;
}

static void audit_tree(lv_obj_t *o, uint8_t lang, const char *tag, int on_screen)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_check_type(o, &lv_label_class)) audit_label(o, lang, tag, on_screen);
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0u; i < n; i++) audit_tree(lv_obj_get_child(o, (int32_t)i), lang, tag, on_screen);
}

static void audit(uint8_t lang, const char *tag)
{
    lv_obj_update_layout(lv_screen_active());
    g_ink_n = 0;
    g_glyph_n = 0;
    audit_tree(lv_screen_active(), lang, tag, 1);
    for (int i = 0; i < g_ink_n; i++) {
        for (int j = i + 1; j < g_ink_n; j++) {
            if (labels_touch(&g_ink[i], &g_ink[j])) {
                char both[200];
                snprintf(both, sizeof(both), "%s | %s", g_ink[i].txt, g_ink[j].txt);
                finding(k_lang_tag[lang], tag, "OVERLAP", "", both);
            }
        }
    }
    audit_tree(lv_layer_top(), lang, tag, 0);
}

/* ---------------------------------------------------------------------------------------------------------------
 * UI states
 * ------------------------------------------------------------------------------------------------------------- */
static ui_spectrogram_t g_spec;
static ui_model_t       g_base;
static uint32_t         g_snap_mask = 1u;

static const ui_file_entry_t k_recs[5] = {
    { .filename = "REC_0043.wav", .dt = { 2026, 11, 20, 5, 14, 32, 0 }, .duration_sec = 192, .resume_sec = 65,
      .unplayed = 1, .has_transcript = 1, .channels = 2, .in_record_dir = 1 },
    { .filename = "REC_0042.wav", .dt = { 2026, 11, 20, 5, 9, 5, 0 }, .duration_sec = 1475,
      .has_transcript = 1, .channels = 2, .in_record_dir = 1 },
    { .filename = "REC_0041.wav", .dt = { 2026, 11, 19, 4, 18, 47, 0 }, .duration_sec = 38,
      .unplayed = 1, .channels = 1, .in_record_dir = 1 },
    { .filename = "REC_0040.wav", .dt = { 2026, 11, 16, 1, 8, 2, 0 }, .duration_sec = 4530,
      .channels = 2, .in_record_dir = 1 },
    { .filename = "REC_0039.wav", .dt = { 2026, 9, 3, 4, 8, 2, 0 }, .duration_sec = 39600,
      .channels = 2, .in_record_dir = 1 },
};
static const ui_file_entry_t k_recs_long[3] = {
    { .filename = "Interview with the harbour master.wav", .dt = { 2025, 12, 30, 2, 8, 2, 0 }, .duration_sec = 245,
      .unplayed = 1, .channels = 2, .in_record_dir = 1 },
    { .filename = "Board meeting 2026-11 budget review.wav", .dt = { 2026, 11, 2, 1, 9, 0, 0 }, .duration_sec = 7300,
      .has_transcript = 1, .channels = 2, .in_record_dir = 1 },
    { .filename = "Field notes", .is_dir = 1, .duration_sec = 12, .in_record_dir = 1 },
};
static const ui_file_entry_t k_books_root[6] = {
    { .filename = "R. L. Stevenson", .is_header = 1 },
    { .filename = "Jekyll and Hyde", .is_dir = 1, .duration_sec = 10, .resume_sec = 3, .mark = UI_MARK_PLAY },
    { .filename = "Treasure_Island", .is_dir = 1, .duration_sec = 34, .mark = UI_MARK_DONE },
    { .filename = "Italo Calvino", .is_header = 1 },
    { .filename = "Il barone rampante", .is_dir = 1, .duration_sec = 30, .parent_hdr_idx = 3 },
    { .filename = "Other", .is_header = 1, .loose_root = 1 },
};
static const ui_file_entry_t k_books_root_long[3] = {
    { .filename = "Robert Louis Balfour Stevenson", .is_header = 1 },
    { .filename = "Strange Case of Dr Jekyll and Mr Hyde", .is_dir = 1, .duration_sec = 10, .resume_sec = 3,
      .mark = UI_MARK_PLAY },
    { .filename = "Strange Case of Dr Jekyll - radio play", .is_dir = 1, .duration_sec = 4 },
};
static const ui_file_entry_t k_chapters[4] = {
    { .filename = "01 Story of the Door.wav", .duration_sec = 1310, .mark = UI_MARK_DONE, .title_off = 3, .channels = 1 },
    { .filename = "02 Search for Hyde.wav", .duration_sec = 1622, .mark = UI_MARK_DONE, .title_off = 3, .channels = 1 },
    { .filename = "03 Jekyll at Ease.wav", .duration_sec = 560, .resume_sec = 211, .mark = UI_MARK_PLAY, .title_off = 3,
      .channels = 1 },
    { .filename = "04 The Carew Case.wav", .duration_sec = 4500, .title_off = 3, .channels = 1 },
};
static const ui_file_entry_t k_chapters_long[3] = {
    { .filename = "03 Dr Jekyll Was Quite at Ease.wav", .duration_sec = 560, .resume_sec = 211, .mark = UI_MARK_PLAY,
      .title_off = 3, .channels = 1 },
    { .filename = "04 The Carew Murder Case.wav", .duration_sec = 900, .title_off = 3, .channels = 1 },
    { .filename = "05 Incident of the Letter.wav", .duration_sec = 800, .title_off = 3, .channels = 1 },
};
static const ui_file_entry_t k_music_root[5] = {
    { .filename = "Shuffle", .mark = UI_MARK_SHUFFLE, .duration_sec = 248 },
    { .filename = "Ensemble de D\xC3\xA9mo", .is_header = 1 },
    { .filename = "R\xC3\xA9p\xC3\xA8te en A", .is_dir = 1, .duration_sec = 7, .parent_hdr_idx = 1 },
    { .filename = "Other", .is_header = 1, .loose_root = 1 },
    { .filename = "Loose tracks", .is_dir = 1, .loose_root = 1, .duration_sec = 12 },
};

static void init_base(void)
{
    ui_spec_reset(&g_spec);
    for (int col = 0; col < 144; col++) {
        int16_t pcm[128];
        float f0  = 300.0f + 900.0f * (0.5f + 0.5f * sinf((float)col * 0.11f));
        float amp = ((col % 28) < 20) ? 14000.0f : 800.0f;
        for (int i = 0; i < 128; i++) {
            float t = (float)i / 16000.0f;
            float s = sinf(6.2831853f * f0 * t) * 0.6f + sinf(6.2831853f * (f0 * 2.0f) * t) * 0.3f;
            pcm[i] = (int16_t)(s * amp);
        }
        ui_spec_push_pcm(&g_spec, pcm, 128u, 1u, 0);
        if (col == 60 || col == 112) ui_spec_drop_marker(&g_spec);
    }

    ui_model_t *b = &g_base;
    memset(b, 0, sizeof(*b));
    ui_settings_defaults(&b->cfg);
    b->now         = (rtc_datetime_t){ 2026, 11, 20, 5, 14, 32, 0 };
    b->batt_pct    = 72;
    b->batt_mv     = 3920;
    b->sd_ok       = 1;
    b->sd_total_mb = 59596;
    b->sd_free_sec = 18u * 3600u + 20u * 60u;
    strcpy(b->bt_name, "Zirmeto_1D");
    b->home_focus      = 1;
    b->has_last        = 1;
    b->last_file       = k_recs[0];
    b->files           = k_recs;
    b->file_count      = 5;
    b->rec_count_valid = 1;
    b->rec_count       = 5;
    b->spec            = &g_spec;
    b->bt_auto_sync    = 1;
    b->bt_auto_off     = 2;
    b->rec_sec         = 13u * 60u + 21u;
    b->rec_blink       = 1;
    b->rec_vu_l        = 68;
    b->rec_vu_r        = 62;
    b->rec_peak_l      = 82;
    b->rec_peak_r      = 74;
    strcpy(b->rec_filename, "REC_0043.wav");
    b->saved_sec      = 754;
    b->saved_channels = 2;
    b->saved_frac_pct = 65;
    b->saved_dt       = b->now;
    strcpy(b->saved_filename, "REC_0043.wav");
    b->play_file     = k_recs[0];
    b->play_pos_sec  = 120;
    b->play_vu_l     = 55;
    b->play_vu_r     = 48;
    b->play_has_prev = 1;
    b->play_has_next = 1;
    b->usb_tx_bytes  = 14800000ull;
    b->usb_rx_bytes  = 262144ull;
    b->set_edit_h    = 14;
    b->set_edit_m    = 32;
}

static void show(ui_screen_id_t scr, const ui_model_t *m, const char *tag)
{
    uint8_t lang = m->cfg.lang;
    ui_i18n_set_lang(lang);
    ui_render_screen(scr, m);
    settle();
    audit(lang, tag);
    g_states++;
    if ((g_snap_mask >> lang) & 1u) write_shot(k_lang_tag[lang], tag);
}

static void tr_model(ui_model_t *m)
{
    m->play_has_transcript   = 1;
    m->play_pos_sec          = 28;
    m->play_pos_ms           = 28400u;
    m->play_dur_ms           = 64783u;
    m->play_file             = k_recs[1];
    m->play_file.duration_sec = 65u;
    m->tr_speaker            = 3u;
    m->tr_speaker_color      = UI_COL_SPEAKER_4;
    strcpy(m->tr_speaker_name, "Earl Maize");
    m->tr_lines[0] = (cwx_tr_slot_t){ 0, UI_COL_SPEAKER_3, 2u, 1u, .text = "Okay, we call loss of" };
    m->tr_lines[1] = (cwx_tr_slot_t){ 1, UI_COL_SPEAKER_4, 3u, 1u, .text = "left, but just heard" };
    m->tr_lines[2] = (cwx_tr_slot_t){ 2, UI_COL_SPEAKER_4, 3u, 0u, .text = "the signal from the" };
    m->tr_lines[3] = (cwx_tr_slot_t){ 3, UI_COL_SPEAKER_4, 3u, 0u, .text = "spacecraft is gone," };
    m->tr_lines[4] = (cwx_tr_slot_t){ 4, UI_COL_SPEAKER_4, 3u, 0u, .text = "and within the next" };
    m->tr_lines[5] = (cwx_tr_slot_t){ 5, UI_COL_SPEAKER_4, 3u, 0u, .text = "forty-five seconds," };
    m->tr_top_line_id = 1;
    m->tr_active_slot = 2;
    m->tr_spoken_len  = 10u;
    m->tr_word_start  = 4u;
    m->tr_word_len    = 6u;
}

static void library_model(ui_model_t *m)
{
    m->books_count        = 3;
    m->books_authors      = 2;
    m->music_count        = 2;
    m->music_albums       = 21;
    m->music_tracks       = 248;
    m->books_resume_idx   = 3;
    m->books_resume_total = 10;
    strcpy(m->books_resume_title, "Jekyll and Hyde");
    m->music_resume_idx   = 4;
    m->music_resume_total = 7;
    strcpy(m->music_resume_title, "R\xC3\xA9p\xC3\xA8te en A");
}

static void set_list(ui_model_t *m, const char *title, int n, const char *const lbls[], const char *const vals[],
                     const uint8_t cols[], int sel, const char *foot)
{
    snprintf(m->list_title, sizeof(m->list_title), "%s", title);
    m->list_sub[0] = '\0';
    m->list_n      = (uint8_t)n;
    m->list_sel    = (uint8_t)sel;
    m->list_scroll = (uint8_t)(sel > 2 ? sel - 2 : 0);
    for (int i = 0; i < n; i++) {
        snprintf(m->list_lbl[i], sizeof(m->list_lbl[i]), "%s", lbls[i]);
        snprintf(m->list_val[i], sizeof(m->list_val[i]), "%s", vals[i]);
        m->list_val_col[i] = cols[i];
    }
    snprintf(m->list_foot, sizeof(m->list_foot), "%s", foot);
}

static ui_model_t fresh(uint8_t lang)
{
    ui_model_t m = g_base;
    m.cfg.lang = lang;
    return m;
}

static void sweep_home(uint8_t lang)
{
    ui_model_t m;
    char tag[40];
    for (int f = 0; f < 4; f++) {
        m = fresh(lang);
        m.home_focus = (uint8_t)f;
        m.bt_unsynced_count = (f == 3) ? 3 : 0;
        snprintf(tag, sizeof(tag), "home4_f%d", f);
        show(UI_SCR_HOME, &m, tag);
    }
    for (int f = 0; f < 6; f++) {
        m = fresh(lang);
        library_model(&m);
        m.home_focus = (uint8_t)f;
        if (f == 0) {
            m.last_lib = OPENFW_LIB_BOOKS;
            m.last_in_books = 1;
            m.last_file = k_chapters[2];
        }
        if (f == 5) {
            m.bt_bg_state = UI_BT_BG_XFER;
            strcpy(m.bt_xfer_name, "REC_0043.wav");
            m.bt_xfer_done = 1310720u;
            m.bt_xfer_total = 7864320u;
            m.bt_pct = 16;
        }
        snprintf(tag, sizeof(tag), "home6_f%d", f);
        show(UI_SCR_HOME, &m, tag);
    }
    m = fresh(lang);
    library_model(&m);
    m.books_resume_idx = 0;
    m.music_resume_idx = 0;
    m.home_focus = 2;
    show(UI_SCR_HOME, &m, "home6_books_fresh");
    m.home_focus = 3;
    show(UI_SCR_HOME, &m, "home6_music_fresh");
    m.music_resume_shuffle = 1;
    show(UI_SCR_HOME, &m, "home6_music_shuffle");
    m.home_focus = 0;
    m.last_lib = OPENFW_LIB_MUSIC;
    show(UI_SCR_HOME, &m, "home6_last_shuffle");
    m = fresh(lang);
    library_model(&m);
    strcpy(m.books_resume_title, "Strange Case of Dr Jek");
    m.home_focus = 2;
    show(UI_SCR_HOME, &m, "home6_books_long");
    m = fresh(lang);
    m.has_last = 0;
    m.home_focus = 0;
    show(UI_SCR_HOME, &m, "home_nolast");
    m = fresh(lang);
    m.rec_count = 1;
    m.sd_free_sec = 199u * 3600u + 59u * 60u;
    show(UI_SCR_HOME, &m, "home_one_rec_199h");
    m = fresh(lang);
    m.sd_ok = 0;
    show(UI_SCR_HOME, &m, "home_nosd");
    m = fresh(lang);
    m.home_focus = 3;
    m.bt_bg_state = UI_BT_BG_QUEUE;
    m.bt_sync_pending = 4;
    show(UI_SCR_HOME, &m, "home_bt_queue");
    m = fresh(lang);
    m.home_focus = 3;
    m.bt_bg_state = UI_BT_BG_CONN;
    show(UI_SCR_HOME, &m, "home_bt_conn");
    m = fresh(lang);
    m.home_focus = 3;
    show(UI_SCR_HOME, &m, "home_bt_idle");
    m.bt_unsynced_count = 99;
    show(UI_SCR_HOME, &m, "home_bt_unsynced");
    m.bt_phone_known = 1;
    m.bt_auto_sync = 0;
    show(UI_SCR_HOME, &m, "home_bt_auto_off");
    m.bt_auto_sync = 1;
    m.bt_bg_state = UI_BT_BG_XFER;
    m.bt_xfer_up = 1u;
    strcpy(m.bt_xfer_name, "REC_0043.cwx");
    m.bt_xfer_done = 2048u;
    show(UI_SCR_HOME, &m, "home_bt_unknown");
    for (int mon = 1; mon <= 12; mon++) {       /* every month and weekday name in the status bar */
        m = fresh(lang);
        m.batt_pct = (uint8_t)(mon * 8);
        m.hp_plugged = 1;
        m.now.hour = 23;
        m.now.minute = 58;
        m.now.month = (uint8_t)mon;
        m.now.day = (uint8_t)(20 + mon % 8);
        snprintf(tag, sizeof(tag), "home_date_m%02d", mon);
        show(UI_SCR_HOME, &m, tag);
    }
    for (int snd = 0; snd < 3; snd++) {
        m = fresh(lang);
        m.home_focus = 2;
        m.cfg.vor_enabled = 1;
        m.cfg.sound_mode = (uint8_t)snd;
        m.cfg.channels = (uint8_t)(1 + (snd & 1));
        snprintf(tag, sizeof(tag), "home_setup_snd%d", snd);
        show(UI_SCR_HOME, &m, tag);
    }
}

static void sweep_rec(uint8_t lang)
{
    ui_model_t m;
    char tag[40];
    for (int snd = 0; snd < 3; snd++) {
        for (int ch = 1; ch <= 2; ch++) {
            m = fresh(lang);
            m.cfg.sound_mode = (uint8_t)snd;
            m.cfg.channels = (uint8_t)ch;
            m.rec_markers = (uint16_t)(snd == 1 ? 0 : 2);
            snprintf(tag, sizeof(tag), "rec_%dch_snd%d", ch, snd);
            show(UI_SCR_REC, &m, tag);
        }
    }
    m = fresh(lang);
    m.rec_sec = 3 * 3600 + 5 * 60 + 9;
    m.sd_free_sec = 540;
    m.rec_markers = 12;
    show(UI_SCR_REC, &m, "rec_3h_lowfree");
    m.sd_free_sec = 199u * 3600u + 59u * 60u;
    show(UI_SCR_REC, &m, "rec_3h_199h_free");
    m = fresh(lang);
    m.rec_vor_wait = 1;
    show(UI_SCR_REC, &m, "rec_vor");
    m.batt_pct = 25;
    show(UI_SCR_REC, &m, "rec_vor_battery");
    m = fresh(lang);
    snprintf(m.rec_warn, sizeof(m.rec_warn), "%s", ui_tr_lang(lang, UI_STR_LOW_BATTERY));
    m.rec_warn_col = UI_COL_AMBER;
    m.batt_pct = 10;
    show(UI_SCR_REC, &m, "rec_warn");
    m = fresh(lang);
    m.rec_stopped = 1;
    show(UI_SCR_REC, &m, "rec_stopped_full");
    snprintf(m.rec_stop_reason, sizeof(m.rec_stop_reason), "%s", ui_tr_lang(lang, UI_STR_LOW_BATTERY));
    show(UI_SCR_REC, &m, "rec_stopped_lowbatt");
    m.rec_filename[0] = '\0';
    show(UI_SCR_REC, &m, "rec_stopped_nothing");
    m = fresh(lang);
    m.sd_ok = 0;
    show(UI_SCR_REC, &m, "rec_nosd");
    m = fresh(lang);
    show(UI_SCR_SAVED, &m, "saved");
    m.charging = 1u;
    show(UI_SCR_SAVED, &m, "saved_charging");
    m.charging = 0u;
    m.saved_sec = 4 * 3600 + 2;
    m.saved_channels = 1;
    m.saved_dt = (rtc_datetime_t){ 2026, 9, 30, 3, 23, 59, 0 };
    strcpy(m.saved_filename, "2026-09-30_23-59-07.wav");
    show(UI_SCR_SAVED, &m, "saved_4h");
}

static void sweep_files(uint8_t lang)
{
    ui_model_t m;
    char tag[40];
    for (int s = 0; s < 5; s++) {
        m = fresh(lang);
        m.file_sel = s;
        m.file_scroll = s > 2 ? s - 2 : 0;
        if (s == 1) {
            m.bt_bg_state = UI_BT_BG_XFER;
            strcpy(m.bt_xfer_name, "REC_0041.wav");
        }
        if (s == 2) m.bt_unsynced_count = 1;
        snprintf(tag, sizeof(tag), "files_s%d", s);
        show(UI_SCR_FILES, &m, tag);
    }
    for (int s = 0; s < 3; s++) {
        m = fresh(lang);
        m.files = k_recs_long;
        m.file_count = 3;
        m.file_sel = s;
        snprintf(tag, sizeof(tag), "files_s%d_long", s);
        show(UI_SCR_FILES, &m, tag);
    }
    m = fresh(lang);
    m.file_count = 0;
    show(UI_SCR_FILES, &m, "files_empty");
    for (int s = 1; s < 5; s++) {
        if (s == 3) continue;
        m = fresh(lang);
        m.files = k_books_root;
        m.file_count = 6;
        m.files_is_grouped = 1;
        m.files_lib = OPENFW_LIB_BOOKS;
        snprintf(m.files_title, sizeof(m.files_title), "%s", ui_tr_lang(lang, UI_STR_TILE_BOOKS));
        m.file_sel = s;
        m.file_scroll = s > 2 ? s - 2 : 0;
        m.file_sel_ord = (uint16_t)(s >= 4 ? 3 : s);
        m.file_sel_total = 3;
        snprintf(tag, sizeof(tag), "books_root_s%d", s);
        show(UI_SCR_FILES, &m, tag);
    }
    m = fresh(lang);
    m.files = k_books_root_long;
    m.file_count = 3;
    m.files_is_grouped = 1;
    m.files_lib = OPENFW_LIB_BOOKS;
    snprintf(m.files_title, sizeof(m.files_title), "%s", ui_tr_lang(lang, UI_STR_TILE_BOOKS));
    m.file_sel = 1;
    m.file_sel_ord = 1;
    m.file_sel_total = 2;
    show(UI_SCR_FILES, &m, "books_root_long");
    for (int s = 0; s < 4; s++) {
        m = fresh(lang);
        m.files = k_chapters;
        m.file_count = 4;
        m.files_lib = OPENFW_LIB_BOOKS;
        strcpy(m.files_title, "Jekyll");
        m.file_sel = s;
        m.file_scroll = s > 2 ? s - 2 : 0;
        snprintf(tag, sizeof(tag), "book_ch_s%d", s);
        show(UI_SCR_FILES, &m, tag);
    }
    m = fresh(lang);
    m.files = k_chapters_long;
    m.file_count = 3;
    m.files_lib = OPENFW_LIB_BOOKS;
    strcpy(m.files_title, "Strange Case of Dr Jeky");
    show(UI_SCR_FILES, &m, "book_ch_long");
    for (int s = 0; s < 5; s++) {
        if (s == 1 || s == 3) continue;
        m = fresh(lang);
        m.files = k_music_root;
        m.file_count = 5;
        m.files_is_grouped = 1;
        m.files_lib = OPENFW_LIB_MUSIC;
        snprintf(m.files_title, sizeof(m.files_title), "%s", ui_tr_lang(lang, UI_STR_TILE_MUSIC));
        m.file_sel = s;
        m.file_scroll = s > 2 ? s - 2 : 0;
        m.file_sel_ord = (uint16_t)(s == 0 ? 1 : s == 2 ? 2 : 3);
        m.file_sel_total = 3;
        snprintf(tag, sizeof(tag), "music_root_s%d", s);
        show(UI_SCR_FILES, &m, tag);
    }
    /* A synthetic record sleeve keeps the gallery independent of any SD card. */
    ui_file_entry_t album = { .filename = "2026 - The Night Train Sessions", .is_dir = 1, .duration_sec = 12 };
    m = fresh(lang);
    m.files = &album;
    m.file_count = m.files_cap = 1;
    m.file_sel_ord = 2;
    m.file_sel_total = 22;
    m.files_lib = OPENFW_LIB_MUSIC;
    m.files_is_grouped = 1;
    strcpy(m.files_title, "Quartet");
    m.cover_page = UI_COVER_NOTE;
    show(UI_SCR_FILES, &m, "album_placeholder");
    uint8_t *cover = cwr_page(CWR_PLAYER);
    for (int y = -20; y < 20; y++) for (int x = -20; x < 20; x++) {
        int r2 = x * x + y * y;
        uint16_t color = r2 < 2 ? UI_COL_BG : r2 < 36 ? UI_COL_BOOKS :
                         r2 < 280 ? (r2 / 24 % 2 ? UI_COL_TILE : UI_COL_BG) :
                         (x + y < 0 ? UI_COL_MUSIC : UI_COL_BT);
        *cover++ = (uint8_t)color;
        *cover++ = (uint8_t)(color >> 8);
    }
    m.cover_page = CWR_PLAYER + 1;
    show(UI_SCR_FILES, &m, "album_cover");
    album.mark = UI_MARK_PLAY;
    album.duration_sec = 160;
    strcpy(album.filename, "2024 - Late sessions and other previously unreleased recordings");
    m.hp_plugged = 1;
    m.file_sel_ord = 123;
    m.file_sel_total = 160;
    strcpy(m.files_title, "A long artist name");
    show(UI_SCR_FILES, &m, "album_long");

    ui_file_entry_t book = { .filename = "Pride and Prejudice", .is_dir = 1, .duration_sec = 61 };
    m = fresh(lang);
    m.file_count = m.files_cap = 1;
    m.file_sel_ord = 2;
    m.file_sel_total = 12;
    m.files_is_grouped = 1;
    m.files = &book;
    m.files_lib = OPENFW_LIB_BOOKS;
    strcpy(m.files_title, "Jane Austen");
    m.cover_page = UI_COVER_NOTE;
    show(UI_SCR_FILES, &m, "book_placeholder");
    /* A portrait jacket with padding on either side. */
    cover = cwr_page(CWR_PLAYER);
    for (int y = 0; y < 40; y++) for (int x = 0; x < 40; x++) {
        uint16_t color = x < 6 || x >= 34 ? UI_COL_BG :
                         x < 9 || y == 3 || y == 36 ? UI_COL_BOOKS :
                         y >= 9 && y <= 17 ? UI_COL_TEXT : UI_COL_BOOKS_BG;
        *cover++ = (uint8_t)color;
        *cover++ = (uint8_t)(color >> 8);
    }
    m.cover_page = CWR_PLAYER + 1;
    book.mark = UI_MARK_PLAY;
    book.resume_sec = 32;
    show(UI_SCR_FILES, &m, "book_progress");
    book.mark = UI_MARK_DONE;
    show(UI_SCR_FILES, &m, "book_finished");

    static const ui_file_entry_t songs[] = {
        { .filename = "01 - First light.mp3", .title_off = 5, .duration_sec = 238 },
        { .filename = "02 - Night train.m4a", .title_off = 5, .duration_sec = 189, .mark = UI_MARK_PLAY },
        { .filename = "03 - On the road.wav", .title_off = 5, .duration_sec = 172 },
    };
    m = fresh(lang);
    m.files = songs;
    m.files_lib = OPENFW_LIB_MUSIC;
    m.file_count = 3;
    m.file_sel = 1;
    strcpy(m.files_title, "Sessions");
    show(UI_SCR_FILES, &m, "music_tracks");
    m = fresh(lang);
    show(UI_SCR_DELETE, &m, "delete");
    m.del_holding = 1;
    m.del_hold_pct = 45;
    show(UI_SCR_DELETE, &m, "delete_hold");
    m = fresh(lang);
    m.files = k_recs_long;
    m.file_count = 3;
    m.file_sel = 0;
    show(UI_SCR_DELETE, &m, "delete_long");
}

static void set_toast(ui_model_t *m, const char *msg, const char *tag);

static void sweep_player(uint8_t lang)
{
    ui_model_t m = fresh(lang);
    show(UI_SCR_PLAYER, &m, "player");
    m.play_state = 1;
    show(UI_SCR_PLAYER, &m, "player_paused");
    m.play_state = 2;
    show(UI_SCR_PLAYER, &m, "player_end");
    m.play_has_next = 0;
    show(UI_SCR_PLAYER, &m, "player_end_last");
    static const int8_t speeds[] = { 2, 4, 8, 16, 32, 64, -1, -2, -4, -8, -16, -32, -64 };
    for (unsigned k = 0; k < sizeof(speeds); k++) {
        char tag[40];
        m = fresh(lang);
        m.play_scrub_speed = speeds[k];
        snprintf(tag, sizeof(tag), "player_speed_%s%d", speeds[k] < 0 ? "rev" : "", abs(speeds[k]));
        show(UI_SCR_PLAYER, &m, tag);
    }
    /* The volume overlay: only while the volume changes (play_vol_hi), in percent, with the output. The title
     * makes room for it and has the whole line again when it goes. */
    m = fresh(lang);
    m.hp_plugged = 1;
    show(UI_SCR_PLAYER, &m, "player_hp");            /* no overlay: the headphone icon is in the status bar */
    m.play_vol_hi = 1;
    show(UI_SCR_PLAYER, &m, "player_vol_hp");
    m.cfg.hp_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_vol_hp_100");
    m.hp_plugged = 0;
    show(UI_SCR_PLAYER, &m, "player_vol_spk");
    m.cfg.spk_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_vol_spk_100");   /* the widest text */
    m.cfg.spk_vol = 0;
    show(UI_SCR_PLAYER, &m, "player_vol_spk_0");
    m.play_bt_audio = 1;
    m.play_bt_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_vol_bt");
    m.play_bt_vol = 16;
    m.hp_plugged = 1;                                /* output Both with the jack in */
    show(UI_SCR_PLAYER, &m, "player_vol_bt_hp");
    m = fresh(lang);
    m.play_vol_hi = 1;
    m.play_scrub_speed = -64;
    show(UI_SCR_PLAYER, &m, "player_vol_at_rev64");  /* the volume wins over the speed pill */
    m = fresh(lang);
    m.play_file = k_recs_long[0];
    m.play_vol_hi = 1;
    m.cfg.spk_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_vol_title_long");
    /* A jump: "-10s" / "+10s" for a second, playing or paused */
    m = fresh(lang);
    m.play_jump = -1;
    show(UI_SCR_PLAYER, &m, "player_jump_back");
    m.play_jump = 1;
    show(UI_SCR_PLAYER, &m, "player_jump_fwd");
    m.play_state = 1;
    m.play_jump = -1;
    show(UI_SCR_PLAYER, &m, "player_jump_back_paused");
    m.play_state = 0;
    m.play_vol_hi = 1;
    show(UI_SCR_PLAYER, &m, "player_jump_vol");      /* the volume wins over the jump */
    m = fresh(lang);
    m.cfg.skip_mode = UI_SKIP_TRACK;
    show(UI_SCR_PLAYER, &m, "player_trackmode");
    m.play_state = 1;
    show(UI_SCR_PLAYER, &m, "player_trackmode_paused");
    /* Output follows the headset (BT=1): the fallback a play press started ("No headset: speaker") and the file
     * moving to the headset when it connects, both over the player */
    m = fresh(lang);
    set_toast(&m, ui_tr_bt_lang(lang, UI_BT_STR_HP_SPK_ONLY), "toast_player_spk_only");
    m.toast_col = UI_COL_AMBER;
    show(UI_SCR_PLAYER, &m, "toast_player_spk_only");
    m = fresh(lang);
    m.play_bt_audio = 1;
    m.play_bt_vol = 16;
    set_toast(&m, ui_tr_bt_lang(lang, UI_BT_STR_HP_CONNECTED), "toast_player_hp_back");
    m.toast_col = UI_COL_GREEN;
    show(UI_SCR_PLAYER, &m, "toast_player_hp_back");
    m = fresh(lang);
    ui_i18n_set_lang(lang);
    ui_render_screen(UI_SCR_PLAYER, &m);         /* take the toast down */
    settle();

    m = fresh(lang);
    m.play_lib = OPENFW_LIB_BOOKS;
    m.play_file = k_chapters[2];
    m.play_item_idx = 3;
    m.play_item_total = 10;
    m.player_track_first = 1;
    strcpy(m.play_ctx_title, "Jekyll");
    m.play_pos_sec = 211;
    show(UI_SCR_PLAYER, &m, "player_book");
    m.play_state = 1;
    show(UI_SCR_PLAYER, &m, "player_book_paused");
    m.play_scrub_speed = 4;
    m.play_state = 0;
    show(UI_SCR_PLAYER, &m, "player_book_4x");
    m.play_scrub_speed = 0;
    m.play_state = 2;
    show(UI_SCR_PLAYER, &m, "player_book_end");
    m = fresh(lang);
    m.play_lib = OPENFW_LIB_BOOKS;
    m.play_file = k_chapters_long[0];
    m.play_item_idx = 13;
    m.play_item_total = 110;
    m.player_track_first = 1;
    strcpy(m.play_ctx_title, "Strange Case of Dr Jeky");
    show(UI_SCR_PLAYER, &m, "player_book_long");
    m = fresh(lang);
    m.play_file = (ui_file_entry_t){ .filename = "07 Intro.wav", .duration_sec = 385, .title_off = 3 };
    m.play_lib = OPENFW_LIB_MUSIC;
    m.play_is_shuffle = 1;
    m.player_track_first = 1;
    strcpy(m.play_ctx_title, "Ensemble de D\xC3\xA9mo");
    show(UI_SCR_PLAYER, &m, "player_shuffle_long");
    m.play_is_shuffle = 0;
    m.play_item_idx = 2;
    m.play_item_total = 12;
    strcpy(m.play_ctx_title, "Sessions");
    strcpy(m.play_file.filename, "02 Night train.m4a");
    show(UI_SCR_PLAYER, &m, "player_music");
    m.play_state = 1;
    show(UI_SCR_PLAYER, &m, "player_music_paused");
    m.play_vol_hi = 1;
    strcpy(m.play_file.filename, "02 A song title that needs the whole line.m4a");
    show(UI_SCR_PLAYER, &m, "player_music_volume_long");

    /* Hours: 1 h and 11 h files, at 1x and on the dial */
    m = fresh(lang);
    m.play_file = k_recs[3];
    m.play_pos_sec = 3725;
    show(UI_SCR_PLAYER, &m, "player_1h");
    m.play_scrub_speed = -8;
    show(UI_SCR_PLAYER, &m, "player_1h_rev8");
    m.play_scrub_speed = -64;
    show(UI_SCR_PLAYER, &m, "player_1h_rev64");
    m.play_scrub_speed = 64;
    m.play_text_hold = 1;                            /* held text (16x and faster) draws like any other */
    show(UI_SCR_PLAYER, &m, "player_1h_64_held");
    m.play_text_hold = 0;
    m.play_scrub_speed = 0;
    m.play_jump = 1;
    show(UI_SCR_PLAYER, &m, "player_1h_jump_fwd");
    m = fresh(lang);
    m.play_file = k_recs[4];
    m.play_pos_sec = 36000 + 125;
    show(UI_SCR_PLAYER, &m, "player_11h");
    m = fresh(lang);
    m.play_file = k_recs_long[0];
    show(UI_SCR_PLAYER, &m, "player_title_long");

    /* Transcript view */
    m = fresh(lang);
    tr_model(&m);
    show(UI_SCR_PLAYER, &m, "player_tr");
    /* Audit all six fallback inks on the actual header, plus CWX stone. */
    for (unsigned slot = 0; slot <= 6; ++slot) {
        char speaker_tag[24];
        m.tr_speaker = slot ? (uint8_t)(slot - 1) : 0;
        m.tr_speaker_color = slot ? 0u : UI_COL_SPEAKER_0;
        snprintf(m.tr_speaker_name, sizeof(m.tr_speaker_name), "Speaker %u", slot ? slot : 7u);
        for (int line = 1; line < 6; ++line) {
            m.tr_lines[line].speaker_idx = m.tr_speaker;
            m.tr_lines[line].speaker_color = m.tr_speaker_color;
        }
        snprintf(speaker_tag, sizeof(speaker_tag), "player_tr_speaker_%u", slot);
        show(UI_SCR_PLAYER, &m, speaker_tag);
    }
    tr_model(&m);
    m.play_vol_hi = 1;
    show(UI_SCR_PLAYER, &m, "player_tr_vol");
    m.cfg.spk_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_tr_vol_100");
    m.hp_plugged = 1;
    m.cfg.hp_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_tr_vol_hp_100");
    m.hp_plugged = 0;
    m.play_bt_audio = 1;
    m.play_bt_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_tr_vol_bt");
    m.play_bt_audio = 0;
    m.cfg.spk_vol = 18;
    m.play_vol_hi = 0;
    m.play_scrub_speed = -4;
    show(UI_SCR_PLAYER, &m, "player_tr_rev4");
    m.play_scrub_speed = 64;
    show(UI_SCR_PLAYER, &m, "player_tr_64");
    m.play_scrub_speed = -64;
    show(UI_SCR_PLAYER, &m, "player_tr_rev64");
    m.play_scrub_speed = 0;
    m.play_jump = -1;
    show(UI_SCR_PLAYER, &m, "player_tr_jump_back");
    m.play_jump = 1;
    show(UI_SCR_PLAYER, &m, "player_tr_jump_fwd");
    m.play_jump = 0;
    m.play_state = 1;
    show(UI_SCR_PLAYER, &m, "player_tr_paused");
    m = fresh(lang);
    tr_model(&m);
    m.tr_speaker_name[0] = '\0';
    m.play_file.duration_sec = 4530;
    m.play_pos_sec = 3725;
    m.play_dur_ms = 4530000u;
    m.play_pos_ms = 3725000u;
    show(UI_SCR_PLAYER, &m, "player_tr_1h");
    m.play_item_idx = 3;
    m.play_item_total = 10;
    show(UI_SCR_PLAYER, &m, "player_tr_1h_tag");
    m.play_scrub_speed = -64;
    show(UI_SCR_PLAYER, &m, "player_tr_1h_rev64");
    m.play_scrub_speed = 0;
    m.play_jump = -1;
    show(UI_SCR_PLAYER, &m, "player_tr_1h_jump_back");
    m.play_jump = 0;
    m.play_vol_hi = 1;
    m.cfg.spk_vol = 31;
    show(UI_SCR_PLAYER, &m, "player_tr_1h_vol_100");
    m = fresh(lang);
    tr_model(&m);
    m.play_has_transcript = 2;
    m.tr_speaker_name[0] = '\0';
    show(UI_SCR_PLAYER, &m, "player_tr_nospeech");
    m = fresh(lang);
    tr_model(&m);
    m.player_hide_cwx = 1;
    show(UI_SCR_PLAYER, &m, "player_tr_hidden");
}

static void sweep_settings(uint8_t lang)
{
    ui_model_t m;
    char tag[40];
    for (int s = 0; s < UI_SET_COUNT; s++) {
        m = fresh(lang);
        m.set_sel = s;
        m.set_scroll = s > 2 ? s - 2 : 0;
        snprintf(tag, sizeof(tag), "set_%02d", s);
        show(UI_SCR_SETTINGS, &m, tag);
    }
    /* every value of every setting, on its own (selected) row */
    for (int v = 0; v < 3; v++) {
        m = fresh(lang);
        m.cfg.sound_mode = (uint8_t)v;
        snprintf(tag, sizeof(tag), "set_sound_%d", v);
        show(UI_SCR_SETTINGS, &m, tag);
    }
    m = fresh(lang);
    m.set_sel = 1;
    m.cfg.channels = 1;
    show(UI_SCR_SETTINGS, &m, "set_mics_1ch");
    m = fresh(lang);
    m.set_sel = 2;
    m.cfg.vor_enabled = 1;
    show(UI_SCR_SETTINGS, &m, "set_vor_on");
    for (int v = 0; v < 5; v++) {
        m = fresh(lang);
        m.set_sel = 4;
        m.set_scroll = 2;
        m.cfg.screen_off_idx = (uint8_t)v;
        m.cfg.brightness_idx = (uint8_t)v;
        snprintf(tag, sizeof(tag), "set_screenoff_%d", v);
        show(UI_SCR_SETTINGS, &m, tag);
        m.set_sel = 3;
        snprintf(tag, sizeof(tag), "set_brightness_%d", v);
        show(UI_SCR_SETTINGS, &m, tag);
    }
    m = fresh(lang);
    m.set_sel = 5;
    m.set_scroll = 4;
    m.set_edit_clock = 1;
    show(UI_SCR_SETTINGS, &m, "set_clock_edit_h");
    m.set_edit_clock = 2;
    show(UI_SCR_SETTINGS, &m, "set_clock_edit_m");
    m = fresh(lang);
    m.set_sel = 6;
    m.set_scroll = 4;
    m.cfg.skip_mode = UI_SKIP_TRACK;
    show(UI_SCR_SETTINGS, &m, "set_skip_track");
    m = fresh(lang);
    m.set_sel = 9;
    m.set_scroll = 7;
    m.hp_plugged = 1;
    show(UI_SCR_SETTINGS, &m, "set_09_hp_plugged");
    m = fresh(lang);
    m.set_sel = 8;
    m.set_scroll = 6;
    m.vbus_present = 1;
    show(UI_SCR_SETTINGS, &m, "set_usb_vbus");
    for (int v = 0; v < 3; v++) {
        m = fresh(lang);
        m.set_sel = UI_SET_ROW_AOUT;
        m.set_scroll = UI_SET_ROW_AOUT - 2;
        m.bt_out_mode = (uint8_t)v;
        snprintf(tag, sizeof(tag), "set_aout_%d", v);
        show(UI_SCR_SETTINGS, &m, tag);
    }
    m = fresh(lang);
    m.set_sel = UI_SET_ROW_AUTO_SYNC;
    m.set_scroll = UI_SET_ROW_AUTO_SYNC - 2;
    m.bt_auto_sync = 0;
    show(UI_SCR_SETTINGS, &m, "set_autosync_off");
    for (int v = 0; v < 4; v++) {
        m = fresh(lang);
        m.set_sel = UI_SET_ROW_AUTO_OFF;
        m.set_scroll = UI_SET_ROW_AUTO_OFF - 2;
        m.bt_auto_off = (uint8_t)v;
        snprintf(tag, sizeof(tag), "set_autooff_%d", v);
        show(UI_SCR_SETTINGS, &m, tag);
    }
    m = fresh(lang);
    show(UI_SCR_ABOUT, &m, "about");
    m.sd_total_mb = 122000;
    m.sd_free_sec = 199u * 3600u;
    m.batt_pct = 100;
    m.batt_mv = 4200;
    show(UI_SCR_ABOUT, &m, "about_128gb");
#if OPENFW_LOGS
    m = fresh(lang);
    m.hsp_secs_left = 42;
    m.hsp_phase = 2;
    m.hsp_plug = 1;
    m.hp_plugged = 1;       /* the headset is in: its bar icon leaves the title the least room */
    show(UI_SCR_HSPROBE, &m, "hsprobe_wait");
    m.hsp_prompt = 3;
    m.hsp_plug = 0;
    m.hp_plugged = 0;
    show(UI_SCR_HSPROBE, &m, "hsprobe_press");
    m.debug_adc = 1980;
    m.debug_key = KEY_VOL_DOWN;
    show(UI_SCR_DEBUG, &m, "debug");
#endif
}

static void sweep_system(uint8_t lang)
{
    ui_model_t m = fresh(lang);
    m.charging = 1;
    m.usb_read_act = 1;
    show(UI_SCR_USB, &m, "usb");
    m.batt_pct = 100;
    m.usb_write_act = 1;
    m.usb_tx_bytes = 123400000000ull;
    m.usb_rx_bytes = 98700000000ull;
    show(UI_SCR_USB, &m, "usb_big");
    m = fresh(lang);
    m.charging = 1;
    show(UI_SCR_CHARGE, &m, "charge");
    m.batt_pct = 100;
    show(UI_SCR_CHARGE, &m, "charge_full");
    m = fresh(lang);
    m.power_hold_pct = 60;
    show(UI_SCR_POWER, &m, "power");
    m.power_hold_pct = 100;
    show(UI_SCR_POWER, &m, "power_done");
}

static void sweep_bt(uint8_t lang)
{
    ui_model_t m = fresh(lang);
    char tag[40];
    m.bt_name[0] = '\0';
    show(UI_SCR_BT, &m, "bt_starting");
    m = fresh(lang);
    show(UI_SCR_BT, &m, "bt_wait");
    m.bt_phone_known = 1;
    m.bt_auto_sync = 0;
    show(UI_SCR_BT, &m, "bt_auto_off");
    m.bt_window_s = 118;
    show(UI_SCR_BT, &m, "bt_window");
    m = fresh(lang);
    m.bt_sync_pending = 4;
    show(UI_SCR_BT, &m, "bt_wait_queue");
    m = fresh(lang);
    m.bt_prompt = 1;
    m.bt_prompt_s = 27;
    strcpy(m.bt_digits, "246810");
    strcpy(m.bt_peer, "Pixel 9");
    show(UI_SCR_BT, &m, "bt_prompt");
    strcpy(m.bt_peer, "Silvio's Pixel 9 Pro XL");
    show(UI_SCR_BT, &m, "bt_prompt_long");
    m = fresh(lang);
    m.bt_state = 1;
    strcpy(m.bt_peer, "Pixel");
    m.bt_bonded = 1;
    show(UI_SCR_BT, &m, "bt_conn");
    strcpy(m.bt_peer, "Silvio's Pixel 9 Pro XL");
    show(UI_SCR_BT, &m, "bt_conn_long");
    m.bt_peer[0] = '\0';
    m.bt_bonded = 0;
    show(UI_SCR_BT, &m, "bt_conn_anon");
    m.bt_sync_pending = 4;
    show(UI_SCR_BT, &m, "bt_conn_queue");
    m = fresh(lang);
    m.bt_state = 2;
    strcpy(m.bt_xfer_name, "REC_0012.WAV");
    m.bt_xfer_done = 1310720u;
    m.bt_xfer_total = 7864320u;
    m.bt_pct = 16;
    show(UI_SCR_BT, &m, "bt_xfer_down");
    m.bt_xfer_up = 1;
    strcpy(m.bt_xfer_name, "REC_0012.cwx");
    m.bt_xfer_total = 0;
    m.bt_xfer_done = 12000;
    show(UI_SCR_BT, &m, "bt_xfer_up");

    /* Bluetooth menu and the headphones screen: rows as src/main.c builds them (run_bt_choice(), hp_build()). */
    const char *lb[8], *vl[8];
    uint8_t cl[8];
    for (int sel = 0; sel < 2; sel++) {
        m = fresh(lang);
        lb[0] = ui_tr_bt_lang(lang, UI_BT_STR_PHONE_SYNC);
        vl[0] = "3";
        cl[0] = 3;
        lb[1] = ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES);
        vl[1] = ui_tr_lang(lang, UI_STR_ON);
        cl[1] = 2;
        set_list(&m, "Bluetooth", 2, lb, vl, cl, sel, ui_tr_bt_lang(lang, sel ? UI_BT_STR_DESC_HP : UI_BT_STR_DESC_PHONE));
        snprintf(tag, sizeof(tag), "btmenu_s%d", sel);
        show(UI_SCR_LIST, &m, tag);
    }
    {   /* the Phone row's footer while recordings wait: "3 unsynced", "In queue: 4" */
        char foot[64];
        m = fresh(lang);
        lb[0] = ui_tr_bt_lang(lang, UI_BT_STR_PHONE_SYNC);
        vl[0] = "3";
        cl[0] = 3;
        lb[1] = ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES);
        vl[1] = "";
        cl[1] = 2;
        snprintf(foot, sizeof(foot), ui_tr_lang(lang, UI_STR_UNSYNCED_FMT), 3u);
        set_list(&m, "Bluetooth", 2, lb, vl, cl, 0, foot);
        show(UI_SCR_LIST, &m, "btmenu_unsynced");
        vl[0] = "99";
        snprintf(foot, sizeof(foot), ui_tr_bt_lang(lang, UI_BT_STR_IN_QUEUE_FMT), 99u);
        set_list(&m, "Bluetooth", 2, lb, vl, cl, 0, foot);
        show(UI_SCR_LIST, &m, "btmenu_queue");
        vl[0] = "100%";
        cl[0] = 1;
        set_list(&m, "Bluetooth", 2, lb, vl, cl, 0, ui_tr_bt_lang(lang, UI_BT_STR_DESC_PHONE));
        show(UI_SCR_LIST, &m, "btmenu_xfer");
    }
    static const ui_bt_str_id_t st[] = { UI_BT_STR_STARTING, UI_BT_STR_PAIRING, UI_BT_STR_CONNECTING,
                                         UI_BT_STR_LINK_STALLED, UI_BT_STR_RECONNECTING, UI_BT_STR_NOT_CONNECTED,
                                         UI_BT_STR_BT_FAULT };
    for (unsigned k = 0; k < sizeof(st) / sizeof(st[0]); k++) {
        m = fresh(lang);
        lb[0] = ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES);
        vl[0] = ui_tr_lang(lang, UI_STR_ON);
        cl[0] = 2;
        lb[1] = ui_tr_bt_lang(lang, st[k]);
        vl[1] = (st[k] == UI_BT_STR_RECONNECTING) ? "12 s" : "";
        cl[1] = 3;
        lb[2] = ui_tr_bt_lang(lang, UI_BT_STR_SEARCH);
        vl[2] = "";
        cl[2] = 1;
        set_list(&m, ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES), 3, lb, vl, cl, (int)(k % 3u),
                 ui_tr_bt_lang(lang, UI_BT_STR_HP_FOOT));
        snprintf(tag, sizeof(tag), "hp_status_%u", k);
        show(UI_SCR_LIST, &m, tag);
    }
    for (int pass = 0; pass < 2; pass++) {
        const char *dev = pass ? "WH-1000XM4 (Silvio)" : "JBL Go";
        char forget[40];
        snprintf(forget, sizeof(forget), "%s%s", ui_tr_bt_lang(lang, UI_BT_STR_FORGET_PREFIX), dev);
        for (int sel = 0; sel < 7; sel++) {
            m = fresh(lang);
            lb[0] = ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES);
            vl[0] = ui_tr_lang(lang, sel ? UI_STR_ON : UI_STR_OFF);
            cl[0] = 2;
            lb[1] = dev;
            vl[1] = "\xE2\x9C\x93";
            cl[1] = 2;
            lb[2] = ui_tr_bt_lang(lang, UI_BT_STR_DISCONNECT);
            vl[2] = "";
            cl[2] = 0;
            lb[3] = ui_tr_bt_lang(lang, UI_BT_STR_SEARCHING);
            vl[3] = "9 s";
            cl[3] = 1;
            lb[4] = forget;
            vl[4] = "";
            cl[4] = 0;
            lb[5] = "Flip 5";
            vl[5] = ui_tr_bt_lang(lang, UI_BT_STR_AUDIO);
            cl[5] = 1;
            lb[6] = "TV";
            vl[6] = ui_tr_bt_lang(lang, UI_BT_STR_OTHER);
            cl[6] = 0;
            set_list(&m, ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES), 7, lb, vl, cl, sel,
                     ui_tr_bt_lang(lang, sel == 3 ? UI_BT_STR_HP_PAIR_HINT : UI_BT_STR_HP_FOOT));
            snprintf(tag, sizeof(tag), "hp_list_s%d%s", sel, pass ? "_long" : "");
            show(UI_SCR_LIST, &m, tag);
        }
    }
}

/* The headphones screen shows its messages ("Search done", "Pairing failed") in the footer as well as in a toast
 * (src/main.c hp_msg_text()). */
static void sweep_hp_messages(uint8_t lang)
{
    static const ui_bt_str_id_t msgs[] = {
        UI_BT_STR_SEARCH_DONE, UI_BT_STR_SEARCH_FAILED, UI_BT_STR_BONDED, UI_BT_STR_PAIR_FAILED,
        UI_BT_STR_PAIR_REFUSED, UI_BT_STR_HP_CONNECTED, UI_BT_STR_CONNECT_FAILED, UI_BT_STR_HP_DISCONNECTED,
        UI_BT_STR_RECONNECTING, UI_BT_STR_HP_FORGOTTEN, UI_BT_STR_PAIR_UNAVAIL, UI_BT_STR_LINK_STALLED_RECONN,
        UI_BT_STR_HP_NOT_READY, UI_BT_STR_NOT_IN_BUILD, UI_BT_STR_HP_PAIR_AGAIN, UI_BT_STR_BT_FAULT,
    };
    const char *lb[2], *vl[2];
    uint8_t cl[2] = { 2, 1 };
    char tag[40];
    for (unsigned k = 0; k < sizeof(msgs) / sizeof(msgs[0]); k++) {
        ui_model_t m = fresh(lang);
        lb[0] = ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES);
        vl[0] = ui_tr_lang(lang, UI_STR_ON);
        lb[1] = ui_tr_bt_lang(lang, UI_BT_STR_SEARCH);
        vl[1] = "";
        set_list(&m, ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES), 2, lb, vl, cl, 0, ui_tr_bt_lang(lang, msgs[k]));
        snprintf(tag, sizeof(tag), "hp_msg_%u", k);
        show(UI_SCR_LIST, &m, tag);
    }
}

/* ui_model_t.toast_msg is a 40-byte buffer; the firmware cuts a longer text short (TOOLONG). */
static void set_toast(ui_model_t *m, const char *msg, const char *tag)
{
    if (strlen(msg) >= sizeof(m->toast_msg)) {
        char detail[64];
        snprintf(detail, sizeof(detail), "%u bytes, max %u", (unsigned)strlen(msg), (unsigned)sizeof(m->toast_msg) - 1u);
        finding(k_lang_tag[m->cfg.lang], tag, "TOOLONG", detail, msg);
    }
    size_t n = strlen(msg) < sizeof(m->toast_msg) ? strlen(msg) : sizeof(m->toast_msg) - 1u;
    while (n > 0u && msg[n] != '\0' && ((uint8_t)msg[n] & 0xC0u) == 0x80u) n--;   /* as copy_cstr() does */
    memcpy(m->toast_msg, msg, n);
    m->toast_msg[n] = '\0';
}

/* Every toast the firmware can raise, over Home. */
static void sweep_toasts(uint8_t lang)
{
    static const ui_str_id_t toasts[] = {
        UI_STR_NOTHING_PLAYED, UI_STR_TOAST_CLOCK_SAVED, UI_STR_TOAST_PLUG_USB, UI_STR_TOAST_UPDATE_MODE,
        UI_STR_LOW_BATTERY, UI_STR_TOAST_END_LIST, UI_STR_TOAST_START_LIST,
#if OPENFW_LOGS
        UI_STR_HSP_SAVED, UI_STR_HSP_NO_SD, UI_STR_HSP_BUSY,
#endif
        UI_STR_TOAST_NO_BT,
    };
    static const ui_bt_str_id_t bt_toasts[] = {
        UI_BT_STR_PAIR_UNAVAIL, UI_BT_STR_SEARCH_DONE, UI_BT_STR_SEARCH_FAILED, UI_BT_STR_PAIR_FAILED,
        UI_BT_STR_PAIR_REFUSED, UI_BT_STR_HP_CONNECTED, UI_BT_STR_CONNECT_FAILED, UI_BT_STR_HP_DISCONNECTED,
        UI_BT_STR_HP_FORGOTTEN, UI_BT_STR_LINK_STALLED_RECONN, UI_BT_STR_HP_NOT_READY, UI_BT_STR_NOT_IN_BUILD,
        UI_BT_STR_HP_NOT_CONNECTED, UI_BT_STR_HP_PAUSED, UI_BT_STR_LOWBATT_BT_OFF, UI_BT_STR_HP_PAIR_AGAIN,
        UI_BT_STR_HP_SPK_ONLY, UI_BT_STR_SYNC_DEFER_OFF, UI_BT_STR_BONDED, UI_BT_STR_RECONNECTING,
        UI_BT_STR_BT_RESTART,
    };
    ui_model_t m;
    char tag[40];
    for (unsigned k = 0; k < sizeof(toasts) / sizeof(toasts[0]); k++) {
        m = fresh(lang);
        snprintf(tag, sizeof(tag), "toast_%u", k);
        set_toast(&m, ui_tr_lang(lang, toasts[k]), tag);
        m.toast_col = UI_COL_AMBER;
        show(UI_SCR_HOME, &m, tag);
    }
    for (unsigned k = 0; k < sizeof(bt_toasts) / sizeof(bt_toasts[0]); k++) {
        m = fresh(lang);
        snprintf(tag, sizeof(tag), "toast_bt_%u", k);
        set_toast(&m, ui_tr_bt_lang(lang, bt_toasts[k]), tag);
        m.toast_col = UI_COL_TEXT;
        show(UI_SCR_HOME, &m, tag);
    }
    m = fresh(lang);
    set_toast(&m, ui_tr_lang(lang, UI_STR_TOAST_SAVE_FAILED), "toast_red");
    m.toast_col = UI_COL_RED;
    show(UI_SCR_HOME, &m, "toast_red");
    m = fresh(lang);
    ui_i18n_set_lang(lang);
    ui_render_screen(UI_SCR_HOME, &m);          /* take the last toast down */
    settle();
    m = fresh(lang);
    snprintf(m.rec_warn, sizeof(m.rec_warn), "%s", ui_tr_lang(lang, UI_STR_STORAGE_ERROR));
    m.rec_warn_col = UI_COL_RED;
    show(UI_SCR_REC, &m, "rec_warn_red");
    m = fresh(lang);
    ui_i18n_set_lang(lang);
    ui_render_screen(UI_SCR_HOME, &m);
    settle();
}

/* A first import often leaves exactly one book or one track on the card. */
static void sweep_small_library(uint8_t lang)
{
    ui_model_t m = fresh(lang);
    m.books_count = m.books_authors = m.music_count = m.music_tracks = m.music_albums = 1u;
    m.home_focus = 2u;
    show(UI_SCR_HOME, &m, "home_one_book");
    m.home_focus = 3u;
    show(UI_SCR_HOME, &m, "home_one_track");
    m.music_resume_shuffle = 1u;
    show(UI_SCR_HOME, &m, "home_one_shuffle");
    m.music_resume_shuffle = 0u;
    m.books_count = m.music_tracks = 3u;
    m.home_focus = 2u;
    show(UI_SCR_HOME, &m, "home_one_author");
    m.home_focus = 3u;
    show(UI_SCR_HOME, &m, "home_one_album");

    ui_file_entry_t rows[2] = {
        { .filename = "R. L. Stevenson", .is_header = 1 },
        { .filename = "Jekyll and Hyde", .is_dir = 1, .duration_sec = 1u },
    };
    m = fresh(lang);
    m.files = rows;
    m.file_count = m.files_cap = 2;
    m.files_is_grouped = 1;
    m.file_sel = m.file_sel_ord = m.file_sel_total = 1;
    m.files_lib = OPENFW_LIB_BOOKS;
    snprintf(m.files_title, sizeof(m.files_title), "%s", ui_tr_lang(lang, UI_STR_TILE_BOOKS));
    show(UI_SCR_FILES, &m, "books_one_chapter");
    strcpy(rows[0].filename, "Artist");
    strcpy(rows[1].filename, "Album");
    m.files_lib = OPENFW_LIB_MUSIC;
    snprintf(m.files_title, sizeof(m.files_title), "%s", ui_tr_lang(lang, UI_STR_TILE_MUSIC));
    show(UI_SCR_FILES, &m, "music_one_track");
}

static void sweep_storage(uint8_t lang)
{
    ui_model_t m = fresh(lang);
    m.sd_total_mb = 32u;
    m.sd_free_sec = 8u * 60u;
    show(UI_SCR_ABOUT, &m, "about_small_card");
    m.sd_total_mb = 122000u;
    m.sd_free_sec = 45u;
    show(UI_SCR_ABOUT, &m, "about_low_space");
    m.home_focus = 1u;
    show(UI_SCR_HOME, &m, "home_low_space");
    m.sd_ok = 0;
    show(UI_SCR_ABOUT, &m, "about_no_card");
}

static void sweep(uint8_t lang)
{
    sweep_home(lang);
    sweep_rec(lang);
    sweep_files(lang);
    sweep_player(lang);
    sweep_settings(lang);
    sweep_system(lang);
    sweep_bt(lang);
    sweep_hp_messages(lang);
    sweep_toasts(lang);
    sweep_small_library(lang);
    sweep_storage(lang);
}

static uint32_t parse_langs(const char *arg)
{
    if (strcmp(arg, "all") == 0) return (1u << UI_LANG_COUNT) - 1u;
    if (strcmp(arg, "none") == 0) return 0u;
    uint32_t mask = 0u;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", arg);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        int hit = 0;
        for (unsigned l = 0; l < (unsigned)UI_LANG_COUNT; l++) {
            if (strcmp(tok, k_lang_tag[l]) == 0) {
                mask |= 1u << l;
                hit = 1;
            }
        }
        if (!hit) {
            fprintf(stderr, "ui_gallery: unknown language \"%s\"\n", tok);
            exit(2);
        }
    }
    return mask;
}

int main(int argc, char **argv)
{
    int check = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            check = 1;
        } else if (strcmp(argv[i], "--langs") == 0 && i + 1 < argc) {
            g_snap_mask = parse_langs(argv[++i]);
        } else if (argv[i][0] != '-') {
            g_out_dir = argv[i];
        } else {
            fprintf(stderr, "usage: ui_gallery <out_dir> [--langs EN,IT,...|all|none] [--check]\n");
            return 2;
        }
    }
    char path[640];
    snprintf(path, sizeof(path), "%s/audit.tsv", g_out_dir);
    g_audit = fopen(path, "w");
    if (!g_audit) {
        perror(path);
        return 2;
    }
    fprintf(g_audit, "lang\tstate\tkind\tdetail\ttext\n");

    lcd_set_rotation(1);
    init_base();
    for (uint8_t lang = 0u; lang < (uint8_t)UI_LANG_COUNT; lang++) sweep(lang);

    /* contrast.tsv: lowest ratio first */
    snprintf(path, sizeof(path), "%s/contrast.tsv", g_out_dir);
    FILE *cf = fopen(path, "w");
    if (!cf) {
        perror(path);
        return 2;
    }
    fprintf(cf, "ratio\ttext\tbehind\tfont\tlabels\tlang\tstate\texample\n");
    for (int done = 0; done < g_contrast_n; done++) {
        int lo = -1;
        for (int i = 0; i < g_contrast_n; i++) {
            if (g_contrast[i].count != 0u &&
                (lo < 0 || contrast_ratio(g_contrast[i].fg, g_contrast[i].bg) <
                               contrast_ratio(g_contrast[lo].fg, g_contrast[lo].bg))) {
                lo = i;
            }
        }
        const contrast_pair_t *cp = &g_contrast[lo];
        uint8_t fr, fgc, fb, br, bgc, bb;
        rgb565_to_rgb888(cp->fg, &fr, &fgc, &fb);
        rgb565_to_rgb888(cp->bg, &br, &bgc, &bb);
        double ratio = contrast_ratio(cp->fg, cp->bg);
        fprintf(cf, "%.2f\t#%02X%02X%02X\t#%02X%02X%02X\t%s\t%u\t%s\t%s\t%s\n",
                ratio, fr, fgc, fb, br, bgc, bb,
                cp->font == 2u ? "lg" : cp->font == 1u ? "md" : "sm", (unsigned)cp->count, cp->lang, cp->tag, cp->txt);
        if (ratio < (cp->font == 2u ? CONTRAST_MIN_LARGE : CONTRAST_MIN)) {
            char detail[64], what[96];
            snprintf(detail, sizeof(detail), "%.2f:1 #%02X%02X%02X on #%02X%02X%02X", ratio, fr, fgc, fb, br, bgc, bb);
            snprintf(what, sizeof(what), "%s (%s, %u labels)", cp->txt[0] ? cp->txt : "(icon)",
                     cp->font == 2u ? "lg" : cp->font == 1u ? "md" : "sm", (unsigned)cp->count);
            finding(cp->lang, cp->tag, "CONTRAST", detail, what);
        }
        g_contrast[lo].count = 0u;
    }
    fclose(cf);
    fclose(g_audit);
    snprintf(path, sizeof(path), "%s/audit.tsv", g_out_dir);

    printf("ui_gallery: %u states in %u languages, %d screenshots, %u text-fit findings (%s)\n",
           g_states / (unsigned)UI_LANG_COUNT, (unsigned)UI_LANG_COUNT, g_shot_no, g_findings, path);
    return (check && g_findings != 0u) ? 1 : 0;
}
