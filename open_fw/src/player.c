/*
 * Smartlink SL6801 OpenFW On-Device WAV & Cassini Timed-Word (`CWX1`) Player
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include "openfw.h"
#include "sl6801_regs.h"
#include "openfw_wav.h"
#include "openfw_cwx.h"
#include "openfw_player.h"
#include "openfw_browse_filter.h"
#include "openfw_mode_scratch.h"
#include "audio_out.h"
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID && !(defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE)
/* BT=1 headphones hooks (docs/BT_A2DP_DESIGN.md §3.1 R-14, §6.6, §6.7): PA off while the headset plays, the wired
 * jack joins / leaves a headset file in output Headphones (route BOTH, no pause), AVRCP keys, headset events pause with
 * the snapshot rewind, bt_vol for the headset route. */
#include "../bt_port/bt_hp.h"
#include "openfw_i18n_bt.h"
int bt_lowbatt_poll(uint32_t now);   /* src/main.c (bt_port/bt_lowbatt.h): 1 = battery low, BT must stop */
/* src/main.c: headset session health ("HH" log line, field diagnostics): ev 0 = loop pass (rate-limited there),
 * 1 = paused, 2 = playing again, 3 = loop pass while paused or at the end (no line: the stream's silence pads are by
 * design then); hs = the key came from the headset (AVRCP), else from the device */
void bt_hp_health(uint32_t now, int ev, int hs);
#define PLAYER_HEALTH(now, ev, hs) bt_hp_health((now), (ev), (hs))
/* the player's state for the headset's AVRCP playback status (bt_hp_set_play_state, BT_HP_PLAY_*) */
#define PLAYER_PLAY_STATE(st) bt_hp_set_play_state(st)
#define PLAYER_BT 1
/* aout_spk_ok(): never on the headset alone, and in output Headphones never but on the fallback a play press allowed
 * (not for the jack's DAC); modes Speaker and Both: as before (route != BT). */
#define PA_SET(on) audio_pa_set((on) && aout_spk_ok())
/* With absolute volume the headset sets its own level: its PCM gain stays at unity (31), the DAC (output mode BOTH:
 * speaker or wired jack) keeps the player's volume; output Headphones' jack beside the headset never above the
 * wired headphones level (player_jack_vol). */
#define PLAYER_SET_VOL(v) \
    aout_set_volume_split(player_jack_vol(m, (v)), (aout_is_bt() && bt_hp_abs_vol()) ? 31u : (v), 0x1FFu)
#else
#define PLAYER_BT 0
#define PLAYER_HEALTH(now, ev, hs) do { } while (0)
#define PLAYER_PLAY_STATE(st) do { } while (0)
#define PA_SET(on) audio_pa_set(on)
#define PLAYER_SET_VOL(v) aout_set_volume((v), 0x1FFu)
#endif

/* A headset/unplug or BT disconnect/suspend event that pauses the player in this loop pass also drops a
 * play/pause, speed-dial, jump, or track-change key of the same pass AND disarms any held release-edge key
 * (LEFT/RIGHT or CWX OK) so releasing that pre-unplug press cannot skip tracks, jump, or unpause onto the speaker. */
static void player_drop_resume_key(player_action_t *act, player_keys_t *keys)
{
    if (*act == PLAYER_ACT_PLAY_PAUSE || *act == PLAYER_ACT_SEEK_FWD ||
        *act == PLAYER_ACT_SEEK_BACK || *act == PLAYER_ACT_TRACK_PREV ||
        *act == PLAYER_ACT_TRACK_NEXT || *act == PLAYER_ACT_JUMP_BACK ||
        *act == PLAYER_ACT_JUMP_FWD) {
        *act = PLAYER_ACT_NONE;
    }
    if (keys->held == KEY_LEFT || keys->held == KEY_RIGHT ||
        (keys->has_cwx && keys->held == KEY_ENTER)) {
        keys->ignore = 1u;
    }
}

#define PLAYER_DAC_CHUNK_FRAMES 1024u

/*
 * Main playback buffers (16 KiB total):
 *   g_file_buf : 4096 B raw SD read buffer (used directly for 16-bit PCM)
 *   g_dec_pcm  : 8192 B (4096 samples) IMA-ADPCM decode buffer: fits
 *                block_align=2048 for both mono (4089) and stereo (2041) frames
 *   g_mono_tx  : 4096 B (1024 stereo frames) mono->stereo expansion staging
 */
#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
#define g_file_buf (g_openfw_mode_scratch.player.file_buf)
#define g_dec_pcm  (g_openfw_mode_scratch.player.dec_pcm)
#define g_mono_tx  (g_openfw_mode_scratch.player.mono_tx)
_Static_assert(sizeof(g_mono_tx) == PLAYER_DAC_CHUNK_FRAMES * 2u * sizeof(int16_t),
               "player scratch mono_tx size mismatch");
#else
static uint8_t  g_file_buf[4096] __attribute__((aligned(4)));
static int16_t  g_dec_pcm[4096]  __attribute__((aligned(4)));
static int16_t  g_mono_tx[PLAYER_DAC_CHUNK_FRAMES * 2u] __attribute__((aligned(4)));
#endif

/* 1-sector alignment cache for sequential WAV reads so unaligned data chunks (e.g. data_offset=60
 * in IMA-ADPCM audiobooks) never trigger unaligned SD reads or duplicate tail-sector CMD17s. */
static uint8_t  g_wav_sec_buf[512] __attribute__((aligned(4)));
static uint64_t g_wav_sec_off   = 0ull;
static uint32_t g_wav_sec_valid = 0u;

static int wav_read_aligned(exfat_vol_t *vol, const exfat_entry_t *ent,
                            uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    uint32_t total = 0u;
    if (out_got) {
        *out_got = 0u;
    }
    if (!vol || !ent || (!dst && len > 0u) || offset >= ent->size) {
        return -1;
    }
    if ((uint64_t)len > ent->size - offset) {
        len = (uint32_t)(ent->size - offset);
    }

    uint32_t mis = (uint32_t)(offset & 511ull);
    if (mis != 0u) {
        uint64_t sec_off = offset & ~511ull;
        if (!g_wav_sec_valid || g_wav_sec_off != sec_off) {
            uint32_t want = (ent->size - sec_off >= 512ull) ? 512u : (uint32_t)(ent->size - sec_off);
            uint32_t got  = 0u;
            if (exfat_read_file(vol, ent, sec_off, g_wav_sec_buf, want, &got) != 0 || got != want) {
                g_wav_sec_valid = 0u;
                return -1;
            }
            g_wav_sec_off   = sec_off;
            g_wav_sec_valid = got;
        }
        if (mis >= g_wav_sec_valid) {
            return -1;
        }
        uint32_t take = g_wav_sec_valid - mis;
        if (take > len) {
            take = len;
        }
        for (uint32_t i = 0u; i < take; i++) {
            dst[i] = g_wav_sec_buf[mis + i];
        }
        offset += take;
        total  += take;
    }

    uint32_t full = (len - total) & ~511u;
    if (full > 0u) {
        if (((uintptr_t)(dst + total) & 3u) == 0u) {
            uint32_t got = 0u;
            if (exfat_read_file(vol, ent, offset, dst + total, full, &got) != 0 || got != full) {
                g_wav_sec_valid = 0u;
                return -1;
            }
            offset += full;
            total  += full;
        } else {
            while (full > 0u) {
                uint32_t got = 0u;
                if (exfat_read_file(vol, ent, offset, g_wav_sec_buf, 512u, &got) != 0 || got != 512u) {
                    g_wav_sec_valid = 0u;
                    return -1;
                }
                g_wav_sec_off   = offset;
                g_wav_sec_valid = 512u;
                for (uint32_t i = 0u; i < 512u; i++) {
                    dst[total + i] = g_wav_sec_buf[i];
                }
                offset += 512u;
                total  += 512u;
                full   -= 512u;
            }
        }
    }

    uint32_t tail = len - total;
    if (tail > 0u) {
        uint64_t sec_off = offset;
        if (!g_wav_sec_valid || g_wav_sec_off != sec_off) {
            uint32_t want = (ent->size - sec_off >= 512ull) ? 512u : (uint32_t)(ent->size - sec_off);
            uint32_t got  = 0u;
            if (exfat_read_file(vol, ent, sec_off, g_wav_sec_buf, want, &got) != 0 || got != want) {
                g_wav_sec_valid = 0u;
                return -1;
            }
            g_wav_sec_off   = sec_off;
            g_wav_sec_valid = got;
        }
        if (g_wav_sec_valid < tail) {
            return -1;
        }
        for (uint32_t i = 0u; i < tail; i++) {
            dst[total + i] = g_wav_sec_buf[i];
        }
        total += tail;
    }

    if (out_got) {
        *out_got = total;
    }
    return 0;
}

/* Retain the continuation of the previous grain for waveform matching. */
#define SCRUB_OVERLAP_MAX 256u
static int16_t        g_scrub_tail[2u * SCRUB_OVERLAP_MAX];
static cwx_tr_pager_t g_tr_pager;

typedef struct {
    exfat_vol_t   *vol;
    exfat_entry_t *ent;
    uint32_t sector_off;
    uint32_t valid;
    uint8_t sector[512];
} exfat_cwx_io_t;

static int exfat_cwx_read_cb(void *user, uint32_t offset, void *dst, uint32_t len, uint32_t *out_read)
{
    exfat_cwx_io_t *io = (exfat_cwx_io_t *)user;
    if (!io || !io->vol || !io->ent) {
        return -1;
    }
    *out_read = 0u;
    while (len > 0u && offset < io->ent->size) {
        uint32_t base = offset & ~511u;
        if (!io->valid || io->sector_off != base) {
            if (exfat_read_file(io->vol, io->ent, base, io->sector, sizeof(io->sector),
                                &io->valid) != 0 || !io->valid) {
                return -1;
            }
            io->sector_off = base;
        }
        uint32_t pos = offset - base;
        if (pos >= io->valid) return -1;
        uint32_t take = io->valid - pos;
        if (take > len) take = len;
        for (uint32_t i = 0; i < take; i++) {
            ((uint8_t *)dst)[*out_read + i] = io->sector[pos + i];
        }
        *out_read += take;
        offset += take;
        len -= take;
    }
    return 0;
}

static void str_copy_cap(char *dst, int cap, const char *src)
{
    int i = 0;
    if (cap <= 0) {
        return;
    }
    while (src && src[i] != '\0' && (i + 1) < cap) {
        dst[i] = src[i];
        i++;
    }
    /* cut at a UTF-8 character boundary (toasts: m->toast_msg is 40 bytes) */
    while (i > 0 && src[i] != '\0' && ((uint8_t)src[i] & 0xC0u) == 0x80u) {
        i--;
    }
    dst[i] = '\0';
}

static void append_str(char *dst, int *pos, int max, const char *s)
{
    while (s && *s != '\0' && *pos < (max - 1)) {
        dst[(*pos)++] = *s++;
    }
}

static void build_path(char *out, int cap, const char *dir_path, const char *name)
{
    int pos = 0;
    if (!dir_path || dir_path[0] == '\0' || (dir_path[0] == '/' && dir_path[1] == '\0')) {
        append_str(out, &pos, cap, "/");
    } else {
        if (dir_path[0] != '/') {
            append_str(out, &pos, cap, "/");
        }
        append_str(out, &pos, cap, dir_path);
        if (pos > 0 && out[pos - 1] != '/') {
            append_str(out, &pos, cap, "/");
        }
    }
    append_str(out, &pos, cap, name);
    out[pos] = '\0';
}

static int make_cwx_path(char *out, int cap, const char *dir_path, const char *wav_name)
{
    char cwx_name[EXFAT_MAX_NAME];
    str_copy_cap(cwx_name, (int)sizeof(cwx_name), wav_name);
    int len = 0;
    while (cwx_name[len] != '\0') {
        len++;
    }
    if (len < 5 || cwx_name[len - 4] != '.') {
        return -1;
    }
    cwx_name[len - 3] = 'c';
    cwx_name[len - 2] = 'w';
    cwx_name[len - 1] = 'x';
    build_path(out, cap, dir_path, cwx_name);
    return 0;
}

static int ascii_eq_ci(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) {
            return 0;
        }
    }
    return *a == '\0' && *b == '\0';
}

int player_dir_has_autoplay(exfat_vol_t *vol, const char *dir_path)
{
    if (!vol || !dir_path || dir_path[0] == '\0') {
        return 0;
    }
    /* exFAT lookups compare names ASCII case-insensitively, so ".AUTOPLAY"
     * or ".Autoplay" created on another OS match too. */
    char path[OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME];
    build_path(path, (int)sizeof(path), dir_path, PLAYER_AUTOPLAY_MARKER);
    exfat_entry_t ent;
    return (exfat_find_path(vol, path, &ent) == 0 && !ent.is_dir) ? 1 : 0;
}

int player_autoplay_next_index(const ui_file_entry_t *files, const char *dirs,
                               unsigned dir_stride, int count, int idx)
{
    if (!files || !dirs || idx < 0 || idx >= count) {
        return -1;
    }
    int next = idx + 1;
    while (next < count && files[next].is_dir) {
        next++;
    }
    if (next >= count) {
        return -1;
    }
    /* Only continue inside the same folder (the root Files view mixes folders) */
    if (!ascii_eq_ci(dirs + (unsigned)idx * dir_stride, dirs + (unsigned)next * dir_stride)) {
        return -1;
    }
    return next;
}

static uint32_t frames_to_ms(uint32_t frames, uint32_t sample_rate)
{
    if (sample_rate == 0u || frames == 0u) {
        return 0u;
    }
    uint64_t ms = ((uint64_t)frames * 1000ull) / (uint64_t)sample_rate;
    return (ms > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)ms;
}

static uint8_t vbat_mv_to_pct(uint32_t mv)
{
    if (mv <= 3400u) return 0u;
    if (mv >= 4180u) return 100u;
    return (uint8_t)(((mv - 3400u) * 100u) / (4180u - 3400u));
}

static uint32_t populate_transcript_lines(ui_model_t *m, cwx_tr_pager_t *pager,
                                          uint32_t pos_ms, int paused)
{
    cwx_tr_view_t view;
    int rc = cwx_tr_pager_update(pager, pos_ms, paused, &view);

    for (uint32_t i = 0u; i < CWX_TR_VIEW_LINES; i++) {
        m->tr_lines[i] = view.lines[i];
    }
    m->tr_active_slot   = view.active_slot;
    m->tr_top_line_id   = view.top_line_id;
    m->tr_spoken_len    = view.spoken_len;
    m->tr_word_start    = view.word_start;
    m->tr_word_len      = view.word_len;
    m->tr_speaker       = view.speaker_idx;
    m->tr_speaker_color = view.speaker_color;
    str_copy_cap(m->tr_speaker_name, (int)sizeof(m->tr_speaker_name), view.speaker_name);

    if (rc <= 0) {
        const char *fallback = (pager && pager->cwx && pager->cwx->title[0])
                             ? pager->cwx->title
                             : m->play_file.filename;
        m->tr_lines[1].line_id       = 0;
        m->tr_lines[1].speaker_idx   = 0u;
        m->tr_lines[1].speaker_color = 0u;
        m->tr_lines[1].turn_start    = 1u;
        str_copy_cap(m->tr_lines[1].text, (int)sizeof(m->tr_lines[1].text), fallback);
        uint8_t flen = 0u;
        while (m->tr_lines[1].text[flen] != '\0') flen++;
        m->tr_active_slot = 1;
        m->tr_top_line_id = 0;
        m->tr_spoken_len  = flen;
        m->tr_word_start  = 0u;
        m->tr_word_len    = 0u;
    }

    /* Compact state signature to avoid redundant redraws between word/line transitions */
    uint32_t sig = (uint32_t)m->tr_top_line_id * 16777619u;
    sig ^= (uint32_t)(uint8_t)m->tr_active_slot;  sig *= 16777619u;
    sig ^= (uint32_t)m->tr_spoken_len;            sig *= 16777619u;
    sig ^= (uint32_t)m->tr_word_start << 8;       sig *= 16777619u;
    sig ^= (uint32_t)m->tr_word_len << 16;        sig *= 16777619u;
    sig ^= (uint32_t)m->tr_speaker << 24;         sig *= 16777619u;
    return sig;
}

void player_keys_init(player_keys_t *s, key_id_t initial, uint32_t now_ms)
{
    s->raw         = initial;
    s->raw_since   = now_ms;
    s->held        = initial;
    s->held_since  = now_ms;
    s->next_repeat = now_ms;
    s->ignore      = (initial != KEY_NONE) ? 1u : 0u;
    s->repeat      = 0u;
    s->track_first = 0u;
    s->has_cwx     = 0u;
    s->hold_fired  = 0u;
    s->dial        = 0u;
}

void player_keys_set_mode(player_keys_t *s, uint8_t track_first, uint8_t has_cwx)
{
    if (!s) {
        return;
    }
    uint8_t tf = track_first ? 1u : 0u;
    uint8_t cw = has_cwx ? 1u : 0u;
    if (s->track_first != tf || s->has_cwx != cw) {
        key_id_t held = s->held;
        uint8_t  dial = s->dial;
        player_keys_init(s, held, s->held_since);
        s->track_first = tf;
        s->has_cwx     = cw;
        s->dial        = dial;
    }
}

void player_keys_set_dial(player_keys_t *s, uint8_t dial)
{
    if (s) {
        s->dial = dial ? 1u : 0u;
    }
}

static void player_keys_resync(player_keys_t *s, key_id_t initial, uint32_t now_ms)
{
    uint8_t tf = s->track_first;
    uint8_t cw = s->has_cwx;
    uint8_t dl = s->dial;
    player_keys_init(s, initial, now_ms);
    s->track_first = tf;
    s->has_cwx     = cw;
    s->dial        = dl;
}

/* Pocket lock (display off): the keys that still act; any other key reads as an unknown one and is ignored. */
static key_id_t pocket_lock_key(key_id_t k)
{
    return (k == KEY_NONE || k == KEY_VOL_UP || k == KEY_VOL_DOWN || k == KEY_ENTER) ? k : KEY_UNKNOWN;
}

static int time_reached(uint32_t now_ms, uint32_t when_ms)
{
    return (int32_t)(now_ms - when_ms) >= 0;
}

static player_action_t seek_action(key_id_t k)
{
    return (k == KEY_RIGHT) ? PLAYER_ACT_SEEK_FWD : PLAYER_ACT_SEEK_BACK;
}

player_action_t player_keys_tick(player_keys_t *s, uint32_t now_ms)
{
    if (s->held == KEY_NONE || s->ignore || !time_reached(now_ms, s->next_repeat)) {
        return PLAYER_ACT_NONE;
    }
    if (s->held == KEY_VOL_UP || s->held == KEY_VOL_DOWN) {
        s->next_repeat = now_ms + PLAYER_KEY_REPEAT_MS;
        return (s->held == KEY_VOL_UP) ? PLAYER_ACT_VOL_UP : PLAYER_ACT_VOL_DOWN;
    }
    if (s->held == KEY_LEFT || s->held == KEY_RIGHT) {
        if (s->track_first) {
            if (!s->hold_fired) {
                s->hold_fired = 1u;
                s->repeat     = 0u;
            } else {
                s->repeat     = 1u;
            }
            s->next_repeat += PLAYER_TRACK_REPEAT_MS;
            if (time_reached(now_ms, s->next_repeat)) s->next_repeat = now_ms + PLAYER_TRACK_REPEAT_MS;
            return seek_action(s->held);
        }
        /* Jump mode. A press at 1x that is still down after PLAYER_TRACK_HOLD_MS enters the dial (hold_fired);
         * a press in the dial stepped it already. Both then step again every PLAYER_KEY_STEP_MS. */
        s->repeat     = s->hold_fired;
        s->hold_fired = 1u;
        s->next_repeat += PLAYER_KEY_STEP_MS;
        if (time_reached(now_ms, s->next_repeat)) s->next_repeat = now_ms + PLAYER_KEY_STEP_MS;
        return seek_action(s->held);
    }
    if (s->held == KEY_ENTER && s->has_cwx && !s->hold_fired) {
        s->hold_fired = 1u;
        return PLAYER_ACT_TOGGLE_CWX;
    }
    return PLAYER_ACT_NONE;
}

player_action_t player_keys_edge(player_keys_t *s, key_id_t key, uint32_t now_ms)
{
    if (key == s->held) {
        return PLAYER_ACT_NONE;
    }

    key_id_t prev_held       = s->held;
    uint8_t  prev_ignore     = s->ignore;
    uint8_t  prev_hold_fired = s->hold_fired;

    player_action_t rel_act = PLAYER_ACT_NONE;
    if (!prev_ignore) {
        if (s->track_first && (prev_held == KEY_LEFT || prev_held == KEY_RIGHT)) {
            rel_act = prev_hold_fired
                    ? PLAYER_ACT_SEEK_STOP
                    : ((prev_held == KEY_RIGHT) ? PLAYER_ACT_TRACK_NEXT : PLAYER_ACT_TRACK_PREV);
        } else if (prev_held == KEY_LEFT || prev_held == KEY_RIGHT) {
            /* jump mode: a tap at 1x jumps on release; after a hold or a dial step the release is silent */
            if (!prev_hold_fired) {
                rel_act = (prev_held == KEY_RIGHT) ? PLAYER_ACT_JUMP_FWD : PLAYER_ACT_JUMP_BACK;
            }
        } else if (s->has_cwx && prev_held == KEY_ENTER && !prev_hold_fired) {
            rel_act = PLAYER_ACT_PLAY_PAUSE;
        }
    }

    s->held       = key;
    s->held_since = now_ms;
    s->ignore     = 0u;
    s->hold_fired = 0u;
    s->repeat     = 0u;

    switch (key) {
    case KEY_NONE:
        return rel_act;
    case KEY_ENTER:
        if (s->has_cwx) {
            s->next_repeat = now_ms + PLAYER_OK_HOLD_MS;
            return rel_act;
        }
        return (rel_act != PLAYER_ACT_NONE) ? rel_act : PLAYER_ACT_PLAY_PAUSE;
    case KEY_BACK:
        return (rel_act != PLAYER_ACT_NONE) ? rel_act : PLAYER_ACT_BACK;
    case KEY_VOL_UP:
    case KEY_VOL_DOWN:
        s->next_repeat = now_ms + PLAYER_KEY_REPEAT_DELAY_MS;
        return (rel_act != PLAYER_ACT_NONE) ? rel_act
             : ((key == KEY_VOL_UP) ? PLAYER_ACT_VOL_UP : PLAYER_ACT_VOL_DOWN);
    case KEY_LEFT:
    case KEY_RIGHT:
        if (s->track_first) {
            s->next_repeat = now_ms + PLAYER_TRACK_HOLD_MS;
            return rel_act;
        }
        if (s->dial) {
            /* in the dial: step on press, as the dial always did */
            s->hold_fired  = 1u;
            s->next_repeat = now_ms + PLAYER_KEY_STEP_MS;
            return (rel_act != PLAYER_ACT_NONE) ? rel_act : seek_action(key);
        }
        /* at 1x: wait for the release (jump) or PLAYER_TRACK_HOLD_MS (into the dial) */
        s->next_repeat = now_ms + PLAYER_TRACK_HOLD_MS;
        return rel_act;
    default:
        s->ignore = 1u;
        return rel_act;
    }
}

player_action_t player_keys_step(player_keys_t *s, key_id_t raw, uint32_t now_ms)
{
    /* Debounce: the resistor ladder passes through other keys' voltage bands
     * while a button moves, so act only on a decode that stayed put. */
    if (raw != s->raw) {
        s->raw       = raw;
        s->raw_since = now_ms;
        return PLAYER_ACT_NONE;
    }
    if (!time_reached(now_ms, s->raw_since + PLAYER_KEY_DEBOUNCE_MS)) {
        return PLAYER_ACT_NONE;
    }

    if (raw == s->held) {
        return player_keys_tick(s, now_ms);
    }
    if (raw != KEY_NONE && s->held != KEY_NONE) {
        player_action_t rel = player_keys_edge(s, KEY_NONE, now_ms);
        if (rel != PLAYER_ACT_NONE) {
            return rel;
        }
    }
    return player_keys_edge(s, raw, now_ms);
}

static uint32_t player_heard_frames(uint32_t played_frames, uint32_t skip_frames)
{
    uint32_t queued = aout_queued_frames();
    uint32_t base   = (played_frames > queued) ? (played_frames - queued) : 0u;
    return base + skip_frames;
}

static void player_seek_to_frame(const wav_stream_info_t *winfo, uint64_t target,
                                 uint32_t *data_off, uint32_t *played_frames)
{
    if (target >= (uint64_t)winfo->total_samples) {
        target = (winfo->total_samples > 0u) ? (uint64_t)(winfo->total_samples - 1u) : 0u;
    }
    uint64_t off64;
    if (winfo->format_tag == WAV_FMT_PCM) {
        off64          = target * (uint64_t)winfo->block_align;
        *played_frames = (uint32_t)target;
    } else {
        uint32_t spb     = (winfo->samples_per_block > 0u) ? (uint32_t)winfo->samples_per_block : 1u;
        uint64_t blk_idx = target / (uint64_t)spb;
        off64            = blk_idx * (uint64_t)winfo->block_align;
        *played_frames   = (uint32_t)(blk_idx * (uint64_t)spb);
    }
    if (off64 > (uint64_t)winfo->data_bytes) {
        off64 = (uint64_t)winfo->data_bytes;
    }
    *data_off = (uint32_t)off64;
}

uint32_t player_jump_target(uint32_t pos, uint32_t total, uint32_t sample_rate, int dir, uint32_t jump_sec)
{
    uint64_t step = (uint64_t)jump_sec * sample_rate;
    if (pos > total) {
        pos = total;
    }
    if (dir < 0) {
        return (step >= pos) ? 0u : (uint32_t)(pos - step);
    }
    return (step >= (uint64_t)(total - pos)) ? total : (uint32_t)(pos + step);
}

int64_t player_scrub_advance(int64_t pos, uint32_t total, int speed, uint32_t sample_rate,
                             uint32_t elapsed_ms, uint32_t *rem_milli)
{
    uint32_t rate = (uint32_t)(speed < 0 ? -speed : speed);
    uint64_t milli = (uint64_t)elapsed_ms * rate * sample_rate + *rem_milli;
    int64_t frames = (int64_t)(milli / 1000u);
    *rem_milli = (uint32_t)(milli % 1000u);
    pos += speed < 0 ? -frames : frames;
    if (pos > 0 && pos < (int64_t)total) return pos;
    *rem_milli = 0;
    return pos <= 0 ? 0 : (int64_t)total;
}

/*
 * Speed-dial engine for every speed except 1x (which is normal playback).
 * scrub_start() begins at a source position, scrub_set_speed() requests a new
 * signed speed (applied at the next grain boundary), scrub_heard() is the
 * position being heard now, and scrub_done() says the engine ran into the start
 * or end of the file. |speed| < UI_SPEED_SILENT plays WSOLA grains; faster
 * speeds read nothing and clock the position from millis().
 *
 * Both directions use the normal PCM/IMA staging buffers. Read a group of
 * complete codec blocks, decode forwards, then walk the PCM in either direction.
 */
#define SCRUB_SEGS 8u
typedef struct {
    int speed;               /* signed source frames per output frame; 0 = engine off */
    int target;              /* requested speed, applied at a grain boundary */
    unsigned fade;           /* 1: the next grain fades out before silence, 2: it did */
    int fade_in;             /* the next grain fades in after silence */
    uint32_t submitted;
    struct { uint32_t start; int speed; } seg[SCRUB_SEGS]; /* speed of submitted frames */
    uint32_t seg_n;          /* segments recorded; seg[(seg_n - 1) % SCRUB_SEGS] is current */
    int64_t next;            /* source boundary after the last submitted sample */
    uint32_t cache_start;
    uint32_t cache_frames;
    uint32_t pending_pos;
    uint32_t pending_count;
    uint32_t overlap;
    uint32_t silent_ms;      /* silent clock: last time next was advanced */
    uint32_t silent_rem;     /* sub-frame remainder of the silent clock */
    int64_t cont;            /* source boundary right after the last grain's audio */
    int cont_speed;          /* speed of the grain that set cont */
    int prime;               /* seed the overlap with the 1x audio still queued */
    int finished;
    int read_error;
} scrub_t;

static int scrub_silent(int speed)
{
    return speed >= UI_SPEED_SILENT || speed <= -UI_SPEED_SILENT;
}

/* Start at source boundary pos. queued_1x frames of normal playback are still in
 * the DAC queue and end at pos: they keep playing, and the first grain crossfades
 * from their continuation, so nothing clicks. With nothing queued (paused, at the
 * end) the first grain fades in instead. */
static void scrub_start(scrub_t *s, int speed, uint32_t pos, uint32_t queued_1x, uint32_t now_ms)
{
    *s = (scrub_t){ .speed = speed, .target = speed, .next = pos, .silent_ms = now_ms,
                    .submitted = queued_1x, .seg_n = 1 };
    s->seg[0].speed = speed;
    if (queued_1x) {
        s->seg[0].speed = 1;
        s->seg[1].start = queued_1x;
        s->seg[1].speed = speed;
        s->seg_n = 2;
        s->prime = 1;
    } else {
        s->fade_in = 1;
    }
}

static void scrub_set_speed(scrub_t *s, int speed)
{
    s->target = speed;
}

/* At a grain boundary: switch to the requested speed. Going silent first plays
 * one more grain at the old speed, faded to zero, so the DAC stops cleanly. */
static void scrub_apply(scrub_t *s, uint32_t now_ms)
{
    if (s->target == s->speed) {
        s->fade = 0;
        return;
    }
    int was_silent = scrub_silent(s->speed), silent = scrub_silent(s->target);
    if (!was_silent && silent && s->fade < 2u && !s->finished) {
        s->fade = 1u;
        return;
    }
    if (was_silent && !silent) s->fade_in = 1;
    if (was_silent) s->overlap = 0; /* else crossfade from the old grain's continuation */
    s->fade = 0;
    s->finished = 0;
    if (s->seg[(s->seg_n - 1u) % SCRUB_SEGS].start != s->submitted) s->seg_n++;
    s->seg[(s->seg_n - 1u) % SCRUB_SEGS].start = s->submitted;
    s->seg[(s->seg_n - 1u) % SCRUB_SEGS].speed = s->target;
    s->speed = s->target;
    s->silent_ms = now_ms;
    s->silent_rem = 0;
}

/* Source position under the DAC: walk the queued frames back through the speeds
 * they were generated at. */
static uint32_t scrub_heard(const scrub_t *s, uint32_t total)
{
    uint32_t left = aout_queued_frames();
    uint32_t end = s->submitted;
    uint32_t n = s->seg_n < SCRUB_SEGS ? s->seg_n : SCRUB_SEGS;
    int64_t distance = 0;
    for (uint32_t i = 0; i < n && left; i++) {
        uint32_t k = (s->seg_n - 1u - i) % SCRUB_SEGS;
        uint32_t frames = end - s->seg[k].start;
        if (frames > left || i + 1u == n) frames = left;
        distance += (int64_t)s->seg[k].speed * frames;
        left -= frames;
        end = s->seg[k].start;
    }
    int64_t pos = s->next - distance;
    if (pos < 0) return 0;
    if (pos > total) return total;
    return (uint32_t)pos;
}

/* Back at 1x: a whole 1x grain went out and only 1x grains are queued, so normal
 * playback can take over at cont without a flush (sample-continuous). */
static int scrub_at_1x(const scrub_t *s)
{
    return s->speed == 1 && s->target == 1 && s->cont_speed == 1 && !s->pending_count &&
           !s->finished && s->submitted - s->seg[(s->seg_n - 1u) % SCRUB_SEGS].start >= aout_queued_frames();
}

/* The engine reached the file start (reverse) or end (forward) and the DAC is empty. */
static int scrub_done(const scrub_t *s, uint32_t total)
{
    if (aout_queued_frames()) return 0;
    if (scrub_silent(s->speed)) return s->speed > 0 ? s->next >= (int64_t)total : s->next <= 0;
    return s->finished;
}

static uint32_t decode_blocks(const wav_stream_info_t *w, uint32_t bytes)
{
    uint32_t decoded = 0;
    uint32_t capacity = (sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) / w->channels;
    for (uint32_t off = 0; off < bytes; off += w->block_align) {
        uint32_t len = bytes - off;
        if (len > w->block_align) len = w->block_align;
        int n = wav_decode_ima_adpcm_block(g_file_buf + off, len, w->channels,
                                           g_dec_pcm + decoded * w->channels, capacity - decoded);
        if (n <= 0) break;
        decoded += (uint32_t)n;
    }
    return decoded;
}

static int scrub_load(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                      const wav_stream_info_t *w, uint32_t frame)
{
    uint32_t blocks = sizeof(g_file_buf) / w->block_align;
    if (w->format_tag == WAV_FMT_IMA_ADPCM) {
        uint32_t fit = (sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) /
                       (w->samples_per_block * (uint32_t)w->channels);
        if (blocks > fit) blocks = fit;
    }
    uint32_t span = blocks * w->samples_per_block;
    s->cache_start = frame - frame % span;
    uint64_t off = (uint64_t)(s->cache_start / w->samples_per_block) * w->block_align;
    if (off >= w->data_bytes) return 0;
    uint32_t len = w->data_bytes - (uint32_t)off;
    if (len > blocks * w->block_align) len = blocks * w->block_align;
    uint32_t got = 0;
    if (exfat_read_file(vol, file, w->data_offset + off, g_file_buf, len, &got) || got != len) {
        s->read_error = 1;
        return 0;
    }
    s->cache_frames = w->format_tag == WAV_FMT_PCM ? len / w->block_align : decode_blocks(w, len);
    if (s->cache_frames == 0u || (frame - s->cache_start) >= s->cache_frames) {
        s->read_error = 1;
        return 0;
    }
    return 1;
}

/* Copy at the original sample rate, preserving stereo pairs in reverse. */
static int scrub_copy(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                      const wav_stream_info_t *w, const int16_t *pcm,
                      int64_t frame, int direction, int16_t *out, uint32_t count)
{
    while (count) {
        uint32_t index = (uint32_t)frame - s->cache_start;
        if (index >= s->cache_frames) {
            if (!scrub_load(s, vol, file, w, (uint32_t)frame)) return 0;
            index = (uint32_t)frame - s->cache_start;
        }
        uint32_t run = direction > 0 ? s->cache_frames - index : index + 1u;
        if (run > count) run = count;
        for (uint32_t n = 0; n < run; n++) {
            const int16_t *sample = pcm + index * w->channels;
            *out++ = sample[0];
            *out++ = sample[w->channels - 1];
            index += direction;
        }
        frame += (int32_t)run * direction;
        count -= run;
    }
    return 1;
}

/* Search a short window for the best match to both channels of the old tail.
 * Sparse comparisons bound CPU time; the splice itself is sample-accurate. */
static uint32_t scrub_match(uint32_t search, uint32_t overlap)
{
    uint32_t best = 0, best_error = UINT32_MAX;
    uint32_t stride = 1u + overlap / 32u;
    for (uint32_t shift = 0; shift <= search; shift++) {
        uint32_t error = 0;
        for (uint32_t i = 0; i < overlap; i += stride) {
            for (unsigned ch = 0; ch < 2; ch++) {
                int diff = g_mono_tx[2u * (i + shift) + ch] - g_scrub_tail[2u * i + ch];
                error += (uint32_t)(diff < 0 ? -diff : diff);
            }
            if (error >= best_error) break;
        }
        if (error < best_error) {
            best_error = error;
            best = shift;
        }
    }
    return best;
}

/* Waveform-similarity overlap-add: advance the file clock at seek speed, but play
 * contiguous audio at 1x inside each grain. Align then crossfade the joins. */
static int scrub_grain(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                       const wav_stream_info_t *w, const int16_t *pcm)
{
    int direction = s->speed > 0 ? 1 : -1;
    int64_t frame = s->next - (direction < 0);
    if (frame < 0 || frame >= w->total_samples) return 0;
    uint32_t available = direction > 0 ? w->total_samples - (uint32_t)frame : (uint32_t)frame + 1u;
    uint32_t hop = w->sample_rate / 32u;
    if (hop > PLAYER_DAC_CHUNK_FRAMES) hop = PLAYER_DAC_CHUNK_FRAMES;
    uint32_t rate = (uint32_t)(direction * s->speed);
    uint32_t output_left = 1u + (available - 1u) / rate;
    if (hop > output_left) hop = output_left;
    uint32_t blend = s->overlap < hop ? s->overlap : hop;
    uint32_t shift = 0;
    if (blend) {
        uint32_t search = w->sample_rate / 80u;
        if (search > PLAYER_DAC_CHUNK_FRAMES - blend) search = PLAYER_DAC_CHUNK_FRAMES - blend;
        if (search > available - hop) search = available - hop;
        if (!scrub_copy(s, vol, file, w, pcm, frame, direction, g_mono_tx, search + blend)) return 0;
        shift = scrub_match(search, blend);
    }
    frame += direction * (int32_t)shift;
    s->cont = frame + direction * (int32_t)hop; /* used for forward 1x hand-over */
    s->cont_speed = s->speed;
    if (!scrub_copy(s, vol, file, w, pcm, frame, direction, g_mono_tx, hop)) return 0;
    for (uint32_t i = 0; i < blend; i++) {
        for (unsigned ch = 0; ch < 2; ch++) {
            uint32_t k = 2u * i + ch;
            int32_t delta = (int32_t)g_mono_tx[k] - g_scrub_tail[k];
            g_mono_tx[k] = (int16_t)(g_scrub_tail[k] + delta * (int32_t)(i + 1u) / (int32_t)blend);
        }
    }
    uint32_t tail = w->sample_rate / 160u;
    if (tail > SCRUB_OVERLAP_MAX) tail = SCRUB_OVERLAP_MAX;
    if (tail > available - shift - hop) tail = available - shift - hop;
    if (!scrub_copy(s, vol, file, w, pcm, frame + direction * (int32_t)hop, direction,
                    g_scrub_tail, tail)) return 0;
    s->overlap = tail;
    s->pending_count = hop;
    s->pending_pos = 0;
    return 1;
}

static void scrub_ramp(uint32_t count, int up)
{
    for (uint32_t i = 0; i < count; i++) {
        int32_t gain = (int32_t)(up ? i + 1u : count - 1u - i);
        for (unsigned ch = 0; ch < 2u; ch++) {
            int16_t *v = &g_mono_tx[2u * i + ch];
            *v = (int16_t)((int32_t)*v * gain / (int32_t)count);
        }
    }
}

static void scrub_queue(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                        const wav_stream_info_t *w, const int16_t *pcm, uint32_t now_ms)
{
    for (unsigned slot = 0; slot < AUDIO_DAC_QUEUE_SLOTS; slot++) {
        if (!s->pending_count) scrub_apply(s, now_ms);
        if (!s->pending_count && scrub_at_1x(s)) return; /* hand over to normal playback */
        if (scrub_silent(s->speed)) {
            /* Nothing is read or submitted. Hold the clock while the faded grain
             * drains (scrub_heard walks through it), then advance in real time. */
            if (!aout_queued_frames()) {
                s->next = player_scrub_advance(s->next, w->total_samples, s->speed, w->sample_rate,
                                               now_ms - s->silent_ms, &s->silent_rem);
            }
            s->silent_ms = now_ms;
            return;
        }
        if (!s->pending_count) {
            if (s->prime) {
                /* Seed the WSOLA overlap with the audio normal playback would play next. */
                s->prime = 0;
                uint32_t tail = w->sample_rate / 160u;
                if (tail > SCRUB_OVERLAP_MAX) tail = SCRUB_OVERLAP_MAX;
                if (s->next + tail <= (int64_t)w->total_samples &&
                    scrub_copy(s, vol, file, w, pcm, s->next, 1, g_scrub_tail, tail)) {
                    s->overlap = tail;
                } else if (s->read_error) {
                    break;
                } else {
                    s->fade_in = 1;
                }
            }
            if (s->finished || !scrub_grain(s, vol, file, w, pcm)) {
                if (!s->read_error) {
                    s->finished = 1; /* End of this directional pass. */
                }
                break;
            }
            if (s->fade == 1u) {
                scrub_ramp(s->pending_count, 0);
                s->fade = 2u;
            } else if (s->fade_in) {
                scrub_ramp(s->pending_count, 1);
            }
            s->fade_in = 0;
        }
        int sent = aout_write(g_mono_tx + 2 * s->pending_pos, s->pending_count, 2);
        if (sent <= 0) break;
        s->pending_pos += (uint32_t)sent;
        s->pending_count -= (uint32_t)sent;
        s->submitted += (uint32_t)sent;
        s->next += (int64_t)sent * s->speed;
    }
}

/* Leave the speed dial for 1x at the heard position (queued grains count). */
static void scrub_stop(scrub_t *s, const wav_stream_info_t *w, uint32_t *data_off,
                       uint32_t *played_frames, uint32_t *skip_frames,
                       uint32_t *buf_pos, uint32_t *buf_frames)
{
    uint32_t heard = scrub_heard(s, w->total_samples);
    aout_flush();
    s->speed = 0;
    player_seek_to_frame(w, heard, data_off, played_frames);
    *skip_frames = heard - *played_frames;
    *buf_pos = *buf_frames = 0u;
}

static void player_pause_rewind(const wav_stream_info_t *winfo,
                                uint32_t *data_off,
                                uint32_t *played_frames,
                                uint32_t *buf_pos,
                                uint32_t *buf_frames,
                                uint32_t *skip_frames)
{
    uint32_t heard = player_heard_frames(*played_frames, *skip_frames);
    player_seek_to_frame(winfo, (uint64_t)heard, data_off, played_frames);
    *skip_frames = (heard > *played_frames) ? (heard - *played_frames) : 0u;
    *buf_pos     = 0u;
    *buf_frames  = 0u;
    aout_flush();
}

#if PLAYER_BT
/* Restart the output for this file at the heard position: the headset came (fallback -> headset) or went (Both ->
 * speaker), or a play press asked for the fallback. Paused or at the end the position is already the heard one (the
 * pause rewound it); the speed dial ends at its heard position. 0 = a new route runs (aout_route()), muted while
 * paused or at the end. */
static int player_reroute(const wav_stream_info_t *winfo, scrub_t *scrub, int paused, int eof_reached, uint8_t vol,
                          uint32_t *data_off, uint32_t *played_frames, uint32_t *skip_frames,
                          uint32_t *buf_pos, uint32_t *buf_frames)
{
    if (scrub->speed) {
        scrub_stop(scrub, winfo, data_off, played_frames, skip_frames, buf_pos, buf_frames);
    } else if (!paused && !eof_reached) {
        player_pause_rewind(winfo, data_off, played_frames, buf_pos, buf_frames, skip_frames);
    }
    audio_pa_set(0);
    aout_stop();
    aout_set_src_channels((uint8_t)winfo->channels);
    if (aout_start(winfo->sample_rate, vol) != 0) {
        return -1;
    }
    aout_set_mute(paused || eof_reached);
    return 0;
}

/* The DAC volume for a restart: wired jack if plugged now, else the speaker. */
static uint8_t player_dac_vol(const ui_model_t *m, int hp)
{
    uint8_t v = hp ? m->cfg.hp_vol : m->cfg.spk_vol;
    return (v > 31u) ? 18u : v;
}

/* Output Headphones, the wired jack plays with the headset (route BOTH, user request 2026-12-02): the DAC level for
 * the shared volume v (the headset's bt_vol, as output Both: one volume, VOL keys and the headset's own volume move
 * both). But the jack never goes above the level stored for wired headphones (hp_vol): a headset at 100 % would
 * otherwise take wired earphones to level 31 at the plug. The headset's level is not touched (nothing is lowered or
 * saved for it, review 2026-12-03): below hp_vol both follow v, above it the jack stays at hp_vol. */
static uint8_t player_jack_vol(const ui_model_t *m, uint8_t v)
{
    uint8_t cap = player_dac_vol(m, 1);
    return (aout_get_mode() == AOUT_MODE_HEADPHONES && aout_route() == AOUT_ROUTE_BOTH && v > cap) ? cap : v;
}

/* A headset file goes on without the headset (Both: the speaker side, Headphones: the jack alone): the DAC volume.
 * Headphones keeps the shared volume the jack was playing at (never above hp_vol, so no jump up); Both takes the jack /
 * speaker volume as before. */
static uint8_t player_kept_dac_vol(const ui_model_t *m, uint8_t volume)
{
    if (aout_get_mode() == AOUT_MODE_HEADPHONES) {
        uint8_t cap = player_dac_vol(m, 1);
        return (volume < cap) ? volume : cap;
    }
    return player_dac_vol(m, keys_read_hp_detect());
}

/* The DAC volume for a restart that output Headphones routes by the debounced jack (hp_in, which audio_out holds
 * through aout_set_jack): with the jack in, that DAC is the wired jack's, so it starts at the wired level whatever a raw
 * read says now (a contact glitch to 0 would start the jack at spk_vol). Otherwise, and in modes Speaker and Both, a
 * fresh read as before. */
static uint8_t player_restart_vol(const ui_model_t *m, int hp_in)
{
    if (aout_get_mode() == AOUT_MODE_HEADPHONES && hp_in) {
        return player_dac_vol(m, 1);
    }
    return player_dac_vol(m, keys_read_hp_detect());
}

/* After player_reroute(): the per-route state of the loop. The jack is read again (a fresh read, not an edge; audio_out
 * gets it too), so the fallback goes to the jack when something is plugged, else to the speaker. Output Headphones, a
 * route that carries the jack (the jack alone, or beside the headset) was chosen by the debounced jack (hp_in, held by
 * audio_out through aout_set_jack): that state stays and its debounce runs on. A raw 0 now is a contact glitch (a fresh
 * read would start the jack alone at spk_vol, or drop it beside the headset), or an unplug the debounce reports 30 ms
 * later (the jack then pauses or drops as on any unplug). The caller fills hp_in / hp_cand / hp_cand_since with the
 * loop's debounce state. */
typedef struct {
    int      bt_only, bt_route, abs_on, hp_in, hp_cand;
    uint32_t hp_cand_since;
    uint8_t  volume;
} player_route_vars_t;

static void player_route_vars(player_route_vars_t *v, const ui_model_t *m, uint32_t now)
{
    v->bt_only       = aout_route() == AOUT_ROUTE_BT;
    v->bt_route      = aout_is_bt();
    if (!(aout_get_mode() == AOUT_MODE_HEADPHONES && v->hp_in &&
          (aout_jack_only() || aout_route() == AOUT_ROUTE_BOTH))) {
        v->hp_in         = keys_read_hp_detect();
        v->hp_cand       = v->hp_in;
        v->hp_cand_since = now;
    }
    aout_set_jack(v->hp_in);
    if (v->bt_route) {
        bt_hp_player_begin();                    /* keys / headset events from before the switch do not apply */
        v->volume = bt_hp_vol31();
        v->abs_on = bt_hp_abs_vol();
    } else {
        v->volume = player_dac_vol(m, v->hp_in);
        v->abs_on = 0;
    }
    PLAYER_SET_VOL(v->volume);
}
#endif

#if PLAYER_BT
/* openfw_player_fallback_reason(): the toast for the next file that starts on the fallback output (-1: "No headset:
 * speaker"); taken by that player entry. */
static int s_fallback_reason = -1;

void openfw_player_fallback_reason(int bt_str_id)
{
    s_fallback_reason = bt_str_id;
}
#endif

static cwx_stream_t g_player_cwx;
static uint8_t s_player_audio_started = 0u;
static uint8_t s_player_last_user_exit = 0u;

int openfw_player_audio_started(void)
{
    return (int)s_player_audio_started;
}

int openfw_player_last_user_exit(void)
{
    return (int)s_player_last_user_exit;
}

static inline uint32_t player_toast_deadline(uint32_t now, uint32_t ms)
{
    uint32_t d = now + ms;
    return d ? d : 1u;
}

__attribute__((weak)) int keys_take_resync(key_id_t *out_held)
{
    if (out_held) {
        *out_held = KEY_NONE;
    }
    return 0;
}

__attribute__((weak)) int recorder_is_active(void)
{
    return 0;
}

int openfw_play_file_ui(exfat_vol_t *vol, const char *dir_path, const char *wav_name,
                        ui_model_t *m)
{
    s_player_audio_started  = 0u;
    s_player_last_user_exit = 0u;
#if PLAYER_BT
    int fallback_reason = s_fallback_reason;        /* one file only: an autoplay next file says "speaker" again */
    s_fallback_reason = -1;
#endif
    uint32_t init_resume_sec = m ? m->play_file.resume_sec : 0u;
    if (m) {
        m->play_state            = 0u;
        m->play_file.filename[0] = '\0';
        m->play_file.resume_sec  = 0u;
    }
    if (!vol || !wav_name || wav_name[0] == '\0' || recorder_is_active()) {
        return 0;
    }

#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
    openfw_mode_scratch_zero(&g_openfw_mode_scratch.player, (uint32_t)sizeof(g_openfw_mode_scratch.player));
#endif

    player_keys_t keys;
    player_keys_init(&keys, keys_flush_events(), millis());

    ui_model_t local_m;
    if (!m) {
        for (uint32_t i = 0u; i < sizeof(local_m); i++) {
            ((uint8_t *)&local_m)[i] = 0u;
        }
        ui_settings_defaults(&local_m.cfg);
        m = &local_m;
    }
    m->play_state            = 0u;
    m->play_file.filename[0] = '\0';
    m->play_file.resume_sec  = 0u;

    char wav_path[OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME];
    build_path(wav_path, (int)sizeof(wav_path), dir_path, wav_name);

    exfat_entry_t wav_ent;
    if (exfat_find_path(vol, wav_path, &wav_ent) != 0 || wav_ent.is_dir || wav_ent.size < 44u) {
        return 0;
    }

    /* Fast path: parse standard WAV headers within the first 512 B sector.
     * Fall back to scanning up to 4096 B when LIST/bext/JUNK chunks precede data. */
    g_wav_sec_valid = 0u;
    wav_stream_info_t winfo;
    uint32_t hdr_read = 0u;
    uint32_t hdr_want = (wav_ent.size > 512u) ? 512u : (uint32_t)wav_ent.size;
    if (exfat_read_file(vol, &wav_ent, 0u, g_file_buf, hdr_want, &hdr_read) != 0 || hdr_read < 44u) {
        return 0;
    }
    if (wav_parse_stream(g_file_buf, hdr_read, &winfo) != 0) {
        if (wav_ent.size <= 512u) {
            return 0;
        }
        uint32_t scan_want = (wav_ent.size > sizeof(g_file_buf))
                           ? (uint32_t)sizeof(g_file_buf)
                           : (uint32_t)wav_ent.size;
        if (exfat_read_file(vol, &wav_ent, 0u, g_file_buf, scan_want, &hdr_read) != 0 ||
            wav_parse_stream(g_file_buf, hdr_read, &winfo) != 0) {
            return 0;
        }
    }
    if (hdr_read >= 512u || hdr_read == wav_ent.size) {
        uint32_t seed = (hdr_read >= 512u) ? 512u : hdr_read;
        for (uint32_t i = 0u; i < seed; i++) {
            g_wav_sec_buf[i] = g_file_buf[i];
        }
        g_wav_sec_off   = 0ull;
        g_wav_sec_valid = seed;
    }
    if (winfo.block_align == 0u || winfo.block_align > sizeof(g_file_buf)) {
        return 0;
    }
    if ((uint64_t)winfo.data_offset > wav_ent.size) {
        return 0;
    }
    if (winfo.format_tag == WAV_FMT_IMA_ADPCM) {
        uint32_t dec_cap = (uint32_t)(sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) / (uint32_t)winfo.channels;
        uint32_t hdr_bytes = (uint32_t)winfo.channels * 4u;
        uint32_t blk_frames = 1u + ((uint32_t)(winfo.block_align - hdr_bytes) * 2u) / (uint32_t)winfo.channels;
        if (blk_frames > dec_cap) {
            return 0;
        }
    }

    /* Clamp data_bytes and total_samples to actual file/data bounds so truncated or overstated headers
     * never seek or read past real audio data. */
    uint64_t avail_bytes = wav_ent.size - (uint64_t)winfo.data_offset;
    if ((uint64_t)winfo.data_bytes > avail_bytes) {
        winfo.data_bytes = (avail_bytes > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)avail_bytes;
    }
    {
        uint64_t max_samples;
        if (winfo.format_tag == WAV_FMT_PCM) {
            max_samples = (uint64_t)(winfo.data_bytes / winfo.block_align);
        } else {
            uint32_t full_blocks = winfo.data_bytes / winfo.block_align;
            uint32_t rem         = winfo.data_bytes % winfo.block_align;
            uint32_t hdr_bytes   = (uint32_t)winfo.channels * 4u;
            uint32_t tail        = (rem >= hdr_bytes)
                                 ? (((rem - hdr_bytes) * 2u) / (uint32_t)winfo.channels + 1u)
                                 : 0u;
            max_samples = (uint64_t)full_blocks * (uint64_t)winfo.samples_per_block + (uint64_t)tail;
        }
        if ((uint64_t)winfo.total_samples > max_samples) {
            winfo.total_samples = (max_samples > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)max_samples;
            winfo.duration_ms = frames_to_ms(winfo.total_samples, winfo.sample_rate);
        }
    }
    if (winfo.total_samples == 0u || winfo.data_bytes == 0u ||
        (winfo.format_tag == WAV_FMT_PCM && winfo.data_bytes < (uint32_t)winfo.block_align) ||
        (winfo.format_tag == WAV_FMT_IMA_ADPCM && winfo.data_bytes < (uint32_t)winfo.channels * 4u)) {
        return 0;
    }

    /* Optional companion Cassini timed-word sidecar (.cwx) */
    int has_cwx = 0;
    exfat_entry_t cwx_ent;
    exfat_cwx_io_t cwx_io = { .vol = vol, .ent = &cwx_ent };
    char cwx_path[OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME];
    if (make_cwx_path(cwx_path, (int)sizeof(cwx_path), dir_path, wav_name) == 0 &&
        exfat_find_path(vol, cwx_path, &cwx_ent) == 0 && !cwx_ent.is_dir &&
        cwx_ent.size <= 0xFFFFFFFFu &&
        cwx_open(&g_player_cwx, exfat_cwx_read_cb, &cwx_io, (uint32_t)cwx_ent.size) == 0) {
        has_cwx = (g_player_cwx.word_count == 0u) ? 2 : 1;
        if (has_cwx == 1) {
            cwx_tr_pager_init(&g_tr_pager, &g_player_cwx, CWX_TR_MAX_LINE_W);
        }
    }

    int hp_in = keys_read_hp_detect();
    uint8_t volume = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
    if (volume > 31u) {
        volume = 18u;
    }
#if PLAYER_BT
    /* The headset ring keeps the source channel count (docs/BT_A2DP_DESIGN.md §3.1 "Mono"): a mono file fills a mono
     * ring (8192 frames = 512 ms at 16 kHz instead of 256 ms stereo) and the BTC tick resamples one channel, not two.
     * Silicon 2026-11-25: with the stereo ring a 16 kHz mono file starved the headset (pads 5-17 per second). */
    aout_set_src_channels((uint8_t)winfo.channels);
    aout_set_jack(hp_in);   /* output Headphones: a plugged jack plays with the headset (or alone without one) */
#endif
    if (aout_start(winfo.sample_rate, volume) != 0) {
#if PLAYER_BT
        if (aout_get_mode() == AOUT_MODE_HEADPHONES) {
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg), ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_NOT_CONNECTED));
            m->toast_col = UI_COL_AMBER;
        }
#endif
        return 0;
    }
    /* Re-sample PB11 after codec analog bias is enabled by audio_dac_start() (via aout_start) */
    int hp_post = keys_read_hp_detect();
    if (hp_post != hp_in) {
        hp_in  = hp_post;
        volume = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
        if (volume > 31u) {
            volume = 18u;
        }
        aout_set_volume(volume, 0x1FFu);
#if PLAYER_BT
        aout_set_jack(hp_in);   /* the route follows on the first pass (aout_jack_follow / the jack-only check) */
#endif
    }
#if PLAYER_BT
    int bt_only = aout_route() == AOUT_ROUTE_BT;   /* the headset alone: jack edges change nothing (R-14) */
    int bt_route = aout_is_bt();                    /* the session can stop under us (BT off, fault) */
    int lowbatt_stop = 0;                           /* this loop stopped headphones mode at low battery */
    int abs_on = 0;                                 /* absolute volume in effect when the gain was last set */
    uint8_t bt_seen  = 0xFFu;                       /* the headset's bt_vol (bt_hp_vol31) the loop last acted on */
    uint8_t sent_vol = 0xFFu;                       /* level the last VOL key sent to the headset; 0xFF: none */
    uint32_t sent_ms = 0u;                          /* when it was sent, until the first report after it; else 0 */
    int bt_move_block = 0;                          /* a move to the ready headset did not reach it: wait for the
                                                     * next time the stream becomes ready */
    int jack_block = 0;                             /* output Headphones: the jack could not join the headset file:
                                                     * wait for the next jack edge or route change */
    /* output Both with no headset stream, or Headphones on the fallback a play press allowed: the jack / speaker
     * plays alone; say so (user report 2026-11-25) */
    int spk_only_toast = aout_bt_missing();
    if (aout_is_bt()) {
        bt_hp_player_begin();                       /* keys / headset events from before this file do not apply */
        volume  = bt_hp_vol31();
        bt_seen = volume;
        abs_on  = bt_hp_abs_vol();
        PLAYER_SET_VOL(volume);
    }
#endif
    /* Route audio to built-in speaker PA (PB30) when no 3.5 mm jack is inserted */
    PA_SET(!hp_in);

    /* Panel is already configured for 160x80 landscape at boot; avoid touching LCDC
     * directly from CPU0 while CPU1 owns the display controller. */

    uint32_t wav_dur_ms = winfo.duration_ms;
    uint32_t dur_ms = (wav_dur_ms > 0u) ? wav_dur_ms
                    : ((has_cwx && g_player_cwx.duration_ms > 0u) ? g_player_cwx.duration_ms : 0u);
    str_copy_cap(m->play_file.filename, (int)sizeof(m->play_file.filename), wav_name);
    m->play_file.duration_sec   = (wav_dur_ms + 500u) / 1000u;
    m->play_file.has_transcript = (uint8_t)has_cwx;
    m->play_file.channels       = (uint8_t)winfo.channels;
    m->play_has_transcript      = has_cwx;
    player_keys_set_mode(&keys, (m->player_track_first || m->cfg.skip_mode == UI_SKIP_TRACK) ? 1u : 0u,
                         has_cwx != 0);
    m->play_vol_hi              = 0u;
    m->play_text_hold           = 0u;
    m->play_jump                = 0;
#if PLAYER_BT
    m->play_bt_audio            = aout_is_bt() ? 1u : 0u;
    m->play_bt_vol              = volume;
#else
    m->play_bt_audio            = 0u;
    m->play_bt_vol              = 0u;
#endif
    m->play_vu_l                = 0u;
    m->play_vu_r                = 0u;
    /* Live position for a power-off mid-track (refreshed on every UI tick) */
    m->play_file.resume_sec     = init_resume_sec;
    m->play_pos_sec             = m->play_file.resume_sec;
    m->play_state               = 0u;

    uint32_t data_off      = 0u;
    uint32_t played_frames = 0u;
    uint32_t skip_frames   = 0u;
    if (m->play_file.resume_sec > 0u && winfo.sample_rate > 0u) {
        uint64_t target = (uint64_t)m->play_file.resume_sec * (uint64_t)winfo.sample_rate;
        if (target < (uint64_t)winfo.total_samples) {
            player_seek_to_frame(&winfo, target, &data_off, &played_frames);
            skip_frames = (uint32_t)target - played_frames;
        }
    }
    const int16_t *pcm_buf = (winfo.format_tag == WAV_FMT_PCM)
                           ? (const int16_t *)(const void *)g_file_buf
                           : g_dec_pcm;
    uint32_t buf_pos       = 0u;
    uint32_t buf_frames    = 0u;
    uint8_t  peak_l_pct    = 0u;
    uint8_t  peak_r_pct    = 0u;
    scrub_t  scrub         = {0};
    int      paused        = 0;
    int      eof_reached   = 0;
    uint32_t telemetry_ms    = millis() - 1000u;
    uint32_t last_ui_ms      = 0u;
    uint32_t last_tr_poll_ms = 0u;
    uint32_t last_anim_ms    = 0u;
    uint32_t last_tr_sig     = 0u;
    uint32_t last_vol_ms     = 0u;
    uint32_t last_jump_ms    = 0u;   /* 0: no jump to show */
    int8_t   jump_dir        = 0;
    uint32_t last_text_ms    = 0u;   /* when the text that follows the position was last redrawn */
    uint32_t toast_until     = 0u;
#if PLAYER_BT
    if (spk_only_toast) {
        /* the reason main.c's connect attempt gave (for one the user must act on: "Pair headset again"), else the
         * plain "No headset: speaker"; output Headphones on the jack alone (no press behind it, so no connect
         * attempt either): "Headset not connected" */
        str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                     ui_tr_bt_lang(m->cfg.lang, aout_jack_only()      ? UI_BT_STR_HP_NOT_CONNECTED
                                                : fallback_reason >= 0 ? (ui_bt_str_id_t)fallback_reason
                                                                       : UI_BT_STR_HP_SPK_ONLY));
        m->toast_col = UI_COL_AMBER;
        toast_until  = player_toast_deadline(millis(), 2000u);
    }
#endif
    int      hp_cand          = hp_in;
    uint32_t hp_cand_since    = millis();
    int      prev_show_player = 1;
    int      prev_blind       = 0;
    int      ui_dirty            = 1;
    int      ret_code            = 0;
    int      any_audio_decoded   = 0;
    int      any_audio_submitted = 0;
    uint32_t seek_stop_at        = 0u;
    uint8_t  seek_stop_pending   = 0u;
    uint8_t  ok_from_scrub       = 0u;


    while (1) {
        wdt_feed();
        if (keys_read_rec_switch()) {
            ret_code = 2;
            s_player_last_user_exit = 1u;
            break;
        }

        uint32_t now = millis();
        int show_player = ui_poll_power_button(UI_SCR_PLAYER, m, now);
        if (show_player && !prev_show_player) {
            ui_dirty     = 1;
            last_text_ms = now - UI_CALM_TEXT_MS;   /* the display is back: its text is due, also at 16x and faster */
        }
        prev_show_player = show_player;
        if (toast_until != 0u && (int32_t)(now - toast_until) >= 0) {
            toast_until     = 0u;
            m->toast_msg[0] = '\0';
            ui_dirty        = 1;
        }
        player_action_t act = PLAYER_ACT_NONE;
        uint32_t act_t_ms = now;
        /* one action a pass, so the gestures see the dial as the last action left it */
        player_keys_set_dial(&keys, (scrub.speed && scrub.target != 1) ? 1u : 0u);
        if (seek_stop_pending && (uint32_t)(now - seek_stop_at) > 120u) {
            seek_stop_pending = 0u;
        }
        /* Pocket lock. With the display off, VOL+/- and OK still act (volume, play/pause) and the display stays
         * off; LEFT, RIGHT and BACK are ignored until the POWER key wakes it. During the power-off hold no key
         * acts. A key held while the display goes off or comes back on is ignored until it is released. */
        int blind = !show_player && ui_screen_is_off();
        if (blind != prev_blind || (!show_player && !blind)) {
            if (keys.track_first && scrub.speed && scrub.target != 1) {
                scrub_set_speed(&scrub, 1);
                ui_dirty = 1;
            }
            seek_stop_pending = 0u;
            ok_from_scrub     = 0u;
            key_id_t held_now = keys_flush_events();
            player_keys_resync(&keys, held_now, now);
        }
        prev_blind = blind;
        if (show_player || blind) {
            key_event_t ev;
            while (keys_peek_event(&ev)) {
                act = player_keys_tick(&keys, ev.t_ms);
                if (act != PLAYER_ACT_NONE) {
                    act_t_ms = ev.t_ms;
                    break;
                }
                key_id_t ev_key = blind ? pocket_lock_key(ev.key) : ev.key;
                if (ev.pressed && keys.held != KEY_NONE && ev_key != keys.held) {
                    act = player_keys_edge(&keys, KEY_NONE, ev.t_ms);
                    if (act != PLAYER_ACT_NONE) {
                        act_t_ms = ev.t_ms;
                        break;
                    }
                }
                if (!keys_pop_event(&ev)) break;
                if (ev.pressed) {
                    if (ev_key == KEY_ENTER && seek_stop_pending &&
                        (uint32_t)(ev.t_ms - seek_stop_at) <= 120u) {
                        ok_from_scrub     = 1u;
                        seek_stop_pending = 0u;
                    } else if (ev_key != KEY_ENTER) {
                        seek_stop_pending = 0u;
                        ok_from_scrub     = 0u;
                    }
                }
                act = player_keys_edge(&keys, ev.pressed ? ev_key : KEY_NONE, ev.t_ms);
                if (act != PLAYER_ACT_NONE) {
                    act_t_ms = ev.t_ms;
                    break;
                }
            }
            if (act == PLAYER_ACT_NONE) {
                key_id_t stable = KEY_NONE;
                if (keys_take_resync(&stable)) {
                    player_keys_resync(&keys, blind ? pocket_lock_key(stable) : stable, now);
                    if (keys.track_first && scrub.speed && scrub.target != 1) {
                        scrub_set_speed(&scrub, 1);
                        ui_dirty = 1;
                    }
                    seek_stop_pending = 0u;
                    ok_from_scrub     = 0u;
                } else {
                    stable = keys_state(NULL);
                    if (blind) stable = pocket_lock_key(stable);
                    if (stable != keys.held && !keys_event_pending()) {
                        if (stable == KEY_NONE) {
                            act = player_keys_edge(&keys, KEY_NONE, now);
                        } else {
                            if (stable == KEY_ENTER && seek_stop_pending &&
                                (uint32_t)(now - seek_stop_at) <= 120u) {
                                ok_from_scrub     = 1u;
                                seek_stop_pending = 0u;
                            }
                            player_keys_resync(&keys, stable, now);
                        }
                    }
                }
                if (act == PLAYER_ACT_NONE) {
                    act = player_keys_tick(&keys, now);
                }
            }
            if (blind) {
                /* no transcript view to toggle on a dark display: a long OK is play/pause too */
                if (act == PLAYER_ACT_TOGGLE_CWX) {
                    act = PLAYER_ACT_PLAY_PAUSE;
                } else if (act != PLAYER_ACT_PLAY_PAUSE && act != PLAYER_ACT_VOL_UP && act != PLAYER_ACT_VOL_DOWN) {
                    act = PLAYER_ACT_NONE;
                }
            }
        }
        int raw_hp = keys_read_hp_detect();
        if (raw_hp != hp_cand) {
            hp_cand       = raw_hp;
            hp_cand_since = now;
        }
        int cur_hp = ((uint32_t)(now - hp_cand_since) >= 30u) ? hp_cand : hp_in;
        int prot_paused = 0;
        (void)prot_paused;
#if PLAYER_BT
        if (bt_only && aout_get_mode() != AOUT_MODE_HEADPHONES) {
            cur_hp = hp_in;                      /* output Both degraded to the headset (no tap): as before */
        }
        /* what the headset is told (AVRCP playback status, design §6.6): sent by bt_hp_poll when it changed */
        PLAYER_PLAY_STATE(eof_reached ? BT_HP_PLAY_STOPPED : paused ? BT_HP_PLAY_PAUSED : BT_HP_PLAY_PLAYING);
        bt_hp_poll();
        PLAYER_HEALTH(now, (paused || eof_reached) ? 3 : 0, 0);
        if (bt_hp_active() && bt_lowbatt_poll(now)) {
            (void)bt_hp_stop();                  /* plan step 8: low battery stops headphones mode (bt_lowbatt.h) */
            lowbatt_stop = 1;
        }
        if (aout_is_bt() && (bt_hp_vol31() != bt_seen || bt_hp_abs_vol() != abs_on)) {
            /* the headset changed its volume (absolute volume CHANGED / SetAbsoluteVolume): follow it, so the next
             * VOL key steps from the headset's value instead of jumping back. Absolute volume itself is known only
             * once the AVRCP capabilities arrive, often after playback started (silicon 2026-11-25: ~1.3 s late):
             * then the PCM gain goes back to unity, or the headset's own volume would attenuate a second time.
             * A headset that rounds absolute volume answers a VOL key with a nearby level (22 goes out as 90, comes
             * back as 88 = 21): that is the echo of the key, not a change. Keep stepping from the sent level, or a
             * rounding headset pins the next press on the same step. */
            uint8_t hs = bt_hp_vol31();
            if (hs != bt_seen) {
                bt_seen = hs;
                if (player_bt_vol_echo(hs, sent_vol, sent_ms != 0u && (uint32_t)(now - sent_ms) < PLAYER_VOL_SHOW_MS)) {
                    hs = sent_vol;                   /* the echo of the last VOL key */
                } else {
                    sent_vol    = 0xFFu;             /* the user set the volume on the headset: follow and show it */
                    last_vol_ms = now ? now : 1u;    /* show it like a VOL key */
                }
                sent_ms = 0u;
                volume  = hs;
            }
            abs_on = bt_hp_abs_vol();
            PLAYER_SET_VOL(volume);
            ui_dirty = 1;
        }
        /* the loop's route state after player_reroute() */
#define PLAYER_TAKE_ROUTE_VARS()                                                                                      \
        do {                                                                                                          \
            player_route_vars_t rv_;                                                                                  \
            rv_.hp_in = hp_in; rv_.hp_cand = hp_cand; rv_.hp_cand_since = hp_cand_since;                              \
            player_route_vars(&rv_, m, now);                                                                          \
            bt_only = rv_.bt_only; bt_route = rv_.bt_route; abs_on = rv_.abs_on; volume = rv_.volume;                 \
            hp_in = rv_.hp_in; hp_cand = rv_.hp_cand; hp_cand_since = rv_.hp_cand_since;                              \
            cur_hp = hp_in;                         /* a fresh read, not a jack edge */                               \
            /* the volume echo state belongs to the old route: on the headset, its level is the one just taken, so   \
             * the follow check does not show it as a headset change; no VOL key is in flight on the new route */    \
            bt_seen = rv_.bt_route ? rv_.volume : 0xFFu; sent_vol = 0xFFu; sent_ms = 0u;                             \
            jack_block = 0;                                                                                           \
            ui_dirty = 1;                                                                                             \
        } while (0)
        if (bt_route && !aout_is_bt() && aout_route() == AOUT_ROUTE_DAC) {
            /* headphones mode stopped under a file in output Both (BT off, fault, low battery): the speaker side
             * keeps playing (point 4 of the output rework: no pause, no reopen). The frames the tap still held for
             * the DAC went with the sink (audio_out counts them as queued): restart the DAC at the heard position,
             * as the link-lost path below does, or the speaker would jump ahead by them. Output Headphones: the same
             * for the wired jack that played with the headset (route BOTH); it is never the speaker. */
            uint8_t kept_vol = player_kept_dac_vol(m, volume);
            if (!paused && !eof_reached &&
                player_reroute(&winfo, &scrub, 0, 0, kept_vol, &data_off,
                               &played_frames, &skip_frames, &buf_pos, &buf_frames) != 0) {
                player_drop_resume_key(&act, &keys);
                paused      = 1;                     /* no output could start: hold the file (route NONE) */
                prot_paused = 1;
            }
            PLAYER_TAKE_ROUTE_VARS();
            if (aout_jack_only()) {
                volume = kept_vol;                   /* the jack goes on at the level it was playing at */
                PLAYER_SET_VOL(volume);
            }
            PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                         ui_tr_bt_lang(m->cfg.lang, lowbatt_stop ? UI_BT_STR_LOWBATT_BT_OFF :
                                                    aout_get_mode() == AOUT_MODE_HEADPHONES ? UI_BT_STR_HP_DISCONNECTED :
                                                                                              UI_BT_STR_HP_SPK_ONLY));
            m->toast_col = UI_COL_AMBER;
            toast_until  = player_toast_deadline(now, 2000u);
        } else if (bt_route && !aout_is_bt()) {
            bt_route = 0;                            /* headphones mode stopped under the file: hold it */
            volume   = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
            abs_on   = 0;
            PLAYER_SET_VOL(volume);
            if (!paused && !eof_reached) {
                player_drop_resume_key(&act, &keys);
                if (scrub.speed) {
                    scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                }
                paused      = 1;
                prot_paused = 1;
                PA_SET(0);
                aout_set_mute(1);
                player_pause_rewind(&winfo, &data_off, &played_frames, &buf_pos, &buf_frames, &skip_frames);
                str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                             ui_tr_bt_lang(m->cfg.lang,
                                           lowbatt_stop ? UI_BT_STR_LOWBATT_BT_OFF : UI_BT_STR_HP_DISCONNECTED));
                m->toast_col = UI_COL_AMBER;
                toast_until  = player_toast_deadline(now, 2000u);
                ui_dirty     = 1;
            }
        }
        {
            uint32_t pev = bt_hp_take_player_events();
            int both_kept = 0;
            if (pev != 0u && aout_route() == AOUT_ROUTE_BOTH && !paused && !eof_reached &&
                (pev & (BT_HP_PEV_REMOTE_SUSPEND | BT_HP_PEV_START_FAILED)) == 0u) {
                /* output Both, the headset link lost or stalled: the speaker was playing this audio already, so it
                 * goes on alone from the heard position (no pause, no reopen; the ring nobody drains any more would
                 * wedge it). The headset's own pause (remote SUSPEND) and a START that failed pause as before.
                 * Output Headphones with the wired jack (route BOTH): the jack goes on alone the same way (never the
                 * speaker: aout_start takes the DAC for the jack only, aout_jack_only). */
                player_drop_resume_key(&act, &keys);
                uint8_t kept_vol = player_kept_dac_vol(m, volume);
                if (player_reroute(&winfo, &scrub, 0, 0, kept_vol, &data_off,
                                   &played_frames, &skip_frames, &buf_pos, &buf_frames) == 0 &&
                    aout_route() == AOUT_ROUTE_DAC) {
                    both_kept = 1;
                    PLAYER_TAKE_ROUTE_VARS();
                    if (aout_jack_only()) {
                        volume = kept_vol;
                        PLAYER_SET_VOL(volume);
                    }
                    PA_SET(!hp_in);
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                 ui_tr_bt_lang(m->cfg.lang, aout_get_mode() == AOUT_MODE_HEADPHONES
                                                                ? UI_BT_STR_HP_DISCONNECTED : UI_BT_STR_HP_SPK_ONLY));
                    m->toast_col = UI_COL_AMBER;
                    toast_until  = player_toast_deadline(now, 2000u);
                } else {
                    PLAYER_TAKE_ROUTE_VARS();   /* no output could start: paused below (route NONE) */
                    paused      = 1;
                    prot_paused = 1;
                    PA_SET(0);
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                 ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_DISCONNECTED));
                    m->toast_col = UI_COL_AMBER;
                    toast_until  = player_toast_deadline(now, 2000u);
                }
            }
            if (!both_kept && pev != 0u && aout_is_bt() && !paused && !eof_reached) {
                /* link lost / stalled / remote suspend / START failed (design §6.7): pause, rewind to the last
                 * heard frame (the transmit path's snapshot), like a headphone unplug. The speed dial is a lasting
                 * state (not a hold), so it ends here too, at its heard position (a frozen snapshot would also stop
                 * its silent clock, which waits for an empty queue). */
                if (scrub.speed) {
                    scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                }
                player_drop_resume_key(&act, &keys);
                paused      = 1;
                prot_paused = 1;
                PA_SET(0);
                aout_set_mute(1);
                player_pause_rewind(&winfo, &data_off, &played_frames, &buf_pos, &buf_frames, &skip_frames);
                str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                             ui_tr_bt_lang(m->cfg.lang,
                                           (pev & BT_HP_PEV_REMOTE_SUSPEND) ? UI_BT_STR_HP_PAUSED :
                                           (pev & BT_HP_PEV_START_FAILED) ? UI_BT_STR_HP_NOT_READY :
                                                                            UI_BT_STR_HP_DISCONNECTED));
                m->toast_col = UI_COL_AMBER;
                toast_until  = player_toast_deadline(now, 2000u);
                ui_dirty     = 1;
            }
        }
        if (!bt_hp_stream_ready()) {
            bt_move_block = 0;
        } else if (aout_bt_missing() && !scrub.speed && !bt_move_block) {
            /* The headset is there (connected after the fallback started, or back in output Both): the file moves to
             * it at the heard position, playing or paused as it was. This direction needs no key press (the privacy
             * rule only forbids headset -> speaker by itself). */
            if (player_reroute(&winfo, &scrub, paused, eof_reached, player_restart_vol(m, hp_in),
                               &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) == 0) {
                PLAYER_TAKE_ROUTE_VARS();
                PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
                if (aout_is_bt()) {
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                 ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_CONNECTED));
                    m->toast_col = UI_COL_GREEN;
                    toast_until  = player_toast_deadline(now, 2000u);
                }
                bt_move_block = !aout_is_bt();  /* the output did not take the headset: no retry every pass */
            } else {
                PLAYER_TAKE_ROUTE_VARS();       /* no output could start: hold the file (route NONE) */
                if (!paused && !eof_reached) {
                    player_drop_resume_key(&act, &keys);
                    paused      = 1;
                    prot_paused = 1;
                }
                PA_SET(0);
            }
        }
        /* output Headphones, a file on the headset: the jack is an extra output; its edges never pause */
        int jack_extra = aout_get_mode() == AOUT_MODE_HEADPHONES && aout_is_bt();
        int unplug = hp_in && !cur_hp && !jack_extra;
#else
        int unplug = hp_in && !cur_hp;   /* BT=0: token for token as before (the image stays byte-identical) */
#endif
        if (scrub.speed && unplug) {
            /* Back to 1x; the headphone code below then pauses at this position. */
            scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
            ui_dirty = 1;
        }
        if (cur_hp != hp_in) {
            int was_hp = hp_in;
            hp_in  = cur_hp;
            volume = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
#if PLAYER_BT
            if (aout_is_bt()) {
                /* BOTH: one volume for both outputs (the headset's bt_vol, or the level its echo stands for) */
                volume = (sent_vol <= 31u) ? sent_vol : bt_hp_vol31();
            }
            aout_set_jack(hp_in);
            jack_block = 0;
#endif
            PLAYER_SET_VOL(volume);
#if PLAYER_BT
            if (was_hp && !hp_in && !paused && !eof_reached && !jack_extra) {   /* the jack beside the headset: no */
#else
            if (was_hp && !hp_in && !paused && !eof_reached) {
#endif
                player_drop_resume_key(&act, &keys);
                paused      = 1;
                prot_paused = 1;
                PA_SET(0);
                aout_set_mute(1);
                player_pause_rewind(&winfo, &data_off, &played_frames,
                                    &buf_pos, &buf_frames, &skip_frames);
                str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                             ui_tr_lang(m->cfg.lang, UI_STR_TOAST_HP_PAUSED));
                m->toast_col = UI_COL_AMBER;
                toast_until  = player_toast_deadline(now, 1500u);
            } else {
                PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
            }
            ui_dirty = 1;
        }
#if PLAYER_BT
        /* Output Headphones, the wired jack with the headset (user request 2026-12-02): on the headset route the
         * route follows the debounced jack in place (aout_jack_follow: no headset restart, no START / SUSPEND, no
         * pause, no rewind). A plug adds the jack, which joins in step with the headset; an unplug drops it and the
         * headset plays on. The speaker amp stays off throughout (aout_spk_ok). */
        if (aout_get_mode() == AOUT_MODE_HEADPHONES && aout_is_bt() && !jack_block &&
            hp_in != (aout_route() == AOUT_ROUTE_BOTH)) {
            uint8_t jv = volume < player_dac_vol(m, 1) ? volume : player_dac_vol(m, 1);   /* = player_jack_vol */
            /* a plug waits for a refilled ring (audio_dac_start busy-waits ~50 ms while the headset lives on it),
             * at most ~300 ms after the plug */
            int jr = aout_jack_follow(jv, (uint32_t)(now - hp_cand_since) >= 330u);
            if (jr > 0) {
                PLAYER_SET_VOL(volume);
                PA_SET(0);
                ui_dirty = 1;
            } else if (jr < 0) {
                jack_block = 1;                      /* not every pass: the next jack edge or route change */
            }
        }
        if (aout_jack_only() && !hp_in && !paused && !eof_reached) {
            /* the headset is gone and the jack was the only output, and no jack now (a restart's fresh read; the
             * unplug edge above pauses already): no jack, no output, never the speaker. Pause at the heard position
             * as an unplug on the DAC route does. The route stays (muted, the amp off): the jack plugged again
             * resumes on Play, a headset that comes back takes the file (aout_bt_missing), and Play with no jack goes
             * through the play-press rules below. */
            if (scrub.speed) {
                scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
            }
            player_drop_resume_key(&act, &keys);
            paused      = 1;
            prot_paused = 1;
            audio_pa_set(0);
            aout_set_mute(1);
            player_pause_rewind(&winfo, &data_off, &played_frames, &buf_pos, &buf_frames, &skip_frames);
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg), ui_tr_lang(m->cfg.lang, UI_STR_TOAST_HP_PAUSED));
            m->toast_col = UI_COL_AMBER;
            toast_until  = player_toast_deadline(now, 1500u);
            ui_dirty     = 1;
        }
        int act_from_hs = 0;                     /* act is an AVRCP key from the headset, not a key on the device */
        if (act == PLAYER_ACT_NONE && aout_is_bt()) {
            if (prot_paused) {
                (void)bt_hp_take_key();
            } else {
                /* AVRCP keys (design §6.6): past the screen-off gate (a headset button in a pocket still works) */
                int hs_key = bt_hp_take_key();
                act_from_hs = hs_key != BT_HP_KEY_NONE;
                switch (hs_key) {
                /* PLAY from a headset that never registered our playback status resumes (paused, or at the end:
                 * from the start); while playing it pauses, as OK does (a one-button headset that always sends PLAY
                 * can still pause). In the speed dial it is OK: back to 1x, playing. */
                case BT_HP_KEY_PLAY:     act = PLAYER_ACT_PLAY_PAUSE; break;
                /* PLAY from a headset that registered our playback status (it knows we play): the same, except
                 * playing at 1x it does nothing. A wear sensor sends PLAY when put on even after the user resumed on
                 * the device meanwhile; that must not pause. */
                case BT_HP_KEY_RESUME:
                    if (!paused && !eof_reached && !(scrub.speed && scrub.target != 1)) {
                        break;
                    }
                    act = PLAYER_ACT_PLAY_PAUSE;
                    break;
                case BT_HP_KEY_PAUSE:
                    /* PAUSE / STOP only ever pause (a wear sensor's take-off; never a resume, field log 2026-12-03:
                     * a PAUSE taken as a toggle started the paused file when the headphones came off) */
                    if (paused || eof_reached) {
                        break;
                    }
                    if (scrub.speed) {
                        /* during the speed dial: leave it at the heard position, then pause as at 1x (OK on the
                         * device would only return to 1x) */
                        scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                    }
                    ok_from_scrub = 0u;              /* a pause, not the OK that snaps a seek back to 1x playing */
                    act = PLAYER_ACT_PLAY_PAUSE;
                    break;
                /* FORWARD / BACKWARD = track skip when track_first, otherwise what a tap on RIGHT / LEFT does:
                 * a jump at 1x, a step in the speed dial */
                case BT_HP_KEY_NEXT:
                    act = keys.track_first ? PLAYER_ACT_TRACK_NEXT : keys.dial ? PLAYER_ACT_SEEK_FWD : PLAYER_ACT_JUMP_FWD;
                    keys.repeat = 0u;
                    break;
                case BT_HP_KEY_PREV:
                    act = keys.track_first ? PLAYER_ACT_TRACK_PREV : keys.dial ? PLAYER_ACT_SEEK_BACK : PLAYER_ACT_JUMP_BACK;
                    keys.repeat = 0u;
                    break;
                case BT_HP_KEY_VOL_UP:   act = PLAYER_ACT_VOL_UP; break;
                case BT_HP_KEY_VOL_DOWN: act = PLAYER_ACT_VOL_DOWN; break;
                default: break;
                }
            }
        }
        if (prot_paused) {
            player_drop_resume_key(&act, &keys);
        } else {
            int track_prev_restart = 0;
            if (act == PLAYER_ACT_TRACK_PREV && (paused || eof_reached)) {
                uint32_t heard_now = scrub.speed ? scrub_heard(&scrub, winfo.total_samples)
                                                 : (eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames));
                if (frames_to_ms(heard_now, winfo.sample_rate) / 1000u >= 3u) {
                    track_prev_restart = 1;
                }
            }
            if (((act == PLAYER_ACT_PLAY_PAUSE && (paused || eof_reached)) ||
                 track_prev_restart ||
                 /* the speed dial unpauses too (audible speeds write to the ring) */
                 ((act == PLAYER_ACT_SEEK_FWD || act == PLAYER_ACT_SEEK_BACK) && !scrub.speed && (paused || eof_reached) &&
                  !(!keys.track_first && !has_cwx && m->cfg.skip_mode == UI_SKIP_TRACK) &&
                  !(eof_reached && act == PLAYER_ACT_SEEK_FWD)) ||
                 /* a jump back from the end plays again */
                 (act == PLAYER_ACT_JUMP_BACK && eof_reached)) &&
                ((aout_is_bt() && !bt_hp_stream_ready()) || aout_route() == AOUT_ROUTE_NONE ||
                 (aout_jack_only() && !hp_in))) {
                /* Nothing would drain the ring (the headset link is down, or the session detached under a
                 * headphones-only file, STEP10 C15). Play pressed with the display on: the user's key starts the
                 * fallback output at the heard position (wired jack if plugged, else the speaker; Both: the speaker
                 * side alone), and the file moves back to the headset when it reconnects. Only this key may do it:
                 * a link lost while playing paused the file and never reaches the speaker by itself. Other keys
                 * (dial, jumps) stay refused, and so do a headset's own AVRCP keys (many headsets send PLAY as they
                 * reconnect, AVCTP before A2DP, or the user presses the headset during a stall: none of that is a key
                 * on the device). In Headphones mode a press on the dark display (pocket lock) is refused too; in
                 * Both the speaker is an output the user chose, so the pocket OK resumes it. Headphones with the wired
                 * jack in: the jack alone, which needs no permission (it is not the speaker, aout_jack_only), so the
                 * pocket OK resumes it too; pulled later, it pauses and the speaker stays off. The jack alone with
                 * no jack plugged any more comes here as well. */
                int rerouted = 0;
                int jack_alone = aout_get_mode() == AOUT_MODE_HEADPHONES && hp_in;
                if (act == PLAYER_ACT_PLAY_PAUSE && !act_from_hs && aout_get_mode() != AOUT_MODE_SPEAKER &&
                    (!blind || aout_get_mode() == AOUT_MODE_BOTH || jack_alone)) {
                    if (!jack_alone) {
                        aout_set_fallback_ok(1);
                    }
                    if (player_reroute(&winfo, &scrub, 1, eof_reached, player_restart_vol(m, hp_in),
                                       &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) == 0) {
                        rerouted = 1;
                        bt_move_block = 0;
                        PLAYER_TAKE_ROUTE_VARS();
                        if (aout_bt_missing()) {
                            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                         ui_tr_bt_lang(m->cfg.lang, aout_jack_only() ? UI_BT_STR_HP_NOT_CONNECTED
                                                                                     : UI_BT_STR_HP_SPK_ONLY));
                            m->toast_col = UI_COL_AMBER;
                            toast_until  = player_toast_deadline(now, 2000u);
                        }
                    } else {
                        PLAYER_TAKE_ROUTE_VARS();
                        aout_set_fallback_ok(0);
                    }
                }
                if (!rerouted) {
                    act = PLAYER_ACT_NONE;
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg), ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_NOT_CONNECTED));
                    m->toast_col = UI_COL_AMBER;
                    toast_until  = player_toast_deadline(now, 1500u);
                    ui_dirty     = 1;
                }
            }
        }
#endif

        int file_dir = 0; /* -1: previous file, +1: next file */
        int jump_end = 0; /* a jump forward ran into the end of the file in this pass */
        if ((act == PLAYER_ACT_JUMP_BACK || act == PLAYER_ACT_JUMP_FWD) && scrub.speed && scrub.target != 1) {
            /* the dial started under a tap (a headset key): the release steps it */
            act = (act == PLAYER_ACT_JUMP_FWD) ? PLAYER_ACT_SEEK_FWD : PLAYER_ACT_SEEK_BACK;
        }
        if (act == PLAYER_ACT_BACK) {
            ret_code = 0;
            s_player_last_user_exit = 1u;
            break;
        } else if (act == PLAYER_ACT_PLAY_PAUSE &&
                   ((scrub.speed && scrub.target != 1) || ok_from_scrub)) {
            /* Any speed other than 1x (or OK immediately following track_first SEEK_STOP):
             * snap to 1x playing without pausing. */
            ok_from_scrub = 0u;
            if (scrub.speed && scrub.target != 1) {
                scrub_set_speed(&scrub, 1);
            }
            paused = 0;
            aout_set_mute(0);
            PA_SET((!hp_in && !eof_reached) ? 1 : 0);
            PLAYER_HEALTH(now, 2, act_from_hs);
            ui_dirty = 1;
        } else if (act == PLAYER_ACT_PLAY_PAUSE) {
            if (scrub.speed) {
                /* Still handing over to 1x: finish now, then pause as at 1x. */
                scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
            }
            if (eof_reached) {
                data_off            = 0u;
                played_frames       = 0u;
                buf_pos             = 0u;
                buf_frames          = 0u;
                skip_frames         = 0u;
                eof_reached         = 0;
                paused              = 0;
                last_tr_sig         = 0u;
                m->play_pos_sec     = 0u;
                m->play_pos_ms      = 0u;
                m->play_state       = 0u;
                m->play_scrub_speed = 0;
                aout_flush();
            } else {
                paused ^= 1;
                if (paused) {
                    aout_set_mute(1);
                    PA_SET(0);
                    player_pause_rewind(&winfo, &data_off, &played_frames,
                                        &buf_pos, &buf_frames, &skip_frames);
                }
            }
            aout_set_mute(paused);
            PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
            PLAYER_HEALTH(now, paused ? 1 : 2, act_from_hs);
            ui_dirty = 1;
        } else if (act == PLAYER_ACT_VOL_UP || act == PLAYER_ACT_VOL_DOWN) {
            /* 10 steps (0 %..100 %) on the 32 levels; a press always moves the percent shown (ui_vol_step) */
            volume = ui_vol_step(volume, (act == PLAYER_ACT_VOL_UP) ? 1 : -1);
#if PLAYER_BT
            if (aout_is_bt()) {
                bt_hp_set_vol31(volume);             /* bt_vol (AVRCP absolute volume when the headset has it) */
                sent_vol = volume;
                sent_ms  = now ? now : 1u;
                bt_seen  = bt_hp_vol31();
            } else
#endif
            if (hp_in) {
                m->cfg.hp_vol = volume;
            } else {
                m->cfg.spk_vol = volume;
            }
            PLAYER_SET_VOL(volume);
            last_vol_ms = now ? now : 1u;
            ui_dirty    = 1;
        } else if (act == PLAYER_ACT_TOGGLE_CWX) {
            seek_stop_pending = 0u;
            ok_from_scrub     = 0u;
            if (has_cwx) {
                m->player_hide_cwx ^= 1u;
                if (!m->player_hide_cwx) {
                    last_tr_sig = 0u;
                }
                last_text_ms = now - UI_CALM_TEXT_MS;   /* the other view: draw its text now, also at 16x and faster */
                ui_dirty = 1;
            }
        } else if (act == PLAYER_ACT_SEEK_STOP) {
            if (scrub.speed && scrub.target != 1) {
                scrub_set_speed(&scrub, 1);
                seek_stop_at      = act_t_ms;
                seek_stop_pending = 1u;
                ui_dirty = 1;
            }
        } else if (act == PLAYER_ACT_TRACK_PREV) {
            uint32_t heard_now = scrub.speed ? scrub_heard(&scrub, winfo.total_samples)
                                             : (eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames));
            uint32_t pos_sec_now = frames_to_ms(heard_now, winfo.sample_rate) / 1000u;
            if (pos_sec_now >= 3u) {
                if (scrub.speed) {
                    scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                }
                data_off            = 0u;
                played_frames       = 0u;
                buf_pos             = 0u;
                buf_frames          = 0u;
                skip_frames         = 0u;
                eof_reached         = 0;
                paused              = 0;
                last_tr_sig         = 0u;
                m->play_pos_sec     = 0u;
                m->play_pos_ms      = 0u;
                m->play_state       = 0u;
                m->play_scrub_speed = 0;
                aout_flush();
                aout_set_mute(0);
                PA_SET(!hp_in);
                ui_dirty            = 1;
            } else {
                file_dir = -1;
            }
        } else if (act == PLAYER_ACT_TRACK_NEXT) {
            file_dir = 1;
        } else if (act == PLAYER_ACT_JUMP_BACK || act == PLAYER_ACT_JUMP_FWD) {
            /* A tap at 1x, playing or paused: UI_JUMP_SEC back or forward, clamped to the file. Paused stays
             * paused. Past the end is the End state (and the next track in an autoplay folder); from the end,
             * back plays the last seconds again and forward is the next file, as RIGHT at the end always was. */
            int fwd = act == PLAYER_ACT_JUMP_FWD;
            if (eof_reached && fwd) {
                file_dir = 1;
            } else {
                if (scrub.speed) {
                    /* Still handing over to 1x: finish now, then jump from the heard position. */
                    scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                }
                uint32_t heard  = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
                uint32_t target = player_jump_target(heard, winfo.total_samples, winfo.sample_rate,
                                                     fwd ? 1 : -1, UI_JUMP_SEC);
                aout_flush();
                buf_pos = buf_frames = 0u;
                if (target >= winfo.total_samples) {
                    PA_SET(0);
                    aout_set_mute(1);
                    paused        = 0;
                    eof_reached   = 1;
                    played_frames = winfo.total_samples;
                    data_off      = winfo.data_bytes;
                    skip_frames   = 0u;
                    peak_l_pct    = 0u;
                    peak_r_pct    = 0u;
                    jump_end      = 1;
                } else {
                    player_seek_to_frame(&winfo, (uint64_t)target, &data_off, &played_frames);
                    skip_frames = target - played_frames;
                    eof_reached = 0;
                    aout_set_mute(paused);
                    PA_SET((!hp_in && !paused) ? 1 : 0);
                }
                last_tr_sig  = 0u;
                jump_dir     = fwd ? 1 : -1;
                last_jump_ms = now ? now : 1u;
                ui_dirty     = 1;
            }
        } else if (act == PLAYER_ACT_SEEK_BACK || act == PLAYER_ACT_SEEK_FWD) {
            int fwd = act == PLAYER_ACT_SEEK_FWD;
            int cur = scrub.speed ? scrub.target : 1;
            /* In !track_first mode, RIGHT at the end skips to the next file (a tap arrives as JUMP_FWD above,
             * this is the hold). In track_first mode, SEEK_BACK/SEEK_FWD only arrive on hold >= 350 ms and
             * always scrub. */
            if (!keys.track_first && eof_reached && fwd && cur == 1) {
                if (!keys.repeat) file_dir = 1;
            } else if (!unplug && !(eof_reached && fwd && cur == 1) && !(keys.repeat && cur == 1 && (paused || eof_reached))) {
                /* (A held key that ran into 0:00 or the end stays stopped there.) */
                int want = ui_speed_step(cur, fwd ? 1 : -1);
                if (!scrub.speed) {
                    /* From 1x, playing or paused: start the dial after the audio
                     * already queued (paused or at the end nothing is queued). */
                    uint32_t queued = (paused || eof_reached) ? 0u : aout_queued_frames();
                    uint32_t pos = eof_reached ? played_frames : played_frames + skip_frames;
                    if (!queued) {
                        aout_flush();
                        pos = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
                    }
                    buf_pos = buf_frames = 0u;
                    scrub_start(&scrub, want, pos, queued, now);
                    paused = 0;
                    eof_reached = 0;
                    aout_set_mute(0);
                    PA_SET(!hp_in);
                } else {
                    scrub_set_speed(&scrub, want);
                }
                ui_dirty = 1;
            }
        }
        if (file_dir != 0) {
            if ((file_dir > 0) ? m->play_has_next : m->play_has_prev) {
                ret_code = file_dir;
                break;
            }
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                         ui_tr_lang(m->cfg.lang, (file_dir > 0) ? UI_STR_TOAST_END_LIST : UI_STR_TOAST_START_LIST));
            m->toast_col = UI_COL_AMBER;
            toast_until  = player_toast_deadline(now, 1500u);
            ui_dirty     = 1;
        }

        /* Refill PCM decode staging buffer & fill the DAC queue before doing display work */
        int eof_before_refill = eof_reached;
        if (scrub.speed) {
            scrub_queue(&scrub, vol, &wav_ent, &winfo, pcm_buf, millis());
            if (scrub.submitted > 0u) {
                any_audio_decoded   = 1;
                any_audio_submitted = 1;
            }
            if (scrub.read_error) {
                goto playback_done;
            }
            if (scrub_at_1x(&scrub)) {
                /* Normal playback continues sample-exactly after the last 1x grain. */
                player_seek_to_frame(&winfo, (uint64_t)scrub.cont, &data_off, &played_frames);
                skip_frames = (uint32_t)scrub.cont - played_frames;
                buf_pos = buf_frames = 0u;
                scrub.speed = 0;
                ui_dirty = 1;
            } else if (scrub_done(&scrub, winfo.total_samples)) {
                /* Forward: land cleanly at EOF without pulsing the speaker PA ON for 1 frame.
                 * Reverse: 1x paused at 0:00. */
                int rev = (scrub.speed < 0);
                scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                PA_SET(0);
                aout_set_mute(1);
                if (rev) {
                    paused = 1;
                } else {
                    paused        = 0;
                    eof_reached   = 1;
                    played_frames = winfo.total_samples;
                    data_off      = winfo.data_bytes;
                    buf_pos       = 0u;
                    buf_frames    = 0u;
                    skip_frames   = 0u;
                    peak_l_pct    = 0u;
                    peak_r_pct    = 0u;
                    aout_flush();
                }
                ui_dirty = 1;
            }
        } else if (!paused && !eof_reached) {
            for (unsigned iter = 0; iter < AUDIO_DAC_QUEUE_SLOTS; iter++) {
                if (buf_pos >= buf_frames) {
                    if (data_off >= winfo.data_bytes || played_frames >= winfo.total_samples) {
                        if (aout_is_busy()) break;
                        eof_reached = 1;
                        peak_l_pct  = 0u;
                        peak_r_pct  = 0u;
                        PA_SET(0);
                        ui_dirty    = 1;
                        break;
                    }
                    uint32_t rem = winfo.data_bytes - data_off;
                    uint32_t chunk;
                    if (winfo.format_tag == WAV_FMT_IMA_ADPCM) {
                        uint32_t frames_cap = (uint32_t)(sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) / winfo.channels;
                        uint32_t blocks = frames_cap / winfo.samples_per_block;
                        chunk = blocks * (uint32_t)winfo.block_align;
                        if (chunk > sizeof(g_file_buf)) chunk = (uint32_t)sizeof(g_file_buf);
                    } else {
                        chunk = (uint32_t)sizeof(g_file_buf);
                    }
                    if (chunk > rem) chunk = rem;
                    if (winfo.format_tag == WAV_FMT_PCM || chunk >= winfo.block_align) {
                        chunk -= chunk % winfo.block_align;
                    } else if (chunk < (uint32_t)winfo.channels * 4u) {
                        chunk = 0u;
                    }
                    if (!chunk) {
                        data_off = winfo.data_bytes;
                        if (!aout_is_busy()) {
                            eof_reached = 1;
                            peak_l_pct  = 0u;
                            peak_r_pct  = 0u;
                            PA_SET(0);
                            ui_dirty    = 1;
                        }
                        break;
                    }

                    uint32_t got = 0u;
                    if (wav_read_aligned(vol, &wav_ent, (uint64_t)winfo.data_offset + data_off,
                                         g_file_buf, chunk, &got) != 0 || got < chunk) {
                        /* Preserve the heard position on media errors. Only a
                         * drained track should trigger autoplay and clear it. */
                        goto playback_done;
                    }
                    data_off += chunk;
                    any_audio_decoded = 1;

                    uint32_t decoded_frames = 0u;
                    if (winfo.format_tag == WAV_FMT_IMA_ADPCM) {
                        decoded_frames = decode_blocks(&winfo, chunk);
                        if (!decoded_frames) {
                            goto playback_done;
                        }
                    } else {
                        decoded_frames = chunk / (uint32_t)winfo.block_align;
                    }

                    if (decoded_frames > winfo.total_samples - played_frames) {
                        decoded_frames = winfo.total_samples - played_frames;
                    }

                    uint32_t start_pos = 0u;
                    if (skip_frames > 0u) {
                        start_pos      = (skip_frames > decoded_frames) ? decoded_frames : skip_frames;
                        played_frames += start_pos;
                        skip_frames   -= start_pos;
                    }

                    int32_t pl = 0, pr = 0;
                    if (winfo.channels == 1u) {
                        for (uint32_t i = start_pos; i < decoded_frames; i++) {
                            int16_t s = pcm_buf[i];
                            int32_t a = (s < 0) ? -(int32_t)s : (int32_t)s;
                            if (a > pl) pl = a;
                        }
                        pr = pl;
                    } else {
                        for (uint32_t i = start_pos; i < decoded_frames; i++) {
                            int16_t l = pcm_buf[i * 2u + 0u];
                            int16_t r = pcm_buf[i * 2u + 1u];
                            int32_t al = (l < 0) ? -(int32_t)l : (int32_t)l;
                            int32_t ar = (r < 0) ? -(int32_t)r : (int32_t)r;
                            if (al > pl) pl = al;
                            if (ar > pr) pr = ar;
                        }
                    }
                    peak_l_pct = (uint8_t)((pl * 100) / 32767);
                    peak_r_pct = (uint8_t)((pr * 100) / 32767);
                    buf_pos    = start_pos;
                    buf_frames = decoded_frames;
                }

                if (buf_pos < buf_frames) {
                    int sent;
                    if (winfo.channels == 2u) {
                        sent = aout_write(&pcm_buf[buf_pos * 2u], buf_frames - buf_pos, 2);
#if PLAYER_BT
                    } else if (aout_is_bt()) {
                        sent = aout_write(&pcm_buf[buf_pos], buf_frames - buf_pos, 1);   /* mono ring: no expansion */
#endif
                    } else {
                        uint32_t n = buf_frames - buf_pos;
                        if (n > PLAYER_DAC_CHUNK_FRAMES) {
                            n = PLAYER_DAC_CHUNK_FRAMES;
                        }
                        const int16_t *src = &pcm_buf[buf_pos];
                        for (uint32_t i = 0u; i < n; i++) {
                            int16_t s = src[i];
                            g_mono_tx[i * 2u + 0u] = s;
                            g_mono_tx[i * 2u + 1u] = s;
                        }
                        sent = aout_write(g_mono_tx, n, 2);
                    }
                    if (sent <= 0) {
                        break;
                    }
                    any_audio_submitted = 1;
                    buf_pos       += (uint32_t)sent;
                    played_frames += (uint32_t)sent;
                }
            }
        }

        /* Folder marked with .autoplay: the end of the track (fully drained; also
         * when the speed dial ran into it, since the dial hands the end over to
         * the normal path above) moves straight on to the next track. */
        if (((!eof_before_refill && eof_reached) || jump_end) && m->play_autoplay && m->play_has_next) {
            ret_code = PLAYER_RC_AUTO_NEXT;
            break;
        }

        /* Drive smooth LVGL animations on single-core / WASM / QEMU (no-op on dual-core CPU1) */
        if (show_player && ui_dispatch_is_animating() && (uint32_t)(now - last_anim_ms) >= 8u) {
            last_anim_ms = now;
            ui_dispatch_tick();
        }

        /* Calmer text at high speed: from UI_SPEED_CALM up, the text that follows the position (the time readout,
         * the transcript lines) is redrawn only every UI_CALM_TEXT_MS. A key still redraws at once (ui_dirty):
         * the speed pill and the footer answer it, the held text waits for its turn. The turn itself is a
         * redraw of its own, so the text moves every UI_CALM_TEXT_MS and not on the next 120 ms redraw. */
        int calm     = scrub.speed && (scrub.target >= UI_SPEED_CALM || scrub.target <= -UI_SPEED_CALM);
        int text_due = !calm || (uint32_t)(now - last_text_ms) >= UI_CALM_TEXT_MS;
        if (calm && text_due) {
            ui_dirty = 1;
        }

        /* Fast zero-I/O transcript word tracking (~33 Hz from RAM pager cache) */
        int tr_populated = 0;
        uint32_t tr_pos_ms = 0u;
        if (show_player && has_cwx == 1 && !m->player_hide_cwx && !ui_dirty && text_due &&
            (uint32_t)(now - last_tr_poll_ms) >= 30u) {
            last_tr_poll_ms = now;
            uint32_t heard = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
            if (scrub.speed) heard = scrub_heard(&scrub, winfo.total_samples);
            tr_pos_ms = frames_to_ms(heard, winfo.sample_rate);
            if (tr_pos_ms > dur_ms && dur_ms > 0u) {
                tr_pos_ms = dur_ms;
            }
            uint32_t cwx_ms = tr_pos_ms;
            if (g_player_cwx.duration_ms > 0u && cwx_ms > g_player_cwx.duration_ms) {
                cwx_ms = g_player_cwx.duration_ms;
            }
            uint32_t sig = populate_transcript_lines(m, &g_tr_pager, cwx_ms, paused && !scrub.speed);
            tr_populated = 1;
            if (sig != last_tr_sig) {
                last_tr_sig = sig;
                ui_dirty    = 1;
            }
        }

        if (ui_dirty || (uint32_t)(now - last_ui_ms) >= 120u) {
            last_ui_ms = now;
            ui_dirty   = 0;
            if ((uint32_t)(now - telemetry_ms) >= 1000u) {
                telemetry_ms = now;
                pmu_poll_charge_manage();
                rtc_get(&m->now);
                uint32_t mv = pmu_read_vbat_mv();
                m->batt_mv    = (uint16_t)mv;
                m->batt_pct   = vbat_mv_to_pct(mv);
                m->charging   = (pmu_get_charge_state() == PMU_CHG_CHARGING) ? 1 : 0;
            }
            m->hp_plugged = hp_in;

            uint32_t pos_ms;
            if (tr_populated) {
                pos_ms = tr_pos_ms;
            } else {
                uint32_t heard  = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
                if (scrub.speed) heard = scrub_heard(&scrub, winfo.total_samples);
                pos_ms = frames_to_ms(heard, winfo.sample_rate);
                if (pos_ms > dur_ms && dur_ms > 0u) {
                    pos_ms = dur_ms;
                }
            }
            m->play_pos_sec     = pos_ms / 1000u;
            m->play_pos_ms      = pos_ms;
            m->play_dur_ms      = dur_ms;
            m->play_state       = scrub.speed ? 0u : eof_reached ? 2u : (paused ? 1u : 0u);
            m->play_scrub_speed = (int8_t)(scrub.speed && scrub.target != 1 ? scrub.target : 0);
            m->play_vol_hi      = (last_vol_ms != 0u && (uint32_t)(now - last_vol_ms) < PLAYER_VOL_SHOW_MS) ? 1u : 0u;
            if (last_jump_ms != 0u && (uint32_t)(now - last_jump_ms) >= PLAYER_JUMP_SHOW_MS) {
                last_jump_ms = 0u;
            }
            m->play_jump        = last_jump_ms ? jump_dir : 0;
            /* a turn is counted, not only flagged: CPU1 may never see the turn's own frame (latest-wins hand-off),
             * so the held frames after it carry the new play_text_seq. play_pos_sec stays live (apmem). */
            m->play_text_hold   = text_due ? 0u : 1u;
            if (text_due) {
                last_text_ms = now;
                m->play_text_seq++;
            }
#if PLAYER_BT
            m->play_bt_audio    = aout_is_bt() ? 1u : 0u;
            m->play_bt_vol      = volume;
#else
            m->play_bt_audio    = 0u;
            m->play_bt_vol      = 0u;
#endif
            m->play_vu_l        = (paused || eof_reached || scrub.speed) ? 0u : peak_l_pct;
            m->play_vu_r        = (paused || eof_reached || scrub.speed) ? 0u : peak_r_pct;

            if (show_player && has_cwx == 1 && !m->player_hide_cwx && !tr_populated && text_due) {
                uint32_t cwx_ms = pos_ms;
                if (g_player_cwx.duration_ms > 0u && cwx_ms > g_player_cwx.duration_ms) {
                    cwx_ms = g_player_cwx.duration_ms;
                }
                last_tr_sig     = populate_transcript_lines(m, &g_tr_pager, cwx_ms, paused && !scrub.speed);
                last_tr_poll_ms = now;
            }
            if (any_audio_decoded && any_audio_submitted) {
                s_player_audio_started = 1u;
            }
            if (show_player) {
                ui_render_screen(UI_SCR_PLAYER, m);
            }
            if (m->play_tick_cb) {
                m->play_tick_cb(now); /* e.g. autoplay-folder position memory */
            }
        }

        if (!keys_event_pending() &&
            (scrub.speed || paused || eof_reached || buf_pos < buf_frames ||
            (aout_is_busy() && (data_off >= winfo.data_bytes || played_frames >= winfo.total_samples)))) {
            OPENFW_TASK_WAIT();
        }
    }

playback_done:
    if (scrub.speed) {
        uint32_t heard = scrub_heard(&scrub, winfo.total_samples);
        m->play_pos_sec = frames_to_ms(heard, winfo.sample_rate) / 1000u;
        eof_reached = (!scrub.read_error && heard == winfo.total_samples);
    } else {
        uint32_t heard = player_heard_frames(played_frames, skip_frames);
        m->play_pos_sec = frames_to_ms(heard, winfo.sample_rate) / 1000u;
    }
    aout_stop();
    PLAYER_PLAY_STATE(BT_HP_PLAY_STOPPED);   /* no file plays: the headset's PLAY / PAUSE have nothing to act on */
    m->play_text_hold = 0u;
    m->play_jump      = 0;
    if (!any_audio_decoded || !any_audio_submitted) {
        m->play_file.filename[0] = '\0';
        m->play_state            = 0u;
        m->play_file.resume_sec  = 0u;
    } else {
        s_player_audio_started  = 1u;
        m->play_state           = eof_reached ? 2u : (paused ? 1u : 0u);
        m->play_file.resume_sec = eof_reached ? 0u : m->play_pos_sec;
    }

    return ret_code;
}

void openfw_play_file(exfat_vol_t *vol, const char *dir_path, const char *wav_name)
{
    (void)openfw_play_file_ui(vol, dir_path, wav_name, (ui_model_t *)0);
}
