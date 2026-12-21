/* Exercise the production playback loop with a 16 kHz DMA clock and a blocking LCD. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "openfw.h"
#include "openfw_player.h"
#include "openfw_browse_filter.h"
#include "openfw_wav.h"
#include "openfw_mp3.h"
#include "openfw_m4a.h"
#include "openfw_cwx.h"
#include "mp3_test_vec.h"
#include "m4a_test_vec.h"

enum { FRAMES = 16017, SLOT_FRAMES = 1024 };
static uint8_t recording[4096 + FRAMES * 4];
static unsigned channels, file_size, now_ms, submitted, consumed, gaps, flush_calls;
static unsigned slots[AUDIO_DAC_QUEUE_SLOTS], head, count;
static int ended;
static int strict = 1;           /* full-drain assertions (plain playback runs) */
static int track_pcm = 0;        /* capture heard PCM stream across pause/resume */
enum { HEARD_MAX = 16000 * 12 };
static int16_t heard_l[HEARD_MAX], heard_r[HEARD_MAX];
static uint16_t heard_t[HEARD_MAX];   /* ms at which each frame was heard */
static unsigned heard_n;
enum { FLUSH_LOG = 16 };
static unsigned flush_at[FLUSH_LOG], flush_ms[FLUSH_LOG];
static int16_t slot_l[AUDIO_DAC_QUEUE_SLOTS][SLOT_FRAMES], slot_r[AUDIO_DAC_QUEUE_SLOTS][SLOT_FRAMES];
static unsigned read_last_ms;
static unsigned fail_read_after_frames;
static int fail_payload_reads;
static unsigned fail_payload_reads_after;
static unsigned payload_reads_ok;
static int fail_dac_writes;
static uint64_t last_failed_read_offset;
static uint64_t last_good_read_offset;
static unsigned win_from, win_to, win_writes, win_reads; /* activity inside [win_from, win_to) */
static int16_t before_win_l;     /* last left sample submitted before win_from */
static int max_scrub_speed;
static int8_t last_scrub_speed;
static uint8_t last_play_state;
static uint32_t last_pos_ms;
static const uint8_t *test_cwx_data;
static uint32_t test_cwx_size;
static unsigned slot_off[AUDIO_DAC_QUEUE_SLOTS];
static unsigned unaligned_reads_after_first;
static unsigned pcm_read_idx;
static key_id_t (*key_script)(unsigned ms);
static unsigned vol_calls;
static uint8_t last_vol_level;   /* level of the last audio_dac_set_volume() */
/* What every redraw showed (reset_run() clears it). */
enum { RLOG_MAX = 1024 };
typedef struct {
    uint32_t ms, pos_ms, tr_sig;
    int8_t   speed, jump;
    uint8_t  hold, vol_hi, state, seq;
} rlog_t;
static rlog_t rlog[RLOG_MAX];
static unsigned rlog_n;
static int drop_volume_release;
static unsigned lookup_delay;
static unsigned time_limit_ms = 6000;
static uint32_t synth_frames;    /* >0: stereo file synthesized on read (L = frame % 30000, R = frame / 30000) */
static int synth_tri;            /* synthesized file is a 200 Hz triangle on both channels instead */
static int synth_mp3;            /* 1: periodic g_test_mp3_16k_mono; 2: 64 x 360B (80k) + 100,000 x 72B (16k) VBR */
static int slow_index_io;
static unsigned slow_index_reads, slow_index_starved;
static unsigned lyric_delay_ms, lyric_reads, lyric_burst, lyric_max_burst;
static int synth_mp3_corrupt_tail; /* >0: corrupt final 200 B of synth_mp3 stream */

/* play_tick_cb probe */
static const ui_model_t *g_tick_model;
static unsigned tick_calls, tick_max_pos, tick_saw_end;
static void count_tick(uint32_t tick_ms)
{
    (void)tick_ms;
    if (!tick_calls) {
        /* Starve the output only for these probes. A pending live save
         * has a deadline across timer wrap, and never holds up pause/EOF. */
        unsigned saved_count = count, saved_ms = now_ms;
        count = 0u;
        now_ms = UINT32_MAX - 100u;
        assert(!openfw_player_save_ready(0u));
        now_ms += 999u;
        assert(!openfw_player_save_ready(0u));
        now_ms++;
        assert(openfw_player_save_ready(0u));
        assert(!openfw_player_save_ready(0u));
        assert(openfw_player_save_ready(1u));
        assert(!openfw_player_save_ready(0u));
        assert(openfw_player_save_ready(2u));
        count = saved_count;
        now_ms = saved_ms;
    }
    tick_calls++;
    if (g_tick_model->play_pos_sec > tick_max_pos) tick_max_pos = g_tick_model->play_pos_sec;
    if (g_tick_model->play_state == 2u) tick_saw_end = 1;
}

/* Simulated 1 kHz SysTick key debouncer + SPSC queue */
static key_event_t stub_q[32];
static unsigned    stub_q_head, stub_q_tail;
static key_id_t    stub_stable = KEY_NONE;
static uint32_t    stub_stable_since = 0;
static key_id_t    stub_cand = KEY_NONE;
static unsigned    stub_cand_cnt = 0;

static void stub_keys_reset(void)
{
    stub_q_head = stub_q_tail = 0;
    stub_stable = KEY_NONE;
    stub_stable_since = 0;
    stub_cand = KEY_NONE;
    stub_cand_cnt = 0;
}

static void stub_keys_push(uint32_t t, key_id_t k, uint8_t pressed)
{
    if (drop_volume_release && k == KEY_VOL_UP && !pressed) return;
    if (stub_q_head - stub_q_tail < 32u) {
        stub_q[stub_q_head & 31u] = (key_event_t){ t, k, pressed };
        stub_q_head++;
    }
}

static void stub_keys_tick_1ms(unsigned t)
{
    key_id_t raw = key_script ? key_script(t) : KEY_NONE;
    if (raw == stub_stable) {
        stub_cand = raw;
        stub_cand_cnt = 0;
        return;
    }
    if (raw == stub_cand) {
        stub_cand_cnt++;
    } else {
        stub_cand = raw;
        stub_cand_cnt = 1;
    }
    if (stub_cand_cnt >= 8u) {
        key_id_t old = stub_stable;
        stub_stable = raw;
        stub_stable_since = t;
        stub_cand_cnt = 0;
        if (old != KEY_NONE) stub_keys_push(t, old, 0u);
        if (raw != KEY_NONE) stub_keys_push(t, raw, 1u);
    }
}

static int16_t sample(unsigned frame, unsigned channel)
{
    return (int16_t)((int)(frame % 30000) * (channel ? -1 : 1));
}

static void advance(unsigned ms)
{
    for (unsigned i = 0; i < ms; i++) {
        now_ms++;
        assert(now_ms < time_limit_ms);
        stub_keys_tick_1ms(now_ms);
    }
    unsigned frames = 16 * ms;
    while (frames && count) {
        unsigned take = slots[head] < frames ? slots[head] : frames;
        if (track_pcm) {
            for (unsigned i = 0; i < take && heard_n < HEARD_MAX; i++) {
                heard_r[heard_n] = slot_r[head][slot_off[head] + i];
                heard_t[heard_n] = (uint16_t)now_ms;
                heard_l[heard_n++] = slot_l[head][slot_off[head] + i];
            }
        }
        slot_off[head] += take;
        slots[head] -= take;
        frames -= take;
        consumed += take;
        if (!slots[head]) {
            slot_off[head] = 0;
            head = (head + 1u) % AUDIO_DAC_QUEUE_SLOTS;
            count--;
        }
    }
    if (submitted && consumed < FRAMES) gaps += frames;
}

static uint8_t  start_level    = 18u;    /* the saved level the player must start the DAC with */
static uint32_t expected_rate  = 16000u; /* expected sample rate passed to audio_dac_start */
int audio_dac_start(uint32_t rate, uint8_t level)
{
    assert(rate == expected_rate && level == start_level);
    return 0;
}
int audio_dac_write_stereo(const int16_t *pcm, uint32_t frames)
{
    if (fail_dac_writes < 0) return -1;
    if (fail_dac_writes > 0) return 0;
    if (count == AUDIO_DAC_QUEUE_SLOTS) return 0;
    if (frames > SLOT_FRAMES) frames = SLOT_FRAMES;
    for (unsigned i = 0; strict && i < frames; i++) { /* in-order samples */
        assert(pcm[2*i] == sample(submitted+i, 0));
        assert(pcm[2*i+1] == sample(submitted+i, channels-1));
    }
    unsigned idx = (head + count) % AUDIO_DAC_QUEUE_SLOTS;
    if (track_pcm) {
        for (unsigned i = 0; i < frames; i++) {
            slot_l[idx][i] = pcm[2*i];
            slot_r[idx][i] = pcm[2*i+1];
        }
        slot_off[idx] = 0;
    }
    submitted += frames;
    lyric_burst = 0;
    if (now_ms >= win_from && now_ms < win_to) win_writes++;
    if (now_ms < win_from) before_win_l = pcm[2 * (frames - 1)];
    slots[idx] = frames;
    count++;
    return (int)frames;
}
int audio_dac_is_busy(void) { return count != 0; }
void audio_dac_flush(void)
{
    if (flush_calls < FLUSH_LOG) {
        flush_at[flush_calls] = heard_n;
        flush_ms[flush_calls] = now_ms;
    }
    flush_calls++;
    head = count = 0;
    for (unsigned i = 0; i < AUDIO_DAC_QUEUE_SLOTS; i++) {
        slots[i] = 0;
        slot_off[i] = 0;
    }
}
uint32_t audio_dac_queued_frames(void)
{
    uint32_t total = 0u;
    for (unsigned i = 0u; i < count; i++) {
        total += slots[(head + i) % AUDIO_DAC_QUEUE_SLOTS];
    }
    return total;
}
void audio_pa_set(int on) { if (!on && strict) assert(consumed == FRAMES); }
void audio_dac_stop(void) { if (strict) assert(!count); count = 0; }
void audio_dac_set_volume(uint8_t level, uint16_t digital) { (void)digital; last_vol_level = level; vol_calls++; }
void audio_dac_set_mute(int mute) { (void)mute; }

static const char *marker_path;   /* existing .autoplay file (exFAT: case-insensitive) */
static const char *test_wav_path; /* overrides "/record/test.wav" when non-NULL */
static const char *test_cwx_path; /* overrides "/record/test.cwx" when non-NULL */
static char last_lookup[OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME];
static uint8_t marker_is_dir;

int exfat_find_path(const exfat_vol_t *vol, const char *path, exfat_entry_t *ent)
{
    (void)vol;
    snprintf(last_lookup, sizeof(last_lookup), "%s", path);
    if (marker_path && strcasecmp(path, marker_path) == 0) {
        *ent = (exfat_entry_t){ .size = 0u, .is_dir = marker_is_dir };
        return 0;
    }
    const char *want_cwx = test_cwx_path ? test_cwx_path : "/record/test.cwx";
    const char *want_wav = test_wav_path ? test_wav_path : "/record/test.wav";
    if (test_cwx_data && strcmp(path, want_cwx) == 0) {
        *ent = (exfat_entry_t){ .size = test_cwx_size, .first_cluster = 0xCAFEBABEu };
        return 0;
    }
    if (strcmp(path, want_wav) != 0) return -1;
    advance(lookup_delay);
    *ent = (exfat_entry_t){ .size = file_size };
    return 0;
}
int exfat_read_file(const exfat_vol_t *vol, const exfat_entry_t *ent,
                    uint64_t offset, void *dst, uint32_t len, uint32_t *got)
{
    (void)vol;
    if (ent->first_cluster == 0xCAFEBABEu && test_cwx_data != NULL) {
        uint32_t avail = (offset < test_cwx_size) ? (test_cwx_size - (uint32_t)offset) : 0u;
        uint32_t take = (len < avail) ? len : avail;
        if (lyric_delay_ms && submitted) {
            lyric_reads++;
            if (++lyric_burst > lyric_max_burst) lyric_max_burst = lyric_burst;
            advance(lyric_delay_ms);
        }
        memcpy(dst, test_cwx_data + offset, take);
        *got = take;
        return 0;
    }
    assert(offset + len <= ent->size);
    if (offset >= 44u) {
        if (fail_payload_reads ||
            (fail_payload_reads_after > 0u && payload_reads_ok >= fail_payload_reads_after)) {
            last_failed_read_offset = offset;
            *got = 0;
            return -1;
        }
        if (fail_payload_reads_after > 0u) {
            payload_reads_ok++;
        }
    }
    if (fail_read_after_frames && consumed >= fail_read_after_frames) {
        *got = 0;
        return -1;
    }
    if (offset > 0u) {
        if (pcm_read_idx > 0u && (offset & 511u) != 0u) {
            unaligned_reads_after_first++;
        }
        pcm_read_idx++;
        read_last_ms = now_ms;
        last_good_read_offset = offset;
        if (now_ms >= win_from && now_ms < win_to) win_reads++;
    }
    if (synth_mp3) {
        uint8_t *d = dst;
        uint32_t period = (uint32_t)sizeof(g_test_mp3_16k_mono);
        for (uint32_t i = 0u; i < len; i++) {
            uint64_t o = offset + i;
            if (synth_mp3_corrupt_tail && ent->size > 200u && o >= ent->size - 200u) {
                d[i] = 0x55u;
            } else if (synth_mp3 == 2) {
                /* 64 x 360 B (80 kbps 16 kHz mono: FF F3 98 C4) + N x 72 B (16 kbps 16 kHz mono: FF F3 28 C4) */
                uint64_t split = 64ull * 360ull;
                if (o < split) {
                    uint32_t fb = (uint32_t)(o % 360ull);
                    d[i] = (fb == 0u) ? 0xFFu : (fb == 1u) ? 0xF3u : (fb == 2u) ? 0x98u : (fb == 3u) ? 0xC4u : 0x00u;
                } else {
                    uint32_t fb = (uint32_t)((o - split) % 72ull);
                    d[i] = (fb == 0u) ? 0xFFu : (fb == 1u) ? 0xF3u : (fb == 2u) ? 0x28u : (fb == 3u) ? 0xC4u : 0x00u;
                }
            } else {
                d[i] = g_test_mp3_16k_mono[(uint32_t)(o % (uint64_t)period)];
            }
        }
    } else if (synth_frames) {
        uint8_t *d = dst;
        for (uint32_t i = 0; i < len; i++) {
            uint64_t o = offset + i;
            if (o < 44u) { d[i] = recording[o]; continue; }
            uint32_t frame = (uint32_t)((o - 44u) / 4u);
            uint16_t v = (uint16_t)((o - 44u) % 4u < 2u ? frame % 30000u : frame / 30000u);
            if (synth_tri) {
                int ph = (int)(frame % 80u);
                v = (uint16_t)(int16_t)((ph < 40 ? ph : 80 - ph) * 400 - 8000);
            }
            d[i] = (uint8_t)(((o - 44u) & 1u) ? v >> 8 : v);
        }
    } else {
        memcpy(dst, recording + offset, len);
    }
    *got = len;
    /* After the simulated 6 MB jump, these low offsets can only belong to the
     * background index. Let the DAC keep draining while its SD reads stall. */
    if (slow_index_io && now_ms >= 12300u && now_ms < 13000u && offset < 4000000u) {
        slow_index_reads++;
        advance(20);
        if (!count) slow_index_starved++;
    } else {
        advance(1);
    }
    return 0;
}
static int (*screen_awake_script)(unsigned ms);
static int (*hp_detect_script)(unsigned ms);

int ui_poll_power_button(ui_screen_id_t screen, ui_model_t *m, uint32_t now)
{
    (void)screen; (void)m;
    return screen_awake_script ? screen_awake_script(now) : 1;
}
/* 1: the display is off (pocket lock); 0 with ui_poll_power_button() == 0: the power-off hold screen is up */
static int power_hold_shown;
int ui_screen_is_off(void)
{
    return !power_hold_shown && screen_awake_script && !screen_awake_script(now_ms);
}

void ui_render_screen(ui_screen_id_t screen, const ui_model_t *m)
{
    assert(screen == UI_SCR_PLAYER);
    ended = m->play_state == 2;
    int spd = m->play_scrub_speed < 0 ? -m->play_scrub_speed : m->play_scrub_speed;
    if (spd > max_scrub_speed) max_scrub_speed = spd;
    last_scrub_speed = m->play_scrub_speed;
    last_play_state = m->play_state;
    last_pos_ms = m->play_pos_ms;
    if (rlog_n < RLOG_MAX) {
        /* the transcript as drawn: top line, active row, spoken prefix, active word */
        uint32_t sig = (uint32_t)m->tr_top_line_id * 16777619u;
        sig = (sig ^ (uint8_t)m->tr_active_slot) * 16777619u;
        sig = (sig ^ m->tr_spoken_len) * 16777619u;
        sig = (sig ^ m->tr_word_start) * 16777619u;
        rlog[rlog_n++] = (rlog_t){ .ms = now_ms, .pos_ms = m->play_pos_ms, .tr_sig = sig, .seq = m->play_text_seq,
                                   .speed = m->play_scrub_speed, .jump = m->play_jump,
                                   .hold = m->play_text_hold, .vol_hi = m->play_vol_hi, .state = m->play_state };
    }
    advance(strict ? 150u : 45u);
}
void ui_dispatch_tick(void) { }
int  ui_dispatch_is_animating(void) { return 0; }
void ui_settings_defaults(ui_settings_t *cfg) { cfg->spk_vol = 18; }
void openfw_mmio_wfi(void) { advance(1); }
uint32_t millis(void) { return now_ms; }
void wdt_feed(void) { }
void mdelay(uint32_t ms) { advance(ms); }
int keys_read_rec_switch(void) { return strict && ended; }
int keys_read_hp_detect(void) { return hp_detect_script ? hp_detect_script(now_ms) : 0; }
uint16_t keys_read_adc(void) { return 0; }
key_id_t keys_decode(uint16_t raw) { (void)raw; return key_script ? key_script(now_ms) : KEY_NONE; }
int keys_event_pending(void) { return stub_q_head != stub_q_tail; }
int keys_peek_event(key_event_t *out)
{
    if (stub_q_head == stub_q_tail) return 0;
    if (out) *out = stub_q[stub_q_tail & 31u];
    return 1;
}
int keys_pop_event(key_event_t *out)
{
    if (stub_q_head == stub_q_tail) return 0;
    if (out) *out = stub_q[stub_q_tail & 31u];
    stub_q_tail++;
    return 1;
}
key_id_t keys_flush_events(void) { stub_q_tail = stub_q_head; return stub_stable; }
key_id_t keys_state(uint32_t *since_ms)
{
    if (since_ms) *since_ms = stub_stable_since;
    return stub_stable;
}
int keys_take_resync(key_id_t *out_held)
{
    if (out_held) *out_held = stub_stable;
    return 0;
}
void lcd_set_rotation(int rotation) { (void)rotation; }
void pmu_poll_charge_manage(void) { }
pmu_chg_state_t pmu_get_charge_state(void) { return PMU_CHG_DISCHARGING; }
uint32_t pmu_read_vbat_mv(void) { return 4000; }
void rtc_get(rtc_datetime_t *dt) { *dt = (rtc_datetime_t){0}; }

/* ---- player_keys_t gesture state machine ---------------------------------- */

static player_action_t feed(player_keys_t *k, key_id_t key, unsigned from, unsigned to,
                            player_action_t *acts, unsigned *n)
{
    player_action_t last = PLAYER_ACT_NONE;
    for (unsigned t = from; t < to; t++) {
        player_action_t a = player_keys_step(k, key, t);
        if (a != PLAYER_ACT_NONE) {
            acts[(*n)++] = a;
            last = a;
        }
    }
    return last;
}

static unsigned count_of(const player_action_t *acts, unsigned n, player_action_t a)
{
    unsigned c = 0;
    for (unsigned i = 0; i < n; i++) c += (acts[i] == a);
    return c;
}

static void test_key_gestures(void)
{
    player_keys_t k;
    player_action_t acts[64];
    unsigned n;

    /* ---- at 1x (jump mode, dial off): a tap jumps on release, a hold enters the dial ---- */

    /* Single RIGHT tap: nothing on the press, one jump when the release is debounced */
    player_keys_init(&k, KEY_NONE, 0); n = 0;
    feed(&k, KEY_RIGHT, 0, 150, acts, &n);
    assert(n == 0);
    feed(&k, KEY_NONE, 150, 150 + PLAYER_KEY_DEBOUNCE_MS, acts, &n);
    assert(n == 0);
    feed(&k, KEY_NONE, 150 + PLAYER_KEY_DEBOUNCE_MS, 1000, acts, &n);
    assert(n == 1 && acts[0] == PLAYER_ACT_JUMP_FWD);

    /* Two quick taps: two jumps, never a dial step or a file change */
    player_keys_init(&k, KEY_NONE, 0); n = 0;
    feed(&k, KEY_RIGHT, 0, 100, acts, &n);
    feed(&k, KEY_NONE, 100, 250, acts, &n);
    feed(&k, KEY_RIGHT, 250, 350, acts, &n);
    feed(&k, KEY_NONE, 350, 2000, acts, &n);
    assert(n == 2 && count_of(acts, n, PLAYER_ACT_JUMP_FWD) == 2);

    /* RIGHT tap then quick LEFT tap: forward jump, then back jump, in order */
    player_keys_init(&k, KEY_NONE, 0); n = 0;
    feed(&k, KEY_RIGHT, 0, 100, acts, &n);
    feed(&k, KEY_NONE, 100, 200, acts, &n);
    feed(&k, KEY_LEFT, 200, 300, acts, &n);
    feed(&k, KEY_NONE, 300, 1000, acts, &n);
    assert(n == 2 && acts[0] == PLAYER_ACT_JUMP_FWD && acts[1] == PLAYER_ACT_JUMP_BACK);

    /* The tap/hold split is PLAYER_TRACK_HOLD_MS from the debounced press, to the millisecond */
    player_keys_init(&k, KEY_NONE, 0);
    assert(player_keys_edge(&k, KEY_LEFT, 100u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS - 1u) == PLAYER_ACT_NONE);
    assert(player_keys_edge(&k, KEY_NONE, 100u + PLAYER_TRACK_HOLD_MS - 1u) == PLAYER_ACT_JUMP_BACK);
    assert(player_keys_edge(&k, KEY_LEFT, 1000u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 1000u + PLAYER_TRACK_HOLD_MS) == PLAYER_ACT_SEEK_BACK);
    assert(k.repeat == 0u && k.hold_fired == 1u);
    assert(player_keys_edge(&k, KEY_NONE, 1000u + PLAYER_TRACK_HOLD_MS + 1u) == PLAYER_ACT_NONE);   /* no jump after a hold */

    /* LEFT hold: into the dial after PLAYER_TRACK_HOLD_MS, then a step every PLAYER_KEY_STEP_MS; release is silent */
    player_keys_init(&k, KEY_NONE, 0); n = 0;
    feed(&k, KEY_LEFT, 0, 30 + PLAYER_TRACK_HOLD_MS, acts, &n);
    assert(n == 0);
    feed(&k, KEY_LEFT, 30 + PLAYER_TRACK_HOLD_MS, 30 + PLAYER_TRACK_HOLD_MS + 3 * PLAYER_KEY_STEP_MS + 1, acts, &n);
    assert(n == 4 && count_of(acts, n, PLAYER_ACT_SEEK_BACK) == 4);
    feed(&k, KEY_NONE, 30 + PLAYER_TRACK_HOLD_MS + 3 * PLAYER_KEY_STEP_MS + 1, 5000, acts, &n);
    assert(n == 4);

    /* A tap straight into another key: the jump first, then the other key */
    player_keys_init(&k, KEY_NONE, 0); n = 0;
    feed(&k, KEY_RIGHT, 0, 100, acts, &n);
    assert(n == 0);
    feed(&k, KEY_BACK, 100, 200, acts, &n);
    assert(n == 2 && acts[0] == PLAYER_ACT_JUMP_FWD && acts[1] == PLAYER_ACT_BACK);

    /* ---- in the dial (dial on): a press steps at once and repeats, exactly as the dial always did ---- */

    /* Single RIGHT tap: one step as soon as the press is debounced */
    player_keys_init(&k, KEY_NONE, 0); player_keys_set_dial(&k, 1u); n = 0;
    feed(&k, KEY_RIGHT, 0, 31, acts, &n);
    assert(n == 1 && acts[0] == PLAYER_ACT_SEEK_FWD);
    feed(&k, KEY_RIGHT, 31, 150, acts, &n);
    feed(&k, KEY_NONE, 150, 1000, acts, &n);
    assert(n == 1);

    /* Two quick taps: two steps, never a jump or a file change */
    player_keys_init(&k, KEY_NONE, 0); player_keys_set_dial(&k, 1u); n = 0;
    feed(&k, KEY_RIGHT, 0, 100, acts, &n);
    feed(&k, KEY_NONE, 100, 250, acts, &n);
    feed(&k, KEY_RIGHT, 250, 350, acts, &n);
    feed(&k, KEY_NONE, 350, 2000, acts, &n);
    assert(n == 2 && count_of(acts, n, PLAYER_ACT_SEEK_FWD) == 2);

    /* RIGHT tap then quick LEFT tap: forward step, then back step, in order */
    player_keys_init(&k, KEY_NONE, 0); player_keys_set_dial(&k, 1u); n = 0;
    feed(&k, KEY_RIGHT, 0, 100, acts, &n);
    feed(&k, KEY_NONE, 100, 200, acts, &n);
    feed(&k, KEY_LEFT, 200, 300, acts, &n);
    feed(&k, KEY_NONE, 300, 1000, acts, &n);
    assert(n == 2 && acts[0] == PLAYER_ACT_SEEK_FWD && acts[1] == PLAYER_ACT_SEEK_BACK);

    /* LEFT hold: step on press (30 ms), then every PLAYER_KEY_STEP_MS; release is silent */
    player_keys_init(&k, KEY_NONE, 0); player_keys_set_dial(&k, 1u); n = 0;
    feed(&k, KEY_LEFT, 0, 30 + 3 * PLAYER_KEY_STEP_MS + 1, acts, &n);
    assert(n == 4 && count_of(acts, n, PLAYER_ACT_SEEK_BACK) == 4);
    feed(&k, KEY_NONE, 30 + 3 * PLAYER_KEY_STEP_MS + 1, 4000, acts, &n);
    assert(n == 4);

    /* A key keeps the meaning it was pressed with. Pressed at 1x, the dial starts under it (a headset key):
     * the release still reports the tap, and the player turns it into a dial step. Pressed in the dial, the
     * dial returns to 1x under it: the release stays silent. */
    player_keys_init(&k, KEY_NONE, 0);
    assert(player_keys_edge(&k, KEY_RIGHT, 100u) == PLAYER_ACT_NONE);
    player_keys_set_dial(&k, 1u);
    assert(player_keys_edge(&k, KEY_NONE, 200u) == PLAYER_ACT_JUMP_FWD);
    assert(player_keys_edge(&k, KEY_RIGHT, 300u) == PLAYER_ACT_SEEK_FWD);
    player_keys_set_dial(&k, 0u);
    assert(player_keys_edge(&k, KEY_NONE, 400u) == PLAYER_ACT_NONE);

    /* ---- common ---- */

    /* VOL+ hold: one step on press, repeats after the delay, stops on release */
    player_keys_init(&k, KEY_NONE, 0); n = 0;
    feed(&k, KEY_VOL_UP, 0, 1030, acts, &n);
    /* press accepted at 30 ms, repeats from 430 ms every 100 ms up to 1029 ms */
    assert(n == 1 + 6 && count_of(acts, n, PLAYER_ACT_VOL_UP) == 7);
    feed(&k, KEY_NONE, 1030, 2000, acts, &n);
    assert(n == 7);

    /* VOL- quick taps: one step each */
    player_keys_init(&k, KEY_NONE, 0); n = 0;
    for (unsigned i = 0; i < 3; i++) {
        feed(&k, KEY_VOL_DOWN, i * 300, i * 300 + 150, acts, &n);
        feed(&k, KEY_NONE, i * 300 + 150, i * 300 + 300, acts, &n);
    }
    assert(n == 3);

    /* Debounce: a short glitch through another key's band does nothing */
    for (unsigned dial = 0; dial < 2; dial++) {
        player_keys_init(&k, KEY_NONE, 0); player_keys_set_dial(&k, (uint8_t)dial); n = 0;
        feed(&k, KEY_BACK, 0, 10, acts, &n);
        feed(&k, KEY_RIGHT, 10, 20, acts, &n);
        feed(&k, KEY_NONE, 20, 100, acts, &n);
        assert(n == 0);
    }

    /* A key held when the player starts is ignored until released: no step, no hold, no jump on its release */
    for (unsigned dial = 0; dial < 2; dial++) {
        player_keys_init(&k, KEY_RIGHT, 0); player_keys_set_dial(&k, (uint8_t)dial); n = 0;
        feed(&k, KEY_RIGHT, 0, 2000, acts, &n);
        feed(&k, KEY_NONE, 2000, 3000, acts, &n);
        assert(n == 0);
    }
    player_keys_init(&k, KEY_ENTER, 0); n = 0;
    feed(&k, KEY_ENTER, 0, 500, acts, &n);
    feed(&k, KEY_NONE, 500, 600, acts, &n);
    feed(&k, KEY_ENTER, 600, 700, acts, &n);
    assert(n == 1 && acts[0] == PLAYER_ACT_PLAY_PAUSE);

    /* Timer wrap-around: hold repeats across the 32-bit rollover (in the dial: 30, 630, 1230 ms) */
    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u); player_keys_set_dial(&k, 1u); n = 0;
    for (unsigned t = 0; t < 1300; t++) {
        player_action_t a = player_keys_step(&k, KEY_RIGHT, 0xFFFFFF00u + t);
        if (a != PLAYER_ACT_NONE) acts[n++] = a;
    }
    assert(n == 3 && count_of(acts, n, PLAYER_ACT_SEEK_FWD) == 3);
    /* ... the hold from 1x (380, 980 ms), and a tap whose release falls after the rollover */
    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u); n = 0;
    for (unsigned t = 0; t < 1300; t++) {
        player_action_t a = player_keys_step(&k, KEY_RIGHT, 0xFFFFFF00u + t);
        if (a != PLAYER_ACT_NONE) acts[n++] = a;
    }
    assert(n == 2 && count_of(acts, n, PLAYER_ACT_SEEK_FWD) == 2);
    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u); n = 0;
    for (unsigned t = 0; t < 600; t++) {
        player_action_t a = player_keys_step(&k, t >= 0x60u && t < 0x120u ? KEY_LEFT : KEY_NONE, 0xFFFFFF00u + t);
        if (a != PLAYER_ACT_NONE) acts[n++] = a;
    }
    assert(n == 1 && acts[0] == PLAYER_ACT_JUMP_BACK);

    /* Direct edge+tick API in the dial: the press itself returns the step, on the same call */
    player_keys_init(&k, KEY_NONE, 0); player_keys_set_dial(&k, 1u);
    assert(player_keys_edge(&k, KEY_RIGHT, 100u) == PLAYER_ACT_SEEK_FWD);
    assert(player_keys_tick(&k, 100u + PLAYER_KEY_STEP_MS - 1u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_KEY_STEP_MS) == PLAYER_ACT_SEEK_FWD);
    assert(k.repeat == 1u);
    assert(player_keys_edge(&k, KEY_NONE, 800u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 5000u) == PLAYER_ACT_NONE);
    /* A late tick repeats once and keeps the period from the tick */
    assert(player_keys_edge(&k, KEY_LEFT, 6000u) == PLAYER_ACT_SEEK_BACK);
    assert(player_keys_tick(&k, 9000u) == PLAYER_ACT_SEEK_BACK);
    assert(player_keys_tick(&k, 9001u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 9000u + PLAYER_KEY_STEP_MS) == PLAYER_ACT_SEEK_BACK);
    /* The hold from 1x: first step after PLAYER_TRACK_HOLD_MS (not a repeat), then every PLAYER_KEY_STEP_MS */
    player_keys_init(&k, KEY_NONE, 0);
    assert(player_keys_edge(&k, KEY_RIGHT, 100u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS) == PLAYER_ACT_SEEK_FWD);
    assert(k.repeat == 0u);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS + PLAYER_KEY_STEP_MS - 1u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS + PLAYER_KEY_STEP_MS) == PLAYER_ACT_SEEK_FWD);
    assert(k.repeat == 1u);

    const key_id_t controls[] = { KEY_ENTER, KEY_BACK, KEY_VOL_UP, KEY_VOL_DOWN };
    const player_action_t actions[] = {
        PLAYER_ACT_PLAY_PAUSE, PLAYER_ACT_BACK, PLAYER_ACT_VOL_UP, PLAYER_ACT_VOL_DOWN
    };
    for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
        for (unsigned dial = 0; dial < 2; dial++) {
            player_keys_init(&k, KEY_NONE, 0); player_keys_set_dial(&k, (uint8_t)dial);
            assert(player_keys_edge(&k, KEY_RIGHT, 20) == (dial ? PLAYER_ACT_SEEK_FWD : PLAYER_ACT_NONE));
            assert(player_keys_edge(&k, KEY_NONE, 40) == (dial ? PLAYER_ACT_NONE : PLAYER_ACT_JUMP_FWD));
            assert(player_keys_edge(&k, controls[i], 60) == actions[i]);
            assert(player_keys_tick(&k, 61) == PLAYER_ACT_NONE);
            assert(player_keys_edge(&k, KEY_NONE, 80) == PLAYER_ACT_NONE);
            assert(player_keys_tick(&k, 2000) == PLAYER_ACT_NONE);
        }
    }

    /* Direct edge+tick API: brief 20 ms VOL_UP tap -> one step, no repeat */
    player_keys_init(&k, KEY_NONE, 0);
    assert(player_keys_edge(&k, KEY_VOL_UP, 100u) == PLAYER_ACT_VOL_UP);
    assert(player_keys_edge(&k, KEY_NONE,   120u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 700u) == PLAYER_ACT_NONE);

    puts("[OK] player key gestures (LEFT/RIGHT at 1x: tap = jump on release, hold 350 ms = into the dial; in the dial: "
         "act on press, repeat while held; VOL repeat, debounce, held-at-start, edge+tick)");
}

static void test_track_first_and_cwx_key_gestures(void)
{
    player_keys_t k;
    player_action_t acts[64];
    unsigned n;

    /* 1. track_first == 1: short tap (< 350 ms) emits TRACK_NEXT / TRACK_PREV on release */
    player_keys_init(&k, KEY_NONE, 0);
    player_keys_set_mode(&k, 1u, 0u);
    n = 0;
    feed(&k, KEY_RIGHT, 0, 200, acts, &n);
    assert(n == 0); /* silent on press */
    feed(&k, KEY_NONE, 200, 300, acts, &n);
    assert(n == 1 && acts[0] == PLAYER_ACT_TRACK_NEXT);

    n = 0;
    feed(&k, KEY_LEFT, 300, 500, acts, &n);
    assert(n == 0);
    feed(&k, KEY_NONE, 500, 600, acts, &n);
    assert(n == 1 && acts[0] == PLAYER_ACT_TRACK_PREV);

    /* 2. track_first == 1: hold >= 350 ms -> SEEK_FWD (repeat==0), then 500 ms repeats (repeat==1), release -> SEEK_STOP */
    player_keys_init(&k, KEY_NONE, 0);
    player_keys_set_mode(&k, 1u, 0u);
    assert(player_keys_edge(&k, KEY_RIGHT, 100u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS - 1u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS) == PLAYER_ACT_SEEK_FWD);
    assert(k.repeat == 0u && k.hold_fired == 1u);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS + PLAYER_TRACK_REPEAT_MS - 1u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_TRACK_HOLD_MS + PLAYER_TRACK_REPEAT_MS) == PLAYER_ACT_SEEK_FWD);
    assert(k.repeat == 1u);
    assert(player_keys_edge(&k, KEY_NONE, 1000u) == PLAYER_ACT_SEEK_STOP);
    assert(player_keys_tick(&k, 2000u) == PLAYER_ACT_NONE);

    /* 3. track_first == 1: direct non-KEY_NONE transition in player_keys_step emits release first */
    player_keys_init(&k, KEY_NONE, 0);
    player_keys_set_mode(&k, 1u, 0u);
    n = 0;
    feed(&k, KEY_RIGHT, 0, 100, acts, &n);
    assert(n == 0);
    feed(&k, KEY_BACK, 100, 200, acts, &n);
    assert(n == 2 && acts[0] == PLAYER_ACT_TRACK_NEXT && acts[1] == PLAYER_ACT_BACK);

    /* 4. has_cwx == 1: OK < 500 ms emits PLAY_PAUSE on release; >= 500 ms emits TOGGLE_CWX once without PLAY_PAUSE */
    player_keys_init(&k, KEY_NONE, 0);
    player_keys_set_mode(&k, 0u, 1u);
    assert(player_keys_edge(&k, KEY_ENTER, 100u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 100u + PLAYER_OK_HOLD_MS - 1u) == PLAYER_ACT_NONE);
    assert(player_keys_edge(&k, KEY_NONE, 500u) == PLAYER_ACT_PLAY_PAUSE);

    assert(player_keys_edge(&k, KEY_ENTER, 600u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 600u + PLAYER_OK_HOLD_MS) == PLAYER_ACT_TOGGLE_CWX);
    assert(player_keys_tick(&k, 600u + PLAYER_OK_HOLD_MS + 100u) == PLAYER_ACT_NONE);
    assert(player_keys_tick(&k, 2000u) == PLAYER_ACT_NONE);
    assert(player_keys_edge(&k, KEY_NONE, 2100u) == PLAYER_ACT_NONE);

    /* Held-at-start KEY_ENTER with has_cwx == 1 is ignored until release */
    player_keys_init(&k, KEY_ENTER, 0u);
    player_keys_set_mode(&k, 0u, 1u);
    assert(player_keys_tick(&k, 1000u) == PLAYER_ACT_NONE);
    assert(player_keys_edge(&k, KEY_NONE, 1100u) == PLAYER_ACT_NONE);
    assert(player_keys_edge(&k, KEY_ENTER, 1200u) == PLAYER_ACT_NONE);
    assert(player_keys_edge(&k, KEY_NONE, 1300u) == PLAYER_ACT_PLAY_PAUSE);

    /* 5. Timer wrap-around across 0xFFFFFF00u -> 0x00000200u for track_first (<350 ms & >=350 ms) and Hold OK */
    /* 5a. track_first == 1 short taps (< 350 ms) both crossing 0xFFFFFFFF -> 0x00000000 */
    uint32_t act_ts[64];
    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u);
    player_keys_set_mode(&k, 1u, 1u);
    n = 0;
    for (unsigned t = 0x60u; t < 0x120u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_RIGHT, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    for (unsigned t = 0x120u; t < 0x1A0u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_NONE, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    assert(n == 1 && acts[0] == PLAYER_ACT_TRACK_NEXT &&
           act_ts[0] == 0xFFFFFF00u + 0x120u + PLAYER_KEY_DEBOUNCE_MS);

    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u);
    player_keys_set_mode(&k, 1u, 1u);
    n = 0;
    for (unsigned t = 0x60u; t < 0x120u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_LEFT, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    for (unsigned t = 0x120u; t < 0x1A0u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_NONE, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    assert(n == 1 && acts[0] == PLAYER_ACT_TRACK_PREV &&
           act_ts[0] == 0xFFFFFF00u + 0x120u + PLAYER_KEY_DEBOUNCE_MS);

    /* 5b. track_first == 1 hold (>= 350 ms) crossing 0xFFFFFFFF -> 0x00000000 */
    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u);
    player_keys_set_mode(&k, 1u, 1u);
    n = 0;
    for (unsigned t = 0; t < 1000; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_RIGHT, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    for (unsigned t = 1000; t < 1100; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_NONE, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    /* Debounced press at +30 ms -> 350 ms hold at +380 ms -> 500 ms repeat at +880 ms -> release SEEK_STOP at +1030 ms */
    assert(n == 3 &&
           acts[0] == PLAYER_ACT_SEEK_FWD &&
           act_ts[0] == 0xFFFFFF00u + PLAYER_KEY_DEBOUNCE_MS + PLAYER_TRACK_HOLD_MS &&
           acts[1] == PLAYER_ACT_SEEK_FWD &&
           act_ts[1] == 0xFFFFFF00u + PLAYER_KEY_DEBOUNCE_MS + PLAYER_TRACK_HOLD_MS + PLAYER_TRACK_REPEAT_MS &&
           acts[2] == PLAYER_ACT_SEEK_STOP &&
           act_ts[2] == 0xFFFFFF00u + 1000u + PLAYER_KEY_DEBOUNCE_MS);

    /* 5c. has_cwx == 1 Hold OK (500 ms) and short OK (< 500 ms) crossing 0xFFFFFFFF -> 0x00000000 */
    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u);
    player_keys_set_mode(&k, 1u, 1u);
    n = 0;
    for (unsigned t = 0; t < 0x280u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_ENTER, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    for (unsigned t = 0x280u; t < 0x300u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_NONE, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    assert(n == 1 && acts[0] == PLAYER_ACT_TOGGLE_CWX &&
           act_ts[0] == 0xFFFFFF00u + PLAYER_KEY_DEBOUNCE_MS + PLAYER_OK_HOLD_MS);

    player_keys_init(&k, KEY_NONE, 0xFFFFFF00u);
    player_keys_set_mode(&k, 1u, 1u);
    n = 0;
    for (unsigned t = 0x40u; t < 0x1A0u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_ENTER, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    for (unsigned t = 0x1A0u; t < 0x220u; t++) {
        uint32_t ts = 0xFFFFFF00u + t;
        player_action_t a = player_keys_step(&k, KEY_NONE, ts);
        if (a != PLAYER_ACT_NONE) { assert(n < 64u); act_ts[n] = ts; acts[n++] = a; }
    }
    assert(n == 1 && acts[0] == PLAYER_ACT_PLAY_PAUSE &&
           act_ts[0] == 0xFFFFFF00u + 0x1A0u + PLAYER_KEY_DEBOUNCE_MS);

    puts("[OK] M4 player key gestures (track_first release/hold/snap, Hold OK .cwx toggle, wrap-safe)");
}

/* ---- playback loop with scripted keys --------------------------------------- */

static key_id_t tap_right(unsigned ms)
{
    return (ms >= 300 && ms < 400) ? KEY_RIGHT : KEY_NONE;
}
static key_id_t tap_right_then_back(unsigned ms)
{
    if (ms >= 300 && ms < 400) return KEY_RIGHT;
    if (ms >= 2000 && ms < 2200) return KEY_BACK;
    return KEY_NONE;
}
static key_id_t tap_left_then_back(unsigned ms)
{
    if (ms >= 300 && ms < 400) return KEY_LEFT;
    if (ms >= 2000 && ms < 2200) return KEY_BACK;
    return KEY_NONE;
}
static key_id_t hold_right_then_back(unsigned ms)
{
    if (ms >= 300 && ms < 1500) return KEY_RIGHT;
    if (ms >= 2000 && ms < 2200) return KEY_BACK;
    return KEY_NONE;
}
static key_id_t hold_vol_up(unsigned ms)
{
    if (ms >= 300 && ms < 1300) return KEY_VOL_UP;
    if (ms >= 1500 && ms < 1700) return KEY_BACK;
    return KEY_NONE;
}
static key_id_t brief_tap_during_render(unsigned ms)
{
    /* First ui_render_screen runs at t=1..46 ms (45 ms stall); a 20 ms VOL+ tap
     * at 10..30 ms starts and ends entirely inside that render stall. */
    if (ms >= 10 && ms < 30) return KEY_VOL_UP;
    if (ms >= 200 && ms < 220) return KEY_BACK;
    return KEY_NONE;
}

static key_id_t lost_release_then_back(unsigned ms)
{
    if (ms >= 50 && ms < 150) return KEY_VOL_UP;
    if (ms >= 1000 && ms < 2500) return KEY_BACK;
    return KEY_NONE;
}

static int screen_off_mid_playback(unsigned ms)
{
    return (ms < 100u || ms >= 1500u) ? 1 : 0;
}

static key_id_t keys_while_screen_off(unsigned ms)
{
    /* Every button, pressed while the power-off hold screen is up (100..1500 ms), is a no-op. */
    if (ms >= 200 && ms < 300) return KEY_VOL_UP;
    if (ms >= 400 && ms < 500) return KEY_ENTER;
    if (ms >= 600 && ms < 700) return KEY_RIGHT;
    if (ms >= 800 && ms < 900) return KEY_BACK;
    /* Key held across the return to the player at 1500 ms must stay ignored until release. */
    if (ms >= 1400 && ms < 1700) return KEY_VOL_UP;
    /* Fresh BACK press afterwards exits normally. */
    if (ms >= 1900 && ms < 2000) return KEY_BACK;
    return KEY_NONE;
}

static key_id_t locked_keys_while_screen_off(unsigned ms)
{
    /* Pocket lock: LEFT, RIGHT and BACK pressed while the display is off (100..1500 ms) are no-ops. */
    if (ms >= 200 && ms < 300) return KEY_RIGHT;
    if (ms >= 400 && ms < 1000) return KEY_LEFT;      /* a long hold does not start the dial either */
    if (ms >= 1100 && ms < 1200) return KEY_BACK;
    /* LEFT held across the wake at 1500 ms stays ignored until release. */
    if (ms >= 1400 && ms < 1700) return KEY_LEFT;
    if (ms >= 1900 && ms < 2000) return KEY_BACK;
    return KEY_NONE;
}

static key_id_t live_keys_while_screen_off(unsigned ms)
{
    /* Pocket lock: VOL+/- and OK act while the display is off (100..1500 ms). */
    if (ms >= 200 && ms < 300) return KEY_VOL_UP;
    if (ms >= 400 && ms < 500) return KEY_VOL_UP;
    if (ms >= 600 && ms < 700) return KEY_VOL_DOWN;
    if (ms >= 800 && ms < 900) return KEY_ENTER;      /* pause */
    if (ms >= 1900 && ms < 2000) return KEY_BACK;
    return KEY_NONE;
}

static key_id_t long_ok_while_screen_off(unsigned ms)
{
    if (ms >= 300 && ms < 900) return KEY_ENTER;      /* 0.6 s hold */
    if (ms >= 1900 && ms < 2000) return KEY_BACK;
    return KEY_NONE;
}

static unsigned ended_at_ms;

static void reset_run(key_id_t (*script)(unsigned))
{
    now_ms = submitted = consumed = gaps = head = count = vol_calls = flush_calls = 0;
    heard_n = unaligned_reads_after_first = pcm_read_idx = ended_at_ms = 0;
    rlog_n = 0;
    last_vol_level = 0xFFu;
    read_last_ms = 0;
    win_from = win_to = win_writes = win_reads = 0;
    before_win_l = 0x7FFF;
    max_scrub_speed = 0;
    last_scrub_speed = 0;
    ended = 0;
    strict = 0;
    track_pcm = 0;
    key_script = script;
    screen_awake_script = NULL;
    hp_detect_script = NULL;
    stub_keys_reset();
}

static key_id_t pause_resume_then_finish(unsigned ms)
{
    if (ended) {
        if (ended_at_ms == 0u) ended_at_ms = ms;
        return (ms < ended_at_ms + 40u) ? KEY_BACK : KEY_NONE;
    }
    if (ms >= 200 && ms < 240) return KEY_ENTER; /* pause while DAC queue has frames */
    if (ms >= 420 && ms < 460) return KEY_ENTER; /* resume */
    return KEY_NONE;
}

/* Hold scrub_key so that the dial starts at scrub_tap_at (+8 ms key debounce): the key goes down
 * PLAYER_TRACK_HOLD_MS earlier. Then OK (back to 1x) and BACK. */
static key_id_t scrub_key;
static unsigned scrub_tap_at;
static key_id_t hold_then_ok(unsigned ms)
{
    if (ms + PLAYER_TRACK_HOLD_MS >= scrub_tap_at && ms < scrub_tap_at + 60) return scrub_key;
    if (ms >= scrub_tap_at + 400 && ms < scrub_tap_at + 460) return KEY_ENTER;
    if (ms >= scrub_tap_at + 700 && ms < scrub_tap_at + 800) return KEY_BACK;
    return KEY_NONE;
}

/* Start of the last run of consecutive source frames in the heard stream. */
static unsigned final_run(int64_t (*frame_of)(unsigned))
{
    unsigned e = heard_n - 1;
    while (e > 0 && frame_of(e) == frame_of(e - 1) + 1) e--;
    return e;
}
static int64_t fixture_frame(unsigned i) { return heard_l[i]; }

/* A 1.8 s stereo file with the source frame index in the left channel.
 * Hold RIGHT: 2x. Hold LEFT: -1x. OK returns to 1x. Neither way is
 * the DAC flushed: queued 1x audio plays out into the first grain, and the last
 * 1x grain hands over to normal playback sample-exactly. */
static void test_audible_scrub(void)
{
    exfat_vol_t vol = {0};
    static const int speeds[] = { 2, -1 };
    synth_frames = 28800;                 /* left = frame index (below the 30000 wrap), room for 2x after the hold */
    file_size = 44 + synth_frames * 4;
    assert(!wav_build_header(recording, 16000, 2, 16, synth_frames * 4));
    for (unsigned c = 0; c < 2; c++) {
        int speed = speeds[c];
        ui_model_t m = {0};
        m.cfg.spk_vol = 18;
        scrub_key = speed < 0 ? KEY_LEFT : KEY_RIGHT;
        scrub_tap_at = speed < 0 ? 500 : PLAYER_TRACK_HOLD_MS + 10;
        reset_run(hold_then_ok);
        track_pcm = 1;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(flush_calls == 0 && max_scrub_speed == (speed < 0 ? -speed : speed));
        unsigned first = 0;
        while (first < heard_n && heard_l[first] == (int)first) first++;
        unsigned end = final_run(fixture_frame);
        assert(end > first + 1000 && heard_n > end + 1000);
        /* 1x audio queued at the press is heard first: about the 4-slot queue. */
        assert(heard_t[first] >= scrub_tap_at + 8 && heard_t[first] <= scrub_tap_at + 8 + 300);
        int direction = speed > 0 ? 1 : -1;
        unsigned native_steps = 0;
        for (unsigned i = first + 1; i < end; i++)
            if (heard_l[i] - heard_l[i - 1] == direction) native_steps++;
        assert(native_steps * 100u > (end - first) * 60u);
        if (speed > 0) assert(heard_l[end] > (int)end && heard_l[end] <= (int)(first + 2 * (end - first) + 600));
        else assert(heard_l[end] < (int)first + 600);
    }
    synth_frames = 0;                     /* back to the 1 s stereo fixture (its samples are still in place) */
    file_size = 44 + FRAMES * 4;
    assert(!wav_build_header(recording, 16000, 2, 16, FRAMES * 4));
    puts("[OK] 2x and -1x dial (hold from 1x): no flush in or out, original-rate grains, contiguous 1x after OK");
}

/* Ladder stepping and the silent clock (pure functions). */
static void test_speed_dial_math(void)
{
    static const int ladder[] = { -64, -32, -16, -8, -4, -2, -1, 1, 2, 4, 8, 16, 32, 64 };
    for (unsigned i = 0; i < 14; i++) {
        assert(ui_speed_step(ladder[i], 1) == ladder[i < 13 ? i + 1 : 13]);
        assert(ui_speed_step(ladder[i], -1) == ladder[i > 0 ? i - 1 : 0]);
        assert(ladder[i] >= INT8_MIN && ladder[i] <= INT8_MAX);   /* ui_model_t.play_scrub_speed is an int8_t */
    }
    assert(ui_speed_step(1, 1) == 2 && ui_speed_step(1, -1) == -1 && ui_speed_step(-1, 1) == 1);
    assert(ui_speed_step(3, 1) == 4 && ui_speed_step(3, -1) == 2);
    /* 64x is the end both ways, from the ladder and from anywhere beyond it */
    assert(ui_speed_step(32, 1) == 64 && ui_speed_step(64, 1) == 64 && ui_speed_step(64, -1) == 32);
    assert(ui_speed_step(-32, -1) == -64 && ui_speed_step(-64, -1) == -64 && ui_speed_step(-64, 1) == -32);
    assert(ui_speed_step(99, 1) == 64 && ui_speed_step(-99, -1) == -64 && UI_SPEED_MAX == 64);

    uint32_t rem = 0;
    /* 1 ms ticks at 44.1 kHz carry the 0.1-frame remainder exactly, both ways. */
    int64_t pos = 1000;
    for (unsigned i = 0; i < 1000; i++) pos = player_scrub_advance(pos, 10000000u, 8, 44100, 1, &rem);
    assert(pos == 1000 + 8 * 44100 && rem == 0);
    for (unsigned i = 0; i < 1000; i++) pos = player_scrub_advance(pos, 10000000u, -8, 44100, 1, &rem);
    assert(pos == 1000);
    /* Clamp at both ends, from any distance, and stay clamped. */
    rem = 0;
    assert(player_scrub_advance(16000, 32000, 32, 16000, 1000, &rem) == 32000 && rem == 0);
    assert(player_scrub_advance(32000, 32000, 32, 16000, 7, &rem) == 32000);
    assert(player_scrub_advance(16000, 32000, -32, 16000, 1000, &rem) == 0 && rem == 0);
    assert(player_scrub_advance(0, 32000, -8, 16000, 3, &rem) == 0);
    assert(player_scrub_advance(5, 32000, -8, 16000, 0, &rem) == 5);
    /* A one-hour 16 kHz chapter at 32x: 1 s of real time is 32 s of audio; at 64x it is 64 s, both ways. */
    rem = 0;
    assert(player_scrub_advance(0, 3600u * 16000u, 32, 16000, 1000, &rem) == 32 * 16000);
    assert(player_scrub_advance(0, 3600u * 16000u, 64, 16000, 1000, &rem) == 64 * 16000 && rem == 0);
    assert(player_scrub_advance(3600 * 16000, 3600u * 16000u, -64, 16000, 1000, &rem) == (3600 - 64) * 16000);
    /* 64x at 48 kHz over a 120 ms redraw period, and the last step into the end of a 12 h file */
    assert(player_scrub_advance(0, 12u * 3600u * 48000u, 64, 48000, 120, &rem) == 64 * 48 * 120 && rem == 0);
    assert(player_scrub_advance((int64_t)12 * 3600 * 48000 - 5, 12u * 3600u * 48000u, 64, 48000, 1, &rem)
           == (int64_t)12 * 3600 * 48000);
    puts("[OK] speed dial ladder (-64..-1, 1..64, clamped) and silent clock remainder/clamping");
}

/* A jump is UI_JUMP_SEC seconds of frames, clamped to the start and the end of the file. */
static void test_jump_target(void)
{
    const uint32_t r = 16000u, total = 60u * 16000u;
    assert(UI_JUMP_SEC == 10);
    assert(player_jump_target(30u * r, total, r, -1, UI_JUMP_SEC) == 20u * r);
    assert(player_jump_target(30u * r, total, r, 1, UI_JUMP_SEC) == 40u * r);
    assert(player_jump_target(10u * r, total, r, -1, UI_JUMP_SEC) == 0u);            /* exactly to 0:00 */
    assert(player_jump_target(10u * r - 1u, total, r, -1, UI_JUMP_SEC) == 0u);       /* clamped at the start */
    assert(player_jump_target(0u, total, r, -1, UI_JUMP_SEC) == 0u);
    assert(player_jump_target(50u * r - 1u, total, r, 1, UI_JUMP_SEC) == total - 1u);
    assert(player_jump_target(50u * r, total, r, 1, UI_JUMP_SEC) == total);          /* exactly the end */
    assert(player_jump_target(55u * r, total, r, 1, UI_JUMP_SEC) == total);          /* clamped at the end */
    assert(player_jump_target(total, total, r, 1, UI_JUMP_SEC) == total);
    assert(player_jump_target(total, total, r, -1, UI_JUMP_SEC) == 50u * r);         /* back from the End state */
    assert(player_jump_target(total + 99u, total, r, -1, UI_JUMP_SEC) == 50u * r);   /* a position past the end */
    /* a file shorter than one jump, and one near the 32-bit frame limit (24 h at 48 kHz = 4.1e9 frames) */
    assert(player_jump_target(3u * r, 5u * r, r, 1, UI_JUMP_SEC) == 5u * r);
    assert(player_jump_target(3u * r, 5u * r, r, -1, UI_JUMP_SEC) == 0u);
    assert(player_jump_target(4147000000u, 4147200000u, 48000u, 1, UI_JUMP_SEC) == 4147200000u);
    assert(player_jump_target(4147000000u, 4147200000u, 48000u, -1, UI_JUMP_SEC) == 4146520000u);
    puts("[OK] jump target: 10 s back / forward in frames, clamped at 0:00 and at the end of the file");
}

/* Volume: 10 steps on the 32 hardware levels, shown as 0..100 %. */
static void test_volume_grid(void)
{
    static const uint8_t grid[11] = { 0, 3, 6, 9, 12, 16, 19, 22, 25, 28, 31 };
    for (unsigned s = 0; s <= 10; s++) {
        assert(ui_vol_step_level(s) == grid[s]);
        assert(ui_vol_pct(grid[s]) == s * 10u);
        assert(ui_vol_step(grid[s], 1) == grid[s < 10 ? s + 1 : 10]);     /* one press, one step; clamped at 100 % */
        assert(ui_vol_step(grid[s], -1) == grid[s > 0 ? s - 1 : 0]);     /* ... and at 0 % */
    }
    /* Every level (speaker, wired and headset levels all use this): a press moves the volume the way of the
     * key, lands on the grid, and changes the percent shown by exactly one step unless it already shows 0 %
     * or 100 %. From an off-grid level that is the first grid level that way whose percent differs. */
    for (unsigned v = 0; v <= 31; v++) {
        unsigned up = ui_vol_step(v, 1), down = ui_vol_step(v, -1), pct = ui_vol_pct(v);
        assert(up >= v && down <= v && up <= 31u);
        assert(v == 31u ? up == 31u : up > v);
        assert(v == 0u ? down == 0u : down < v);
        assert(ui_vol_pct(up) % 10u == 0u && ui_vol_step_level(ui_vol_pct(up) / 10u) == up);
        assert(ui_vol_step_level(ui_vol_pct(down) / 10u) == down);
        assert(ui_vol_pct(up) == (pct < 100u ? pct + 10u : 100u));          /* the number always moves ... */
        assert(ui_vol_pct(down) == (pct > 0u ? pct - 10u : 0u));            /* ... by one step */
        for (unsigned s = 0; s <= 10; s++) {   /* no grid level that way shows a new percent before it */
            assert(!(grid[s] > v && grid[s] < up && s * 10u != pct));
            assert(!(grid[s] < v && grid[s] > down && s * 10u != pct));
        }
        /* the percent shown for a level is its nearest step */
        unsigned shown = ui_vol_step_level(ui_vol_pct(v) / 10u);
        for (unsigned s = 0; s <= 10; s++) {
            assert(abs((int)shown - (int)v) <= abs((int)grid[s] - (int)v));
        }
    }
    /* the factory default 18 is off the grid: it reads 60 %, VOL+ makes it 22 (70 %), VOL- 16 (50 %); 19, which
     * also reads 60 %, is skipped. 20 (60 %) goes to 22 / 16, 14 (50 %) to 19 / 12, 30 (100 %) stays at 100 % */
    assert(ui_vol_pct(18) == 60u && ui_vol_step(18, 1) == 22u && ui_vol_step(18, -1) == 16u);
    assert(ui_vol_step(20, 1) == 22u && ui_vol_step(20, -1) == 16u);
    assert(ui_vol_step(14, 1) == 19u && ui_vol_step(14, -1) == 12u);
    assert(ui_vol_step(30, 1) == 31u && ui_vol_step(30, -1) == 28u && ui_vol_step(1, -1) == 0u);
    assert(ui_vol_step(21, 1) == 25u);                                     /* a rounding headset's 21 (70 %) */
    assert(ui_vol_step(99, 1) == 31u && ui_vol_step(99, -1) == 28u && ui_vol_pct(99) == 100u);
    /* headset echo of a VOL key: same percent always; the percent next to it only as the first report soon after */
    assert(player_bt_vol_echo(21u, 22u, 0) && player_bt_vol_echo(27u, 28u, 0));
    assert(!player_bt_vol_echo(23u, 25u, 0) && player_bt_vol_echo(23u, 25u, 1));
    assert(!player_bt_vol_echo(16u, 22u, 1) && !player_bt_vol_echo(21u, 0xFFu, 1));
    puts("[OK] volume grid: 0,3,6,9,12,16,19,22,25,28,31 = 0..100 %, every press moves the percent one step, "
         "off-grid levels (18 -> 22 / 16) go to the next percent the way of the key");
}

/* ---- speed dial on a long synthetic file, against an ideal model ---------- */

typedef struct { key_id_t key; unsigned from, to; } press_t;
static const press_t *dial_presses;
static unsigned dial_npress;
static key_id_t dial_script(unsigned ms)
{
    for (unsigned i = 0; i < dial_npress; i++)
        if (ms >= dial_presses[i].from && ms < dial_presses[i].to) return dial_presses[i].key;
    return KEY_NONE;
}

enum { DIAL_RATE = 16000, DIAL_SECS = 120, DIAL_MS = 8000 };
static int64_t model_pos[DIAL_MS];
static int model_speed[DIAL_MS];

/* 1 ms model of the keys: a press is seen 8 ms after it starts (debounce), a release 8 ms after it ends.
 * LEFT/RIGHT pressed in the dial step it at once and every PLAYER_KEY_STEP_MS while held. Pressed at 1x
 * (playing or paused), a release before PLAYER_TRACK_HOLD_MS jumps UI_JUMP_SEC (paused stays paused, past
 * the end is the end); held longer, the key enters the dial and then steps it every PLAYER_KEY_STEP_MS. */
enum { DIAL_PRESSES = 16 };
static void dial_model(unsigned start_s)
{
    int64_t pos = (int64_t)start_s * DIAL_RATE, total = (int64_t)DIAL_SECS * DIAL_RATE;
    int speed = 1, paused = 0, ended = 0;
    uint8_t kind[DIAL_PRESSES] = {0};   /* LEFT/RIGHT: 1 = pressed in the dial, 2 = pressed at 1x */
    assert(dial_npress <= DIAL_PRESSES);
    for (unsigned t = 0; t < DIAL_MS; t++) {
        for (unsigned i = 0; i < dial_npress; i++) {
            const press_t *p = &dial_presses[i];
            unsigned at = p->from + 8, rel = p->to + 8;
            if (ended) continue;
            if (p->key == KEY_ENTER) {
                int fire = t == at || (t > at && t < rel && (t - at) % PLAYER_KEY_STEP_MS == 0);
                if (!fire) continue;
                if (speed != 1) speed = 1, paused = 0;
                else if (t == at) paused ^= 1;
            } else if (p->key == KEY_LEFT || p->key == KEY_RIGHT) {
                int dir = p->key == KEY_RIGHT ? 1 : -1, fire = 0;
                if (t == at) kind[i] = speed != 1 ? 1 : 2;
                if (kind[i] == 1) {
                    fire = t == at || (t > at && t < rel && (t - at) % PLAYER_KEY_STEP_MS == 0);
                } else if (kind[i] == 2) {
                    unsigned hold = at + PLAYER_TRACK_HOLD_MS;
                    fire = t >= hold && t < rel && (t - hold) % PLAYER_KEY_STEP_MS == 0;
                    if (t == rel && rel < hold && speed == 1) {
                        pos += dir * UI_JUMP_SEC * DIAL_RATE;
                        if (pos < 0) pos = 0;
                        if (pos >= total) pos = total, paused = 0, ended = 1;
                    }
                }
                if (fire) {
                    speed = ui_speed_step(speed, dir);
                    paused = 0;
                }
            }
        }
        if (!paused && !ended) {
            pos += speed * (DIAL_RATE / 1000);
            if (pos <= 0 && speed < 0) pos = 0, speed = 1, paused = 1;
            if (pos >= total) pos = total, speed = 1, ended = 1;
        }
        model_pos[t] = pos;
        model_speed[t] = paused ? 0 : speed;
    }
}

static int64_t synth_frame(unsigned i) { return (int64_t)heard_r[i] * 30000 + heard_l[i]; }

/* play_tick_cb probe for the dial: what position memory would see at each tick */
enum { DIAL_TICKS = 1024 };
static const ui_model_t *dial_tick_model;
static unsigned dial_ticks, dial_tick_ms[DIAL_TICKS];
static uint32_t dial_tick_pos[DIAL_TICKS];
static int8_t dial_tick_speed[DIAL_TICKS];
static uint8_t dial_tick_state[DIAL_TICKS];
static void dial_tick(uint32_t now)
{
    if (dial_ticks >= DIAL_TICKS) return;
    dial_tick_ms[dial_ticks] = now;
    dial_tick_pos[dial_ticks] = dial_tick_model->play_pos_ms;
    dial_tick_speed[dial_ticks] = dial_tick_model->play_scrub_speed;
    dial_tick_state[dial_ticks] = dial_tick_model->play_state;
    dial_ticks++;
}

static void test_speed_dial(void)
{
    exfat_vol_t vol = {0};
    synth_frames = DIAL_RATE * DIAL_SECS;
    file_size = 44 + synth_frames * 4;
    assert(!wav_build_header(recording, DIAL_RATE, 2, 16, synth_frames * 4));
    channels = 2;
    time_limit_ms = DIAL_MS;
    /* Hold RIGHT 40..1700 ms: into the dial at 2x (48 + 350 = 398), then 4x (998), 8x (1598). */
    static const press_t fwd8[] = { {KEY_RIGHT, 40, 1700}, {KEY_ENTER, 3400, 3460}, {KEY_BACK, 4000, 4100} };
    static const press_t rev8[] = { {KEY_LEFT, 40, 2300}, {KEY_ENTER, 3900, 3960}, {KEY_BACK, 4500, 4600} };
    static const press_t to_zero[] = { {KEY_LEFT, 40, 3500}, {KEY_BACK, 4500, 4600} }; /* held on past 0:00 */
    static const press_t to_end[] = { {KEY_RIGHT, 40, 3100}, {KEY_BACK, 4500, 4600} };
    /* paused, a hold starts the dial (and playback); in the dial a tap steps: 2x -> tap LEFT 1x */
    static const press_t from_pause[] = { {KEY_ENTER, 100, 160}, {KEY_RIGHT, 400, 800},
                                          {KEY_ENTER, 1700, 1760}, {KEY_BACK, 2300, 2400} };
    static const press_t through_1x[] = { {KEY_RIGHT, 100, 500}, {KEY_LEFT, 1000, 1060}, {KEY_LEFT, 1600, 2000},
                                          {KEY_RIGHT, 2500, 2560}, {KEY_BACK, 3100, 3200} };
    static const press_t down_from_8[] = { {KEY_RIGHT, 40, 1700}, {KEY_LEFT, 2900, 2960},
                                           {KEY_ENTER, 3600, 3660}, {KEY_BACK, 4200, 4300} };
    /* taps at 1x jump 10 s */
    static const press_t jump_back[] = { {KEY_LEFT, 300, 400}, {KEY_BACK, 1500, 1600} };
    static const press_t jump_fwd[] = { {KEY_RIGHT, 300, 400}, {KEY_RIGHT, 700, 760}, {KEY_BACK, 1900, 2000} };
    static const press_t jump_paused[] = { {KEY_ENTER, 100, 160}, {KEY_LEFT, 400, 460}, {KEY_LEFT, 700, 760},
                                           {KEY_RIGHT, 1000, 1060}, {KEY_ENTER, 1400, 1460}, {KEY_BACK, 2000, 2100} };
    /* 2x by a hold, back to 1x by a tap, then the next tap is a jump again */
    static const press_t dial_then_jump[] = { {KEY_RIGHT, 100, 500}, {KEY_LEFT, 1000, 1060}, {KEY_LEFT, 1600, 1660},
                                              {KEY_BACK, 2800, 2900} };
    static const struct { const char *name; const press_t *p; unsigned n, start_s; } cases[] = {
        { "fwd 2-4-8x, OK", fwd8, 3, 60 },
        { "rev -1..-8x, OK", rev8, 3, 60 },
        { "rev to 0:00", to_zero, 2, 10 },
        { "fwd to end", to_end, 2, 100 },
        { "pause, hold RIGHT, OK", from_pause, 4, 60 },
        { "2x, 1x, -1x, 1x", through_1x, 5, 60 },
        { "8x down to 4x", down_from_8, 4, 30 },
        { "tap LEFT: -10 s", jump_back, 2, 60 },
        { "tap RIGHT twice", jump_fwd, 3, 60 },
        { "tap LEFT at 0:05", jump_back, 2, 5 },
        { "tap RIGHT at 1:55", jump_fwd, 3, 115 },
        { "paused: -10 -10 +10", jump_paused, 6, 60 },
        { "2x, tap 1x, tap -10 s", dial_then_jump, 4, 60 },
    };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ui_model_t m = {0};
        m.cfg.spk_vol = 18;
        m.play_file.resume_sec = cases[c].start_s;
        m.play_tick_cb = dial_tick;
        dial_tick_model = &m;
        dial_ticks = 0;
        dial_presses = cases[c].p;
        dial_npress = cases[c].n;
        dial_model(cases[c].start_s);
        reset_run(dial_script);
        track_pcm = 1;
        /* Silent stretch in the model: nothing may be read or written inside it. */
        unsigned s0 = 0, s1 = 0;
        for (unsigned t = 0; t < DIAL_MS; t++) {
            int sp = model_speed[t] < 0 ? -model_speed[t] : model_speed[t];
            if (sp >= UI_SPEED_SILENT && !s0) s0 = t;
            if (s0 && !s1 && sp < UI_SPEED_SILENT) s1 = t;
        }
        if (s0) {
            win_from = s0 + 150;
            win_to = s1 ? s1 - 30 : DIAL_MS;
        }
        unsigned w_from = win_from, w_to = win_to;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        win_from = w_from; win_to = w_to;
        assert(flush_calls <= FLUSH_LOG);

        if (s0) {
            assert(win_writes == 0 && win_reads == 0);
            assert(before_win_l == 0);                    /* last grain faded to zero */
        }
        /* The final run of contiguous frames is 1x playback again; compare where it
         * started with the model at that moment. */
        unsigned last = flush_calls ? flush_calls - 1 : 0;
        unsigned at = heard_n ? final_run(synth_frame) : 0;
        int64_t want = model_pos[heard_t[at]];
        int max_sp = 1;
        for (unsigned t = 0; t < heard_t[at]; t++)
            if (abs(model_speed[t]) > max_sp) max_sp = abs(model_speed[t]);
        int64_t tol = 16 * (450 + 150 * (int64_t)max_sp); /* key latency, render stalls, queue drains */
        int64_t got;
        if (model_pos[DIAL_MS - 1] == 0) {
            want = 0;
            at = flush_at[last];
            assert(heard_n == at && last_play_state == 1 && last_pos_ms == 0);   /* paused at 0:00 */
            unsigned zero_ms = 0;
            while (model_pos[zero_ms]) zero_ms++;
            assert(flush_ms[last] < zero_ms + 300);   /* hold repeats past 0:00 do nothing */
            got = 0;
        } else if (model_pos[DIAL_MS - 1] == (int64_t)synth_frames) {
            want = synth_frames;
            at = flush_at[last];
            assert(heard_n == at && last_play_state == 2 && m.play_file.resume_sec == 0);  /* normal EOF */
            got = want;
        } else {
            assert(heard_n > at + 1000);
            got = synth_frame(at);
        }
        printf("    %-18s from %3us: 1x again at %8.3fs (model %8.3fs), top %dx\n", cases[c].name,
               cases[c].start_s, got / (double)DIAL_RATE, want / (double)DIAL_RATE, max_scrub_speed);
        assert(got >= want - tol && got <= want + tol);
        /* Whenever the dial reads 1x (also while grains hand back over to 1x),
         * the position the tick callback sees (and position memory would store)
         * is the frame being heard at that moment. */
        unsigned checked = 0;
        for (unsigned k = 0; k < dial_ticks; k++) {
            if (dial_tick_speed[k] != 0 || dial_tick_state[k] != 0) continue;
            unsigned i = 0;
            while (i + 1 < heard_n && heard_t[i + 1] <= dial_tick_ms[k]) i++;
            if (!heard_n || (unsigned)heard_t[i] + 2u < dial_tick_ms[k]) continue;   /* nothing audible right then */
            /* the instant of a jump: the last frame heard is the old place, the readout already the new one */
            if (i + 1 < heard_n && synth_frame(i + 1) != synth_frame(i) + 1) continue;
            int64_t live = synth_frame(i), shown = (int64_t)dial_tick_pos[k] * 16;
            assert(shown >= live - 16 * 60 && shown <= live + 16 * 60);
            checked++;
        }
        if (model_pos[DIAL_MS - 1] != 0 && model_pos[DIAL_MS - 1] != (int64_t)synth_frames)
            assert(checked >= 3);   /* cases that end back at 1x, playing */
    }
    synth_frames = 0;
    time_limit_ms = 6000;
    win_from = win_to = 0;
    puts("[OK] speed dial and jumps against the model: hold enters the dial, silent >= 8x (no SD reads or DAC "
         "writes, faded last grain), OK/step back to 1x at the heard frame, pause -> hold RIGHT, reverse to 0:00 "
         "pauses, forward to the end ends, taps jump 10 s (clamped, paused stays paused)");
}

/* 200 Hz triangle (slope 400 per sample) through every kind of transition:
 * 1x -> 2x (hold) -> 4x -> 8x (silent) -> 4x -> OK -> -1x (hold) -> 1x -> 2x (hold) -> OK. No heard
 * sample may jump far beyond the signal's own slope. */
static void test_dial_clicks(void)
{
    static const press_t script[] = {
        {KEY_RIGHT, 300, 700}, {KEY_RIGHT, 1200, 1260}, {KEY_RIGHT, 1800, 1860}, {KEY_LEFT, 2800, 2860},
        {KEY_ENTER, 3300, 3360}, {KEY_LEFT, 3900, 4300}, {KEY_RIGHT, 4800, 4860}, {KEY_RIGHT, 5400, 5800},
        {KEY_ENTER, 6300, 6360}, {KEY_BACK, 7000, 7100},
    };
    exfat_vol_t vol = {0};
    synth_frames = 16000 * 120;
    synth_tri = 1;
    file_size = 44 + synth_frames * 4;
    assert(!wav_build_header(recording, 16000, 2, 16, synth_frames * 4));
    channels = 2;
    time_limit_ms = 8000;
    ui_model_t m = {0};
    m.cfg.spk_vol = 18;
    m.play_file.resume_sec = 60;
    dial_presses = script;
    dial_npress = sizeof(script) / sizeof(script[0]);
    reset_run(dial_script);
    track_pcm = 1;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(flush_calls == 0 && max_scrub_speed == 8);
    int worst = 0;
    unsigned worst_at = 0;
    for (unsigned i = 1; i < heard_n; i++) {
        int d = abs(heard_l[i] - heard_l[i - 1]);
        if (d > worst) worst = d, worst_at = i;
        d = abs(heard_r[i] - heard_r[i - 1]);
        if (d > worst) worst = d, worst_at = i;
    }
    printf("    largest step %d (signal slope 400) at %u ms over %u heard frames\n", worst,
           (unsigned)heard_t[worst_at], heard_n);
    assert(worst <= 1600);
    synth_frames = 0;
    synth_tri = 0;
    time_limit_ms = 6000;
    puts("[OK] speed dial transitions are click-free (no flushes, crossfades and fades only)");
}

/* The dial's end of file is the normal one: with .autoplay a fast-forward into
 * the end continues with the next track; without it the player stays on End
 * even while RIGHT is still held. */
static void test_dial_autoplay(void)
{
    static const press_t hold_to_end[] = { {KEY_RIGHT, 40, 3500}, {KEY_BACK, 4500, 4600} };
    exfat_vol_t vol = {0};
    synth_frames = 16000 * 120;
    file_size = 44 + synth_frames * 4;
    assert(!wav_build_header(recording, 16000, 2, 16, synth_frames * 4));
    channels = 2;
    time_limit_ms = 8000;
    for (int autoplay = 1; autoplay >= 0; autoplay--) {
        ui_model_t m = {0};
        m.cfg.spk_vol = 18;
        m.play_file.resume_sec = 100;
        m.play_has_next = 1;
        m.play_autoplay = (uint8_t)autoplay;
        dial_presses = hold_to_end;
        dial_npress = 2;
        reset_run(dial_script);
        int rc = openfw_play_file_ui(&vol, "/record", "test.wav", &m);
        if (autoplay) {
            assert(rc == PLAYER_RC_AUTO_NEXT && now_ms < 3500 && m.play_file.resume_sec == 0);
        } else {
            assert(rc == 0 && last_play_state == 2 && now_ms >= 4500);   /* End screen, no file change */
        }
    }
    synth_frames = 0;
    time_limit_ms = 6000;
    puts("[OK] speed dial into the end: .autoplay continues with the next track, otherwise End (held RIGHT never changes file)");
}

static void put_le16_t(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

/* A 37-sample period doesn't divide the grain length. Check the frequency
 * actually heard between the two DMA flushes, including the splice regions. */
static void test_scrub_pitch(void)
{
    exfat_vol_t vol = {0};
    enum { PITCH_FRAMES = 32000 };        /* 2 s of mono: room for 2x after the 350 ms hold */
    channels = 1;
    file_size = 44 + PITCH_FRAMES * 2;
    assert(file_size <= sizeof(recording));
    assert(!wav_build_header(recording, 16000, 1, 16, PITCH_FRAMES * 2));
    for (unsigned i = 0; i < PITCH_FRAMES; i++) {
        int phase = (int)(i % 37);
        int16_t v = (int16_t)(phase < 19 ? phase * 1000 - 9000 : (37 - phase) * 1000 - 9000);
        put_le16_t(recording + 44 + 2*i, (uint16_t)v);
    }
    for (int dir = -1; dir <= 1; dir += 2) {
        ui_model_t m = {0};
        m.cfg.spk_vol = 18;
        scrub_key = dir > 0 ? KEY_RIGHT : KEY_LEFT;
        scrub_tap_at = dir > 0 ? PLAYER_TRACK_HOLD_MS + 10 : 500;
        reset_run(hold_then_ok);
        track_pcm = 1;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        /* Dial audio only: after the queued 1x audio, before OK's queued grains end. */
        unsigned from = 0, to;
        while (from < heard_n && heard_t[from] < scrub_tap_at + 300) from++;
        to = from;
        while (to < heard_n && heard_t[to] < scrub_tap_at + 480) to++;
        assert(to > from + 1000);
        unsigned crossings = 0, span = to - from;
        for (unsigned i = from + 1; i < to; i++)
            if (heard_l[i-1] <= 0 && heard_l[i] > 0) crossings++;
        assert(crossings * 37 + 38 >= span && crossings * 37 <= span + 38);
        printf("[OK] %s scrub: %u Hz (input 432 Hz)\n", dir > 0 ? "Forward" : "Reverse",
               (crossings * 16000u + span / 2u) / span);
    }
}

static void put_le32_t(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void test_pause_zero_loss_and_ima2048(void)
{
    static ui_model_t m;
    exfat_vol_t vol = {0};

    /* 1. Pause/Resume zero-sample-loss on 16-bit stereo PCM (already in recording[]) */
    channels = 2;
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    reset_run(pause_resume_then_finish);
    track_pcm = 1;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(ended == 1);
    assert(flush_calls >= 1u);
    assert(heard_n == FRAMES);
    for (unsigned i = 0; i < FRAMES; i++) {
        assert(heard_l[i] == sample(i, 0));
    }

    /* 2. Seek flushes DAC queue immediately */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    reset_run(hold_right_then_back);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(flush_calls >= 1u);

    /* 3. IMA-ADPCM block_align=2048 (both mono 4089 spb & stereo 2041 spb) decodes cleanly */
    for (unsigned ch = 1; ch <= 2; ch++) {
        uint16_t ba  = 2048u;
        uint16_t spb = (ch == 1u) ? 4089u : 2041u;
        uint32_t nblk = 10u;
        uint32_t data_bytes = nblk * ba;
        memset(recording, 0, 60u + data_bytes);
        memcpy(&recording[0], "RIFF", 4u);
        put_le32_t(&recording[4], 52u + data_bytes);
        memcpy(&recording[8], "WAVEfmt ", 8u);
        put_le32_t(&recording[16], 20u);
        put_le16_t(&recording[20], WAV_FMT_IMA_ADPCM);
        put_le16_t(&recording[22], (uint16_t)ch);
        put_le32_t(&recording[24], 16000u);
        put_le32_t(&recording[28], 16000u * ba / spb);
        put_le16_t(&recording[32], ba);
        put_le16_t(&recording[34], 4u);
        put_le16_t(&recording[36], 2u);
        put_le16_t(&recording[38], spb);
        memcpy(&recording[40], "fact", 4u);
        put_le32_t(&recording[44], 4u);
        put_le32_t(&recording[48], nblk * spb);
        memcpy(&recording[52], "data", 4u);
        put_le32_t(&recording[56], data_bytes);
        for (uint32_t b = 0u; b < nblk; b++) {
            uint8_t *blk = &recording[60u + b * ba];
            put_le16_t(&blk[0], (uint16_t)1200);
            blk[2] = 10u;
            if (ch == 2u) {
                put_le16_t(&blk[4], (uint16_t)-1200);
                blk[6] = 10u;
            }
        }
        file_size = 60u + data_bytes;
        channels  = ch;
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 18;
        reset_run(pause_resume_then_finish);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(ended == 1);
        assert(consumed == nblk * spb);

        /* One second lands inside a block in both formats. */
        m.play_file.resume_sec = 1u;
        reset_run(pause_resume_then_finish);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(ended && consumed == nblk * spb - 16000u);
    }

    /* 4. Unaligned IMA-ADPCM (data_offset=60, block_align=256, spb=505, multi-read) keeps every read 512B aligned */
    {
        uint16_t ba  = 256u;
        uint16_t spb = 505u;
        uint32_t nblk = 20u; /* 5120 bytes -> 3 aligned multi-sector chunks of 2048/2048/1024 */
        uint32_t data_bytes = nblk * ba;
        memset(recording, 0, 60u + data_bytes);
        memcpy(&recording[0], "RIFF", 4u);
        put_le32_t(&recording[4], 52u + data_bytes);
        memcpy(&recording[8], "WAVEfmt ", 8u);
        put_le32_t(&recording[16], 20u);
        put_le16_t(&recording[20], WAV_FMT_IMA_ADPCM);
        put_le16_t(&recording[22], 1u);
        put_le32_t(&recording[24], 16000u);
        put_le32_t(&recording[28], 16000u * ba / spb);
        put_le16_t(&recording[32], ba);
        put_le16_t(&recording[34], 4u);
        put_le16_t(&recording[36], 2u);
        put_le16_t(&recording[38], spb);
        memcpy(&recording[40], "fact", 4u);
        put_le32_t(&recording[44], 4u);
        put_le32_t(&recording[48], nblk * spb);
        memcpy(&recording[52], "data", 4u);
        put_le32_t(&recording[56], data_bytes);
        file_size = 60u + data_bytes;
        channels  = 1u;
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 18;
        reset_run(pause_resume_then_finish);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(ended == 1 && consumed == nblk * spb);
        assert(unaligned_reads_after_first == 0u);
    }

    /* 5. WAV header with 1024-byte JUNK chunk before data (>512 B) parses & plays */
    uint32_t junk_len = 1024u;
    uint32_t pcm_frames = 2048u;
    uint32_t pcm_bytes = pcm_frames * 2u;
    memset(recording, 0, 44u + 8u + junk_len + pcm_bytes);
    memcpy(&recording[0], "RIFF", 4u);
    put_le32_t(&recording[4], 36u + 8u + junk_len + pcm_bytes);
    memcpy(&recording[8], "WAVEfmt ", 8u);
    put_le32_t(&recording[16], 16u);
    put_le16_t(&recording[20], WAV_FMT_PCM);
    put_le16_t(&recording[22], 1u);
    put_le32_t(&recording[24], 16000u);
    put_le32_t(&recording[28], 32000u);
    put_le16_t(&recording[32], 2u);
    put_le16_t(&recording[34], 16u);
    memcpy(&recording[36], "JUNK", 4u);
    put_le32_t(&recording[40], junk_len);
    uint32_t data_hdr = 44u + junk_len;
    memcpy(&recording[data_hdr], "data", 4u);
    put_le32_t(&recording[data_hdr + 4u], pcm_bytes);
    file_size = data_hdr + 8u + pcm_bytes;
    channels  = 1u;
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    reset_run(pause_resume_then_finish);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(ended == 1 && consumed == pcm_frames);

    puts("[OK] player pause/resume 0-loss, seek flush, IMA-ADPCM block_align=2048 (1ch/2ch), >512B JUNK header");
}

static void test_scripted_keys(void)
{
    static ui_model_t m;
    exfat_vol_t vol = {0};
    channels = 2; /* the main() loop leaves the stereo fixture in place */

    /* "Track" mode: one short RIGHT tap (<350ms) with a next file returns 1 on release */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.cfg.skip_mode = UI_SKIP_TRACK;
    m.play_has_next = 1;
    reset_run(tap_right);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 1);
    assert(now_ms < 500);

    /* "Jump" mode: a held RIGHT enters the dial instead and never changes file, even held on past the end */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.play_has_next = 1;
    reset_run(hold_right_then_back);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(now_ms >= 2000 && max_scrub_speed >= 2);

    /* "Jump" mode: the tap that changes file in "Track" mode jumps 10 s: past the end of this 1 s file, so
     * it lands on End and stays on this file */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.play_has_next = 1;
    reset_run(tap_right_then_back);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(now_ms >= 2000 && max_scrub_speed == 0 && last_play_state == 2u && m.play_file.resume_sec == 0u);

    /* "Track" mode: LEFT on the first file: toast, stay, then BACK leaves */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.cfg.skip_mode = UI_SKIP_TRACK;
    reset_run(tap_left_then_back);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(now_ms >= 2000);
    assert(strcmp(m.toast_msg, "Start of list") == 0 || m.toast_msg[0] == '\0');

    /* Hold VOL+ for 1 s: 18 (off the grid) -> 19, 22, 25, 28, 31 and it stays at 31 (100 %) */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    reset_run(hold_vol_up);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.cfg.spk_vol == 31 && last_vol_level == 31);
    assert(vol_calls >= 5 && vol_calls <= 8);

    /* Brief 20 ms VOL+ tap during a 45 ms render stall, then brief 20 ms BACK tap */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    reset_run(brief_tap_during_render);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.cfg.spk_vol == 22 && vol_calls == 1);
    assert(now_ms < 400);

    /* The same volume tap now lands entirely inside file lookup. */
    reset_run(brief_tap_during_render);
    m.cfg.spk_vol = 18;
    lookup_delay = 60;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.cfg.spk_vol == 22 && vol_calls == 1);
    lookup_delay = 0;

    /* A lost release must stop repeats, and a held Back must return promptly. */
    reset_run(lost_release_then_back);
    drop_volume_release = 1;
    m.cfg.spk_vol = 18;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.cfg.spk_vol == 22 && vol_calls == 1);
    assert(now_ms < 1200);
    drop_volume_release = 0;

    /* While the power-off hold screen is up, all buttons (and keys held across its end) are no-ops. */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.play_has_next = 1;
    reset_run(keys_while_screen_off);
    screen_awake_script = screen_off_mid_playback;
    power_hold_shown = 1;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.cfg.spk_vol == 18 && vol_calls == 0);
    assert(flush_calls == 0);
    assert(now_ms >= 1900);
    power_hold_shown = 0;

    /* Pocket lock, display off: LEFT, RIGHT and BACK (and a key held across the wake) are no-ops. */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.play_has_next = 1;
    reset_run(locked_keys_while_screen_off);
    screen_awake_script = screen_off_mid_playback;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.cfg.spk_vol == 18 && vol_calls == 0);
    assert(flush_calls == 0 && max_scrub_speed == 0);
    assert(now_ms >= 1900);                 /* the BACK at 1100 ms did not leave the player */
    assert(m.play_state == 2u);             /* the 1 s file played to its end: never paused, never on the dial */

    /* Pocket lock, display off: VOL+/- change the volume and OK pauses, without waking the display. */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.play_has_next = 1;
    reset_run(live_keys_while_screen_off);
    screen_awake_script = screen_off_mid_playback;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.cfg.spk_vol == 22 && vol_calls == 3);          /* 18 (60 %) -> 22 (70 %) -> 25 (80 %) -> 22 (70 %) */
    assert(m.play_state == 1u);                             /* paused by OK at 800 ms, still paused at BACK */
    assert(now_ms >= 1900);

    /* A long OK with the display off pauses like a short one. */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 18;
    m.play_has_next = 1;
    reset_run(long_ok_while_screen_off);
    screen_awake_script = screen_off_mid_playback;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(m.play_state == 1u && vol_calls == 0);
    screen_awake_script = NULL;

    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] player loop: Track RIGHT -> next file at once, Track LEFT at start -> stays, Jump RIGHT (tap or hold) never changes file, hold VOL+ steps the 10 % grid, brief 20ms tap in render stall, pocket lock");
}

/* ---- per-folder .autoplay ------------------------------------------------- */

static key_id_t back_after_end(unsigned ms)
{
    if (ended) {
        if (ended_at_ms == 0u) ended_at_ms = ms;
        return (ms < ended_at_ms + 40u) ? KEY_BACK : KEY_NONE;
    }
    return KEY_NONE;
}

static void test_autoplay(void)
{
    /* Marker detection: one lookup of <dir>/.autoplay (exFAT matches it
     * case-insensitively, so .AUTOPLAY counts too); a folder named .autoplay does not */
    exfat_vol_t vol = {0};
    marker_path = "/audiobooks/Jekyll_Hyde/.AUTOPLAY";
    assert(player_dir_has_autoplay(&vol, "/audiobooks/Jekyll_Hyde") == 1);
    assert(strcmp(last_lookup, "/audiobooks/Jekyll_Hyde/.autoplay") == 0);
    assert(player_dir_has_autoplay(&vol, "/audiobooks/jekyll_hyde/") == 1);
    assert(player_dir_has_autoplay(&vol, "/audiobooks/Other") == 0);
    marker_is_dir = 1;
    assert(player_dir_has_autoplay(&vol, "/audiobooks/Jekyll_Hyde") == 0);
    marker_is_dir = 0;
    assert(player_dir_has_autoplay(&vol, "") == 0);
    assert(player_dir_has_autoplay(NULL, "/audiobooks/Jekyll_Hyde") == 0);
    marker_path = "/.autoplay";
    assert(player_dir_has_autoplay(&vol, "/") == 1);
    marker_path = NULL;

    /* Next-track selection in Files-list order: skips folder rows, never
     * leaves the folder, stops (-1) after the last track. */
    enum { N = 7, CAP = 48 };
    static ui_file_entry_t files[N];
    static char dirs[N][CAP];
    static const struct { const char *dir; const char *name; uint8_t is_dir; } rows[N] = {
        { "/audiobooks/JH/Extras", "Extras",          1 },
        { "/audiobooks/JH",        "JH_01a_Cap1.wav", 0 },
        { "/audiobooks/JH",        "JH_01b_Cap1.wav", 0 },
        { "/audiobooks/JH/Sub",    "Sub",             1 },
        { "/audiobooks/jh",        "JH_02a_Cap2.wav", 0 },
        { "/record",               "REC_0001.wav",    0 },
        { "/record",               "REC_0002.wav",    0 },
    };
    for (int i = 0; i < N; i++) {
        memset(&files[i], 0, sizeof(files[i]));
        snprintf(files[i].filename, sizeof(files[i].filename), "%s", rows[i].name);
        files[i].is_dir = rows[i].is_dir;
        snprintf(dirs[i], CAP, "%s", rows[i].dir);
    }
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, N, 1) == 2);
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, N, 2) == 4); /* skips folder row */
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, N, 4) == -1); /* next is /record */
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, N, 5) == 6);
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, N, 6) == -1); /* last: no wrap */
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, N, -1) == -1);
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, N, N) == -1);
    assert(player_autoplay_next_index(files, &dirs[0][0], CAP, 3, 2) == -1); /* end of list */

    /* Playback: natural end of track with autoplay returns PLAYER_RC_AUTO_NEXT
     * once the DAC queue has fully drained, with the resume point cleared. */
    static ui_model_t m;
    channels = 2; /* rebuild the plain 16 kHz stereo PCM fixture */
    {
        uint32_t bytes = FRAMES * channels * 2;
        file_size = 44 + bytes;
        assert(!wav_build_header(recording, 16000, channels, 16, bytes));
        for (unsigned i = 0; i < FRAMES; i++) {
            for (unsigned ch = 0; ch < channels; ch++) {
                uint16_t sv = (uint16_t)sample(i, ch);
                unsigned off = 44 + (i * channels + ch) * 2;
                recording[off] = (uint8_t)sv;
                recording[off + 1] = (uint8_t)(sv >> 8);
            }
        }
    }
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol      = 18;
    m.play_has_next    = 1;
    m.play_autoplay    = 1;
    reset_run(back_after_end);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == PLAYER_RC_AUTO_NEXT);
    assert(consumed == FRAMES && count == 0);
    assert(m.play_file.resume_sec == 0u);
    assert(ended == 0); /* never sat on the End screen */

    /* An SD error during playback must preserve the audible position. */
    synth_frames = 60u * 16000u;
    file_size = 44u + synth_frames * 4u;
    assert(!wav_build_header(recording, 16000, 2, 16, file_size - 44u));
    reset_run(NULL);
    m.play_file.resume_sec = 10u;
    fail_read_after_frames = 17000u;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(!ended && consumed >= fail_read_after_frames);
    assert(m.play_file.resume_sec == 10u + consumed / 16000u);
    fail_read_after_frames = 0;
    synth_frames = 0;
    file_size = 44u + FRAMES * 4u;
    assert(!wav_build_header(recording, 16000, 2, 16, file_size - 44u));

    /* Autoplay folder but last track: stops at the end as before. The tick
     * callback (position memory) sees the live position and the End state. */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol      = 18;
    m.play_has_next    = 0;
    m.play_autoplay    = 1;
    m.play_tick_cb     = count_tick;
    tick_calls = tick_max_pos = tick_saw_end = 0;
    g_tick_model = &m;
    reset_run(back_after_end);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(ended == 1 && consumed == FRAMES);
    assert(tick_calls > 0 && tick_saw_end && tick_max_pos == FRAMES / 16000);

    /* No marker: a next file exists but the player waits on the End screen */
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol      = 18;
    m.play_has_next    = 1;
    m.play_autoplay    = 0;
    reset_run(back_after_end);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
    assert(ended == 1 && consumed == FRAMES);

    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] .autoplay: marker lookup (case-insensitive, file only), same-folder next-track order, EOF auto-advance only with marker and next track");
}

static uint8_t m4_saw_hide1_playing;
static uint8_t m4_saw_hide0_after_toggle;
static uint8_t m4_saw_paused_after_tap;
static const ui_model_t *m4_obs_model;

static void m4_cwx_tick_cb(uint32_t ms)
{
    if (!m4_obs_model) return;
    if (ms >= 850u && ms < 1100u && m4_obs_model->player_hide_cwx == 1u && m4_obs_model->play_state == 0u) {
        m4_saw_hide1_playing = 1u;
    }
    if (ms >= 1950u && ms < 2200u && m4_obs_model->player_hide_cwx == 0u && m4_obs_model->play_state == 0u) {
        m4_saw_hide0_after_toggle = 1u;
    }
    if (ms >= 2600u && m4_obs_model->play_state == 1u) {
        m4_saw_paused_after_tap = 1u;
    }
}

static void test_m4_player_loop_behaviors(void)
{
    exfat_vol_t vol = {0};
    synth_frames = 16000u * 30u;
    file_size = 44u + synth_frames * 4u;
    assert(!wav_build_header(recording, 16000u, 2u, 16u, synth_frames * 4u));
    channels = 2u;
    time_limit_ms = 8000u;

    /* 1. Track mode and Music with the default jump setting: short tap (<350 ms) RIGHT -> returns 1; short tap LEFT at <3 s -> returns -1 */
    for (int music = 0; music <= 1; ++music) {
        const char *dir = music ? "/music" : "/record";
        test_wav_path = music ? "/music/test.wav" : NULL;
        static const press_t p_next[] = { { KEY_RIGHT, 100u, 200u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_lib = music ? OPENFW_LIB_MUSIC : OPENFW_LIB_FILES;
        m.player_track_first = !music;
        m.play_has_next = 1u;
        dial_presses = p_next;
        dial_npress = 1u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, dir, "test.wav", &m) == 1);
        assert(now_ms >= 200u && now_ms < 450u);

        static const press_t p_prev[] = { { KEY_LEFT, 100u, 200u } };
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 18u;
        m.play_lib = music ? OPENFW_LIB_MUSIC : OPENFW_LIB_FILES;
        m.player_track_first = !music;
        m.play_has_prev = 1u;
        m.play_file.resume_sec = 1u;
        dial_presses = p_prev;
        dial_npress = 1u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, dir, "test.wav", &m) == -1);
        test_wav_path = NULL;
    }

    /* 2. track_first == 1: short tap LEFT at >= 3 s restarts at 0:00 (even with play_has_prev == 0!) */
    for (int has_prev = 0; has_prev <= 1; has_prev++) {
        static const press_t p_restart[] = { { KEY_LEFT, 100u, 200u }, { KEY_BACK, 500u, 600u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_has_prev = (uint8_t)has_prev;
        m.play_file.resume_sec = 8u;
        dial_presses = p_restart;
        dial_npress = 2u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(last_pos_ms < 2000u);
        assert(m.toast_msg[0] == '\0');
    }

    /* 3. track_first == 1: hold RIGHT >= 350 ms enters speed dial, release snaps back to 1x WITHOUT skipping */
    {
        static const press_t p_hold_scrub[] = { { KEY_RIGHT, 100u, 1100u }, { KEY_BACK, 1700u, 1800u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_has_next = 1u;
        dial_presses = p_hold_scrub;
        dial_npress = 2u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(max_scrub_speed >= 2);
        assert(last_scrub_speed == 0);
        assert(now_ms >= 1700u);
    }

    /* 4. Hold OK (500 ms) toggles player_hide_cwx without pausing when .cwx is present; <500 ms pauses */
    {
        uint8_t cwx_buf[256];
        memset(cwx_buf, 0, sizeof(cwx_buf));
        uint32_t spk_off   = CWX_HEADER_SIZE;
        uint32_t seek_off  = spk_off + CWX_SPEAKER_SIZE;
        uint32_t words_off = seek_off + CWX_SEEK_SIZE;
        uint32_t wp        = words_off;

        /* Word 0 */
        put_le32_t(&cwx_buf[wp + 0u], 100u);
        put_le32_t(&cwx_buf[wp + 4u], 400u);
        cwx_buf[wp + 8u]  = 0u;
        cwx_buf[wp + 9u]  = CWX_FLAG_TURN_START;
        cwx_buf[wp + 10u] = 5u;
        memcpy(&cwx_buf[wp + 11u], "Hello", 5u);
        wp += 16u;

        memcpy(&cwx_buf[0], "CWX1", 4u);
        put_le16_t(&cwx_buf[4], 1u);
        put_le16_t(&cwx_buf[6], 1u);
        put_le32_t(&cwx_buf[8], 30000u);
        put_le32_t(&cwx_buf[12], 1u);
        put_le32_t(&cwx_buf[16], spk_off);
        put_le32_t(&cwx_buf[20], seek_off);
        put_le32_t(&cwx_buf[24], 1u);
        put_le32_t(&cwx_buf[28], words_off);
        memcpy(&cwx_buf[32], "CWX Test", 8u);
        put_le16_t(&cwx_buf[spk_off + 0u], 0x07FFu);
        memcpy(&cwx_buf[spk_off + 4u], "A", 1u);
        put_le32_t(&cwx_buf[seek_off + 0u], 0u);
        put_le32_t(&cwx_buf[seek_off + 4u], 0u);

        test_cwx_data = cwx_buf;
        test_cwx_size = wp;

        static const press_t p_cwx[] = {
            { KEY_ENTER, 100u, 750u },   /* hold >= 500 ms -> hide_cwx = 1, still playing */
            { KEY_ENTER, 1200u, 1850u }, /* hold >= 500 ms -> hide_cwx = 0, still playing */
            { KEY_ENTER, 2300u, 2450u }, /* tap < 500 ms  -> pause (play_state == 1) */
            { KEY_BACK,  2800u, 2900u },
        };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_tick_cb = m4_cwx_tick_cb;
        m4_obs_model = &m;
        m4_saw_hide1_playing = m4_saw_hide0_after_toggle = m4_saw_paused_after_tap = 0u;
        dial_presses = p_cwx;
        dial_npress = 4u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(m.play_has_transcript == 1);
        assert(m4_saw_hide1_playing == 1u);
        assert(m4_saw_hide0_after_toggle == 1u);
        assert(m4_saw_paused_after_tap == 1u);
        assert(last_play_state == 1u);
        assert(m.player_hide_cwx == 0u);

        /* Play the same CWX with a prepared row, then corrupt its final run.
         * The fallback must reinitialize the overlaid pager and retain "Hello". */
        uint8_t *tail = cwx_buf + wp;
        tail[1] = tail[2] = 1;
        put_le32_t(tail + 4, 100);
        put_le32_t(tail + 8, 400);
        tail[12] = 90;
        tail[13] = 149;
        tail[15] = 0xA5;
        memset(tail + 16, 255, 4);
        put_le32_t(tail + 21, 100);
        memcpy(tail + 29, "CWR1", 4);
        put_le32_t(tail + 33, wp);
        put_le32_t(tail + 37, 1);
        put_le32_t(tail + 41, 1);
        test_cwx_size = wp + 45;
        for (int bad = 0; bad < 2; bad++) {
            tail[20] = 214 + bad;
            static const press_t stop[] = { { KEY_BACK, 1200u, 1300u } };
            m = (ui_model_t){0};
            m.cfg.spk_vol = 18u;
            dial_presses = stop;
            dial_npress = 1;
            reset_run(dial_script);
            assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
            assert(m.tr_active_slot == 1);
            if (bad) {
                assert(!m.tr_page && !strcmp(m.tr_lines[1].text, "Hello"));
            } else {
                assert(m.tr_page == CWR_PLAYER + 1 && m.tr_lines[1].geometry.spans[0][0] == 90);
                assert(cwr_page(CWR_PLAYER)[0] == 0xA5);
            }
        }

        test_cwx_data = NULL;
        test_cwx_size = 0u;
        m4_obs_model = NULL;
    }

    /* 5. Without .cwx: OK pauses immediately on press, player_hide_cwx stays 0 */
    {
        static const press_t p_nocwx[] = { { KEY_ENTER, 100u, 750u }, { KEY_BACK, 1000u, 1100u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        dial_presses = p_nocwx;
        dial_npress = 2u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(m.play_has_transcript == 0);
        assert(m.player_hide_cwx == 0u);
        assert(last_play_state == 1u);
    }

    /* 6. Short .cwx (2000 ms) with longer .wav (30 s): WAV duration and position are NOT clamped to .cwx */
    {
        uint8_t cwx_buf[256];
        memset(cwx_buf, 0, sizeof(cwx_buf));
        uint32_t spk_off   = CWX_HEADER_SIZE;
        uint32_t seek_off  = spk_off + CWX_SPEAKER_SIZE;
        uint32_t words_off = seek_off + CWX_SEEK_SIZE;
        uint32_t wp        = words_off;
        put_le32_t(&cwx_buf[wp + 0u], 100u);
        put_le32_t(&cwx_buf[wp + 4u], 1800u);
        cwx_buf[wp + 8u]  = 0u;
        cwx_buf[wp + 9u]  = CWX_FLAG_TURN_START;
        cwx_buf[wp + 10u] = 5u;
        memcpy(&cwx_buf[wp + 11u], "Short", 5u);
        wp += 16u;

        memcpy(&cwx_buf[0], "CWX1", 4u);
        put_le16_t(&cwx_buf[4], 1u);
        put_le16_t(&cwx_buf[6], 1u);
        put_le32_t(&cwx_buf[8], 2000u); /* short .cwx duration: 2 s vs 30 s WAV */
        put_le32_t(&cwx_buf[12], 1u);
        put_le32_t(&cwx_buf[16], spk_off);
        put_le32_t(&cwx_buf[20], seek_off);
        put_le32_t(&cwx_buf[24], 1u);
        put_le32_t(&cwx_buf[28], words_off);
        memcpy(&cwx_buf[32], "Short CWX", 9u);
        put_le16_t(&cwx_buf[spk_off + 0u], 0x07FFu);
        memcpy(&cwx_buf[spk_off + 4u], "A", 1u);
        put_le32_t(&cwx_buf[seek_off + 0u], 0u);
        put_le32_t(&cwx_buf[seek_off + 4u], 0u);

        test_cwx_data = cwx_buf;
        test_cwx_size = wp;

        for (int hide = 0; hide <= 1; hide++) {
            static const press_t p_short[] = { { KEY_BACK, 1500u, 1600u } };
            ui_model_t m = {0};
            m.cfg.spk_vol = 18u;
            m.play_file.resume_sec = 5u;
            m.player_hide_cwx = (uint8_t)hide;
            dial_presses = p_short;
            dial_npress = 1u;
            reset_run(dial_script);
            assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
            assert(m.play_has_transcript == 1);
            assert(m.play_dur_ms == 30000u);
            assert(m.play_pos_ms >= 6000u);
            assert(m.play_pos_sec >= 6u);
            assert(m.play_file.resume_sec >= 6u);
        }

        test_cwx_data = NULL;
        test_cwx_size = 0u;
    }

    synth_frames = 0u;
    time_limit_ms = 6000u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] M4 playback loop: track_first tap/hold/snap, >=3s PREV restart, Hold OK .cwx toggle without pause");
}

static void test_m4_long_path_playback(void)
{
    exfat_vol_t vol = {0};
    synth_frames = 16000u * 10u;
    file_size = 44u + synth_frames * 4u;
    assert(!wav_build_header(recording, 16000u, 2u, 16u, synth_frames * 4u));
    channels = 2u;
    time_limit_ms = 6000u;

    uint8_t cwx_buf[256];
    memset(cwx_buf, 0, sizeof(cwx_buf));
    uint32_t spk_off   = CWX_HEADER_SIZE;
    uint32_t seek_off  = spk_off + CWX_SPEAKER_SIZE;
    uint32_t words_off = seek_off + CWX_SEEK_SIZE;
    uint32_t wp        = words_off;
    put_le32_t(&cwx_buf[wp + 0u], 100u);
    put_le32_t(&cwx_buf[wp + 4u], 400u);
    cwx_buf[wp + 8u]  = 0u;
    cwx_buf[wp + 9u]  = CWX_FLAG_TURN_START;
    cwx_buf[wp + 10u] = 7u;
    memcpy(&cwx_buf[wp + 11u], "Chapter", 7u);
    wp += 18u;
    memcpy(&cwx_buf[0], "CWX1", 4u);
    put_le16_t(&cwx_buf[4], 1u);
    put_le16_t(&cwx_buf[6], 1u);
    put_le32_t(&cwx_buf[8], 10000u);
    put_le32_t(&cwx_buf[12], 1u);
    put_le32_t(&cwx_buf[16], spk_off);
    put_le32_t(&cwx_buf[20], seek_off);
    put_le32_t(&cwx_buf[24], 1u);
    put_le32_t(&cwx_buf[28], words_off);
    memcpy(&cwx_buf[32], "Long Path", 9u);
    put_le16_t(&cwx_buf[spk_off + 0u], 0x07FFu);
    memcpy(&cwx_buf[spk_off + 4u], "A", 1u);
    put_le32_t(&cwx_buf[seek_off + 0u], 0u);
    put_le32_t(&cwx_buf[seek_off + 4u], 0u);

    /* Case 1: >= 150 B Book path + .cwx + .autoplay + Hold OK toggle */
    {
        const char *book_dir =
            "/audiobooks/Fyodor_Mikhailovich_Dostoevsky_Collection/The_Brothers_Karamazov_Unabridged_Volume_01";
        const char *book_wav = "012_Book_Three_The_Sensualists_Part_Two_Chapter_04.wav";
        const char *book_cwx = "012_Book_Three_The_Sensualists_Part_Two_Chapter_04.cwx";
        char full_wav[256], full_cwx[256], full_auto[256];
        snprintf(full_wav, sizeof(full_wav), "%s/%s", book_dir, book_wav);
        snprintf(full_cwx, sizeof(full_cwx), "%s/%s", book_dir, book_cwx);
        snprintf(full_auto, sizeof(full_auto), "%s/.autoplay", book_dir);
        assert(strlen(book_dir) < OPENFW_MENU_DIR_CAP);
        assert(strlen(book_wav) < EXFAT_MAX_NAME);
        assert(strlen(full_wav) >= 150u && strlen(full_wav) <= 159u);

        marker_path = full_auto;
        assert(player_dir_has_autoplay(&vol, book_dir) == 1);
        assert(strcmp(last_lookup, full_auto) == 0);
        marker_path = NULL;

        test_wav_path = full_wav;
        test_cwx_path = full_cwx;
        test_cwx_data = cwx_buf;
        test_cwx_size = wp;

        static const press_t p_hold_ok[] = {
            { KEY_ENTER, 100u, 750u }, /* Hold OK >= 500 ms -> hide_cwx = 1 without pause */
            { KEY_BACK,  1200u, 1300u },
        };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_tick_cb = m4_cwx_tick_cb;
        m4_obs_model = &m;
        m4_saw_hide1_playing = m4_saw_hide0_after_toggle = m4_saw_paused_after_tap = 0u;
        dial_presses = p_hold_ok;
        dial_npress = 2u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, book_dir, book_wav, &m) == 0);
        assert(m.play_has_transcript == 1);
        assert(strcmp(m.play_file.filename, book_wav) == 0);
        assert(m4_saw_hide1_playing == 1u);
        assert(m.player_hide_cwx == 1u);
        assert(last_play_state == 0u);
        assert(consumed > 0u);
    }

    /* Case 2: near-max OPENFW_MENU_DIR_CAP (159 B) + EXFAT_MAX_NAME (63 B) = 211 B Music/Book path */
    {
        const char *music_dir =
            "/music/Symphony_Orchestra_Philharmonic_Recordings_London/"
            "Complete_Beethoven_Symphonies_Remastered_Edition_No_01_To_09_Studio_Master_Collection_Vol_1";
        const char *music_wav = "09_Symphony_No_9_In_D_Minor_Op_125_IV_Presto_Allegro_Assai.wav";
        const char *music_cwx = "09_Symphony_No_9_In_D_Minor_Op_125_IV_Presto_Allegro_Assai.cwx";
        char full_wav[256], full_cwx[256], full_auto[256];
        snprintf(full_wav, sizeof(full_wav), "%s/%s", music_dir, music_wav);
        snprintf(full_cwx, sizeof(full_cwx), "%s/%s", music_dir, music_cwx);
        snprintf(full_auto, sizeof(full_auto), "%s/.autoplay", music_dir);
        assert(strlen(music_dir) < OPENFW_MENU_DIR_CAP);
        assert(strlen(music_wav) < EXFAT_MAX_NAME);
        assert(strlen(full_wav) > 200u && strlen(full_wav) < OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME);

        marker_path = full_auto;
        assert(player_dir_has_autoplay(&vol, music_dir) == 1);
        assert(strcmp(last_lookup, full_auto) == 0);
        marker_path = NULL;

        test_wav_path = full_wav;
        test_cwx_path = full_cwx;
        static const press_t p_ok_toggle[] = {
            { KEY_ENTER, 100u, 750u },
            { KEY_BACK,  1200u, 1300u },
        };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_tick_cb = m4_cwx_tick_cb;
        m4_obs_model = &m;
        m4_saw_hide1_playing = 0u;
        dial_presses = p_ok_toggle;
        dial_npress = 2u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, music_dir, music_wav, &m) == 0);
        assert(m.play_has_transcript == 1);
        assert(strcmp(m.play_file.filename, music_wav) == 0);
        assert(m4_saw_hide1_playing == 1u);
        assert(m.player_hide_cwx == 1u);
        assert(last_play_state == 0u);
        assert(consumed > 0u);
    }

    test_wav_path = NULL;
    test_cwx_path = NULL;
    test_cwx_data = NULL;
    test_cwx_size = 0u;
    m4_obs_model = NULL;
    synth_frames = 0u;
    time_limit_ms = 6000u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] M4 long paths: >=150 B Book & >200 B Music paths play with .cwx, .autoplay, and Hold OK toggle");
}

static void test_zero_sample_and_first_block_error(void)
{
    exfat_vol_t vol = {0};
    strict = 0;
    track_pcm = 0;
    synth_frames = 0u;
    time_limit_ms = 6000u;
    test_wav_path = NULL;
    test_cwx_path = NULL;
    test_cwx_data = NULL;
    test_cwx_size = 0u;

    /* 1. 44-byte truncated WAV (header declares 32000 B data, file_size == 44 B on disk) */
    assert(!wav_build_header(recording, 16000u, 1u, 16u, 32000u));
    file_size = 44u;
    consumed = submitted = head = count = 0u;
    ended = 0;
    ui_model_t m1 = {0};
    m1.cfg.spk_vol = 18u;
    m1.play_state = 2u; /* stale EOF state must not leak */
    snprintf(m1.play_file.filename, sizeof(m1.play_file.filename), "%s", "stale.wav");
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m1) == 0);
    assert(m1.play_file.filename[0] == '\0');
    assert(m1.play_state == 0u);
    assert(submitted == 0u && consumed == 0u);

    /* 2. Immediate first-block payload read error (resume_sec == 0 and sought resume_sec == 1 on 2s WAV) */
    assert(!wav_build_header(recording, 16000u, 1u, 16u, 32000u * 2u));
    file_size = 44u + 32000u * 2u;
    fail_payload_reads = 1;
    last_failed_read_offset = 0u;
    key_script = NULL;
    stub_keys_reset();

    ui_model_t m2 = {0};
    m2.cfg.spk_vol = 18u;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m2) == 0);
    assert(m2.play_file.filename[0] == '\0');
    assert(m2.play_state == 0u);
    assert(last_failed_read_offset == 512u);

    last_failed_read_offset = 0u;
    ui_model_t m3 = {0};
    m3.cfg.spk_vol = 18u;
    m3.play_file.resume_sec = 1u;
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m3) == 0);
    assert(m3.play_file.filename[0] == '\0');
    assert(m3.play_state == 0u);
    assert(m3.play_file.resume_sec == 0u);
    assert(last_failed_read_offset >= 31744u);
    assert(openfw_player_audio_started() == 0);
    assert(openfw_player_last_user_exit() == 0);

    fail_payload_reads = 0;
    strict = 1;
    puts("[OK] Zero-sample truncated WAV & immediate first-block read error clear filename/play_state");
}

static unsigned gating_tick_not_started;
static unsigned gating_tick_started;
static void gating_tick_cb(uint32_t ms)
{
    (void)ms;
    if (openfw_player_audio_started()) {
        gating_tick_started++;
    } else {
        gating_tick_not_started++;
    }
}

static void test_pre_audio_exit_and_tick_gating(void)
{
    exfat_vol_t vol = {0};
    strict = 0;
    track_pcm = 0;
    synth_frames = 0u;
    time_limit_ms = 6000u;
    test_wav_path = NULL;
    test_cwx_path = NULL;
    test_cwx_data = NULL;
    test_cwx_size = 0u;

    assert(!wav_build_header(recording, 16000u, 1u, 16u, 32000u * 2u));
    file_size = 44u + 32000u * 2u;
    channels = 1u;

    /* 1. aout_write() returns -1 on iter 1 while play_tick_cb runs -> audio_started stays 0 */
    {
        static const press_t p_back[] = { { KEY_BACK, 200u, 280u } };
        fail_dac_writes = -1;
        gating_tick_not_started = gating_tick_started = 0u;
        dial_presses = p_back;
        dial_npress = 1u;
        reset_run(dial_script);
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_tick_cb = gating_tick_cb;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(gating_tick_not_started > 0u);
        assert(gating_tick_started == 0u);
        assert(m.play_file.filename[0] == '\0');
        assert(m.play_state == 0u);
        assert(m.play_file.resume_sec == 0u);
        assert(openfw_player_audio_started() == 0);
        assert(openfw_player_last_user_exit() == 1);
    }

    /* 2. aout_write() returns 0 on iter 1 with resume_sec=1 -> audio_started stays 0, resume_sec cleared */
    {
        static const press_t p_back[] = { { KEY_BACK, 200u, 280u } };
        fail_dac_writes = 1;
        gating_tick_not_started = gating_tick_started = 0u;
        dial_presses = p_back;
        dial_npress = 1u;
        reset_run(dial_script);
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 1u;
        m.play_tick_cb = gating_tick_cb;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(gating_tick_not_started > 0u);
        assert(gating_tick_started == 0u);
        assert(m.play_file.filename[0] == '\0');
        assert(m.play_state == 0u);
        assert(m.play_file.resume_sec == 0u);
        assert(openfw_player_audio_started() == 0);
        assert(openfw_player_last_user_exit() == 1);
    }

    /* 3. Early BACK before first audio decode (queued during lookup_delay) -> user_exit == 1, 0 frames decoded */
    {
        static const press_t p_early_back[] = { { KEY_BACK, 5u, 65u } };
        fail_dac_writes = 0;
        lookup_delay = 50u;
        gating_tick_not_started = gating_tick_started = 0u;
        dial_presses = p_early_back;
        dial_npress = 1u;
        reset_run(dial_script);
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_tick_cb = gating_tick_cb;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        lookup_delay = 0u;
        assert(consumed == 0u && submitted == 0u);
        assert(gating_tick_started == 0u);
        assert(m.play_file.filename[0] == '\0');
        assert(m.play_state == 0u);
        assert(m.play_file.resume_sec == 0u);
        assert(openfw_player_audio_started() == 0);
        assert(openfw_player_last_user_exit() == 1);
    }

    /* 4. Normal playback -> play_tick_cb sees audio_started == 1 and user_exit == 1 on later BACK */
    {
        static const press_t p_late_back[] = { { KEY_BACK, 200u, 280u } };
        fail_dac_writes = 0;
        gating_tick_not_started = gating_tick_started = 0u;
        dial_presses = p_late_back;
        dial_npress = 1u;
        reset_run(dial_script);
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_tick_cb = gating_tick_cb;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(gating_tick_started > 0u);
        assert(strcmp(m.play_file.filename, "test.wav") == 0);
        assert(openfw_player_audio_started() == 1);
        assert(openfw_player_last_user_exit() == 1);
    }

    /* 5. Pause on iter 1 + first-grain scrub SD read failure -> read_error exits cleanly without EOF/started */
    {
        static const press_t p_scrub_err[] = {
            { KEY_ENTER, 5u, 45u },
            { KEY_RIGHT, 100u, 600u },   /* held: the dial starts from pause */
        };
        fail_dac_writes = 0;
        fail_payload_reads = 1;
        lookup_delay = 50u;
        gating_tick_not_started = gating_tick_started = 0u;
        dial_presses = p_scrub_err;
        dial_npress = 2u;
        reset_run(dial_script);
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_tick_cb = gating_tick_cb;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        fail_payload_reads = 0;
        lookup_delay = 0u;
        assert(gating_tick_started == 0u);
        assert(m.play_file.filename[0] == '\0');
        assert(m.play_state == 0u);
        assert(m.play_file.resume_sec == 0u);
        assert(openfw_player_audio_started() == 0);
        assert(openfw_player_last_user_exit() == 0);
    }

    /* 6. Overstated IMA-ADPCM fact chunk (10s claimed, 2.56s data) + resume_sec=5 -> clamped, never false EOF */
    {
        uint16_t ba = 2048u, spb = 4089u;
        uint32_t nblk = 10u, data_bytes = nblk * ba;
        memset(recording, 0, 60u + data_bytes);
        memcpy(&recording[0], "RIFF", 4u);
        put_le32_t(&recording[4], 52u + data_bytes);
        memcpy(&recording[8], "WAVEfmt ", 8u);
        put_le32_t(&recording[16], 20u);
        put_le16_t(&recording[20], WAV_FMT_IMA_ADPCM);
        put_le16_t(&recording[22], 1u);
        put_le32_t(&recording[24], 16000u);
        put_le32_t(&recording[28], 16000u * ba / spb);
        put_le16_t(&recording[32], ba);
        put_le16_t(&recording[34], 4u);
        put_le16_t(&recording[36], 2u);
        put_le16_t(&recording[38], spb);
        memcpy(&recording[40], "fact", 4u);
        put_le32_t(&recording[44], 4u);
        put_le32_t(&recording[48], 160000u); /* overstated 10s */
        memcpy(&recording[52], "data", 4u);
        put_le32_t(&recording[56], data_bytes);
        file_size = 60u + data_bytes;
        channels = 1u;

        static const press_t p_back[] = { { KEY_BACK, 200u, 280u } };
        fail_dac_writes = -1;
        gating_tick_not_started = gating_tick_started = 0u;
        dial_presses = p_back;
        dial_npress = 1u;
        reset_run(dial_script);
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 5u;
        m.play_tick_cb = gating_tick_cb;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(gating_tick_started == 0u);
        assert(m.play_file.filename[0] == '\0');
        assert(m.play_state == 0u);
        assert(m.play_file.resume_sec == 0u);
        assert(openfw_player_audio_started() == 0);
    }

    /* 7. Pause on iter 1 + scrub_queue() submits >=1 grain before scrub.read_error -> audio_started == 1 & filename kept */
    {
        assert(!wav_build_header(recording, 16000u, 1u, 16u, 32000u * 4u));
        file_size = 44u + 32000u * 4u;
        channels = 1u;
        static const press_t p_scrub_partial_err[] = {
            { KEY_ENTER, 5u, 45u },
            { KEY_RIGHT, 100u, 600u },   /* held: the dial starts from pause */
        };
        fail_dac_writes = 0;
        fail_payload_reads = 0;
        fail_payload_reads_after = 1u;
        payload_reads_ok = 0u;
        lookup_delay = 50u;
        gating_tick_not_started = gating_tick_started = 0u;
        dial_presses = p_scrub_partial_err;
        dial_npress = 2u;
        reset_run(dial_script);
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_tick_cb = gating_tick_cb;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        fail_payload_reads_after = 0u;
        payload_reads_ok = 0u;
        lookup_delay = 0u;
        assert(submitted > 0u);
        assert(strcmp(m.play_file.filename, "test.wav") == 0);
        assert(m.play_state == 0u);
        assert(openfw_player_audio_started() == 1);
        assert(openfw_player_last_user_exit() == 0);
    }

    fail_dac_writes = 0;
    fail_payload_reads_after = 0u;
    payload_reads_ok = 0u;
    lookup_delay = 0u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] Pre-audio BACK vs read-error distinction & 0-frame play_tick_cb gating");
}

static int hp_unplug_at_200(unsigned ms)
{
    return (ms < 200u) ? 1 : 0;
}

static void test_unplug_disarms_release_edge_keys(void)
{
    exfat_vol_t vol = {0};
    strict = 0;
    track_pcm = 0;
    synth_frames = 16000u * 20u;
    file_size = 44u + synth_frames * 4u;
    assert(!wav_build_header(recording, 16000u, 2u, 16u, synth_frames * 4u));
    channels = 2u;
    time_limit_ms = 6000u;

    /* 1. track_first=1: holding KEY_RIGHT (<350 ms) across headphone unplug must NOT emit TRACK_NEXT on release */
    {
        static const press_t p_unplug_right[] = {
            { KEY_RIGHT, 180u, 320u },
            { KEY_BACK,  600u, 680u },
        };
        ui_model_t m = {0};
        m.cfg.hp_vol = 18u;
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_has_next = 1u;
        dial_presses = p_unplug_right;
        dial_npress = 2u;
        reset_run(dial_script);
        hp_detect_script = hp_unplug_at_200;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(last_play_state == 1u);
        assert(now_ms >= 600u);
    }

    /* 2. track_first=1: holding KEY_LEFT (<350 ms) across unplug must NOT emit TRACK_PREV or restart/unpause */
    {
        static const press_t p_unplug_left[] = {
            { KEY_LEFT, 180u, 320u },
            { KEY_BACK, 600u, 680u },
        };
        ui_model_t m = {0};
        m.cfg.hp_vol = 18u;
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_has_prev = 1u;
        m.play_file.resume_sec = 5u;
        dial_presses = p_unplug_left;
        dial_npress = 2u;
        reset_run(dial_script);
        hp_detect_script = hp_unplug_at_200;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(last_play_state == 1u);
        assert(last_pos_ms >= 4000u);
        assert(now_ms >= 600u);
    }

    /* 2b. Jump mode: a LEFT / RIGHT tap held across the unplug must NOT jump on release */
    for (int right = 0; right <= 1; right++) {
        static const press_t p_unplug_tap[2][2] = {
            { { KEY_LEFT,  180u, 320u }, { KEY_BACK, 600u, 680u } },
            { { KEY_RIGHT, 180u, 320u }, { KEY_BACK, 600u, 680u } },
        };
        ui_model_t m = {0};
        m.cfg.hp_vol = 18u;
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 5u;
        dial_presses = p_unplug_tap[right];
        dial_npress = 2u;
        reset_run(dial_script);
        hp_detect_script = hp_unplug_at_200;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(last_play_state == 1u);
        assert(last_pos_ms >= 5000u && last_pos_ms < 5600u);   /* paused where the unplug caught it */
        assert(now_ms >= 600u);
        for (unsigned i = 0; i < rlog_n; i++) assert(rlog[i].jump == 0);
    }

    /* 3. has_cwx=1: holding KEY_ENTER (<500 ms) across headphone unplug must NOT unpause on release */
    {
        uint8_t cwx_buf[256];
        memset(cwx_buf, 0, sizeof(cwx_buf));
        uint32_t spk_off   = CWX_HEADER_SIZE;
        uint32_t seek_off  = spk_off + CWX_SPEAKER_SIZE;
        uint32_t words_off = seek_off + CWX_SEEK_SIZE;
        uint32_t wp        = words_off;
        put_le32_t(&cwx_buf[wp + 0u], 100u);
        put_le32_t(&cwx_buf[wp + 4u], 400u);
        cwx_buf[wp + 8u]  = 0u;
        cwx_buf[wp + 9u]  = CWX_FLAG_TURN_START;
        cwx_buf[wp + 10u] = 5u;
        memcpy(&cwx_buf[wp + 11u], "Hello", 5u);
        wp += 16u;
        memcpy(&cwx_buf[0], "CWX1", 4u);
        put_le16_t(&cwx_buf[4], 1u);
        put_le16_t(&cwx_buf[6], 1u);
        put_le32_t(&cwx_buf[8], 20000u);
        put_le32_t(&cwx_buf[12], 1u);
        put_le32_t(&cwx_buf[16], spk_off);
        put_le32_t(&cwx_buf[20], seek_off);
        put_le32_t(&cwx_buf[24], 1u);
        put_le32_t(&cwx_buf[28], words_off);
        memcpy(&cwx_buf[32], "CWX Unplug", 10u);
        put_le16_t(&cwx_buf[spk_off + 0u], 0x07FFu);
        memcpy(&cwx_buf[spk_off + 4u], "A", 1u);
        put_le32_t(&cwx_buf[seek_off + 0u], 0u);
        put_le32_t(&cwx_buf[seek_off + 4u], 0u);

        test_cwx_data = cwx_buf;
        test_cwx_size = wp;

        static const press_t p_unplug_enter[] = {
            { KEY_ENTER, 180u, 320u },
            { KEY_BACK,  600u, 680u },
        };
        ui_model_t m = {0};
        m.cfg.hp_vol = 18u;
        m.cfg.spk_vol = 18u;
        dial_presses = p_unplug_enter;
        dial_npress = 2u;
        reset_run(dial_script);
        hp_detect_script = hp_unplug_at_200;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(m.play_has_transcript == 1);
        assert(last_play_state == 1u);
        assert(now_ms >= 600u);

        test_cwx_data = NULL;
        test_cwx_size = 0u;
    }

    /* 4. Fresh tap AFTER pre-unplug key is released still works normally */
    {
        static const press_t p_unplug_then_tap[] = {
            { KEY_RIGHT, 180u, 320u }, /* ignored across unplug */
            { KEY_RIGHT, 450u, 530u }, /* fresh tap after release -> TRACK_NEXT */
        };
        ui_model_t m = {0};
        m.cfg.hp_vol = 18u;
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_has_next = 1u;
        dial_presses = p_unplug_then_tap;
        dial_npress = 2u;
        reset_run(dial_script);
        hp_detect_script = hp_unplug_at_200;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 1);
        assert(now_ms >= 450u);
    }

    hp_detect_script = NULL;
    synth_frames = 0u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] Headphone unplug disarms held release-edge keys (track_first RIGHT/LEFT, jump-mode taps, CWX ENTER)");
}

static void test_m6_phase3_player_regressions(void)
{
    exfat_vol_t vol = {0};
    strict = 0;
    track_pcm = 0;
    synth_frames = 0u;
    test_wav_path = NULL;
    test_cwx_path = NULL;
    test_cwx_data = NULL;
    test_cwx_size = 0u;
    hp_detect_script = NULL;

    /* 1. F-01 / R4-1: NULL vol or empty wav_name resets stale play_state / filename / resume_sec */
    {
        ui_model_t m = {0};
        m.play_state = 2u;
        m.play_file.resume_sec = 42u;
        snprintf(m.play_file.filename, sizeof(m.play_file.filename), "%s", "prev.wav");
        assert(openfw_play_file_ui(NULL, "/record", "test.wav", &m) == 0);
        assert(m.play_state == 0u && m.play_file.filename[0] == '\0' && m.play_file.resume_sec == 0u);

        m.play_state = 2u;
        m.play_file.resume_sec = 99u;
        snprintf(m.play_file.filename, sizeof(m.play_file.filename), "%s", "prev.wav");
        assert(openfw_play_file_ui(&vol, "/record", "", &m) == 0);
        assert(m.play_state == 0u && m.play_file.filename[0] == '\0' && m.play_file.resume_sec == 0u);
    }

    /* 2. R4-2: ADPCM decode_blocks() == 0 during scrub sets s->read_error instead of EOF/AUTO_NEXT */
    {
        /* 2ch stereo IMA-ADPCM, block_align=256 (249 frames/block), 16 blocks = 3984 frames,
         * plus a 255-byte malformed trailing block ((255-8)&7 != 0) at chunk boundary frame 3984: the
         * header math counts 248 more frames (4232 in all) that no decoder can produce. */
        uint32_t data_bytes = 16u * 256u + 255u;
        assert(44u + data_bytes <= sizeof(recording));
        memset(recording, 0, 44u + data_bytes);
        memcpy(recording + 0u,  "RIFF", 4u);
        put_le32_t(recording + 4u, 36u + data_bytes);
        memcpy(recording + 8u,  "WAVE", 4u);
        memcpy(recording + 12u, "fmt ", 4u);
        put_le32_t(recording + 16u, 20u);
        put_le16_t(recording + 20u, WAV_FMT_IMA_ADPCM);
        put_le16_t(recording + 22u, 2u);
        put_le32_t(recording + 24u, 16000u);
        put_le32_t(recording + 28u, 16000u * 256u / 249u);
        put_le16_t(recording + 32u, 256u);
        put_le16_t(recording + 34u, 4u);
        put_le16_t(recording + 36u, 2u);
        put_le16_t(recording + 38u, 249u);
        memcpy(recording + 40u, "data", 4u);
        put_le32_t(recording + 44u, data_bytes);
        /* Adjust test header size vs fact-less WAV_FMT_IMA_ADPCM (48 B header) */
        memcpy(recording + 40u, "data", 4u);
        put_le32_t(recording + 44u, data_bytes);
        file_size = 48u + data_bytes;
        /* Actually put "data" at offset 40? Wait: fmt chunk csize=20 ends at 12+8+20 = 40!
         * So "data" header IS at 40..47, payload starts at 48. Correct! */
        /* The file is 0.26 s long and a hold needs 350 ms: pause it before any audio (OK lands in the file
         * lookup), then hold RIGHT. The dial starts at frame 0 on silence, so its 2x grains fall on 0, 1000,
         * 2000, 3000, 4000: the last one lies in the bad block (frames 3984..4231). */
        static const press_t p_scrub_corrupt[] = {
            { KEY_ENTER, 5u, 45u },
            { KEY_RIGHT, 100u, 900u },
            { KEY_BACK,  1300u, 1380u },
        };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_autoplay = 1u;
        m.play_has_next = 1u;
        channels = 2u;
        time_limit_ms = 6000u;
        dial_presses = p_scrub_corrupt;
        dial_npress = 3u;
        reset_run(dial_script);
        lookup_delay = 50u;
        int rc = openfw_play_file_ui(&vol, "/record", "test.wav", &m);
        lookup_delay = 0u;
        assert(rc == 0 && rc != PLAYER_RC_AUTO_NEXT);
        assert(last_play_state != 2u);
        assert(max_scrub_speed >= 2 && now_ms < 1300u);   /* the dial ran into the bad block and the player left */
    }

    /* 3. R4-3 & R4-4 & R4-18: WAV duration beats CWX duration, TRACK_PREV >=3s resets play_pos_sec,
     *    and toast wrapping across UINT32_MAX -> 0 still expires */
    {
        synth_frames = 16000u * 10u; /* 10 s WAV */
        file_size = 44u + synth_frames * 4u;
        assert(!wav_build_header(recording, 16000u, 2u, 16u, synth_frames * 4u));
        channels = 2u;
        uint8_t cwx_buf[256];
        memset(cwx_buf, 0, sizeof(cwx_buf));
        uint32_t spk_off   = CWX_HEADER_SIZE;
        uint32_t seek_off  = spk_off + CWX_SPEAKER_SIZE;
        uint32_t words_off = seek_off + CWX_SEEK_SIZE;
        uint32_t wp        = words_off;
        put_le32_t(&cwx_buf[wp + 0u], 100u);
        put_le32_t(&cwx_buf[wp + 4u], 400u);
        cwx_buf[wp + 8u]  = 0u;
        cwx_buf[wp + 9u]  = CWX_FLAG_TURN_START;
        cwx_buf[wp + 10u] = 2u;
        memcpy(&cwx_buf[wp + 11u], "Hi", 2u);
        wp += 13u;
        memcpy(&cwx_buf[0], "CWX1", 4u);
        put_le16_t(&cwx_buf[4], 1u);
        put_le16_t(&cwx_buf[6], 1u);
        put_le32_t(&cwx_buf[8], 99000u); /* CWX claims 99 s, WAV is 10 s */
        put_le32_t(&cwx_buf[12], 1u);
        put_le32_t(&cwx_buf[16], spk_off);
        put_le32_t(&cwx_buf[20], seek_off);
        put_le32_t(&cwx_buf[24], 1u);
        put_le32_t(&cwx_buf[28], words_off);
        memcpy(&cwx_buf[32], "DurTest", 7u);
        put_le16_t(&cwx_buf[spk_off + 0u], 0x07FFu);
        memcpy(&cwx_buf[spk_off + 4u], "A", 1u);
        put_le32_t(&cwx_buf[seek_off + 0u], 0u);
        put_le32_t(&cwx_buf[seek_off + 4u], 0u);
        test_cwx_data = cwx_buf;
        test_cwx_size = wp;

        static const press_t p_dur_toast[] = {
            { KEY_LEFT, 100u, 180u }, /* hit start-of-list toast at ~180 ms */
            { KEY_BACK, 2000u, 2080u },
        };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        m.play_has_prev = 0u;
        dial_presses = p_dur_toast;
        dial_npress = 2u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(m.play_file.duration_sec == 10u);
        assert(m.toast_msg[0] == '\0');
        test_cwx_data = NULL;
        test_cwx_size = 0u;
    }

    /* 4. R4-9: track_first == 1, hold RIGHT >= 400 ms (scrubbing), press OK directly -> 1x playing, NOT paused */
    {
        synth_frames = 16000u * 30u;
        file_size = 44u + synth_frames * 4u;
        assert(!wav_build_header(recording, 16000u, 2u, 16u, synth_frames * 4u));
        channels = 2u;
        static const press_t p_scrub_ok[] = {
            { KEY_RIGHT, 80u, 520u },  /* holds >=350 ms -> scrubs at +2x */
            { KEY_ENTER, 540u, 620u }, /* direct OK press within 120 ms of release -> snap to 1x playing */
            { KEY_BACK,  850u, 930u },
        };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.player_track_first = 1u;
        dial_presses = p_scrub_ok;
        dial_npress = 3u;
        reset_run(dial_script);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(last_play_state == 0u);
        assert(last_scrub_speed == 0);
    }

    /* 5. R4-14: player_keys_set_mode resets stale hold state on mode transition */
    {
        player_keys_t k;
        player_keys_init(&k, KEY_NONE, 0u);
        player_keys_set_dial(&k, 1u);
        assert(player_keys_edge(&k, KEY_RIGHT, 100u) == PLAYER_ACT_SEEK_FWD);
        assert(k.hold_fired == 1u);
        player_keys_set_mode(&k, 1u, 1u);
        assert(k.ignore == 1u && k.hold_fired == 0u && k.dial == 1u);
    }

    hp_detect_script = NULL;
    synth_frames = 0u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] M6 Phase 3 player regressions (F-01/R4-2/R4-3/R4-9/R4-14/R4-18)");
}

/* ---- taps at 1x: 10 s jumps ------------------------------------------------- */

static void use_synth_file(unsigned secs)
{
    synth_frames = 16000u * secs;
    file_size = 44u + synth_frames * 4u;
    assert(!wav_build_header(recording, 16000u, 2u, 16u, synth_frames * 4u));
    channels = 2u;
}

static void run_presses(const press_t *p, unsigned n)
{
    dial_presses = p;
    dial_npress = n;
    reset_run(dial_script);
    track_pcm = 1;
}

/* The key stub reports an edge of the script 7 ms later (8 equal 1 ms samples, the first on the edge): a key
 * down at 300 is pressed at 307, up at 400 is released at 407. */
static void test_jump(void)
{
    exfat_vol_t vol = {0};
    use_synth_file(120u);
    time_limit_ms = 8000u;
    const int64_t jump = (int64_t)UI_JUMP_SEC * 16000;

    /* 1. A tap on LEFT / RIGHT while playing: on the release the position moves exactly 10 s from the frame
     *    being heard, playback goes on, the dial never starts, and "-10s" / "+10s" shows for about a second. */
    for (int fwd = 0; fwd <= 1; fwd++) {
        const press_t p[] = { { fwd ? KEY_RIGHT : KEY_LEFT, 300u, 400u }, { KEY_BACK, 2000u, 2100u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 60u;
        run_presses(p, 2u);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(flush_calls == 1u && max_scrub_speed == 0);
        assert(flush_ms[0] >= 407u && flush_ms[0] < 407u + 60u);              /* on the release, not on the press */
        unsigned a = flush_at[0];
        assert(a > 0u && heard_n > a + 16000u);
        assert(synth_frame(a) == synth_frame(a - 1u) + 1 + (fwd ? jump : -jump));
        for (unsigned i = a + 1u; i < heard_n; i++) assert(synth_frame(i) == synth_frame(i - 1u) + 1);
        assert(last_play_state == 0u);
        uint32_t want_ms = 60000u + 2000u + (fwd ? 10000u : -10000u);
        assert(last_pos_ms + 300u >= want_ms && last_pos_ms <= want_ms + 300u);
        assert(m.play_file.resume_sec == (fwd ? 71u : 51u) || m.play_file.resume_sec == (fwd ? 72u : 52u));
        unsigned shown = 0, first_ms = 0, last_ms = 0;
        for (unsigned i = 0; i < rlog_n; i++) {
            if (rlog[i].jump == 0) continue;
            assert(rlog[i].jump == (fwd ? 1 : -1) && rlog[i].speed == 0);
            if (!shown++) first_ms = rlog[i].ms;
            last_ms = rlog[i].ms;
        }
        assert(shown >= 4u && first_ms >= 407u && first_ms < 407u + 60u);     /* drawn at once */
        assert(last_ms < first_ms + PLAYER_JUMP_SHOW_MS && last_ms + 200u >= first_ms + PLAYER_JUMP_SHOW_MS);
        assert(m.play_jump == 0);
    }

    /* 2. A hold is not a jump: the dial starts after PLAYER_TRACK_HOLD_MS, nothing is flushed, no "+10s". */
    {
        static const press_t p[] = { { KEY_RIGHT, 300u, 700u }, { KEY_ENTER, 1300u, 1360u }, { KEY_BACK, 2000u, 2100u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 60u;
        run_presses(p, 3u);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(flush_calls == 0u && max_scrub_speed == 2);
        unsigned dial_ms = 0;
        for (unsigned i = 0; i < rlog_n; i++) {
            assert(rlog[i].jump == 0);
            if (!dial_ms && rlog[i].speed == 2) dial_ms = rlog[i].ms;
        }
        assert(dial_ms >= 307u + PLAYER_TRACK_HOLD_MS && dial_ms < 307u + PLAYER_TRACK_HOLD_MS + 60u);
    }

    /* 3. Clamp at the start: 4 s in, LEFT lands on frame 0 and playback goes on from there. */
    {
        static const press_t p[] = { { KEY_LEFT, 300u, 400u }, { KEY_BACK, 1500u, 1600u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 4u;
        run_presses(p, 2u);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(flush_calls == 1u && synth_frame(flush_at[0]) == 0 && heard_n > flush_at[0] + 8000u);
        assert(last_play_state == 0u && last_pos_ms >= 800u && last_pos_ms < 1400u);
    }

    /* 4. Clamp at the end: 5 s before it, RIGHT lands on End: nothing more is played, the file does not
     *    change (a next file exists, the folder is not autoplay) and the resume point is cleared. */
    {
        static const press_t p[] = { { KEY_RIGHT, 300u, 400u }, { KEY_BACK, 1200u, 1300u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 115u;
        m.play_has_next = 1u;
        run_presses(p, 2u);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(last_play_state == 2u && m.play_file.resume_sec == 0u && max_scrub_speed == 0);
        assert(flush_calls == 1u && heard_n == flush_at[0]);
        for (unsigned i = 0; i < rlog_n; i++) {
            if (rlog[i].ms > 470u) assert(rlog[i].state == 2u && rlog[i].pos_ms == 120000u);
        }
    }
    /*    From End, a second tap: RIGHT is the next file (or the "End of list" toast when there is none), as
     *    RIGHT at the end always was; LEFT plays the last 10 s again. */
    for (int second = 1; second <= 3; second++) {
        const press_t p[] = { { KEY_RIGHT, 300u, 400u },
                              { second == 3 ? KEY_LEFT : KEY_RIGHT, 900u, 1000u },
                              { KEY_BACK, 2300u, 2400u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 115u;
        m.play_has_next = (second == 1) ? 1u : 0u;
        run_presses(p, 3u);
        int rc = openfw_play_file_ui(&vol, "/record", "test.wav", &m);
        if (second == 1) {
            assert(rc == 1 && now_ms >= 1007u && now_ms < 1100u);             /* the next file, on the release */
        } else if (second == 2) {
            assert(rc == 0 && last_play_state == 2u && flush_calls == 1u);
            assert(strcmp(m.toast_msg, "End of list") == 0);
        } else {
            assert(rc == 0 && last_play_state == 0u && flush_calls == 2u);
            assert(synth_frame(flush_at[1]) == (int64_t)synth_frames - jump);  /* from the end, back 10 s */
            assert(heard_n > flush_at[1] + 16000u);
            assert(last_pos_ms >= 110900u && last_pos_ms < 111700u);
        }
    }

    /* 5. In an autoplay folder a jump past the end moves on to the next track, like the dial running into it. */
    {
        static const press_t p[] = { { KEY_RIGHT, 300u, 400u }, { KEY_BACK, 2000u, 2100u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 115u;
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        run_presses(p, 2u);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == PLAYER_RC_AUTO_NEXT);
        assert(now_ms >= 407u && now_ms < 500u && m.play_file.resume_sec == 0u);
    }

    /* 6. Paused: each tap moves the position 10 s and it stays paused and silent; OK then plays from there. */
    {
        static const press_t p[] = { { KEY_ENTER, 100u, 160u }, { KEY_LEFT, 400u, 460u }, { KEY_LEFT, 700u, 760u },
                                     { KEY_RIGHT, 1000u, 1060u }, { KEY_ENTER, 1400u, 1460u }, { KEY_BACK, 2000u, 2100u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 60u;
        run_presses(p, 6u);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(max_scrub_speed == 0);
        uint32_t paused_ms = 0;
        unsigned heard_at_pause = 0;
        for (unsigned i = 0; i < rlog_n; i++) {
            const rlog_t *r = &rlog[i];
            if (r->ms >= 200u && r->ms < 1400u) assert(r->state == 1u);       /* paused through all three taps */
            if (r->ms >= 200u && r->ms < 400u) paused_ms = r->pos_ms;
            if (r->ms >= 530u && r->ms < 700u) assert(r->pos_ms == paused_ms - 10000u && r->jump == -1);
            if (r->ms >= 830u && r->ms < 1000u) assert(r->pos_ms == paused_ms - 20000u && r->jump == -1);
            if (r->ms >= 1130u && r->ms < 1400u) assert(r->pos_ms == paused_ms - 10000u && r->jump == 1);
        }
        assert(paused_ms >= 60000u && paused_ms < 60400u);
        while (heard_at_pause < heard_n && heard_t[heard_at_pause] < 300u) heard_at_pause++;
        assert(heard_at_pause > 0u && heard_at_pause < heard_n);
        assert(heard_t[heard_at_pause] >= 1407u);                             /* silent while paused */
        int64_t resumed = synth_frame(heard_at_pause), left = synth_frame(heard_at_pause - 1u) + 1;
        assert(resumed == left - jump);                                       /* exactly 10 s before the pause point */
        assert(last_play_state == 0u);
    }

    /* 7. Pocket lock: with the display off a LEFT tap and a RIGHT hold do nothing (no jump, no dial). */
    {
        static const press_t p[] = { { KEY_LEFT, 300u, 400u }, { KEY_RIGHT, 600u, 1200u }, { KEY_BACK, 1900u, 2000u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 60u;
        run_presses(p, 3u);
        screen_awake_script = screen_off_mid_playback;       /* display off from 100 to 1500 ms */
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(flush_calls == 0u && max_scrub_speed == 0 && m.play_state == 0u);
        for (unsigned i = 1; i < heard_n; i++) assert(synth_frame(i) == synth_frame(i - 1u) + 1);
        assert(m.play_pos_sec == 61u || m.play_pos_sec == 62u);
        screen_awake_script = NULL;
    }

    synth_frames = 0u;
    time_limit_ms = 6000u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] jumps: a tap moves exactly 10 s on release and shows it for 1 s, a hold enters the dial instead, "
         "clamped at 0:00 and at the end (End, next track with autoplay), paused stays paused, locked with the display off");
}

/* ---- volume: 10 % steps and the 1.5 s overlay ---------------------------------- */

static int hp_always(unsigned ms) { (void)ms; return 1; }

static void test_volume_overlay(void)
{
    exfat_vol_t vol = {0};
    use_synth_file(30u);
    time_limit_ms = 8000u;

    /* 1. Speaker, saved level 18 (off the grid, reads 60 %). VOL+ goes to 22 (70 %), VOL+ 25 (80 %),
     *    VOL- 22. The overlay is up from the first press until 1.5 s after the last one, and not before. */
    {
        static const press_t p[] = { { KEY_VOL_UP, 300u, 360u }, { KEY_VOL_UP, 600u, 660u },
                                     { KEY_VOL_DOWN, 900u, 960u }, { KEY_BACK, 3200u, 3300u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.cfg.hp_vol = 7u;
        run_presses(p, 4u);
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(m.cfg.spk_vol == 22u && m.cfg.hp_vol == 7u && vol_calls == 3u && last_vol_level == 22u);
        unsigned on = 0, first_on = 0, last_on = 0;
        for (unsigned i = 0; i < rlog_n; i++) {
            const rlog_t *r = &rlog[i];
            if (r->ms < 307u) assert(!r->vol_hi);
            if (r->ms >= 307u + 60u && r->ms < 907u + PLAYER_VOL_SHOW_MS - 10u) assert(r->vol_hi);
            if (r->ms >= 907u + PLAYER_VOL_SHOW_MS + 80u) assert(!r->vol_hi);
            if (r->vol_hi) {
                if (!on++) first_on = r->ms;
                last_on = r->ms;
            }
        }
        assert(on >= 10u && first_on < 307u + 60u);                           /* a key redraws at once */
        assert(last_on < 907u + 80u + PLAYER_VOL_SHOW_MS && last_on + 200u >= 907u + PLAYER_VOL_SHOW_MS);
    }

    /* 2. Wired headphones (their own level, 18): hold VOL-: 16, 12, 9, 6, 3, 0 and it stays at 0 %. The
     *    speaker level is not touched. Every step rewinds the 1.5 s. */
    {
        static const press_t p[] = { { KEY_VOL_DOWN, 300u, 1700u }, { KEY_BACK, 3600u, 3700u } };
        ui_model_t m = {0};
        m.cfg.spk_vol = 22u;
        m.cfg.hp_vol = 18u;
        run_presses(p, 2u);
        hp_detect_script = hp_always;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        hp_detect_script = NULL;
        assert(m.cfg.hp_vol == 0u && m.cfg.spk_vol == 22u && last_vol_level == 0u);
        assert(vol_calls >= 7u && vol_calls <= 12u);
        for (unsigned i = 0; i < rlog_n; i++) {
            if (rlog[i].ms >= 370u && rlog[i].ms < 1600u + PLAYER_VOL_SHOW_MS) assert(rlog[i].vol_hi);
            if (rlog[i].ms >= 1707u + PLAYER_VOL_SHOW_MS + 80u) assert(!rlog[i].vol_hi);
        }
    }

    /* 3. Every saved level 0..31 (settings.bin keeps whatever it held): one VOL+ or VOL- lands on the grid,
     *    the way of the key, and that is what the DAC gets and what is saved. */
    for (unsigned v = 0; v <= 31u; v++) {
        for (int up = 0; up <= 1; up++) {
            const press_t p[] = { { up ? KEY_VOL_UP : KEY_VOL_DOWN, 100u, 160u }, { KEY_BACK, 300u, 360u } };
            ui_model_t m = {0};
            m.cfg.spk_vol = (uint8_t)v;
            run_presses(p, 2u);
            track_pcm = 0;
            start_level = (uint8_t)v;
            assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
            start_level = 18u;
            uint8_t want = ui_vol_step(v, up ? 1 : -1);
            assert(m.cfg.spk_vol == want && last_vol_level == want && vol_calls == 1u);
            assert(ui_vol_pct(want) % 10u == 0u && ui_vol_step_level(ui_vol_pct(want) / 10u) == want);
        }
    }

    synth_frames = 0u;
    time_limit_ms = 6000u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] volume: 10 % steps on the saved 0..31 level (18 -> 22 / 16), clamped at 0 and 100 %, speaker and "
         "wired levels kept apart, overlay from the first press to 1.5 s after the last");
}

/* ---- calmer text at 16x and faster ------------------------------------------------ */

enum { CALM_WORDS = 600 };
static uint8_t calm_cwx[CWX_HEADER_SIZE + CWX_SPEAKER_SIZE + CALM_WORDS * (CWX_SEEK_SIZE + 15u)];

/* One 4-letter word a second for CALM_WORDS seconds, with the 1 s seek table. */
static uint32_t build_calm_cwx(void)
{
    uint32_t spk_off = CWX_HEADER_SIZE, seek_off = spk_off + CWX_SPEAKER_SIZE;
    uint32_t words_off = seek_off + CALM_WORDS * CWX_SEEK_SIZE;
    memset(calm_cwx, 0, sizeof(calm_cwx));
    memcpy(&calm_cwx[0], "CWX1", 4u);
    put_le16_t(&calm_cwx[4], 1u);
    put_le16_t(&calm_cwx[6], 1u);
    put_le32_t(&calm_cwx[8], CALM_WORDS * 1000u);
    put_le32_t(&calm_cwx[12], CALM_WORDS);
    put_le32_t(&calm_cwx[16], spk_off);
    put_le32_t(&calm_cwx[20], seek_off);
    put_le32_t(&calm_cwx[24], CALM_WORDS);
    put_le32_t(&calm_cwx[28], words_off);
    memcpy(&calm_cwx[32], "Calm", 4u);
    put_le16_t(&calm_cwx[spk_off], 0x07FFu);
    memcpy(&calm_cwx[spk_off + 4u], "A", 1u);
    for (uint32_t i = 0; i < CALM_WORDS; i++) {
        uint8_t *w = &calm_cwx[words_off + i * 15u];
        put_le32_t(&calm_cwx[seek_off + i * CWX_SEEK_SIZE], i * 15u);
        put_le32_t(&calm_cwx[seek_off + i * CWX_SEEK_SIZE + 4u], i);
        put_le32_t(&w[0], i * 1000u);
        put_le32_t(&w[4], i * 1000u + 900u);
        w[8]  = 0u;
        w[9]  = (i % 7u == 0u) ? CWX_FLAG_TURN_START : 0u;
        w[10] = 4u;
        w[11] = 'w';
        w[12] = (uint8_t)('0' + i / 100u);
        w[13] = (uint8_t)('0' + (i / 10u) % 10u);
        w[14] = (uint8_t)('0' + i % 10u);
    }
    return words_off + CALM_WORDS * 15u;
}

static void test_slow_transcript(void)
{
    /* A cold resume used to perform 12 reads in a row before another
     * audio write. Include a transcript without the optional seek table. */
    static const press_t leave[] = { { KEY_BACK, 2200u, 2300u } };
    exfat_vol_t vol = {0};
    use_synth_file(600u);
    for (int indexed = 1; indexed >= 0; indexed--) {
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 500u;
        test_cwx_data = calm_cwx;
        test_cwx_size = build_calm_cwx();
        if (!indexed) put_le32_t(&calm_cwx[24], 0);
        run_presses(leave, 1u);
        lyric_delay_ms = 30u;
        lyric_reads = lyric_burst = lyric_max_burst = 0;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        printf("    lyrics at 500 s, index %d: %u reads, up to %u between refills, %u missing frames\n",
               indexed, lyric_reads, lyric_max_burst, gaps);
        assert(lyric_reads && lyric_max_burst == 1u && !gaps);
        assert(m.tr_active_slot > 0 && (unsigned)m.tr_active_slot < CWX_TR_VIEW_LINES);
        assert(strstr(m.tr_lines[m.tr_active_slot].text, "w502"));
    }
    test_cwx_data = NULL;
    test_cwx_size = lyric_delay_ms = synth_frames = 0u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
}

static void test_calm_text(void)
{
    exfat_vol_t vol = {0};
    use_synth_file(600u);
    time_limit_ms = 9000u;
    /* Hold RIGHT into the dial and up to 16x (2x 398, 4x 998, 8x 1598, 16x 2198), a tap to 32x, a VOL+ tap,
     * a tap to 64x, then OK back to 1x. 10 s + 9 + 29 + 42 + 77 s: well inside the 10 minute file. */
    static const press_t p[] = { { KEY_RIGHT, 40u, 2300u }, { KEY_RIGHT, 4000u, 4060u }, { KEY_VOL_UP, 4700u, 4760u },
                                 { KEY_RIGHT, 5300u, 5360u }, { KEY_ENTER, 6500u, 6560u }, { KEY_BACK, 7300u, 7400u } };
    for (int tr = 0; tr <= 1; tr++) {
        ui_model_t m = {0};
        m.cfg.spk_vol = 18u;
        m.play_file.resume_sec = 10u;
        if (tr) {
            test_cwx_data = calm_cwx;
            test_cwx_size = build_calm_cwx();
        }
        run_presses(p, 6u);
        track_pcm = 0;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(m.play_has_transcript == tr && max_scrub_speed == 64 && m.play_text_hold == 0u);

        unsigned calm_n = 0, fresh_n = 0, held_n = 0, sig_changes_fresh = 0;
        uint32_t calm_from = 0, calm_to = 0, last_fresh = 0, shown_sig = 0, max_gap = 0;
        uint8_t shown_seq = 0;
        int key32 = 0, key64 = 0, keyvol = 0;
        for (unsigned i = 0; i < rlog_n; i++) {
            const rlog_t *r = &rlog[i];
            int sp = r->speed < 0 ? -r->speed : r->speed;
            if (sp < UI_SPEED_CALM) {
                assert(!r->hold);                       /* 1x .. 8x: the text follows every redraw, as before */
                last_fresh = r->ms;
                shown_sig = r->tr_sig;
                shown_seq = r->seq;
                continue;
            }
            if (!calm_n++) calm_from = r->ms;
            calm_to = r->ms;
            /* the position itself stays live under the held text (a speed step restarts the seek clock, so
             * the redraw of that key may show the position of the redraw before it) */
            if (i > 0) assert(r->speed == rlog[i - 1].speed ? r->pos_ms > rlog[i - 1].pos_ms : r->pos_ms >= rlog[i - 1].pos_ms);
            if (r->hold) {
                held_n++;
                assert(r->ms - last_fresh < UI_CALM_TEXT_MS);
                assert(!tr || r->tr_sig == shown_sig);  /* the transcript lines did not move either */
                /* every held frame carries the count of the last turn: CPU1 may never see the turn's frame */
                assert(r->seq == shown_seq);
            } else {
                /* a refresh: at least 500 ms after the one before, and no later than a redraw in the way */
                if (fresh_n++) {
                    assert(r->ms - last_fresh >= UI_CALM_TEXT_MS);
                    if (r->ms - last_fresh > max_gap) max_gap = r->ms - last_fresh;
                }
                if (r->tr_sig != shown_sig) sig_changes_fresh++;
                assert(r->seq == (uint8_t)(shown_seq + 1u));   /* each turn counts once */
                last_fresh = r->ms;
                shown_sig = r->tr_sig;
                shown_seq = r->seq;
            }
            /* a key redraws at once, whatever the text is doing: the new speed / the volume is on screen
             * within one redraw of the key (8 ms debounce, at most one 45 ms redraw in the way) */
            if (r->ms >= 4007u && r->ms < 4007u + 60u && r->speed == 32) key32 = r->hold ? 2 : 1;
            if (r->ms >= 5307u && r->ms < 5307u + 60u && r->speed == 64) key64 = r->hold ? 2 : 1;
            if (r->ms >= 4707u && r->ms < 4707u + 60u && r->vol_hi) keyvol = r->hold ? 2 : 1;
        }
        printf("    %s: %u redraws at 16x..64x over %u ms, text redrawn %u times (longest wait %u ms), held %u\n",
               tr ? "transcript view" : "standard view", calm_n, (unsigned)(calm_to - calm_from), fresh_n,
               (unsigned)max_gap, held_n);
        assert(calm_from >= 2197u && calm_from < 2197u + 80u);       /* from the step to 16x ... */
        assert(calm_to + 170u >= 6507u && calm_to < 6507u + 60u);    /* ... to OK (the last redraw before it) */
        assert(key32 && key64 && keyvol);
        assert(key32 == 2 || key64 == 2 || keyvol == 2);   /* at least one key redraw fell inside a held window */
        /* twice a second: 4.3 s of 16x..64x is 8 text redraws, against about 40 redraws in all */
        assert(fresh_n >= 7u && fresh_n <= 9u && max_gap <= UI_CALM_TEXT_MS + 60u);
        assert(calm_n >= 3u * fresh_n && held_n == calm_n - fresh_n);
        if (tr) assert(sig_changes_fresh >= fresh_n - 1u);  /* each transcript refresh shows new lines */
        test_cwx_data = NULL;
        test_cwx_size = 0u;
    }

    synth_frames = 0u;
    time_limit_ms = 6000u;
    key_script = NULL;
    stub_keys_reset();
    strict = 1;
    puts("[OK] calmer text: at 16x, 32x and 64x the time readout and the transcript lines are redrawn every 500 ms, "
         "a key (speed step, VOL) still redraws at once, below 16x every redraw refreshes the text");
}

static key_id_t mp3_back_on_end(unsigned ms)
{
    (void)ms;
    return ended ? KEY_BACK : KEY_NONE;
}

static key_id_t mp3_back_at_350ms(unsigned ms)
{
    return (ms >= 350u && ms < 420u) ? KEY_BACK : KEY_NONE;
}

static key_id_t mp3_jump_fwd_once(unsigned ms)
{
    return (ms >= 400u && ms < 460u) ? KEY_RIGHT : KEY_NONE;
}

static key_id_t mp3_scrub_2x_to_end(unsigned ms)
{
    /* Hold RIGHT 100..520 ms (-> 2x audible WSOLA scrub all the way to EOF) */
    return (ms >= 100u && ms < 520u) ? KEY_RIGHT : KEY_NONE;
}

static key_id_t mp3_scrub_8x_to_end(unsigned ms)
{
    /* Hold RIGHT 100..520 ms (-> 2x), tap RIGHT 600..660 ms (-> 4x), tap RIGHT 750..810 ms (-> 8x to EOF) */
    if (ms >= 100u && ms < 520u) return KEY_RIGHT;
    if (ms >= 600u && ms < 660u) return KEY_RIGHT;
    if (ms >= 750u && ms < 810u) return KEY_RIGHT;
    return KEY_NONE;
}

static key_id_t mp3_scrub_64x_to_end(unsigned ms)
{
    /* Hold RIGHT 40..3600 ms to step 1x -> 2x -> 4x -> 8x -> 16x -> 32x -> 64x silent scrub */
    return (ms >= 40u && ms < 3600u) ? KEY_RIGHT : KEY_NONE;
}

static key_id_t mp3_coarse_scrub_600s_immediate_back(unsigned ms)
{
    /* Step to 64x (40..3600 ms), silent-scrub at 64x until ~12,200 ms (~600 s nominal / ~6.00 MB physical),
     * press OK to return to 1x audible coarse epoch, then exit via BACK at 12,420 ms before background catch-up */
    if (ms >= 40u    && ms < 3600u)  return KEY_RIGHT;
    if (ms >= 12200u && ms < 12260u) return KEY_ENTER;
    if (ms >= 12420u && ms < 12490u) return KEY_BACK;
    return KEY_NONE;
}

static key_id_t mp3_coarse_scrub_600s_catchup_1x(unsigned ms)
{
    /* Step to 64x (40..3600 ms), silent-scrub to ~600 s nominal, press OK at 12,200 ms, then continue 1x audible
     * playback across incremental background catch-up until BACK at 24,500 ms */
    if (ms >= 40u    && ms < 3600u)  return KEY_RIGHT;
    if (ms >= 12200u && ms < 12260u) return KEY_ENTER;
    if (ms >= 24500u && ms < 24580u) return KEY_BACK;
    return KEY_NONE;
}

static key_id_t mp3_coarse_backjump_behind_highwater(unsigned ms)
{
    /* 1) Step to 64x (40..3600 ms), silent-scrub to ~600 s nominal (~6.00 MB), OK at 12,200 ms -> coarse epoch 1.
     * 2) Tap RIGHT (+10 s jump) at 12,400 ms so cur_frame_off advances ~20 KiB ahead of ~6.00 MB.
     * 3) Play 1x until 15,750 ms so incremental catch-up advances max_indexed_off PAST ~6.005 MB while still behind
     *    cur_frame_off (~6.026 MB).
     * 4) Tap LEFT twice (-10 s at 15,750 ms and -10 s at 15,920 ms = -20 s net!) placing cur_frame_off (~5.986 MB)
     *    BEHIND max_indexed_off!
     * 5) Tap OK (Pause) at 16,100 ms to force synchronous catch-up resolution, then BACK at 16,300 ms. */
    if (ms >= 40u    && ms < 3600u)  return KEY_RIGHT;
    if (ms >= 12200u && ms < 12260u) return KEY_ENTER;
    if (ms >= 12400u && ms < 12460u) return KEY_RIGHT;
    if (ms >= 15750u && ms < 15810u) return KEY_LEFT;
    if (ms >= 15920u && ms < 15980u) return KEY_LEFT;
    if (ms >= 16100u && ms < 16160u) return KEY_ENTER;
    if (ms >= 16300u && ms < 16380u) return KEY_BACK;
    return KEY_NONE;
}

static unsigned g_coarse_saw_uncal;
static unsigned g_coarse_saw_cal_after_ok;
static uint32_t g_coarse_min_cal_pos_after_ok;

static void mp3_coarse_tick_probe(uint32_t tick_ms)
{
    if (tick_ms < 12300u || g_tick_model->play_scrub_speed != 0) {
        return;
    }
    if (!openfw_player_pos_calibrated()) {
        g_coarse_saw_uncal++;
    } else {
        g_coarse_saw_cal_after_ok++;
        if (g_tick_model->play_pos_sec < g_coarse_min_cal_pos_after_ok) {
            g_coarse_min_cal_pos_after_ok = g_tick_model->play_pos_sec;
        }
    }
}

static void mp3_coarse_fail_catchup_tick(uint32_t tick_ms)
{
    if (tick_ms >= 12300u && g_tick_model && g_tick_model->play_scrub_speed == 0 &&
        !openfw_player_pos_calibrated()) {
        fail_payload_reads = 1;
    }
}

static key_id_t mp3_nav_keys(unsigned ms)
{
    /* 1) Pause at 300..420 ms, 2) Unpause at 500..540 ms, 3) +10s tap at 700..760 ms,
     * 4) Hold RIGHT at 1000..1500 ms (2x WSOLA), 5) OK back to 1x at 1700..1740 ms,
     * 6) Hold LEFT at 1900..2400 ms (-1x WSOLA), 7) BACK exit at 2650..2750 ms */
    if (ms >= 300u  && ms < 360u)  return KEY_ENTER;
    if (ms >= 500u  && ms < 560u)  return KEY_ENTER;
    if (ms >= 700u  && ms < 760u)  return KEY_RIGHT;
    if (ms >= 1000u && ms < 1450u) return KEY_RIGHT;
    if (ms >= 1700u && ms < 1760u) return KEY_ENTER;
    if (ms >= 1900u && ms < 2350u) return KEY_LEFT;
    if (ms >= 2650u && ms < 2750u) return KEY_BACK;
    return KEY_NONE;
}

static void test_mp3_playback_and_features(void)
{
    exfat_vol_t vol = {0};

    /* 1. Raw 16 kHz mono MP3: complete DMA drain, 512B-aligned reads, non-silent sine output */
    strict = 0;
    track_pcm = 1;
    heard_n = 0;
    test_wav_path = "/record/clip.mp3";
    test_cwx_path = "/record/clip.cwx";
    memcpy(recording, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
    file_size = (unsigned)sizeof(g_test_mp3_16k_mono);
    now_ms = submitted = consumed = gaps = head = count = flush_calls = 0;
    unaligned_reads_after_first = pcm_read_idx = 0;
    ended = 0;
    key_script = mp3_back_on_end;
    stub_keys_reset();
    time_limit_ms = 6000u;

    assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", NULL) == 0);
    key_script = NULL;
    stub_keys_reset();
    assert(openfw_player_audio_started() == 1);
    assert(consumed == 12u * 576u);
    assert(heard_n == 12u * 576u);
    assert(unaligned_reads_after_first == 0u);
    int32_t peak = 0;
    {
        static mp3_dec_t     ref_dec;
        static mp3_scratch_t ref_scr;
        static int16_t       ref_pcm[12u * 576u];
        mp3_dec_init(&ref_dec);
        unsigned ref_n = 0u, off = 0u;
        while (off < sizeof(g_test_mp3_16k_mono)) {
            mp3_frame_info_t fi;
            int n = mp3_decode_frame(&ref_dec, &ref_scr, g_test_mp3_16k_mono + off,
                                     (int)(sizeof(g_test_mp3_16k_mono) - off),
                                     ref_pcm + ref_n, &fi);
            assert(n == 576 && fi.frame_bytes == 144);
            ref_n += (unsigned)n;
            off   += (unsigned)fi.frame_bytes;
        }
        assert(ref_n == heard_n);
        for (unsigned i = 0; i < heard_n; i++) {
            assert(heard_l[i] == ref_pcm[i] && heard_r[i] == ref_pcm[i]);
            int32_t a = (heard_l[i] < 0) ? -(int32_t)heard_l[i] : (int32_t)heard_l[i];
            if (a > peak) peak = a;
        }
    }
    assert(peak > 3500 && peak < 4500);

    /* 2. ID3v2 header (with 1024 B embedded tag) + .cwx transcript + .autoplay advance */
    uint32_t tag_payload = 1024u;
    memset(recording, 0, 10u + tag_payload);
    recording[0] = 'I'; recording[1] = 'D'; recording[2] = '3';
    recording[3] = 3u;  recording[4] = 0u;  recording[5] = 0u;
    recording[6] = 0u;  recording[7] = 0u;
    recording[8] = (uint8_t)((tag_payload >> 7) & 0x7Fu);
    recording[9] = (uint8_t)(tag_payload & 0x7Fu);
    memcpy(recording + 10u + tag_payload, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
    file_size = (unsigned)(10u + tag_payload + sizeof(g_test_mp3_16k_mono));

    /* Minimal valid 0-word CWX1 summary header (64 B) paired with clip.mp3 */
    uint8_t mini_cwx[64];
    memset(mini_cwx, 0, sizeof(mini_cwx));
    memcpy(mini_cwx, "CWX1", 4u);
    mini_cwx[4]  = 1u;
    mini_cwx[16] = 64u;
    mini_cwx[20] = 64u;
    mini_cwx[28] = 64u;
    test_cwx_data = mini_cwx;
    test_cwx_size = (uint32_t)sizeof(mini_cwx);

    ui_model_t m;
    memset(&m, 0, sizeof(m));
    ui_settings_defaults(&m.cfg);
    m.play_has_next = 1u;
    m.play_autoplay = 1u;
    now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
    ended = 0;
    assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
    assert(m.play_has_transcript == 2);
    assert(consumed == 12u * 576u);
    assert(m.play_file.resume_sec == 0u);
    test_cwx_data = NULL;
    test_cwx_size = 0u;

    /* 3. Multi-second MP3 (13 s): pause/resume, +10s jump, 2x/-1x WSOLA speed dial, resume save */
    unsigned blocks = 30u; /* 30 * 0.432 s = 12.96 s, 51,840 B <= sizeof(recording) */
    assert(blocks * sizeof(g_test_mp3_16k_mono) <= sizeof(recording));
    for (unsigned b = 0; b < blocks; b++) {
        memcpy(recording + b * sizeof(g_test_mp3_16k_mono), g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
    }
    file_size = (unsigned)(blocks * sizeof(g_test_mp3_16k_mono));
    memset(&m, 0, sizeof(m));
    ui_settings_defaults(&m.cfg);
    now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = rlog_n = 0;
    max_scrub_speed = 0;
    ended = 0;
    time_limit_ms = 10000u;
    key_script = mp3_nav_keys;
    stub_keys_reset();
    assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
    assert(openfw_player_audio_started() == 1);
    assert(max_scrub_speed >= 2);
    assert(m.play_file.resume_sec >= 9u); /* started at 0, jumped +10s, scrubbed, saved resume_sec */

    /* 4. Corrupt / non-MP3 file cleanly rejected without crash */
    memset(recording, 0x5Au, 256u);
    file_size = 256u;
    key_script = NULL;
    stub_keys_reset();
    now_ms = submitted = consumed = head = count = 0;
    ended = 0;
    assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
    assert(openfw_player_audio_started() == 0);

    /* 5. LAME/Xing gapless VBR playback: exact 2,500 sample count & <= 1 LSB vs ffmpeg mp3float */
    memcpy(recording, g_test_mp3_16k_vbr_lame, sizeof(g_test_mp3_16k_vbr_lame));
    file_size = (unsigned)sizeof(g_test_mp3_16k_vbr_lame);
    memset(&m, 0, sizeof(m));
    ui_settings_defaults(&m.cfg);
    now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
    ended = 0;
    key_script = mp3_back_on_end;
    stub_keys_reset();
    assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
    assert(consumed == 2500u && heard_n == 2500u);
    for (size_t g = 0u; g < sizeof(g_test_mp3_16k_vbr_golden) / sizeof(g_test_mp3_16k_vbr_golden[0]); g++) {
        int diff = (int)heard_l[g_test_mp3_16k_vbr_golden[g].idx] - (int)g_test_mp3_16k_vbr_golden[g].val;
        if (diff < 0) diff = -diff;
        assert(diff <= 1);
    }

    /* 6. Pause/unpause sample continuity on MP3: zero lost or duplicated samples vs sequential decode */
    {
        unsigned p_blocks = 6u; /* 6 * 6,912 = 41,472 samples = 2.592 s */
        for (unsigned b = 0; b < p_blocks; b++) {
            memcpy(recording + b * sizeof(g_test_mp3_16k_mono), g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        }
        file_size = (unsigned)(p_blocks * sizeof(g_test_mp3_16k_mono));

        static int16_t seq_l[6u * 12u * 576u];
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_back_on_end;
        stub_keys_reset();
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(heard_n == p_blocks * 12u * 576u);
        memcpy(seq_l, heard_l, heard_n * sizeof(int16_t));

        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        reset_run(pause_resume_then_finish);
        track_pcm = 1;
        strict = 0;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(flush_calls >= 1u);
        assert(heard_n == p_blocks * 12u * 576u);
        for (unsigned i = 0; i < heard_n; i++) {
            int diff = (int)heard_l[i] - (int)seq_l[i];
            if (diff < 0) diff = -diff;
            assert(diff <= 2);
        }
    }

    /* 7. Mid-stream sample-rate/channel change (16 kHz mono -> 48 kHz stereo) must NOT trigger autoplay
     *    or wipe resume bookmark as if clean EOF occurred */
    {
        unsigned pre_blocks = 6u; /* ~2.59 s at 16 kHz mono */
        for (unsigned b = 0; b < pre_blocks; b++) {
            memcpy(recording + b * sizeof(g_test_mp3_16k_mono), g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        }
        uint32_t mix_off = (uint32_t)(pre_blocks * sizeof(g_test_mp3_16k_mono));
        memcpy(recording + mix_off, g_test_mp3_48k_stereo, sizeof(g_test_mp3_48k_stereo));
        /* Patch CBR byte span so prober's audio_bytes covers both sections without early byte clamp */
        file_size = mix_off + (unsigned)sizeof(g_test_mp3_48k_stereo);
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = NULL;
        stub_keys_reset();
        time_limit_ms = 8000u;
        int rc_mix = openfw_play_file_ui(&vol, "/record", "clip.mp3", &m);
        assert(rc_mix == 0); /* aborted on format mismatch, NOT PLAYER_RC_AUTO_NEXT! */
        assert(m.play_state != 2u);
        assert(m.play_file.resume_sec >= 2u);
    }

    /* 7. Four zero bytes mid-tail followed by valid audio frames MUST be treated as corruption (not clean EOF) */
    {
        unsigned pre_blocks = 5u;
        for (unsigned b = 0u; b < pre_blocks; b++) {
            memcpy(recording + b * sizeof(g_test_mp3_16k_mono), g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        }
        uint32_t z_off = (uint32_t)(pre_blocks * sizeof(g_test_mp3_16k_mono));
        memcpy(recording + z_off, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        memset(recording + z_off, 0u, 4u); /* overwrite 1 frame header with 4 zeros inside final 4096 B */
        file_size = z_off + (unsigned)sizeof(g_test_mp3_16k_mono);
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = NULL;
        stub_keys_reset();
        time_limit_ms = 8000u;
        int rc_z = openfw_play_file_ui(&vol, "/record", "clip.mp3", &m);
        assert(rc_z == 0); /* aborted on corrupt zeroed header, NOT PLAYER_RC_AUTO_NEXT! */
        assert(m.play_state != 2u);
        assert(m.play_file.resume_sec >= 2u);
    }

    /* 8. >64-frame CBR prefix (64 frames @ 64 kbps = 288 B) followed by 72 frames @ 32 kbps (144 B) plays ALL 136 frames */
    {
        /* Build a valid silent 16 kHz mono 64 kbps MPEG-2 frame (header FF F3 88 C4 -> 288 B) */
        uint8_t f64[288];
        memset(f64, 0u, sizeof(f64));
        f64[0] = 0xFFu; f64[1] = 0xF3u; f64[2] = 0x88u; f64[3] = 0xC4u;
        for (unsigned i = 0u; i < 64u; i++) {
            memcpy(recording + i * sizeof(f64), f64, sizeof(f64));
        }
        uint32_t tail_off = 64u * (uint32_t)sizeof(f64);
        for (unsigned b = 0u; b < 6u; b++) {
            memcpy(recording + tail_off + b * sizeof(g_test_mp3_16k_mono),
                   g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        }
        file_size = tail_off + 6u * (unsigned)sizeof(g_test_mp3_16k_mono);
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = NULL;
        stub_keys_reset();
        time_limit_ms = 12000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        assert(submitted == (64u + 72u) * 576u);

        /* 9. Resume recovery on underestimated untagged VBR (initial est 57,600 samples = 3.6 s < resume_sec = 4 s
         *    < real 78,336 samples = 4.896 s) walks headers cleanly and resumes at 4.000 s (64,000 samples) */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_file.resume_sec = 4u;
        m.play_has_next        = 1u;
        m.play_autoplay        = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = NULL;
        stub_keys_reset();
        time_limit_ms = 8000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        assert(submitted == (64u + 72u) * 576u - 4u * 16000u);
    }

    /* 10. +10s jump-forward on underestimated untagged VBR (64 frames @ 80 kbps = 360 B + 276 frames @ 16 kbps = 72 B;
     *     initial est ~4.28 s, real 12.24 s) lands at ~10.45 s and plays remaining ~1.79 s instead of premature End */
    {
        uint8_t f80[360];
        uint8_t f16[72];
        memset(f80, 0u, sizeof(f80));
        memset(f16, 0u, sizeof(f16));
        f80[0] = 0xFFu; f80[1] = 0xF3u; f80[2] = 0x98u; f80[3] = 0xC4u; /* 80 kbps 16 kHz mono -> 360 B */
        f16[0] = 0xFFu; f16[1] = 0xF3u; f16[2] = 0x28u; f16[3] = 0xC4u; /* 16 kbps 16 kHz mono -> 72 B */
        for (unsigned i = 0u; i < 64u; i++) {
            memcpy(recording + i * sizeof(f80), f80, sizeof(f80));
        }
        uint32_t off16 = 64u * (uint32_t)sizeof(f80);
        for (unsigned i = 0u; i < 276u; i++) {
            memcpy(recording + off16 + i * sizeof(f16), f16, sizeof(f16));
        }
        file_size = off16 + 276u * (unsigned)sizeof(f16);
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_jump_fwd_once;
        stub_keys_reset();
        time_limit_ms = 8000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        /* ~0.46s before jump (~7,360 samples) + ~1.78s after +10s jump (~28,480 samples) -> > 30,000 samples played */
        assert(submitted >= 30000u && now_ms >= 2000u);

        /* 10b. Forward 2x audible WSOLA scrub on the same underestimated VBR stream rebuilds sequential scrub
         *      compressed buffer across duration-extension header walks without read_error or skipped EOF */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_scrub_2x_to_end;
        stub_keys_reset();
        time_limit_ms = 10000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        assert(m.play_file.duration_known == 1u && m.play_file.duration_sec == 12u);

        /* 10c. Forward 8x scrub on the same underestimated untagged VBR stream extends past 4.28 s estimate
         *      all the way to verified 12.24 s physical EOF */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_scrub_8x_to_end;
        stub_keys_reset();
        time_limit_ms = 6000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        assert(m.play_file.duration_known == 1u && m.play_file.duration_sec == 12u);

        /* 10d. Mid-stream corruption encountered during +10s jump walk aborts cleanly (NOT End/PLAYER_RC_AUTO_NEXT) */
        memset(recording + off16 + 100u * sizeof(f16), 0x55u, sizeof(f16));
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_jump_fwd_once;
        stub_keys_reset();
        time_limit_ms = 6000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(m.play_state != 2u);

        /* 10e. Large (>4 MiB) untagged MP3 (35,000 frames x 144 B = 5,040,000 B = 1,260 s) silent-scrubbed at 64x
         *      reaches End cleanly without extending estimated duration indefinitely, and rejects corrupt physical tails */
        synth_mp3              = 1;
        synth_mp3_corrupt_tail = 0;
        file_size              = 35000u * 144u; /* 5,040,000 B > 4 MiB -> 1,260 s */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_scrub_64x_to_end;
        stub_keys_reset();
        time_limit_ms = 30000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        assert(m.play_file.duration_sec == 1260u);

        synth_mp3_corrupt_tail = 1;
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_scrub_64x_to_end;
        stub_keys_reset();
        time_limit_ms = 30000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(m.play_state != 2u);

        /* 10f. Large (>4 MiB) underestimated VBR bookmark recovery (64 x 360 B + 100,000 x 72 B = 7,223,040 B,
         *      prefix est ~722 s, real ~3,602 s): recovering a valid mid-file 1,800 s bookmark lands at 1,800 s
         *      by exact frame progression rather than near EOF */
        synth_mp3              = 2;
        synth_mp3_corrupt_tail = 0;
        file_size              = 64u * 360u + 100000u * 72u; /* 7,223,040 B */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_file.resume_sec = 1800u;
        m.play_has_next        = 1u;
        m.play_autoplay        = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_back_at_350ms;
        stub_keys_reset();
        time_limit_ms = 10000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(m.play_state != 2u);
        assert(m.play_pos_sec >= 1800u && m.play_pos_sec <= 1802u);
        assert(m.play_file.duration_sec >= 3580u && m.play_file.duration_sec <= 3610u);

        /* 10g. Bookmark BELOW an inaccurate prefix duration estimate on the same 7,223,040 B VBR file
         *      (600 s bookmark < ~722 s prefix estimate): resolves via verified frame progression to ~1.22 MB
         *      (frame ~16,666) instead of proportional coarse seek at ~6.00 MB (~2,991 s)! */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_file.resume_sec = 600u;
        m.play_has_next        = 1u;
        m.play_autoplay        = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        last_good_read_offset = 0ull;
        ended = 0;
        key_script = mp3_back_at_350ms;
        stub_keys_reset();
        time_limit_ms = 10000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(m.play_state != 2u);
        assert(m.play_pos_sec >= 600u && m.play_pos_sec <= 602u);
        /* Exact 600 s physical byte offset is 64*360 + (16666-64)*72 = 1,218,384 B (<< 6,000,000 B!) */
        assert(last_good_read_offset >= 1200000ull && last_good_read_offset <= 1250000ull);
        assert(m.play_file.duration_sec >= 3540u && m.play_file.duration_sec <= 3610u);

        /* 10h. Bookmarks saved after coarse seeking preserve the HEARD physical location (~2,991 s at ~6.00 MB,
         *      NOT the uncalibrated nominal ~600 s dial estimate!):
         *      (A) Immediate BACK right after returning to 1x from 64x silent scrub resolves resume_sec to ~2,991 s,
         *          and reopening that bookmark seeks right back to ~6.00 MB!
         *      (B) Continuing 1x playback resolves cur_epoch -> 0 incrementally with 0 DAC gaps while suppressing
         *          uncalibrated tick saves via openfw_player_pos_calibrated(). */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        last_good_read_offset = 0ull;
        ended = 0;
        key_script = mp3_coarse_scrub_600s_immediate_back;
        stub_keys_reset();
        time_limit_ms = 25000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(openfw_player_pos_calibrated() == 1);
        uint32_t saved_coarse_sec = m.play_file.resume_sec;
        assert(saved_coarse_sec >= 2850u && saved_coarse_sec <= 3150u);

        /* Reopen from saved_coarse_sec: startup progression walk lands right back at ~6.00 MB physical offset! */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_file.resume_sec = saved_coarse_sec;
        m.play_has_next        = 1u;
        m.play_autoplay        = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        last_good_read_offset = 0ull;
        ended = 0;
        key_script = mp3_back_at_350ms;
        stub_keys_reset();
        time_limit_ms = 12000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(m.play_pos_sec >= saved_coarse_sec && m.play_pos_sec <= saved_coarse_sec + 2u);
        assert(last_good_read_offset >= 5700000ull && last_good_read_offset <= 6300000ull);

        /* (B) Incremental 1x background catch-up: zero DAC gaps, zero premature nominal ~600 s calibrated ticks */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        m.play_tick_cb  = mp3_coarse_tick_probe;
        g_tick_model    = &m;
        g_coarse_saw_uncal            = 0u;
        g_coarse_saw_cal_after_ok     = 0u;
        g_coarse_min_cal_pos_after_ok = UINT32_MAX;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_coarse_scrub_600s_catchup_1x;
        stub_keys_reset();
        time_limit_ms = 30000u;
        slow_index_io = 1;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        slow_index_io = 0;
        printf("[MP3 seek] slow index reads: %u; reads draining DAC: %u\n", slow_index_reads, slow_index_starved);
        assert(slow_index_reads > 0u && slow_index_starved == 0u);
        assert(gaps == 0u);
        assert(g_coarse_saw_uncal > 0u);
        assert(g_coarse_saw_cal_after_ok > 0u);
        assert(g_coarse_min_cal_pos_after_ok >= 2850u);
        assert(m.play_file.resume_sec >= 2850u && m.play_file.resume_sec <= 3160u);

        /* (C) Backward jumps (-20 s net after +10 s + partial catch-up) placing playback BEHIND max_indexed_off,
         *     followed by Pause + Back: MUST resolve to the exact earlier physical position (~saved_coarse_sec - 7 s),
         *     NEVER max_indexed_off! */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = mp3_coarse_backjump_behind_highwater;
        stub_keys_reset();
        time_limit_ms = 25000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        assert(openfw_player_pos_calibrated() == 1);
        assert(m.play_state == 1u); /* paused */
        assert(m.play_file.resume_sec + 4u <= saved_coarse_sec &&
               m.play_file.resume_sec + 11u >= saved_coarse_sec);

        /* (D) Transient SD read error during coarse catch-up MUST retain the last calibrated heard position (~150..165 s),
         *     NEVER overwriting resume_sec with the uncalibrated nominal coarse time (~600+ s)! */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_file.resume_sec = 150u;
        m.play_has_next        = 1u;
        m.play_autoplay        = 1u;
        m.play_tick_cb         = mp3_coarse_fail_catchup_tick;
        g_tick_model           = &m;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        fail_payload_reads     = 0;
        ended = 0;
        key_script = mp3_coarse_scrub_600s_catchup_1x;
        stub_keys_reset();
        time_limit_ms = 25000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
        fail_payload_reads = 0;
        assert(openfw_player_pos_calibrated() == 0);
        assert(m.play_file.resume_sec >= 150u && m.play_file.resume_sec <= 170u);

        synth_mp3              = 0;
        synth_mp3_corrupt_tail = 0;
    }

    /* 11. Stale/under-reported Xing total_frames (30 frames advertised on an 84-frame physical stream)
     *     continues decoding all 84 physical frames instead of cutting off halfway */
    {
        uint8_t xhdr[144];
        memset(xhdr, 0u, sizeof(xhdr));
        xhdr[0] = 0xFFu; xhdr[1] = 0xF3u; xhdr[2] = 0x48u; xhdr[3] = 0xC4u;
        memcpy(&xhdr[13], "Xing", 4u);
        xhdr[20] = 0x01u; /* frames flag only */
        xhdr[24] = 30u;   /* falsely advertises 30 frames (>64 physical frames follow so probe doesn't hit EOF) */
        memcpy(recording, xhdr, sizeof(xhdr));
        for (unsigned b = 0u; b < 7u; b++) {
            memcpy(recording + sizeof(xhdr) + b * sizeof(g_test_mp3_16k_mono),
                   g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        }
        file_size = (unsigned)sizeof(xhdr) + 7u * (unsigned)sizeof(g_test_mp3_16k_mono); /* 84 playable frames */
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_has_next = 1u;
        m.play_autoplay = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = NULL;
        stub_keys_reset();
        time_limit_ms = 8000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        assert(submitted == 84u * 576u);

        /* 12. >64-frame LAME gapless stream (84 frames, enc_delay=576 -> lead_skip=1105, enc_pad=1728 -> tail_trim=1199,
         *     exact net = 84*576 - 1105 - 1199 = 46,080 samples = 2.880 s): triggering EOF header walk via +10s jump or
         *     resume recovery preserves gapless tail_trim instead of expanding exact total_samples to 47,279 */
        memset(xhdr, 0u, sizeof(xhdr));
        xhdr[0] = 0xFFu; xhdr[1] = 0xF3u; xhdr[2] = 0x48u; xhdr[3] = 0xC4u;
        memcpy(&xhdr[13], "Xing", 4u);
        xhdr[20] = 0x01u;
        xhdr[24] = 84u; /* accurate 84 audio frames (>64 so initial probe keeps duration_exact=0) */
        memcpy(&xhdr[25], "LAME3.100", 9u);
        /* 24-bit [enc_delay=576 (0x240) | enc_pad=1728 (0x6C0)] at p+21..23 -> bytes 46..48 */
        xhdr[46] = 0x24u;
        xhdr[47] = 0x06u;
        xhdr[48] = 0xC0u;
        memcpy(recording, xhdr, sizeof(xhdr));
        memset(&m, 0, sizeof(m));
        ui_settings_defaults(&m.cfg);
        m.play_file.resume_sec = 4u; /* > 2.88 s -> triggers startup EOF header walk, resets to 0, plays exact 46,080 samples */
        m.play_has_next        = 1u;
        m.play_autoplay        = 1u;
        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        key_script = NULL;
        stub_keys_reset();
        time_limit_ms = 8000u;
        assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
        assert(submitted == 84u * 576u - 1105u - 1199u);
        /* Bug #6: >64-frame Xing declared_frames stream starts with duration_exact=0, then upgrades
         * duration_known -> 1 once physical EOF matches declared_frames! */
        assert(m.play_file.duration_known == 1u);

        /* 13. Bug #3 & Bug #6b: Flat Xing TOC reverse WSOLA scrub below epoch_origin_fidx extends epoch backward
         *     via verified physical frame chain instead of looping at the flat TOC bucket, and rewinding back
         *     to 0:00 resets approx_seek_used so playing to EOF upgrades duration_known -> 1. */
        {
            /* 38 blocks * 12 frames = 456 frames (16.416 s at 16 kHz, 576 spf, 144 B/frame = 65,808 B <= recording[]) */
            uint8_t xtoc[144];
            memset(xtoc, 0u, sizeof(xtoc));
            xtoc[0] = 0xFFu; xtoc[1] = 0xF3u; xtoc[2] = 0x48u; xtoc[3] = 0xC4u;
            memcpy(&xtoc[13], "Xing", 4u);
            xtoc[20] = 0x03u; /* frames + TOC */
            xtoc[23] = 0x01u; xtoc[24] = 0xC8u; /* 456 frames */
            /* Quantized flat TOC bucket across 20%..85% -> all map to 224 (~87.5% byte offset = 57,600 B) */
            for (unsigned ti = 0u; ti < 100u; ti++) {
                xtoc[25u + ti] = (ti < 20u) ? (uint8_t)(ti * 2u) : ((ti <= 85u) ? 224u : (uint8_t)(224u + (ti - 85u) * 2u));
            }
            file_size = (unsigned)sizeof(xtoc) + 38u * (unsigned)sizeof(g_test_mp3_16k_mono);
            assert(file_size <= sizeof(recording));
            memcpy(recording, xtoc, sizeof(xtoc));
            for (unsigned b = 0u; b < 38u; b++) {
                memcpy(recording + sizeof(xtoc) + b * sizeof(g_test_mp3_16k_mono),
                       g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
            }
            uint64_t bucket_off = (uint64_t)sizeof(xtoc) + ((uint64_t)(file_size - sizeof(xtoc)) * 224ull) / 256ull;

            /* Tap RIGHT (+10 s -> ~61%, landing in flat TOC[61]=224 at ~bucket_off), then hold LEFT (220..1200 ms ->
             * -1x/-2x reverse WSOLA scrub below epoch_origin_fidx inside flat TOC=224!), then OK + BACK */
            static const press_t p_flat_toc[] = {
                { KEY_RIGHT,  100u,  150u },
                { KEY_LEFT,   220u, 1200u },
                { KEY_ENTER, 1260u, 1310u },
                { KEY_BACK,  1400u, 1460u },
            };
            memset(&m, 0, sizeof(m));
            ui_settings_defaults(&m.cfg);
            last_good_read_offset = 0ull;
            run_presses(p_flat_toc, 4u);
            time_limit_ms = 8000u;
            assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == 0);
            assert(last_good_read_offset + 2500ull < bucket_off);

            /* Tap RIGHT (+10 s -> approx_seek_used=1), then tap LEFT twice (-> 0:00, cur_epoch==0 -> approx_seek_used=0),
             * then play to EOF -> duration_known must upgrade to 1! */
            static const press_t p_seek_zero[] = {
                { KEY_RIGHT,  60u, 110u },
                { KEY_LEFT,  180u, 230u },
                { KEY_LEFT,  300u, 350u },
            };
            memset(&m, 0, sizeof(m));
            ui_settings_defaults(&m.cfg);
            m.play_has_next = 1u;
            m.play_autoplay = 1u;
            run_presses(p_seek_zero, 3u);
            time_limit_ms = 25000u;
            assert(openfw_play_file_ui(&vol, "/record", "clip.mp3", &m) == PLAYER_RC_AUTO_NEXT);
            assert(m.play_file.duration_known == 1u);
        }
    }

    test_wav_path = NULL;
    test_cwx_path = NULL;
    track_pcm = 0;
    strict = 1;
    time_limit_ms = 6000u;
    puts("[OK] MP3 playback: 16 kHz mono decode, LAME gapless VBR, 0-loss pause/resume, mid-stream format guard, .cwx, .autoplay, WSOLA scrub");
}

static void test_m4a_playback_and_chapters(void)
{
    exfat_vol_t vol = {0};
    strict = 0;

    /* 1. Full end-to-end 3-chapter .m4b playback: exact sample count, live chapter tag "3/3" at EOF, non-silent sine */
    {
        assert(sizeof(g_test_m4b_16k_3chap) <= sizeof(recording));
        memcpy(recording, g_test_m4b_16k_3chap, sizeof(g_test_m4b_16k_3chap));
        file_size     = (unsigned)sizeof(g_test_m4b_16k_3chap);
        test_wav_path = "/audiobooks/Author/Book/book.m4b";

        ui_model_t m = {0};
        ui_settings_defaults(&m.cfg);
        m.play_has_next  = 1u;
        m.play_autoplay  = 1u;
        m.play_item_idx  = 1u;
        m.play_item_total = 1u;

        now_ms = submitted = consumed = gaps = head = count = flush_calls = heard_n = 0;
        ended = 0;
        track_pcm = 1;
        key_script = NULL;
        stub_keys_reset();
        time_limit_ms = 10000u;

        assert(openfw_play_file_ui(&vol, "/audiobooks/Author/Book", "book.m4b", &m) == PLAYER_RC_AUTO_NEXT);
        assert(m.play_file.duration_known == 1u);
        assert(submitted >= 75000u && submitted <= 78000u);
        assert(strcmp(m.play_ctx_tag, "3/3") == 0);
        int16_t peak = 0;
        for (unsigned i = 2000u; i + 2000u < heard_n; i++) {
            int16_t v = heard_l[i] < 0 ? (int16_t)(-heard_l[i]) : heard_l[i];
            if (v > peak) peak = v;
        }
        assert(peak > 8000);
    }

    /* AAC scrub grains cross access-unit boundaries. The sine fixture never
     * approaches clipping, even after overlap-add; arbitrary IMDCT workspace
     * submitted as PCM produces rail-to-rail spikes. */
    {
        static const press_t p[] = { { KEY_RIGHT, 100u, 535u }, { KEY_BACK, 1850u, 1920u } };
        ui_model_t m = {0};
        ui_settings_defaults(&m.cfg);
        m.player_track_first = 1u;
        run_presses(p, 2u);
        track_pcm = 1;
        assert(openfw_play_file_ui(&vol, "/audiobooks/Author/Book", "book.m4b", &m) == 0);
        int peak = 0;
        for (unsigned i = 0; i < heard_n; i++) {
            int a = abs((int)heard_l[i]);
            if (a > peak) peak = a;
        }
        printf("    AAC audible scrub peak %d over %u frames\n", peak, heard_n);
        assert(max_scrub_speed == 2 && heard_n > 16000u && peak < 31000);
    }

    /* 2. Embedded chapter navigation in track_first mode:
     *    - RIGHT tap jumps Chapter 1 (0.0 s) -> Chapter 2 (~3.5 s), tag becomes "2/3"
     *    - Immediate LEFT tap (< 3 s into Chapter 2) jumps back to Chapter 1 (0.0 s), tag becomes "1/3"
     *    - Play >= 3.1 s into Chapter 1, then LEFT tap restarts Chapter 1 (0.0 s) instead of exiting file! */
    {
        static const press_t p_chaps[] = {
            { KEY_RIGHT,  200u,  260u }, /* tap NEXT -> jump to Chapter 2 (~3.5 s, tag 2/3) */
            { KEY_LEFT,   600u,  660u }, /* < 3 s into Ch 2: tap PREV -> back to Chapter 1 (0.0 s, tag 1/3) */
            { KEY_LEFT,  3900u, 3960u }, /* > 3.2 s into Ch 1: tap PREV -> restart Ch 1 (0.0 s, stays in file!) */
            { KEY_RIGHT, 4200u, 4260u }, /* tap NEXT -> Chapter 2 (tag 2/3) */
            { KEY_BACK,  4500u, 4560u },
        };
        ui_model_t m = {0};
        ui_settings_defaults(&m.cfg);
        m.player_track_first = 1u;
        m.play_has_prev      = 1u;
        m.play_has_next      = 1u;
        m.play_item_idx      = 1u;
        m.play_item_total    = 1u;

        run_presses(p_chaps, 5u);
        time_limit_ms = 10000u;
        assert(openfw_play_file_ui(&vol, "/audiobooks/Author/Book", "book.m4b", &m) == 0);
        assert(strcmp(m.play_ctx_tag, "2/3") == 0);
        assert(m.play_pos_sec >= 3u && m.play_pos_sec <= 4u);
    }

    /* 3. 22.05 kHz stereo .m4a music track with WSOLA 2x audible scrub */
    {
        assert(sizeof(g_test_m4a_22k_stereo) <= sizeof(recording));
        memcpy(recording, g_test_m4a_22k_stereo, sizeof(g_test_m4a_22k_stereo));
        file_size     = (unsigned)sizeof(g_test_m4a_22k_stereo);
        test_wav_path = "/music/Artist/Album/track.m4a";

        static const press_t p_scrub[] = {
            { KEY_RIGHT,  50u, 450u }, /* hold >= 350 ms -> 2x WSOLA scrub */
            { KEY_BACK,  520u, 570u },
        };
        ui_model_t m = {0};
        ui_settings_defaults(&m.cfg);
        m.player_track_first = 1u;
        expected_rate = 22050u;
        run_presses(p_scrub, 2u);
        time_limit_ms = 6000u;
        assert(openfw_play_file_ui(&vol, "/music/Artist/Album", "track.m4a", &m) == 0);
        expected_rate = 16000u;
        assert(max_scrub_speed == 2);
        assert(openfw_player_pos_calibrated() == 1);
    }

    test_wav_path = NULL;
    track_pcm     = 0;
    strict        = 1;
    time_limit_ms = 6000u;
    puts("[OK] M4A/M4B playback: 16 kHz 3-chapter .m4b, PREV/NEXT chapter skip & 3s restart, 22.05k stereo .m4a WSOLA scrub");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    test_key_gestures();
    test_track_first_and_cwx_key_gestures();
    for (channels = 1; channels <= 2; channels++) {
        uint32_t bytes = FRAMES * channels * 2;
        file_size = 44 + bytes;
        assert(!wav_build_header(recording, 16000, channels, 16, bytes));
        for (unsigned i = 0; i < FRAMES; i++) {
            for (unsigned ch = 0; ch < channels; ch++) {
                uint16_t s = (uint16_t)sample(i, ch);
                unsigned off = 44 + (i * channels + ch) * 2;
                recording[off] = (uint8_t)s;
                recording[off+1] = (uint8_t)(s >> 8);
            }
        }
        now_ms = submitted = consumed = gaps = head = count = flush_calls = 0;
        unaligned_reads_after_first = pcm_read_idx = 0;
        ended = 0;
        exfat_vol_t vol = {0};
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", NULL) == 2);
        assert(consumed == FRAMES && gaps == 0);
        assert(unaligned_reads_after_first == 0u);
    }
    puts("[OK] 16 kHz mono and stereo playback, 512B aligned SD reads, blocking display, complete DMA drain");
    test_audible_scrub();
    test_speed_dial_math();
    test_jump_target();
    test_volume_grid();
    test_scripted_keys(); /* uses the stereo fixture left by the loop above */
    test_pause_zero_loss_and_ima2048();
    test_scrub_pitch();
    test_autoplay();
    test_speed_dial();   /* replaces the fixture with a synthetic 2-minute file */
    test_dial_clicks();
    test_dial_autoplay();
    test_m4_player_loop_behaviors();
    test_m4_long_path_playback();
    test_zero_sample_and_first_block_error();
    test_pre_audio_exit_and_tick_gating();
    test_unplug_disarms_release_edge_keys();
    test_m6_phase3_player_regressions();
    test_jump();
    test_volume_overlay();
    test_slow_transcript();
    test_calm_text();
    test_mp3_playback_and_features();
    test_m4a_playback_and_chapters();
    return 0;
}
