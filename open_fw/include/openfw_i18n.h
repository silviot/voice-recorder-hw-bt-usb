/*
 * Cassini OpenFW — Internationalization (i18n)
 *
 * 17 European languages stored in .rodata (Quad XIP NOR, 0 extra SRAM).
 * Language index is persisted in ui_settings_t.lang (/cassini/settings.bin).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_I18N_H
#define OPENFW_I18N_H

#include <stdint.h>

#ifndef OPENFW_LOGS
#define OPENFW_LOGS 1
#endif

typedef enum {
    UI_LANG_EN = 0, /* English (default) */
    UI_LANG_IT,     /* Italiano */
    UI_LANG_FR,     /* Français */
    UI_LANG_ES,     /* Español */
    UI_LANG_DE,     /* Deutsch */
    UI_LANG_NL,     /* Nederlands */
    UI_LANG_DA,     /* Dansk */
    UI_LANG_PL,     /* Polski */
    UI_LANG_SK,     /* Slovenčina */
    UI_LANG_SL,     /* Slovenščina */
    UI_LANG_SV,     /* Svenska */
    UI_LANG_FI,     /* Suomi */
    UI_LANG_CS,     /* Čeština */
    UI_LANG_ET,     /* Eesti */
    UI_LANG_HU,     /* Magyar */
    UI_LANG_BG,     /* Български */
    UI_LANG_RO,     /* Română */
    UI_LANG_RU,     /* Русский */
    UI_LANG_COUNT
} ui_lang_t;

typedef enum {
    /* Date / time / space */
    UI_STR_TODAY = 0,
    UI_STR_YESTERDAY,
    UI_STR_DATE_UNKNOWN,
    UI_STR_LEFT_FMT,           /* "%s left" */
    UI_STR_SPACE_LEFT_FMT,     /* "%s of space left" */

    /* Home tiles & details. The Settings tile shows UI_STR_SETTINGS, the title of the screen it opens. */
    UI_STR_TILE_LAST,          /* "Resume": plays the last played item */
    UI_STR_TILE_FILES,         /* "Recordings" */
    UI_STR_TILE_BOOKS,
    UI_STR_TILE_MUSIC,         /* reserved for future Music tile */
    UI_STR_TILE_SYNC,          /* "Bluetooth": phone sync and headphones */
    UI_STR_STORAGE_ERROR,
    UI_STR_CONNECT_USB_CHECK,
    UI_STR_NOTHING_PLAYED,
    UI_STR_RESUME_AT_FMT,      /* "Resume at %s" */
    UI_STR_PLAY_FROM_START,
    UI_STR_RECORDING_ONE,
    UI_STR_RECORDING_MANY,
    UI_STR_AUDIOBOOKS,
    UI_STR_BOOK_ONE,
    UI_STR_BOOK_MANY,
    UI_STR_GAIN,
    UI_STR_VOR_ON,
    UI_STR_VOR_OFF,
    UI_STR_BT_FILE_SYNC,
    UI_STR_DEVICE_NAME_FMT,    /* "Device name %s" */

    /* Recording & Rec error */
    UI_STR_WAITING_VOICE,
    UI_STR_RESUMES_SPEAK,
    UI_STR_OK_MARK,
    UI_STR_NOT_RECORDING,
    UI_STR_NOTHING_RECORDED,
    UI_STR_SLIDE_REC_OFF_USB,
    UI_STR_USB_CHECK_STORAGE,
    UI_STR_STOPPED,
    UI_STR_STORAGE_FULL,
    UI_STR_WRITE_ERROR,
    UI_STR_LOW_BATTERY,
    UI_STR_START_FAILED,
    UI_STR_SAVED_FILE_FMT,     /* "Saved %s" */
    UI_STR_RECORDED_FMT,       /* "%s recorded" */
    UI_STR_SLIDE_REC_CONT,

    /* Saved screen */
    UI_STR_SAVED,
    UI_STR_SAVED_FOOTER,

    /* Files & empty files */
    UI_STR_FILES,
    UI_STR_FILES_FOOTER,
    UI_STR_NO_RECORDINGS,
    UI_STR_SLIDE_REC_RECORD,

    /* Player */
    UI_STR_PLAYING,
    UI_STR_PAUSED,
    UI_STR_END,
    UI_STR_OK_REPLAY,
    UI_STR_OK_REPLAY_NEXT,
    UI_STR_PREV,
    UI_STR_NEXT,
    UI_STR_PAUSE,
    UI_STR_PLAY,
    UI_STR_FAST,               /* player speed dial: forward 2x/4x */
    UI_STR_REVERSE,            /* reverse -1x..-4x */
    UI_STR_SEEKING,            /* silent 8x and above, either way */

    /* Delete confirm */
    UI_STR_DELETE_Q,
    UI_STR_KEEP_HOLD_OK,
    UI_STR_DEL_FOOTER,

    /* Settings */
    UI_STR_SETTINGS,
    UI_STR_SET_MIC_GAIN,
    UI_STR_SET_SOUND,
    UI_STR_SET_MICS,
    UI_STR_SET_VOR,
    UI_STR_SET_BRIGHTNESS,
    UI_STR_SET_SCREEN_OFF,
    UI_STR_SET_CLOCK,
    UI_STR_SET_SKIP,
    UI_STR_SET_LANGUAGE,
    UI_STR_SET_USB_DISK,
    UI_STR_SET_ABOUT,
    UI_STR_SND_RAW,
    UI_STR_SND_CLARITY,
    UI_STR_SND_BYPASS,
    UI_STR_SKIP_TRACK,
    UI_STR_SKIP_JUMP,       /* "Jump" in English; "10s" (UI_JUMP_SEC) where the row label already means jump */
    UI_STR_NEVER,
    UI_STR_ON,
    UI_STR_OFF,
    UI_STR_CONNECT,
    UI_STR_UNPLUGGED,
    UI_STR_INPUT,
    UI_STR_CLOCK_EDIT_FOOT,
    UI_STR_DESC_ABOUT,
    UI_STR_DESC_SND_RAW,
    UI_STR_DESC_SND_CLARITY,
    UI_STR_DESC_SND_BYPASS,
    UI_STR_DESC_MIC_1CH,
    UI_STR_DESC_MIC_2CH,
    UI_STR_DESC_VOR,
    UI_STR_DESC_BRIGHTNESS,
    UI_STR_DESC_SCREEN_OFF,
    UI_STR_DESC_CLOCK,
    UI_STR_DESC_SKIP,
    UI_STR_DESC_LANGUAGE,
    UI_STR_DESC_USB_MOUNT,
    UI_STR_DESC_USB_PLUG,

    /* About, USB, Bluetooth, Charge, Power */
    UI_STR_ABOUT_STORAGE_FMT,  /* "Storage %u.%u GB · %uh left" */
    UI_STR_ABOUT_BATT_FMT,     /* "Battery %u.%02u V · %u%%" */
    UI_STR_ABOUT_FOOTER,
    UI_STR_USB_EJECT,
    UI_STR_BT_SYNC,
    UI_STR_BT_WAITING,
    UI_STR_BT_OPEN_APP,
    UI_STR_BT_CONNECTED_FMT,   /* "✓ Connected · %s" */
    UI_STR_PHONE,
    UI_STR_BT_FOOTER,
    UI_STR_CHARGING,
    UI_STR_CHARGE_FOOTER,
    UI_STR_POWER_OFF,
    UI_STR_POWERING_OFF,
    UI_STR_KEEP_HOLD_PWR,

    /* Toasts */
    UI_STR_TOAST_DELETED,
    UI_STR_TOAST_DEL_FAILED,
    UI_STR_TOAST_SAVE_FAILED,
    UI_STR_TOAST_CLOCK_SAVED,
    UI_STR_TOAST_PLUG_USB,
    UI_STR_TOAST_UPDATE_MODE,
    UI_STR_TOAST_HP_PAUSED,
    UI_STR_TOAST_END_LIST,
    UI_STR_TOAST_START_LIST,
    UI_STR_TOAST_NO_BT,        /* BT=0 / HCI probe image: the Bluetooth tile only says so */

#if OPENFW_LOGS
    /* Headset button probe (diagnostic) */
    UI_STR_SET_HSPROBE,        /* "Headset test": Settings row and the probe screen's title */
    UI_STR_DESC_HSPROBE,
    UI_STR_HSP_HINT,           /* "Plug headset, press button" */
    UI_STR_HSP_PRESS_FMT,      /* "PRESS button now %u/5" */
    UI_STR_HSP_WAIT_FMT,       /* "%u s left" */
    UI_STR_HSP_PLUG_FMT,       /* "Plug %s · phase %u/3": %s is UI_STR_HSP_PLUG_YES, UI_STR_HSP_PLUG_NO or "?" */
    UI_STR_HSP_FOOTER,
    UI_STR_HSP_SAVED,          /* "Saved HSPROBE.LOG" */
    UI_STR_HSP_NO_SD,
    UI_STR_HSP_BUSY,
    UI_STR_HSP_PLUG_YES,       /* "YES": headset plug detected */
    UI_STR_HSP_PLUG_NO,        /* "no" */
#endif

    /* M3: Home Books/Music/Sync, Grouped Library & Compact Footers */
    UI_STR_BOOKS_AUTHORS_FMT,  /* "%u books · %u authors" */
    UI_STR_MUSIC_STATS_FMT,    /* "%u tracks · %u albums" */
    UI_STR_SHUFFLE_ALL,        /* "Shuffle all" */
    UI_STR_OTHER_GROUP,        /* "Other" */
    UI_STR_LOOSE_TRACKS,       /* "Loose tracks" */
    UI_STR_CHAPTERS_FMT,       /* "%u chapters" */
    UI_STR_TRACKS_FMT,         /* "%u tracks" */
    UI_STR_CH_OF_FMT,          /* "ch %u of %u" */
    UI_STR_TRK_OF_FMT,         /* "%u of %u" */
    UI_STR_OPEN,               /* "Open" */
    UI_STR_RESUME,             /* "Resume" */
    UI_STR_FINISHED,           /* "Finished" */
    UI_STR_UNSYNCED_FMT,       /* "%u unsynced" */
    UI_STR_STORAGE_ERR_USB,    /* "Storage error · connect USB" */

    UI_STR_COUNT
} ui_str_id_t;

void        ui_i18n_set_lang(uint8_t lang);
uint8_t     ui_i18n_get_lang(void);
const char *ui_lang_native_name(uint8_t lang);
const char *ui_tr(ui_str_id_t id);
const char *ui_tr_lang(uint8_t lang, ui_str_id_t id);
const char *ui_i18n_weekday(uint8_t lang, uint8_t wd);     /* 0=Mon..6=Sun */
const char *ui_i18n_month(uint8_t lang, uint8_t month);    /* 1=Jan..12=Dec */

#endif /* OPENFW_I18N_H */
