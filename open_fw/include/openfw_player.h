/*
 * Smartlink SL6801 OpenFW On-Device WAV & Cassini Timed-Word (`CWX1`) Player
 *
 * Streams 16-bit PCM or Microsoft IMA-ADPCM .wav files from exFAT over
 * Audio DAC0+DAC1 + DMAC CH0, rendering synchronized speaker-turn-ordered
 * captions or the time-first player screen via UI_SCR_PLAYER on 160x80 LCD.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_PLAYER_H
#define OPENFW_PLAYER_H

#include "openfw_fs.h"
#include "openfw_ui.h"

/*
 * Player key gestures (debounced, time-based; pure logic so it is host-testable):
 *   OK            play / pause at 1x (replay at end); at any other speed: back to 1x.
 *                 When has_cwx != 0, short release (< PLAYER_OK_HOLD_MS) plays/pauses
 *                 and holding >= PLAYER_OK_HOLD_MS toggles the .cwx view once.
 *   BACK          leave the player
 *   VOL+/VOL-     one step on press, then auto-repeat while held
 *   LEFT/RIGHT    in speed mode (track_first == 0): press steps the speed dial
 *                 (-32x .. -1x, 1x .. 32x, see ui_speed_step()), repeating every
 *                 PLAYER_KEY_STEP_MS while held. In track-first mode (track_first != 0):
 *                 release < PLAYER_TRACK_HOLD_MS skips tracks (TRACK_PREV/NEXT), while
 *                 holding >= PLAYER_TRACK_HOLD_MS enters the speed dial (repeating every
 *                 PLAYER_TRACK_REPEAT_MS) and release emits SEEK_STOP.
 * A key already held when the player starts is ignored until it is released,
 * so the OK press that opened the player does not trigger anything.
 */
#define PLAYER_KEY_DEBOUNCE_MS      30u
#define PLAYER_KEY_STEP_MS         600u  /* LEFT/RIGHT held: repeat period (speed mode) */
#define PLAYER_TRACK_HOLD_MS       350u  /* LEFT/RIGHT held: enter speed dial (track_first) */
#define PLAYER_TRACK_REPEAT_MS     500u  /* LEFT/RIGHT held: repeat period (track_first) */
#define PLAYER_OK_HOLD_MS          500u  /* OK held: toggle .cwx view when has_cwx != 0 */
#define PLAYER_KEY_REPEAT_DELAY_MS 400u  /* VOL press -> first repeat */
#define PLAYER_KEY_REPEAT_MS       100u  /* VOL repeat period */

typedef enum {
    PLAYER_ACT_NONE = 0,
    PLAYER_ACT_PLAY_PAUSE,
    PLAYER_ACT_BACK,
    PLAYER_ACT_VOL_UP,
    PLAYER_ACT_VOL_DOWN,
    PLAYER_ACT_SEEK_BACK,   /* LEFT press or hold repeat */
    PLAYER_ACT_SEEK_FWD,    /* RIGHT press or hold repeat */
    PLAYER_ACT_TRACK_PREV,  /* LEFT release <350ms (track_first) or AVRCP PREV */
    PLAYER_ACT_TRACK_NEXT,  /* RIGHT release <350ms (track_first) or AVRCP NEXT */
    PLAYER_ACT_SEEK_STOP,   /* LEFT/RIGHT release after hold_fired (track_first) */
    PLAYER_ACT_TOGGLE_CWX,  /* OK hold >=500ms when has_cwx != 0 */
} player_action_t;

typedef struct {
    key_id_t raw;          /* last raw decode */
    uint32_t raw_since;    /* when raw last changed */
    key_id_t held;         /* debounced key */
    uint32_t held_since;   /* when held was accepted */
    uint32_t next_repeat;  /* next VOL / LEFT / RIGHT / OK repeat or hold */
    uint8_t  ignore;       /* held key is ignored until released */
    uint8_t  repeat;       /* the last LEFT/RIGHT action was a hold repeat */
    uint8_t  track_first;  /* 1: LEFT/RIGHT release <350ms skips track, hold scrubs */
    uint8_t  has_cwx;      /* 1: OK hold >=500ms emits PLAYER_ACT_TOGGLE_CWX */
    uint8_t  hold_fired;   /* current held key already fired its hold action */
} player_keys_t;

void            player_keys_init(player_keys_t *s, key_id_t initial, uint32_t now_ms);
void            player_keys_set_mode(player_keys_t *s, uint8_t track_first, uint8_t has_cwx);
player_action_t player_keys_tick(player_keys_t *s, uint32_t now_ms);
player_action_t player_keys_edge(player_keys_t *s, key_id_t key, uint32_t now_ms);
player_action_t player_keys_step(player_keys_t *s, key_id_t raw, uint32_t now_ms);

/*
 * Per-folder "autoplay next track" & resume behavior:
 *   - A folder containing .autoplay (matched case-insensitively) or living under
 *     /audiobooks advances at EOF through that folder's tracks in sorted order;
 *     /music advances sequentially across albums or via the Music Shuffle deck.
 *   - Files & Books persist per-track resume positions (".autoplay.state" +
 *     last_loc.bin); Music always resumes tracks from 0:00 (or saved Shuffle
 *     seed/cursor).
 */
#define PLAYER_AUTOPLAY_MARKER ".autoplay"
#define PLAYER_RC_AUTO_NEXT    3

/* 1 when dir_path/.autoplay exists as a file (one exFAT path lookup). */
int player_dir_has_autoplay(exfat_vol_t *vol, const char *dir_path);
/*
 * Next track after files[idx] for autoplay: skips folder entries and returns
 * -1 at the end of the list or when the next track lives in another folder.
 * dirs points at count rows of dir_stride bytes (one folder path per entry).
 */
int player_autoplay_next_index(const ui_file_entry_t *files, const char *dirs,
                               unsigned dir_stride, int count, int idx);

/*
 * Silent seek clock (|speed| >= UI_SPEED_SILENT): move pos (a frame boundary in
 * [0, total]) by elapsed_ms * |speed| * sample_rate / 1000 in the direction of
 * speed, clamped to the file. *rem_milli carries the sub-frame remainder.
 */
int64_t player_scrub_advance(int64_t pos, uint32_t total, int speed, uint32_t sample_rate,
                             uint32_t elapsed_ms, uint32_t *rem_milli);

/*
 * Before calling, set m->play_has_prev / m->play_has_next to say whether a
 * previous / next file exists; without one the player shows a toast instead
 * of returning -1 / 1. Set m->play_autoplay (with play_has_next) to have the
 * natural end of the track return PLAYER_RC_AUTO_NEXT.
 *
 * Returns:
 *   0 : exited via KEY_BACK
 *   1 : requested next track
 *  -1 : requested previous track
 *   2 : interrupted by REC slide switch ON
 *   3 : PLAYER_RC_AUTO_NEXT, track ended and m->play_autoplay was set
 */
int  openfw_play_file_ui(exfat_vol_t *vol, const char *dir_path, const char *wav_name,
                         ui_model_t *m);
void openfw_play_file(exfat_vol_t *vol, const char *dir_path, const char *wav_name);
int  openfw_player_audio_started(void);
int  openfw_player_last_user_exit(void);

#endif /* OPENFW_PLAYER_H */
