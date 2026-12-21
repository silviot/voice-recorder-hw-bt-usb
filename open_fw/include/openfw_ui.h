/*
 * Zirmeto OpenFW — 160x80 Landscape Anti-Aliased UI Contract
 *
 * Defines the RGB565 palette, UI icon identifiers, live 128-pt FFT Mel
 * spectrogram, shared formatting helpers, and the hardware-agnostic UI
 * state model (ui_model_t) bound onto LVGL v9 / EEZ Studio screens.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_UI_H
#define OPENFW_UI_H

#include <stdint.h>
#include "openfw.h"
#include "openfw_cwx.h"
#include "openfw_i18n.h"

#include "openfw_ui_colors.h"

#define UI_W            160
#define UI_H            80
#define UI_BAR_H        14

/* Book and album snapshots share the prepared transcript pages. A placeholder
 * reserves the cover's space while the selection settles or if a file is bad. */
#define UI_COVER_SIDE   40u
#define UI_COVER_BYTES  (UI_COVER_SIDE * UI_COVER_SIDE * 2u)
#define UI_COVER_NOTE   UINT8_MAX
_Static_assert(UI_COVER_BYTES <= CWR_PAGE_BYTES, "album cover must fit an IPC page");

/* =========================================================================
 * UI Icon Identifiers (mapped to glyphs/widgets in ui_theme.c / EEZ Studio)
 * ========================================================================= */
typedef enum {
    UI_ICON_NONE = 0,
    UI_ICON_PLAY,
    UI_ICON_PAUSE,
    UI_ICON_STOP,
    UI_ICON_DOT,
    UI_ICON_LEFT,
    UI_ICON_RIGHT,
    UI_ICON_UP,
    UI_ICON_DOWN,
    UI_ICON_REW,
    UI_ICON_FFW,
    UI_ICON_CHECK,
    UI_ICON_SPK,
    UI_ICON_HP,
    UI_ICON_FLAG,
    UI_ICON_BOLT,
    UI_ICON_FILES,
    UI_ICON_SETUP,
    UI_ICON_BT,
    UI_ICON_USB,
    UI_ICON_MIC,
    UI_ICON_BOOK,
    UI_ICON_MUSIC,
    UI_ICON_SHUFFLE,
    UI_ICON_PINECONE,
    UI_ICON_EQUALIZER,
    UI_ICON_VOICE,
    UI_ICON_SUN,
    UI_ICON_MOON,
    UI_ICON_CLOCK,
    UI_ICON_SKIP,
    UI_ICON_GLOBE,
    UI_ICON_OUTPUT,
    UI_ICON_SYNC,
    UI_ICON_POWER,
    UI_ICON_DIAGNOSTICS,
    UI_ICON_SET_MIC,
    UI_ICON_SET_USB,
    UI_ICON_SET_HP,
} ui_icon_t;

/* =========================================================================
 * Shared Formatting Helpers (src/ui/ui_theme.c)
 * ========================================================================= */
void ui_format_duration(char *dst, int dst_len, uint32_t secs);
void ui_format_clock(char *dst, int dst_len, uint8_t hour, uint8_t minute);
void ui_format_free_time(char *dst, int dst_len, uint32_t free_secs);
void ui_format_date_label(char *dst, int dst_len,
                          const rtc_datetime_t *now, const rtc_datetime_t *rec);
void ui_format_date_label_lang(char *dst, int dst_len,
                               const rtc_datetime_t *now, const rtc_datetime_t *rec, uint8_t lang);

/* =========================================================================
 * Live 128-pt FFT Mel Spectrogram (ui_spectrogram.c)
 * ========================================================================= */
#define UI_SPEC_W       144u
#define UI_SPEC_H       24u
#define UI_SPEC_FFT_N   128u

typedef struct {
    uint16_t pixels[UI_SPEC_H][UI_SPEC_W]; /* scrolling RGB565 framebuffer */
    uint8_t  markers[UI_SPEC_W];           /* 1 if a marker sits at column x */
    uint16_t col_count;
} ui_spectrogram_t;

void ui_spec_reset(ui_spectrogram_t *sp);
void ui_spec_push_pcm(ui_spectrogram_t *sp, const int16_t *pcm, uint32_t frames,
                      uint8_t channels, int vor_paused);
void ui_spec_drop_marker(ui_spectrogram_t *sp);
void ui_spec_blit(const ui_spectrogram_t *sp, int16_t x, int16_t y);

/* =========================================================================
 * UI Screen Models & State Machine (ui_screens.c)
 * ========================================================================= */
typedef enum {
    UI_SCR_HOME = 0,
    UI_SCR_REC,
    UI_SCR_SAVED,
    UI_SCR_FILES,
    UI_SCR_PLAYER,
    UI_SCR_DELETE,
    UI_SCR_SETTINGS,
    UI_SCR_ABOUT,
    UI_SCR_USB,
    UI_SCR_BT,
    UI_SCR_CHARGE,
    UI_SCR_POWER,
    UI_SCR_OFF,
#if OPENFW_LOGS
    UI_SCR_HSPROBE,     /* Headset button probe (diagnostic, reuses the About layout) */
#endif
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    UI_SCR_LIST,            /* BT=1: generic list on the Settings layout (Bluetooth mode choice, headphones) */
#endif
#if OPENFW_LOGS
    UI_SCR_DEBUG,           /* live key ladder on the About layout */
#endif
} ui_screen_id_t;

/* Settings rows 0..8 are fixed (sound .. USB disk; mic gain is automatic); then BT=1 (not HCI_PROBE) adds
 * "Audio output", "Auto sync", "Auto off", then About, then (LOGS=1 only) Headset button test last. Row indices are
 * UI-only: nothing persisted is indexed by them (settings.bin stores fields, bt_hp_cfg.bin the output mode). */
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID && !(defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE)
#define UI_SET_ROW_AOUT      9
#define UI_SET_ROW_AUTO_SYNC 10
#define UI_SET_ROW_AUTO_OFF  11
#define UI_SET_ROW_ABOUT     12
#if OPENFW_LOGS
#define UI_SET_HSPROBE       13
#define UI_SET_DEBUG         14
#define UI_SET_COUNT         15
#else
#define UI_SET_COUNT         13
#endif
#else
#define UI_SET_ROW_ABOUT  9
#if OPENFW_LOGS
#define UI_SET_HSPROBE    10
#define UI_SET_DEBUG      11
#define UI_SET_COUNT      12
#else
#define UI_SET_COUNT      10
#endif
#endif
#define UI_LIST_ROWS      12        /* UI_SCR_LIST rows (title + 3 visible, scrolled) */

typedef enum {
    UI_SKIP_JUMP = 0,        /* LEFT/RIGHT tap: jump UI_JUMP_SEC (Music skips tracks); hold: the player speed dial (settings.bin value 0) */
    UI_SKIP_LEGACY_10_30,    /* old 10/30 s skip setting, loaded as UI_SKIP_JUMP */
    UI_SKIP_TRACK,           /* LEFT/RIGHT tap: change file; hold: scrub */
} ui_skip_mode_t;

#define UI_JUMP_SEC 10       /* one LEFT/RIGHT tap at 1x; the "10s" texts in ui_i18n.c say the same number */

/* Player speed dial: signed playback speed, no 0. |speed| <= 4 is audible,
 * 8x and above seek silently. Returns the next speed toward dir (+1/-1),
 * clamped at the ends. From UI_SPEED_CALM up the position moves too fast to
 * read, so the text that follows it is redrawn only every UI_CALM_TEXT_MS. */
#define UI_SPEED_SILENT 8
#define UI_SPEED_CALM   16
#define UI_SPEED_MAX    64
#define UI_CALM_TEXT_MS 500u
static inline int ui_speed_step(int speed, int dir)
{
    static const int8_t ladder[] = { -64, -32, -16, -8, -4, -2, -1, 1, 2, 4, 8, 16, 32, 64 };
    const int n = (int)(sizeof(ladder) / sizeof(ladder[0]));
    int i = 0;
    while (i < n - 1 && ladder[i] < speed) i++;
    if (ladder[i] != speed && dir < 0 && i > 0) i--; /* off-ladder: nearest step that way */
    else if (ladder[i] == speed) i += dir > 0 ? 1 : -1;
    if (i < 0) i = 0;
    if (i > n - 1) i = n - 1;
    return ladder[i];
}

/* Player volume: 10 steps shown as 0 %..100 % on the 32 hardware levels (settings.bin keeps the level 0..31).
 * Step s sits at level round(s * 31 / 10): 0, 3, 6, 9, 12, 16, 19, 22, 25, 28, 31. */
#define UI_VOL_STEPS 10u
static inline uint8_t ui_vol_step_level(unsigned step)
{
    if (step > UI_VOL_STEPS) step = UI_VOL_STEPS;
    return (uint8_t)((step * 31u + UI_VOL_STEPS / 2u) / UI_VOL_STEPS);
}
/* The percent shown for a level: the nearest step (a level off the grid reads as the step next to it). */
static inline unsigned ui_vol_pct(unsigned level)
{
    if (level > 31u) level = 31u;
    return ((level * UI_VOL_STEPS + 15u) / 31u) * (100u / UI_VOL_STEPS);
}
/* One VOL+ (dir > 0) or VOL- press: the next step that way from the percent shown now, clamped at 0 and 31.
 * So a press always changes the percent shown unless it is already 0 % or 100 %. A level off the grid (an old
 * settings.bin, the default 18, a headset's own volume) reads as its nearest step: 18 shows 60 %, so VOL+
 * goes to 22 (70 %) and VOL- to 16 (50 %); it does not stop on 19, which shows 60 % too. */
static inline uint8_t ui_vol_step(unsigned level, int dir)
{
    unsigned shown = ui_vol_pct(level) / (100u / UI_VOL_STEPS);
    if (dir > 0) {
        return ui_vol_step_level(shown + 1u);   /* ui_vol_step_level() clamps at UI_VOL_STEPS (31) */
    }
    return ui_vol_step_level(shown > 0u ? shown - 1u : 0u);
}

typedef enum {
    UI_SCR_OFF_15S = 0,
    UI_SCR_OFF_30S,
    UI_SCR_OFF_1M,
    UI_SCR_OFF_5M,
    UI_SCR_OFF_NEVER,
} ui_screen_off_t;

typedef struct {
    uint8_t lang;           /* ui_lang_t (0=English default); keeps openfw_persist_t 64-byte layout */
    uint8_t mic_gain;       /* 0..31 (default 20) */
    uint8_t sound_mode;     /* 0=Raw, 1=Clarity (default), 2=Bypass */
    uint8_t channels;       /* 1=1ch, 2=2ch (default) */
    uint8_t vor_enabled;    /* 0=Off (default), 1=On */
    uint8_t brightness_idx; /* 0..4 => 20,40,60,80(def),100% */
    uint8_t screen_off_idx; /* ui_screen_off_t (default 30s) */
    uint8_t skip_mode;      /* ui_skip_mode_t (default UI_SKIP_JUMP) */
    uint8_t hp_vol;         /* 0..31 (default 18); the player moves it on the ui_vol_step() grid */
    uint8_t spk_vol;        /* 0..31 (default 18); the player moves it on the ui_vol_step() grid */
} ui_settings_t;

/* Zero for chapters and for the other libraries. Other shares the physical root. */
enum { BOOKS_NONE, BOOKS_AUTHORS, BOOKS_WORKS, BOOKS_OTHER };

#define UI_MARK_NONE    0u
#define UI_MARK_PLAY    1u
#define UI_MARK_DONE    2u
#define UI_MARK_SHUFFLE 3u

typedef struct {
    char           filename[64];       /* 0..63: raw UTF-8 filename or header/Other/Shuffle label */
    rtc_datetime_t dt;                 /* 64..71: timestamp (8 B) */
    uint32_t       duration_sec;       /* 72..75: secs, or chapter/track count at roots */
    uint32_t       resume_sec;         /* 76..79: secs, or cur_chapter_1based at Books root */
    uint8_t        unplayed       : 1; /* 80 b0 */
    uint8_t        has_transcript : 2; /* 80 b1..2 */
    uint8_t        channels       : 3; /* 80 b3..5 */
    uint8_t        is_dir         : 1; /* 80 b6 */
    uint8_t        in_record_dir  : 1; /* 80 b7 */
    uint8_t        is_header      : 1; /* 81 b0: Author/Artist/Other non-selectable header */
    uint8_t        mark           : 2; /* 81 b1..2: UI_MARK_{NONE,PLAY,DONE,SHUFFLE} */
    uint8_t        strip_num      : 1; /* 81 b3: display stripped leading number */
    uint8_t        loose_root     : 1; /* 81 b4: Music "Loose tracks" virtual album / loose wav */
    uint8_t        wav_probed     : 1; /* 81 b5: audio header/stream metadata probe attempted */
    uint8_t        in_record_ns   : 1; /* 81 b6: 1 when file lives in /record-ns */
    uint8_t        duration_known : 1; /* 81 b7: 1 when duration_sec is verified exact (safe for resume clamp) */
    uint8_t        parent_hdr_idx;     /* 82: 0xFF = root/Other/flat, else header row idx */
    uint8_t        title_off      : 6; /* 83 b0..5: first display byte in filename[64] */
    uint8_t        shared_credit  : 1; /* 83 b6: repeated "Artist - " in this album */
    uint8_t        has_versions   : 1; /* 83 b7: same title, different parenthetical takes */
} ui_file_entry_t;
_Static_assert(sizeof(((ui_file_entry_t *)0)->filename) <= 64u, "title_off must fit six bits");
_Static_assert(sizeof(ui_file_entry_t) <= 88u, "ui_file_entry_t must be <= 88 bytes");

#define UI_BT_BG_OFF    0u
#define UI_BT_BG_CONN   1u
#define UI_BT_BG_XFER   2u
#define UI_BT_BG_QUEUE  3u

#define UI_HOME_MAX_TILES 6u

typedef enum {
    UI_HOME_TILE_LAST  = 0,
    UI_HOME_TILE_FILES = 1, /* /record + /cassini */
    UI_HOME_TILE_BOOKS = 2, /* /audiobooks (auto-shown when books_count > 0) */
    UI_HOME_TILE_MUSIC = 3, /* /music (auto-shown when music_count > 0) */
    UI_HOME_TILE_SETUP = 4,
    UI_HOME_TILE_SYNC  = 5,
} ui_home_tile_id_t;

typedef struct {
    /* Global hardware telemetry */
    rtc_datetime_t now;
    uint8_t        batt_pct;
    uint16_t       batt_mv;
    int            charging;
    int            hp_plugged;
    int            sd_ok;
    uint32_t       sd_total_mb;
    uint32_t       sd_free_sec;
    char           bt_name[16];

    /* Settings */
    ui_settings_t  cfg;

    /* Home */
    uint8_t        home_focus;      /* 0 .. active_tiles - 1 (def 1=Files) */
    uint8_t        rec_count_valid; /* 1 when rec_count holds /record+/record-ns total */
    uint8_t        last_in_books;   /* 1 when last_file lives under /audiobooks */
    uint8_t        last_lib;        /* OPENFW_LIB_{FILES,BOOKS,MUSIC} */
    uint16_t       rec_count;       /* /record + /record-ns item count for Files Home card */
    uint16_t       books_count;     /* /audiobooks item count (>0 enables Books tile on Home) */
    uint16_t       music_count;     /* /music album count (>0 enables Music tile on Home) */
    uint16_t       books_authors;   /* /audiobooks distinct author count */
    uint16_t       music_albums;    /* /music album count */
    uint16_t       music_tracks;    /* /music total track count */
    uint16_t       books_resume_idx;
    uint16_t       books_resume_total;
    uint16_t       music_resume_idx;
    uint16_t       music_resume_total;
    uint8_t        music_resume_shuffle;
    char           books_resume_title[24];
    char           music_resume_title[24];
    int            has_last;
    ui_file_entry_t last_file;

    /* Recording */
    uint32_t       rec_sec;
    uint8_t        rec_blink;       /* 0 or 1 at 1 Hz */
    uint8_t        rec_vor_wait;    /* 1 when VOR paused */
    uint8_t        rec_stopped;     /* 1 when stopped with REC switch still ON */
    char           rec_stop_reason[24];
    char           rec_filename[64];
    uint16_t       rec_markers;
    uint8_t        rec_vu_l;
    uint8_t        rec_vu_r;
    uint8_t        rec_peak_l;
    uint8_t        rec_peak_r;
    uint8_t        rec_clip_l;
    uint8_t        rec_clip_r;
    uint8_t        rec_gain_bar;    /* 1 while VOL+/- adjusting gain */
    char           rec_warn[36];    /* non-empty => amber/red warning pill */
    uint16_t       rec_warn_col;
    ui_spectrogram_t *spec;

    /* Saved card */
    uint32_t       saved_sec;
    uint8_t        saved_channels;
    uint8_t        saved_frac_pct;  /* 0..100 remaining green countdown bar */
    char           saved_filename[64];
    rtc_datetime_t saved_dt;

    /* Files */
    uint8_t        files_lib;       /* OPENFW_LIB_* for this browser, independent of Last */
    uint8_t        cover_page;      /* 0 list, UI_COVER_NOTE placeholder, else CWR page + 1 */
    const ui_file_entry_t *files;
    int            files_offset;    /* logical index of files[0] (0 unless windowed for CPU1 IPC) */
    int            files_cap;       /* >0 caps readable entries in files[]; 0 means file_count */
    int            file_count;
    int            file_sel;
    int            file_scroll;
    char           files_title[24]; /* library, opened folder, or focused author or artist */
    /* In-screen navigation (e.g. folder enter/leave): bump nav_seq via
     * ui_model_nav() and the next render pushes the page in nav_dir. */
    uint8_t        nav_seq;
    uint8_t        nav_dir;         /* UI_NAV_FORWARD / UI_NAV_BACK */
    uint8_t        books_level : 2;
    uint8_t        files_is_grouped : 1;/* Books author/book lists or Music root */

    /* Player */
    uint8_t        play_lib;        /* OPENFW_LIB_* of the playing path, including Shuffle */
    ui_file_entry_t play_file;
    uint32_t       play_pos_sec;
    uint32_t       play_pos_ms;      /* millisecond playback position for smooth progress */
    uint32_t       play_dur_ms;      /* millisecond duration for smooth progress */
    uint8_t        play_state;       /* 0=Playing, 1=Paused, 2=End */
    int8_t         play_scrub_speed; /* speed dial: 0=1x normal, else -64..-1, 2..64 */
    uint8_t        play_vol_hi;      /* 1 while the volume changes and for 1.5 s after: the volume overlay shows */
    uint8_t        play_bt_audio;    /* 1 when routed over BT headphones */
    uint8_t        play_bt_vol;      /* 0..31 BT headphone volume */
    uint8_t        play_vu_l;
    uint8_t        play_vu_r;
    uint8_t        play_text_hold;   /* 1: the time readout keeps what it showed (dial at UI_SPEED_CALM and faster;
                                      * play_pos_sec itself stays live for auto-resume) unless play_text_seq moved */
    int            play_has_transcript;
    uint8_t        play_has_prev;    /* set by caller: a previous file exists */
    uint8_t        play_has_next;    /* set by caller: a next file exists */
    uint8_t        play_autoplay;    /* set by caller: continue with the next file at end of track */
    uint8_t        play_is_shuffle;  /* 1 when playing via Music Shuffle all */
    uint8_t        player_hide_cwx;  /* 1 to hide .cwx text view and show standard player */
    uint8_t        player_track_first;/* 1 for release-edge PREV/NEXT track skip + hold scrub */
    int8_t         play_jump;        /* -1 / +1 for 1 s after a UI_JUMP_SEC jump back / forward, else 0 */
    uint8_t        play_text_seq;    /* +1 on each UI_CALM_TEXT_MS turn of the time readout. CPU1 sees only the newest
                                      * snapshot, so the turn's own frame (hold 0) may never reach it: a held frame
                                      * with a new seq is a turn too. One byte: it fills a padding hole, and
                                      * cpu1_ui_slot_t has no room for a 4-byte copy of the shown seconds */
    uint16_t       play_item_idx;    /* 1-based chapter/track index */
    uint16_t       play_item_total;  /* folder chapter/track count (or total shuffle tracks) */
    char           play_ctx_tag[16]; /* e.g. "3/10" or "🔀" */
    char           play_ctx_title[24]; /* Book title, Album title, or Shuffle Artist */
    void         (*play_tick_cb)(uint32_t now_ms); /* optional, called by the player after each UI tick */
    cwx_tr_slot_t  tr_lines[CWX_TR_VIEW_LINES]; /* [0]=above, [1..4]=visible, [5]=below */
    int8_t         tr_active_slot;   /* 1..4 active row in tr_lines[], or -1 */
    uint8_t        tr_page;          /* zero: native, otherwise CWR page number + 1 */
    int32_t        tr_top_line_id;   /* monotonic line_id of tr_lines[1] (drives scroll anim) */
    uint8_t        tr_spoken_len;    /* spoken prefix bytes in active line */
    uint8_t        tr_word_start;    /* active word byte offset in active line */
    uint8_t        tr_word_len;      /* active word byte len (0 = silence/no pill) */
    uint8_t        tr_speaker;       /* active speaker index */
    uint16_t       tr_speaker_color; /* active speaker RGB565 color (0 = palette fallback) */
    char           tr_speaker_name[20]; /* active speaker label */

    /* Delete confirmation */
    uint8_t        del_hold_pct;    /* 0..100 */
    uint8_t        del_holding;

    /* Settings */
    int            set_sel;         /* 0..UI_SET_COUNT-1 */
    int            set_scroll;
    uint8_t        set_edit_clock;  /* 0=no, 1=hour, 2=min */
    uint8_t        set_edit_h;
    uint8_t        set_edit_m;
    uint8_t        set_input_vu;    /* live input meter on Mic gain row */
    uint8_t        set_input_peak;

    /* USB */
    uint8_t        vbus_present;
    uint8_t        usb_read_act;
    uint8_t        usb_write_act;
    uint16_t       file_sel_ord;    /* 1-based selectable ordinal (excluding headers) */
    uint16_t       file_sel_total;  /* total selectable items (excluding headers) */
    uint64_t       usb_tx_bytes;    /* device -> host (IN) */
    uint64_t       usb_rx_bytes;    /* host -> device (OUT) */

    /* Bluetooth Sync */
    uint8_t        bt_state;        /* 0=wait, 1=conn, 2=file transfer (bt_xfer_*) */
    char           bt_peer[24];
    uint8_t        bt_xfer_up;      /* 1: phone -> device; 0: device -> phone */
    char           bt_xfer_name[24];
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    uint8_t        bt_phone_known;  /* previously authenticated phone, in the gap before bt_xfer_done */
#endif
    uint32_t       bt_xfer_done;    /* bytes */
    uint32_t       bt_xfer_total;   /* bytes; 0 = unknown: no bar */
    uint8_t        bt_pct;          /* bt_xfer_done of bt_xfer_total, 0..100 */
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    /* BT=1 phone mode (bt_xrec_get_ui): SSP numeric-comparison prompt and pairing state; bt_peer = prompt peer */
    uint8_t        bt_prompt;       /* 1: show bt_digits, ENTER accepts, BACK rejects */
    uint8_t        bt_prompt_s;     /* seconds until the prompt rejects by itself */
    uint8_t        bt_bonded;       /* the shown peer holds a MITM bond */
    uint16_t       bt_window_s;     /* pairing window seconds left (0 = closed) */
    char           bt_digits[8];
    /* BT=1 generic list screen (UI_SCR_LIST): Bluetooth mode choice, headphones screen. Text from openfw_i18n_bt.h;
     * the buffers hold the longest translation (UTF-8: Cyrillic is 2 bytes a letter), tests/test_ui_render.c. */
    char           list_title[20];
    char           list_sub[12];
    uint8_t        list_n, list_sel, list_scroll;
    char           list_lbl[UI_LIST_ROWS][34];
    char           list_val[UI_LIST_ROWS][14];
    uint8_t        list_val_col[UI_LIST_ROWS];   /* 0 dim, 1 ink, 2 green, 3 amber */
    char           list_foot[64];
    uint8_t        bt_out_mode;     /* Settings "Audio output": 0 Speaker, 1 Headphones, 2 Both */
    uint8_t        bt_auto_sync;    /* Settings "Auto sync": 0 Off, 1 On (default) */
    uint8_t        bt_auto_off;     /* Settings "Auto off": 0 Off, 1 2m, 2 5m (default), 3 15m */
    uint8_t        bt_bg_syncing;   /* 1 while background phone sync is active */
    uint8_t        bt_bg_state;     /* UI_BT_BG_* */
    uint8_t        bt_sync_pending; /* +XREC:SYNC,<pending> count on phone (0..99) */
    uint8_t        bt_unsynced_count; /* untranscribed WAV files in /record (0..99) */
#endif

    /* Power off */
    uint8_t        power_hold_pct;  /* 0..100 */

    /* Active Toast overlay */
    char           toast_msg[40];      /* UTF-8; keep every toast under 40 bytes (Cyrillic: 2 bytes a letter),
                                        * cpu1_ui_slot_t has no room for a longer one */
    uint16_t       toast_col;       /* UI_COL_AMBER / UI_COL_TEXT / UI_COL_GREEN */

    /* The two diagnostic screens are mutually exclusive. Keep the CPU1
     * snapshot size unchanged. */
    union {
        struct {
            uint8_t hsp_secs_left, hsp_phase, hsp_prompt;
            int8_t  hsp_plug;
        };
        struct {
            uint16_t debug_adc;
            uint8_t  debug_key;
        };
    };
} ui_model_t;

/* CPU0 calls this on its copy of the model between begin_write and publish.
 * The thumbnail and transcript are exclusive. CPU1 can retain the slot until
 * finish_read, while the producer page can be reused for the next screen. */
static inline void ui_stage_snapshot_media(ui_model_t *dst, ui_screen_id_t scr, unsigned slot)
{
    unsigned page = CWR_SLOT0 + slot;
    if (scr != UI_SCR_FILES) dst->cover_page = 0u;
    if (scr != UI_SCR_PLAYER || dst->play_has_transcript != 1 || dst->player_hide_cwx)
        dst->tr_page = 0u;
    if (dst->tr_page == CWR_PLAYER + 1u) {
        __builtin_memcpy(cwr_page(page), cwr_page(CWR_PLAYER), CWR_PAGE_BYTES);
        dst->tr_page = (uint8_t)(page + 1u);
    } else if (dst->cover_page == CWR_PLAYER + 1u) {
        __builtin_memcpy(cwr_page(page), cwr_page(CWR_PLAYER), UI_COVER_BYTES);
        dst->cover_page = (uint8_t)(page + 1u);
    }
}

/* Same values as ui_transition_t (src/ui/ui_port.h). */
#define UI_NAV_FORWARD 1u
#define UI_NAV_BACK    2u

static inline uint8_t ui_home_build_tiles(const ui_model_t *m, uint8_t out_tiles[UI_HOME_MAX_TILES])
{
    uint8_t n = 0u;
    out_tiles[n++] = (uint8_t)UI_HOME_TILE_LAST;
    out_tiles[n++] = (uint8_t)UI_HOME_TILE_FILES;
    if (m && m->sd_ok && m->books_count > 0u) {
        out_tiles[n++] = (uint8_t)UI_HOME_TILE_BOOKS;
    }
    if (m && m->sd_ok && m->music_count > 0u) {
        out_tiles[n++] = (uint8_t)UI_HOME_TILE_MUSIC;
    }
    out_tiles[n++] = (uint8_t)UI_HOME_TILE_SETUP;
    out_tiles[n++] = (uint8_t)UI_HOME_TILE_SYNC;
    return n;
}

/* Request a push transition for the next render of the same screen. */
static inline void ui_model_nav(ui_model_t *m, uint8_t dir)
{
    m->nav_dir = dir;
    m->nav_seq++;
}

void ui_settings_defaults(ui_settings_t *cfg);
int ui_poll_power_button(ui_screen_id_t screen, ui_model_t *model, uint32_t now);
int ui_screen_is_off(void);     /* the display is off (idle timeout or POWER): the player's pocket lock applies */
void ui_render_screen(ui_screen_id_t scr, const ui_model_t *m);
void ui_rec_update_live(const ui_model_t *m);
void ui_rec_push_live(const ui_model_t *m, const int16_t *pcm, uint32_t frames,
                      uint8_t channels, int vor_paused, int full_render);
void ui_spec_reset_async(ui_spectrogram_t *sp);
void ui_spec_drop_marker_async(ui_spectrogram_t *sp);
void ui_render_screen_sync(ui_screen_id_t scr, const ui_model_t *m);
void ui_rec_update_live_sync(const ui_model_t *m);
void ui_dispatch_tick(void);
int  ui_dispatch_is_animating(void);

/* =========================================================================
 * Persistent Settings & Last-Played Resume State (/cassini/settings.bin)
 * ========================================================================= */
#define OPENFW_PERSIST_MAGIC   0x3143464Fu /* "OFC1" little-endian */
#define OPENFW_PERSIST_VERSION 1u

typedef struct {
    uint32_t      magic;
    uint16_t      version;
    uint8_t       has_last;
    uint8_t       reserved0;
    ui_settings_t cfg;
    uint8_t       reserved1[2];
    uint32_t      last_resume_sec;
    char          last_filename[32];
    uint8_t       reserved2[6];
    uint16_t      crc16;
} openfw_persist_t;

#define OPENFW_PERSIST_LOC_MAGIC_V1   0x314C464Fu /* "OFL1" little-endian */
#define OPENFW_PERSIST_LOC_VERSION_V1 1u
#define OPENFW_PERSIST_LOC_MAGIC      0x324C464Fu /* "OFL2" little-endian */
#define OPENFW_PERSIST_LOC_VERSION    2u

#define OPENFW_LIB_FILES              0u
#define OPENFW_LIB_BOOKS              1u
#define OPENFW_LIB_MUSIC              2u
#define OPENFW_LIB_COUNT              3u

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t  has_last;
    uint8_t  reserved0;
    uint32_t last_resume_sec;
    char     last_filename[64];
    char     last_dir[48];
    uint8_t  reserved1[2];
    uint16_t crc16;
} openfw_persist_loc_t;

typedef struct {
    char     dir[160];       /* e.g. "/audiobooks/Stevenson/Jekyll Hyde" */
    char     filename[64];   /* e.g. "03 Dr Jekyll Was Quite at Ease.wav" */
    uint32_t resume_sec;     /* saved position in seconds for each library */
    uint16_t item_idx;       /* 1-based chapter/track index */
    uint16_t item_total;     /* folder chapter/track count */
    uint8_t  valid;          /* 1 when populated */
    uint8_t  shuffle;        /* Music: 1 if last session was Shuffle all */
    uint16_t reserved;
} openfw_lib_cursor_t;       /* 236 bytes */

typedef struct {
    uint32_t            magic;      /* "OFL2" (0x324C464Fu) */
    uint16_t            version;    /* 2 */
    uint8_t             active_lib; /* 0=Files, 1=Books, 2=Music */
    uint8_t             reserved0;
    openfw_lib_cursor_t lib[OPENFW_LIB_COUNT];
    uint16_t            reserved1;
    uint16_t            crc16;
} openfw_persist_loc_v2_t;          /* 720 bytes */

int ui_persist_load(exfat_vol_t *vol, ui_settings_t *cfg,
                    char *last_file, uint32_t *last_resume, int *has_last);
int ui_persist_save(exfat_vol_t *vol, const ui_settings_t *cfg,
                    const char *last_file, uint32_t last_resume, int has_last);
int ui_persist_load_loc(exfat_vol_t *vol, char *last_file, uint32_t file_cap,
                        char *last_dir, uint32_t dir_cap,
                        uint32_t *last_resume, int *has_last);
int ui_persist_save_loc(exfat_vol_t *vol, const char *last_file,
                        const char *last_dir, uint32_t last_resume, int has_last);
int ui_persist_load_loc_v2(exfat_vol_t *vol, openfw_persist_loc_v2_t *out);
int ui_persist_save_loc_v2(exfat_vol_t *vol, const openfw_persist_loc_v2_t *loc);

/* =========================================================================
 * Persistent Crash & Watchdog Diagnostics (/cassini/crash.log)
 * ========================================================================= */
#define OPENFW_CRASH_LOG_MAX_BYTES 16384u
#define OPENFW_CRASH_BC_MAGIC      0x43524243u /* "CRBC" little-endian */
#define OPENFW_CRASH_BC_GUARD      0xA55Au

#define OPENFW_CRASH_FLG_REC       0x01u
#define OPENFW_CRASH_FLG_PLAY      0x02u
#define OPENFW_CRASH_FLG_BT_HP     0x04u
#define OPENFW_CRASH_FLG_BT_PHONE  0x08u
#define OPENFW_CRASH_FLG_USB       0x10u

typedef struct {
    uint32_t magic;      /* OPENFW_CRASH_BC_MAGIC when initialized */
    uint32_t uptime_ms;  /* Last sampled millis() before reset */
    uint8_t  screen;     /* ui_screen_id_t */
    uint8_t  active_lib; /* OPENFW_LIB_FILES / BOOKS / MUSIC */
    uint8_t  flags;      /* OPENFW_CRASH_FLG_* bitmask */
    uint8_t  reserved;
    uint16_t vbat_mv;    /* Last sampled battery voltage (mV) */
    uint16_t guard;      /* OPENFW_CRASH_BC_GUARD */
    char     tag[16];    /* Active filename or mode tag (NUL-terminated) */
} openfw_crash_bc_t;     /* 32 bytes */

typedef struct {
    rtc_datetime_t    dt;
    const char       *fw_ver;
    uint32_t          fault_code;
    uint32_t          pc;
    uint32_t          lr;
    uint32_t          cfsr;
    uint32_t          bfar;
    uint32_t          in_exp;
    uint32_t          strike;
    uint32_t          vbat_mv;
    uint8_t           pmu_pon0;
    uint8_t           pmu_pon1;
    uint8_t           pmu_poff;
    uint8_t           pmu_24;
    uint8_t           pmu_26;
    uint8_t           has_bc;
    uint8_t           ring_wrapped;
    openfw_crash_bc_t bc;
} openfw_crash_report_t;

int openfw_crash_bc_is_valid(const openfw_crash_bc_t *bc);
/* /cassini/bt.log: the log ring's new content since *pos, appended under a size cap (persist.c). pos = the ring
 * position already in the file and the ring's reset_gen at that time. */
#define OPENFW_BT_LOG_MAX_BYTES 32768u
typedef struct {
    uint32_t widx;
    uint32_t gen;
} openfw_bt_log_pos_t;
int openfw_bt_log_append(exfat_vol_t *vol, const openfw_log_t *ring, openfw_bt_log_pos_t *pos,
                         const rtc_datetime_t *dt, uint32_t uptime_ms);
/* The bt.log position kept across a soft reboot (main.c, .noinit next to the ring). A session that ends in a reboot
 * (XREC REBOOT, OTA, DFU, a BT hard path) cannot write the card there (BT task, or a fault path); its lines stay in
 * the ring, and the next boot appends them from the kept position instead of starting at its own first line. */
typedef struct {
    uint32_t            magic;
    openfw_bt_log_pos_t pos;
    uint32_t            check;
} openfw_bt_log_keep_t;
void openfw_bt_log_keep_set(openfw_bt_log_keep_t *keep, const openfw_bt_log_pos_t *pos);
/* Boot: *out = where bt.log continues. 1 = resumed from the kept position (the ring holds lines not yet in bt.log),
 * 0 = this boot's lines only (no valid kept position, or it does not fit the ring). */
int openfw_bt_log_pos_resume(const openfw_bt_log_keep_t *keep, const openfw_log_t *ring, int ring_valid,
                             openfw_bt_log_pos_t *out);
int openfw_crash_log_append(exfat_vol_t *vol, const openfw_crash_report_t *rep,
                            const openfw_log_t *log_ring);

#endif /* OPENFW_UI_H */
