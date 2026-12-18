/* BT=1 player on the headset route (src/player.c with OPENFW_BT_BLUEDROID, the real src/audio_out.c and
 * bt_port/hp_sink.c; hp_tx's app-side calls are faked over the ring). Built by `make test-bt-hp`.
 *
 * Silicon 2026-11-25 (docs/BT_A2DP_HP_SESSION.md): a 16 kHz mono file played to the headset sent 5-17 packets per
 * second with no real PCM, while the bench tone (16 kHz mono through the same aout -> ring -> x3 resampler -> SBC
 * path) sent none. The player never told audio_out its file was mono, so the ring was stereo: half the depth
 * (4096 frames = 256 ms instead of 512 ms) for twice the BTC resampler work. The app task (priority 1, below every
 * Bluetooth task) is not scheduled for a few hundred ms at a time under that load; the ring must cover those gaps.
 *
 * Model: the BTC consumer pulls packets of 8 SBC frames x 128 output frames at 48 kHz in real time on a virtual
 * clock; the app task is descheduled for STALL_MS once a second (at a UI tick). Checks: no packet without real PCM
 * between the first and the last real one, every source frame consumed, the ring is mono for a mono file and fed
 * without expansion; a stereo file keeps a stereo ring; the DAC route still expands mono.
 * Output mode Both (Settings -> Audio output): mono and stereo files with the headset connected (both outputs get
 * every frame, sample exact; the speaker never runs ahead of the headset; one volume = bt_vol, the headset at unity
 * under absolute volume) and not connected (speaker only, speaker volume); with the app task out 400 ms/s the speaker
 * runs dry and must drop its backlog (audio_out.c pump_dac resync) instead of holding the headset's ring.
 * SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw.h"
#include "openfw_player.h"
#include "openfw_wav.h"
#include "mp3_test_vec.h"
#include "m4a_test_vec.h"
#include "openfw_i18n_bt.h"
#include "audio_out.h"
#include "hp_sink.h"
#include "hp_tx.h"
#include "bt_hp.h"

enum {
    RATE = 16000,
    FRAMES = 3 * RATE,          /* 3 s file */
    RING_BYTES = 16384,         /* bt_port/bt_hp_bluedroid.c HP_RING_BYTES */
    CONN_RATE = 48000,
    PKT_FRAMES = 8 * 128,       /* fpp 8 x 128 PCM per SBC frame (48 kHz, 16 blocks, 8 subbands) */
    STALL_MS = 400,             /* app task descheduled once a second (silicon: 300-480 ms loop lags) */
    MAX_PKTS = 4096,
};

enum { TEST_AAC_AUS = 1024 };
static uint8_t recording[512u * (TEST_AAC_AUS + 1u)];
static int aac_dial;
static unsigned aac_missing, aac_active, aac_speeds;
static unsigned save_cost_ms, save_at_ms, save_waits, pending_pad;
static int saw_end_input, saw_refill;
static void aac_keys(void);
static unsigned channels, file_size, now_ms, time_limit_ms;
static int ended, stall_on;
static aout_route_t seen_route;
static uint16_t seen_gain;
static unsigned last_stall_ms;

/* ---- headset side: real ring, fake hp_tx (app-side calls only), consumer clocked on the virtual time ---- */
static hp_sink_t sink;
static int16_t ring[RING_BYTES / 2];
static hp_tx_t fake_tx;
static uint32_t pkt_credit;                    /* output frames owed to the consumer, x1000 */
static uint8_t pkt_real[MAX_PKTS];
static unsigned pkts, src_consumed;
static int16_t pull_buf[PKT_FRAMES * 2];
static unsigned hold_from, hold_until;
static unsigned book_delay, book_fail, book_reads;
static uint32_t book_hash;

uint32_t hp_tx_app_downstream_frames(const hp_tx_t *t)
{
    /* Exercise the live music tap once the first packets have left the ring. */
    if (!save_cost_ms) return 0u;
    unsigned latency = hp_tx_lat_ms(t) * 44100u / 1000u;
    return src_consumed < latency ? src_consumed : latency;
}
uint32_t hp_tx_app_queued_frames(const hp_tx_t *t) { (void)t; return hp_sink_queued(&sink); }
int hp_tx_app_is_busy(const hp_tx_t *t)
{
    (void)t;
    if (HP_LD(&sink.input_done)) saw_end_input = 1;
    if (HP_LD(&sink.refill_ms) == 16u) saw_refill = 1;
    return hp_sink_queued(&sink) > 0u;
}
void hp_tx_request_flush(hp_tx_t *t) { (void)t; hp_sink_flush(&sink); }
void hp_tx_request_drop(hp_tx_t *t) { (void)t; hp_sink_flush(&sink); }
static int bt_ready = 1;                     /* headset connected, stream OPEN / STARTED */
static int link_ready(void) { return bt_ready; }
static void link_start(void) { }
static const aout_bt_link_t k_link = { link_ready, link_start };

static void btc_run_ms(void)
{
    /* A link with no packet credits stops taking source frames. When it
     * recovers, the listener plays on at the regular rate. */
    if (now_ms >= hold_from && now_ms < hold_until) return;
    pkt_credit += CONN_RATE;                    /* 48 frames per ms, x1000 */
    while (pkt_credit >= PKT_FRAMES * 1000u) {
        pkt_credit -= PKT_FRAMES * 1000u;
        uint32_t real = 0;
        for (int f = 0; f < 8; f++) {
            uint32_t used = 0;
            uint32_t got = hp_sink_pull(&sink, pull_buf, 128, 2, &used);
            if (book_hash) {
                for (uint32_t j = 0; j < 2u * got; j++)
                    book_hash = (book_hash ^ (uint16_t)pull_buf[j]) * 16777619u;
            }
            if (aac_dial && now_ms >= 500u && now_ms < 8200u) {
                aac_missing += 128u - got;
                for (uint32_t j = 0; j < 2u * got; j++) aac_active += pull_buf[j] != 0;
            }
            if (save_cost_ms) {
                /* Include partial packets, excluding silence before the first
                 * real sample and after the last one. */
                if (got) {
                    if (src_consumed || real) aac_missing += pending_pad;
                    pending_pad = 0u;
                }
                pending_pad += 128u - got;
            }
            real += used;
        }
        src_consumed += real;
        assert(pkts < MAX_PKTS);
        pkt_real[pkts++] = real != 0u;
    }
}

/* Packets with no real PCM between the first and the last real one (hp_tx's pad_pkts mid-stream). */
static unsigned mid_pads(void)
{
    unsigned first = 0, last = 0, n = 0;
    while (first < pkts && !pkt_real[first]) first++;
    for (unsigned i = 0; i < pkts; i++) if (pkt_real[i]) last = i;
    for (unsigned i = first; i < last; i++) n += !pkt_real[i];
    return n;
}

/* ---- fake DAC (speaker route): 4 slots, mono expansion check ---- */
static unsigned dac_slots[AUDIO_DAC_QUEUE_SLOTS], dac_head, dac_count, dac_submitted, dac_consumed;
static unsigned dac_level, dac_starved_ms, dac_writes, max_skew, dac_next, dac_skipped, dac_small_mid;
static unsigned book_event, book_stage, book_pause_frame;
static int dac_running;
/* audio_dac_start() again mid-file (the player restarts the output at the heard position when the headset comes or
 * goes): the next write may go back; dac_restart_at is where it started (UINT_MAX: no restart write yet) */
static int dac_restart;
static int dac_flushed;   /* audio_dac_flush since the last write: the next write may go back (a pause's rewind) */
static unsigned dac_restart_at = ~0u, dac_starts;

/* The wired jack (PB11, keys_read_hp_detect): jack_raw is the pin; jack_on_at / jack_off_at switch it at that
 * virtual ms (a blip shorter than the player's 30 ms debounce must change nothing). The speaker amp: every switch-on
 * is counted, and also those while the jack is in or the route is the headset alone. */
static int jack_raw;
static unsigned jack_on_at = ~0u, jack_off_at = ~0u;
/* jack_glitch_until: the pin reads 0 before that virtual ms (a contact glitch the 30 ms debounce must hide).
 * jack_on_queued: the jack plugs once the headset's ring holds no more than that (after 1 s: the file's tail, which
 * nobody refills any more); jack_plug_ms is when. */
static unsigned jack_glitch_until, jack_on_queued, jack_plug_ms;
static unsigned pa_on_calls, pa_on_jack, pa_on_bt;
/* audio_dac_start: silicon busy-waits ~50 ms in it on the app task (mdelay) while the BTC consumer keeps pulling;
 * dac_start_cost_ms models that. Where (now, ring write index, headset reader) the last start happened. */
static unsigned dac_start_cost_ms, dac_start_ms, dac_start_wr, dac_start_src, dac_start_lvl;
/* the jack added mid-file: it must never run ahead of what the headset already took from the ring */
static unsigned jack_skew_from = ~0u, jack_ahead_max;
static uint32_t s_cur_rate = RATE;
static unsigned s_cur_frames = FRAMES;
static int      s_skip_sample_check = 0;

enum { BOOK_BLOCKS = 192, BOOK_SPB = 505 };
static int16_t book_pcm[BOOK_BLOCKS * BOOK_SPB * 2];
static int book_ima;
static int16_t sample(unsigned frame, unsigned ch)
{
    if (book_ima) return book_pcm[frame * channels + ch];
    return (int16_t)((int)(frame % 30000) * (ch ? -1 : 1));
}

static void advance(unsigned ms)
{
    for (unsigned i = 0; i < ms; i++) {
        now_ms++;
        if (aac_dial) aac_keys();
        assert(now_ms < time_limit_ms);
        if (now_ms == jack_on_at) jack_raw = 1;
        if (now_ms == jack_off_at) jack_raw = 0;
        if (jack_on_queued && now_ms > 1000u && hp_sink_queued(&sink) <= jack_on_queued) {
            jack_raw = 1;
            jack_plug_ms = now_ms;
            jack_on_queued = 0;
        }
        btc_run_ms();
        unsigned frames = (unsigned)(((uint64_t)now_ms * s_cur_rate) / 1000u -
                                     ((uint64_t)(now_ms - 1u) * s_cur_rate) / 1000u);
        if (dac_running && dac_next && dac_next < s_cur_frames && !dac_count) {
            dac_starved_ms++;                   /* the DAC ran dry mid-file (an audible gap on the speaker) */
        }
        while (frames && dac_count) {
            unsigned take = dac_slots[dac_head] < frames ? dac_slots[dac_head] : frames;
            dac_slots[dac_head] -= take;
            frames -= take;
            dac_consumed += take;
            if (!dac_slots[dac_head]) {
                dac_head = (dac_head + 1u) % AUDIO_DAC_QUEUE_SLOTS;
                dac_count--;
            }
        }
        if (dac_consumed && src_consumed && dac_next < s_cur_frames) {
            /* BOTH: the speaker must not run ahead of what the headset already took from the ring */
            unsigned skew = dac_consumed > src_consumed ? dac_consumed - src_consumed : 0u;
            if (skew > max_skew) max_skew = skew;
        }
        if (jack_skew_from != ~0u && dac_restart_at != ~0u && dac_consumed > jack_skew_from) {
            unsigned heard = dac_restart_at + (dac_consumed - jack_skew_from);   /* the jack's current frame */
            unsigned ahead = heard > src_consumed ? heard - src_consumed : 0u;
            if (ahead > jack_ahead_max) jack_ahead_max = ahead;
        }
    }
}

int audio_dac_start(uint32_t rate, uint8_t level)
{
    assert(rate == s_cur_rate);
    dac_level = level;
    dac_start_lvl = level;
    dac_running = 1;
    dac_restart = 1;
    dac_starts++;
    dac_start_ms = now_ms;
    dac_start_wr = sink.wr;
    dac_start_src = src_consumed;
    if (dac_start_cost_ms) {
        advance(dac_start_cost_ms);
    }
    return 0;
}
int audio_dac_can_write(void) { return dac_running && dac_count < AUDIO_DAC_QUEUE_SLOTS; }
int audio_dac_write_stereo(const int16_t *pcm, uint32_t frames)
{
    if (!dac_running || dac_count == AUDIO_DAC_QUEUE_SLOTS) return 0;
    if (frames > 1024u) frames = 1024u;
    /* BOTH may drop a backlog after the DAC ran dry (audio_out.c pump_dac): a forward jump, counted. After a restart
     * the first write may also go back (less than the sample period of 30000 frames) */
    unsigned at = dac_next;
    if (!s_skip_sample_check) {
        if (dac_restart && book_ima) {
            at = RATE;   /* the book resumes at 1 s, IMA samples are not a unique ramp */
        } else if (dac_restart || dac_flushed) {   /* a pause rewinds to the heard position and flushes (same DAC) */
            at = dac_next > 29999u ? dac_next - 29999u : 0u;
        }
        while (!book_ima && pcm[0] != sample(at, 0)) {
            assert(at < s_cur_frames);
            at++;
        }
        if (dac_restart) {
            dac_restart = 0;
            dac_restart_at = at;
        } else if (!dac_flushed) {
            dac_skipped += at - dac_next;
        }
        dac_flushed = 0;
        if (book_ima) assert(at + frames <= s_cur_frames);
        for (unsigned i = 0; i < frames; i++) {
            assert(pcm[2 * i] == sample(at + i, 0));
            assert(pcm[2 * i + 1] == sample(at + i, channels - 1));
        }
    } else {
        if (dac_restart) {
            dac_restart = 0;
            dac_restart_at = at;
        }
        dac_flushed = 0;
    }
    dac_next = at + frames;
    if (dac_count > 0u && frames < 512u && hp_sink_queued(&sink) > 0u) {
        dac_small_mid++;
    }
    dac_writes++;
    dac_slots[(dac_head + dac_count) % AUDIO_DAC_QUEUE_SLOTS] = frames;
    dac_count++;
    dac_submitted += frames;
    return (int)frames;
}
int audio_dac_is_busy(void) { return dac_count != 0; }
void audio_dac_flush(void) { dac_count = 0; dac_flushed = 1; }
uint32_t audio_dac_queued_frames(void)
{
    uint32_t q = 0;
    for (unsigned i = 0; i < dac_count; i++) q += dac_slots[(dac_head + i) % AUDIO_DAC_QUEUE_SLOTS];
    return q;
}
static int seen_dac_muted = 0;
void audio_dac_set_mute(int m)
{
    if (m && dac_count && book_stage == 1 && book_event <= 1) {
        book_pause_frame = dac_consumed < src_consumed ? dac_consumed : src_consumed;
    }
    seen_dac_muted = m;
}
void audio_dac_set_volume(uint8_t v, uint16_t d) { (void)d; dac_level = v; }
void audio_dac_stop(void) { dac_running = 0; dac_count = 0; }
void audio_pa_set(int on)
{
    if (on) {
        pa_on_calls++;
        pa_on_jack += jack_raw != 0;
        pa_on_bt += aout_route() == AOUT_ROUTE_BT;
    }
}

/* ---- headphones session: configurable keys, events & mute tracking ---- */
void bt_hp_poll(void) { }
int bt_hp_stop(void) { return 0; }
int bt_hp_active(void) { return 1; }
int bt_hp_stream_ready(void) { return bt_ready; }
static int pending_bt_key = BT_HP_KEY_NONE;
static uint32_t pending_bt_pev = 0u;
typedef struct { key_event_t q[8]; unsigned head, tail; } bt_dev_q_t;
static bt_dev_q_t dev_q;
static key_id_t dev_stable = KEY_NONE;
static int exit_on_eof = 1;
static void (*bt_tick_hook)(const ui_model_t *m) = NULL;
static void bt_push_dev_key(key_id_t k, uint8_t pressed)
{
    dev_stable = pressed ? k : KEY_NONE;
    if (dev_q.head - dev_q.tail < 8u) {
        dev_q.q[dev_q.head & 7u] = (key_event_t){ now_ms, k, pressed };
        dev_q.head++;
    }
}
static void bt_reset_dev_keys(void) { memset(&dev_q, 0, sizeof(dev_q)); dev_stable = KEY_NONE; }
int bt_hp_take_key(void) { int k = pending_bt_key; pending_bt_key = BT_HP_KEY_NONE; return k; }
uint32_t bt_hp_take_player_events(void) { uint32_t e = pending_bt_pev; pending_bt_pev = 0u; return e; }
void bt_hp_player_begin(void) { }
static uint8_t s_play_st = 0xFFu;    /* what the player told the headset (AVRCP playback status), 0xFF: never */
void bt_hp_set_play_state(uint8_t st) { s_play_st = st; }
static unsigned pause_restarts;
void bt_hp_pause_stream(void)
{
    assert(aout_is_bt() && HP_LD(&sink.mute) && !hp_sink_queued(&sink));
    pause_restarts++;
}
static uint8_t bt_vol31 = 18u;
static int abs_vol;
uint8_t bt_hp_vol31(void) { return bt_vol31; }
static unsigned bt_set_vol_calls;   /* the player wrote the headset's (saved) volume: only a VOL key may */
void bt_hp_set_vol31(uint8_t v) { bt_vol31 = v; bt_set_vol_calls++; }
int bt_hp_abs_vol(void) { return abs_vol; }
int bt_lowbatt_poll(uint32_t now) { (void)now; return 0; }
static uint32_t s_health_pause, s_health_play, s_health_play_hs, s_health_idle, s_health_idle_playing;
void bt_hp_health(uint32_t now, int ev, int hs)   /* src/main.c: the HH log line; counted here */
{
    (void)now;
    if (ev == 3) {
        s_health_idle++;                  /* a loop pass while paused / at the end: baselines only, no line */
        s_health_idle_playing += s_play_st == BT_HP_PLAY_PLAYING;
    } else if (ev == 1) {
        s_health_pause++;
    } else if (ev == 2) {
        s_health_play++;
        s_health_play_hs += hs ? 1u : 0u;
    }
}
static char s_tr[UI_BT_STR_COUNT][8];
const char *ui_tr_bt_lang(uint8_t lang, ui_bt_str_id_t id)   /* "BT<id>": the toasts below are checked by id */
{
    (void)lang;
    if ((unsigned)id >= UI_BT_STR_COUNT) return "";
    snprintf(s_tr[id], sizeof(s_tr[id]), "BT%u", (unsigned)id);
    return s_tr[id];
}
const char *ui_tr_bt(ui_bt_str_id_t id)
{
    return ui_tr_bt_lang(UI_LANG_EN, id);
}
static int toast_spk_only;   /* a render showed the "speaker only" toast */
static int toast_connected;  /* a render showed "Headset connected" (the file moved to the headset) */
static int saw_pause;        /* a render showed the file paused */
static int toast_pair_again; /* a render showed "Pair headset again" */
static int toast_jack_paused;   /* a render showed "Headphones out · paused" (the jack unplug pause) */
static int toast_disconnected;  /* a render showed "Headset disconnected" */

/* ---- file, UI, keys, board ---- */
static const char *s_bt_test_path = "/record/test.wav";
int exfat_find_path(const exfat_vol_t *vol, const char *path, exfat_entry_t *ent)
{
    (void)vol;
    if (strcmp(path, s_bt_test_path)) return -1;
    *ent = (exfat_entry_t){ .size = file_size };
    return 0;
}
int exfat_read_file(const exfat_vol_t *vol, const exfat_entry_t *ent, uint64_t offset, void *dst, uint32_t len,
                    uint32_t *got)
{
    (void)vol;
    assert(offset + len <= ent->size);
    if (book_ima) book_reads++;
    if (now_ms >= 1150u && now_ms < hold_until && aout_wav_running()) {
        /* During the hold the primary cursor is stopped on a full ring. */
        if (book_fail) {
            book_fail = 0;
            *got = 0;
            return -1;
        }
        if (book_delay) {
            advance(book_delay);
            book_delay = 0;
        }
    }
    memcpy(dst, recording + offset, len);
    *got = len;
    /* Each synthetic AAC block occupies one sector. Charge a decode to
     * each read, including the frame decoded for pre-roll during a seek. */
    advance((aac_dial || save_cost_ms) && offset >= 512u ? 16u : 1u);
    return 0;
}
static int screen_off;   /* pocket lock: the display is off (the player is "blind": VOL and OK act) */
int ui_poll_power_button(ui_screen_id_t screen, ui_model_t *m, uint32_t now)
{
    (void)screen; (void)m; (void)now;
    return !screen_off;
}
int ui_screen_is_off(void) { return screen_off; }
void ui_render_screen(ui_screen_id_t screen, const ui_model_t *m)
{
    assert(screen == UI_SCR_PLAYER);
    if (aac_dial && m->play_scrub_speed == 2) aac_speeds |= 1u;
    if (aac_dial && m->play_scrub_speed == 4) aac_speeds |= 2u;
    ended = m->play_state == 2;
    seen_route = aout_route();
    seen_gain = sink.gain_q15;
    if (strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_SPK_ONLY)) == 0) toast_spk_only = 1;
    if (strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_CONNECTED)) == 0) toast_connected = 1;
    if (strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_PAIR_AGAIN)) == 0) toast_pair_again = 1;
    if (strcmp(m->toast_msg, ui_tr_lang(m->cfg.lang, UI_STR_TOAST_HP_PAUSED)) == 0) toast_jack_paused = 1;
    if (strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_DISCONNECTED)) == 0) toast_disconnected = 1;
    if (m->play_state == 1u) saw_pause = 1;
    if (bt_tick_hook) bt_tick_hook(m);
    advance(2);
    if (stall_on && now_ms - last_stall_ms >= 1000u) {
        last_stall_ms = now_ms;
        advance(STALL_MS);   /* the app task is not scheduled: only the BTC consumer runs */
    }
}
void ui_dispatch_tick(void) { }
int  ui_dispatch_is_animating(void) { return 0; }
void ui_settings_defaults(ui_settings_t *cfg) { cfg->spk_vol = 18; }
void openfw_mmio_wfi(void) { advance(1); }
uint32_t millis(void) { return now_ms; }
void wdt_feed(void) { }
void mdelay(uint32_t ms) { advance(ms); }
int keys_read_rec_switch(void) { return exit_on_eof ? ended : 0; }
int keys_read_hp_detect(void) { return now_ms < jack_glitch_until ? 0 : jack_raw; }
uint16_t keys_read_adc(void) { return 0; }
key_id_t keys_decode(uint16_t raw) { (void)raw; return KEY_NONE; }
int keys_event_pending(void) { return dev_q.head != dev_q.tail; }
int keys_peek_event(key_event_t *out) {
    if (dev_q.head == dev_q.tail) return 0;
    if (out) *out = dev_q.q[dev_q.tail & 7u];
    return 1;
}
int keys_pop_event(key_event_t *out) {
    if (!keys_peek_event(out)) return 0;
    dev_q.tail++;
    return 1;
}
key_id_t keys_flush_events(void) { dev_q.tail = dev_q.head; return dev_stable; }
key_id_t keys_state(uint32_t *since_ms) { if (since_ms) *since_ms = 0; return dev_stable; }
int keys_take_resync(key_id_t *out_held) { if (out_held) *out_held = dev_stable; return 0; }
void lcd_set_rotation(int rotation) { (void)rotation; }
void pmu_poll_charge_manage(void) { }
pmu_chg_state_t pmu_get_charge_state(void) { return PMU_CHG_DISCHARGING; }
uint32_t pmu_read_vbat_mv(void) { return 4000; }
void rtc_get(rtc_datetime_t *dt) { *dt = (rtc_datetime_t){0}; }

static void make_file(unsigned ch)
{
    uint32_t bytes = FRAMES * ch * 2u;
    channels = ch;
    file_size = 44u + bytes;
    assert(!wav_build_header(recording, RATE, (uint16_t)ch, 16, bytes));
    for (unsigned i = 0; i < FRAMES; i++) {
        for (unsigned c = 0; c < ch; c++) {
            uint16_t s = (uint16_t)sample(i, c);
            unsigned off = 44u + (i * ch + c) * 2u;
            recording[off] = (uint8_t)s;
            recording[off + 1] = (uint8_t)(s >> 8);
        }
    }
}

static void play(aout_mode_t mode, unsigned ch, int stall)
{
    static ui_model_t m;
    exfat_vol_t vol = {0};
    make_file(ch);
    memset(&m, 0, sizeof(m));
    m.cfg.spk_vol = 10;                  /* != the headset's bt_vol (18 by default) */
    now_ms = 0;
    time_limit_ms = 60000;
    ended = 0;
    stall_on = stall;
    last_stall_ms = 0;
    pkts = src_consumed = pkt_credit = 0;
    dac_head = dac_count = dac_submitted = dac_consumed = 0;
    dac_level = dac_starved_ms = dac_writes = max_skew = dac_next = dac_skipped = dac_small_mid = 0;
    hp_sink_init(&sink, ring, sizeof(ring));
    hp_sink_set_out_rate(&sink, CONN_RATE);
    aout_bt_attach(&fake_tx, &sink, &k_link, 0);
    aout_set_mode(mode);
    assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 2);
    assert(ended);
    assert(m.play_bt_audio == ((mode != AOUT_MODE_SPEAKER && bt_ready) ? 1u : 0u));
    if (m.play_bt_audio) {
        assert(m.play_bt_vol == bt_vol31);
    }
    advance(50);   /* the encoder takes the last chunk */
    aout_set_src_channels(2u);
}

/* A headset that keeps absolute volume in its own 16 steps (multiples of 8 of 0..127) and reports the level it
 * set: round_down 0 rounds to the nearest step, 1 rounds down. Returns the bt_vol31 it reports for a level sent. */
static uint8_t headset_round(uint8_t v31, int round_down)
{
    unsigned v = (v31 * 127u + 15u) / 31u;
    unsigned q = round_down ? (v / 8u) * 8u : ((v + 4u) / 8u) * 8u;
    if (q > 127u) q = 127u;
    return (uint8_t)((q * 31u + 63u) / 127u);
}

/* VOL+ / VOL- against a rounding headset. Each key is answered by the headset's rounded report one redraw later;
 * the player must keep stepping from the level it sent (22 -> 25 -> 28 -> 31), not from the echo (21 -> 22 -> 21
 * forever), and must not show the echo as a change of its own. A report that really differs is still followed. */
static int bt_round_stage = 0;
static int bt_round_down = 0;
static uint32_t bt_round_key_ms = 0;
static void bt_round_hook(const ui_model_t *m)
{
    static const uint8_t up_path[] = { 22u, 25u, 28u, 31u };
    static uint8_t want = 0u;
    int st = bt_round_stage;
    if (st == 0) {
        if (m->play_state == 0u && m->play_pos_ms >= 300u) {
            pending_bt_key = BT_HP_KEY_VOL_UP;      /* 19 (60 %) -> 22 */
            want = up_path[0];
            bt_round_key_ms = now_ms;
            bt_round_stage = 1;
        }
        return;
    }
    if (st >= 1 && st <= 4) {                        /* the key went out: the headset answers with its rounding */
        assert(bt_vol31 == want && m->play_bt_vol == want && m->play_vol_hi == 1u);
        bt_vol31 = headset_round(want, bt_round_down);
        bt_round_stage = st + 10;
        return;
    }
    if (st >= 11 && st <= 14) {                      /* the echo: the player keeps the level it sent */
        assert(m->play_bt_vol == want && m->play_vol_hi == 1u);
        if (st < 14) {
            pending_bt_key = BT_HP_KEY_VOL_UP;
            want = up_path[st - 10];
            bt_round_key_ms = now_ms;
            bt_round_stage = st - 9;
        } else {
            pending_bt_key = BT_HP_KEY_VOL_DOWN;    /* 100 % -> 90 % */
            want = 28u;
            bt_round_key_ms = now_ms;
            bt_round_stage = 20;
        }
        return;
    }
    if (st == 20) {
        assert(bt_vol31 == 28u && m->play_bt_vol == 28u);
        if (now_ms - bt_round_key_ms >= 1000u) {
            bt_vol31 = headset_round(28u, bt_round_down);   /* a late echo: the same percent, 1 s after the key */
            bt_round_stage = 21;
        }
        return;
    }
    if (st == 21) {
        assert(m->play_bt_vol == 28u);
        if (now_ms - bt_round_key_ms >= PLAYER_VOL_SHOW_MS + 100u) {
            /* the overlay ran out 1.5 s after the key: the echo (less than 1 s ago) did not restart it */
            assert(m->play_vol_hi == 0u);
            bt_vol31 = 12u;                          /* the user turns the headset down to 40 %: followed, shown */
            bt_round_key_ms = now_ms;
            bt_round_stage = 22;
        }
        return;
    }
    if (st == 22) {
        assert(m->play_bt_vol == 12u && m->play_vol_hi == 1u);
        pending_bt_key = BT_HP_KEY_VOL_UP;          /* steps from the headset's own level: 12 -> 16 */
        bt_round_stage = 23;
        return;
    }
    if (st == 23) {
        assert(bt_vol31 == 16u && m->play_bt_vol == 16u);
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        bt_round_stage = 24;
    }
}

/* EOF on the headset, then the link drops, then Play: the play press starts the fallback (the speaker here: no
 * jack), from the start of the file, and says so. Before the output rework the press was refused ("Headset not
 * connected") and nothing played until the file was opened again. */
static int eof_guard_stage = 0;
static void eof_restart_guard_hook(const ui_model_t *m)
{
    if (eof_guard_stage == 0 && m->play_state == 2u) {
        bt_ready = 0;
        pending_bt_pev = BT_HP_PEV_LINK_LOST;
        bt_push_dev_key(KEY_ENTER, 1u);
        bt_push_dev_key(KEY_ENTER, 0u);
        eof_guard_stage = 1;
    } else if (eof_guard_stage == 1) {
        /* KEY_ENTER press just popped; wait one more pass for release */
        eof_guard_stage = 2;
    } else if (eof_guard_stage == 2) {
        assert(m->play_state == 0u);
        assert(aout_route() == AOUT_ROUTE_DAC);
        assert(strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_SPK_ONLY)) == 0);
        eof_guard_stage = 3;
    } else if (eof_guard_stage == 3 && m->play_state == 2u) {
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        eof_guard_stage = 4;
    }
}

/* Privacy rule: the link drops while the headset plays; for 3 s nobody presses a key: the file stays paused and the
 * DAC (the speaker) never starts. Then Play: the fallback starts at the heard position. via_detach: the session
 * stopped under the file (BT off, fault, low battery: aout_bt_attach(NULL)) instead of a link-lost event. */
static int priv_stage, priv_via_detach;
static unsigned priv_t0, priv_pos_ms;
static void privacy_hook(const ui_model_t *m)
{
    switch (priv_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            bt_ready = 0;
            if (priv_via_detach) {
                aout_bt_attach(NULL, NULL, NULL, 0);
            } else {
                pending_bt_pev = BT_HP_PEV_LINK_LOST;
            }
            priv_t0 = now_ms;
            priv_stage = 1;
        }
        break;
    case 1:
        assert(m->play_state == 1u);                          /* paused, not moved */
        assert(dac_starts == 0u && dac_submitted == 0u);       /* the speaker never ran */
        assert(aout_route() != AOUT_ROUTE_DAC && !toast_spk_only);
        assert(strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_DISCONNECTED)) == 0 || m->toast_msg[0] == '\0');
        if (now_ms - priv_t0 >= 3000u) {
            priv_pos_ms = m->play_pos_ms;
            bt_push_dev_key(KEY_ENTER, 1u);
            bt_push_dev_key(KEY_ENTER, 0u);
            priv_stage = 2;
        }
        break;
    case 2:
        priv_stage = 3;                                       /* the release */
        break;
    case 3:
        assert(m->play_state == 0u && aout_route() == AOUT_ROUTE_DAC);
        assert(strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_SPK_ONLY)) == 0);
        /* the position is kept: the speaker starts where the headset was last heard (the pause rewound to it) */
        assert(dac_restart_at != ~0u);
        assert(dac_restart_at + RATE / 1000u >= priv_pos_ms * (RATE / 1000u) &&
               dac_restart_at <= priv_pos_ms * (RATE / 1000u) + RATE / 1000u);
        priv_stage = 4;
        break;
    default:
        break;
    }
}

/* Headphones mode, a play press found no headset (main.c allowed the fallback): the speaker plays; the headset
 * connects at 1 s: the file moves to it, position kept, "Headset connected". */
static int move_stage, move_after;
static void move_to_headset_hook(const ui_model_t *m)
{
    if (move_stage == 0) {
        assert(aout_route() == AOUT_ROUTE_DAC && m->play_bt_audio == 0u);
        if (m->play_pos_ms >= 1000u) {
            bt_ready = 1;
            move_stage = 1;
        }
    } else if (move_stage == 1) {
        assert(aout_route() == AOUT_ROUTE_BT && m->play_bt_audio == 1u && m->play_state == 0u);
        assert(toast_connected);
        assert(!m->play_vol_hi);                 /* the move takes the headset's level: no volume overlay */
        move_stage = 2;
    } else if (move_stage == 2 && move_after < 20) {
        /* the passes after the move: the follow check must not count the level just taken as a headset change
         * (bt_seen is refreshed with the route, PLAYER_TAKE_ROUTE_VARS) */
        assert(!m->play_vol_hi);
        move_after++;
    }
}

/* Output Both: the link drops mid-file: the speaker goes on alone (no pause, no reopen); the headset comes back at
 * 2 s and joins again. both_pause: the user paused first; the link drops while paused; Play resumes on the speaker
 * (before: refused, "Headset not connected", until the file was opened again). */
static int both_stage, both_pause;
static void both_link_hook(const ui_model_t *m)
{
    switch (both_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            if (both_pause) {
                bt_push_dev_key(KEY_ENTER, 1u);
                bt_push_dev_key(KEY_ENTER, 0u);
                both_stage = 10;
            } else {
                bt_ready = 0;
                pending_bt_pev = BT_HP_PEV_LINK_LOST;
                both_stage = 1;
            }
        }
        break;
    case 10:
        both_stage = 11;
        break;
    case 11:
        assert(m->play_state == 1u);
        bt_ready = 0;
        pending_bt_pev = BT_HP_PEV_LINK_LOST;
        both_stage = 12;
        break;
    case 12:
        assert(m->play_state == 1u);                          /* the user's pause stays */
        bt_push_dev_key(KEY_ENTER, 1u);
        bt_push_dev_key(KEY_ENTER, 0u);
        both_stage = 13;
        break;
    case 13:
        both_stage = 1;
        break;
    case 1:
        assert(m->play_state == 0u && aout_route() == AOUT_ROUTE_DAC && m->play_bt_audio == 0u);
        assert(strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_SPK_ONLY)) == 0);
        if (m->play_pos_ms >= 2000u) {
            bt_ready = 1;
            both_stage = 2;
        }
        break;
    case 2:
        assert(m->play_state == 0u && aout_route() == AOUT_ROUTE_BOTH && toast_connected);
        both_stage = 3;
        break;
    default:
        break;
    }
}

/* Disconnected-headset guard on multi-chapter .m4b: tapping NEXT (ch 1 -> ch 2) or PREV (< 3 s into ch 2 -> ch 1)
 * while paused after BT link loss must refuse with "Headset not connected" and stay paused instead of unpausing
 * onto a dead route as an in-file chapter seek. */
static int m4b_disc_stage;
static unsigned m4b_disc_pos_ms;
static void m4b_disc_chap_hook(const ui_model_t *m)
{
    switch (m4b_disc_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 3700u) { /* inside chapter 2 (~3.5 s..4.2 s), < 3 s into ch 2 */
            assert(strcmp(m->play_ctx_tag, "2/3") == 0);
            bt_ready = 0;
            pending_bt_pev = BT_HP_PEV_LINK_LOST;
            m4b_disc_stage = 1;
        }
        break;
    case 1:
        assert(m->play_state == 1u);
        m4b_disc_pos_ms = m->play_pos_ms;
        bt_push_dev_key(KEY_RIGHT, 1u); /* TRACK_NEXT: ch 2 -> ch 3 (in-file chapter skip!) */
        bt_push_dev_key(KEY_RIGHT, 0u);
        m4b_disc_stage = 2;
        break;
    case 2:
        if (!keys_event_pending()) {
            assert(m->play_state == 1u && dac_starts == 0u);
            assert(strcmp(m->play_ctx_tag, "2/3") == 0);
            assert(m->play_pos_ms == m4b_disc_pos_ms);
            assert(strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_NOT_CONNECTED)) == 0);
            bt_push_dev_key(KEY_LEFT, 1u); /* TRACK_PREV (< 3 s into ch 2 -> ch 1 in-file chapter skip!) */
            bt_push_dev_key(KEY_LEFT, 0u);
            m4b_disc_stage = 3;
        }
        break;
    case 3:
        if (!keys_event_pending()) {
            assert(m->play_state == 1u && dac_starts == 0u);
            assert(strcmp(m->play_ctx_tag, "2/3") == 0);
            assert(m->play_pos_ms == m4b_disc_pos_ms);
            bt_push_dev_key(KEY_BACK, 1u);
            bt_push_dev_key(KEY_BACK, 0u);
            m4b_disc_stage = 4;
        }
        break;
    default:
        break;
    }
}

/* Pocket lock: display off, the headset link drops, OK pressed in the pocket: OK still acts (play/pause) but does not
 * start the speaker; the file stays paused and dark. Runs on the player's tick callback (no redraw while dark). */
static int pocket_stage;
static ui_model_t *pocket_m;
static unsigned pocket_t0;
static void pocket_tick(uint32_t now)
{
    const ui_model_t *m = pocket_m;
    switch (pocket_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            screen_off = 1;
            pocket_stage = 1;
        }
        break;
    case 1:
        bt_ready = 0;
        pending_bt_pev = BT_HP_PEV_LINK_LOST;
        pocket_stage = 2;
        break;
    case 2:
        if (m->play_state == 1u) {
            bt_push_dev_key(KEY_ENTER, 1u);
            bt_push_dev_key(KEY_ENTER, 0u);
            pocket_t0 = now;
            pocket_stage = 3;
        }
        break;
    case 3:
        assert(m->play_state == 1u && dac_starts == 0u && dac_submitted == 0u);
        if (now - pocket_t0 >= 500u) {
            screen_off = 0;                                   /* the display comes back (its keys are flushed) */
            pocket_stage = 4;
        }
        break;
    case 4:
        assert(m->play_state == 1u && dac_starts == 0u);
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        pocket_stage = 5;
        break;
    default:
        break;
    }
}

/* Privacy rule, headset keys: Headphones mode, the link drops while the headset plays (paused, route still BT: the
 * session is up and reconnecting), the display stays on. The headset sends AVRCP PLAY / PAUSE (resume on connect,
 * AVCTP before A2DP; or the user presses the headset during a stall): that is not a key on the device, so the speaker
 * never starts; only the device's own OK does (then the fallback runs). */
static int hs_stage, hs_key;
static unsigned hs_t0;
static void hs_key_hook(const ui_model_t *m)
{
    switch (hs_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            bt_ready = 0;
            pending_bt_pev = BT_HP_PEV_LINK_LOST;
            hs_stage = 1;
        }
        break;
    case 1:
        assert(m->play_state == 1u);
        pending_bt_key = hs_key;                              /* the headset's PLAY / PAUSE */
        hs_t0 = now_ms;
        hs_stage = 2;
        break;
    case 2:
        assert(m->play_state == 1u && dac_starts == 0u && dac_submitted == 0u);
        assert(!aout_fallback_ok() && aout_route() == AOUT_ROUTE_BT);
        if (pending_bt_key == BT_HP_KEY_NONE && now_ms - hs_t0 < 600u) {
            pending_bt_key = hs_key;                          /* pressed again, and again */
        }
        if (now_ms - hs_t0 >= 1000u) {
            bt_push_dev_key(KEY_BACK, 1u);
            bt_push_dev_key(KEY_BACK, 0u);
            hs_stage = 3;
        }
        break;
    default:
        break;
    }
}

/* Output Both, pocket lock: paused (display on), the link drops while paused, the display goes dark, OK in the
 * pocket: in Both the speaker is an output the user chose, so the pocket OK resumes the file on it, at the paused
 * position (before: refused with a toast nobody could see, until the display was woken). Runs on the tick callback. */
static int bpk_stage;
static ui_model_t *bpk_m;
static unsigned bpk_pos_ms, bpk_t0;
static void both_pocket_tick(uint32_t now)
{
    const ui_model_t *m = bpk_m;
    switch (bpk_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            bt_push_dev_key(KEY_ENTER, 1u);
            bt_push_dev_key(KEY_ENTER, 0u);
            bpk_stage = 1;
        }
        break;
    case 1:
        if (m->play_state == 1u && !keys_event_pending()) {
            bt_ready = 0;
            pending_bt_pev = BT_HP_PEV_LINK_LOST;
            screen_off = 1;
            bpk_t0 = now;
            bpk_stage = 2;
        }
        break;
    case 2:
        assert(m->play_state == 1u);
        if (now - bpk_t0 >= 200u) {
            bpk_pos_ms = m->play_pos_ms;
            dac_restart_at = ~0u;
            bt_push_dev_key(KEY_ENTER, 1u);
            bt_push_dev_key(KEY_ENTER, 0u);
            bpk_t0 = now;
            bpk_stage = 3;
        }
        break;
    case 3:
        if (m->play_state == 0u) {
            assert(aout_route() == AOUT_ROUTE_DAC);
            assert(dac_restart_at == ~0u || (dac_restart_at + RATE / 1000u >= bpk_pos_ms * (RATE / 1000u) &&
                                             dac_restart_at <= bpk_pos_ms * (RATE / 1000u) + RATE / 1000u));
            screen_off = 0;
            bpk_stage = 4;
        } else {
            assert(now - bpk_t0 < 500u);                      /* the pocket OK must resume */
        }
        break;
    case 4:
        if (dac_restart_at != ~0u) {
            assert(dac_restart_at + RATE / 1000u >= bpk_pos_ms * (RATE / 1000u) &&
                   dac_restart_at <= bpk_pos_ms * (RATE / 1000u) + RATE / 1000u);
            bpk_stage = 5;
        }
        break;
    default:
        break;
    }
}

/* Output Both, headphones mode stops under the playing file (low battery, BT off, fault: aout_bt_attach(NULL), no
 * link event): the speaker goes on from what it had heard. The frames the headset ring's tap still held for the DAC
 * go with the sink; without a rewind over them the speaker jumped ahead by up to the ring (8192 mono frames here). */
static int bdet_stage;
static unsigned bdet_heard;
static void both_detach_hook(const ui_model_t *m)
{
    switch (bdet_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            assert(aout_route() == AOUT_ROUTE_BOTH && hp_sink_tap_avail(&sink) > 0u);
            bt_ready = 0;
            bdet_heard = dac_consumed;                        /* what the speaker played so far */
            dac_restart_at = ~0u;
            aout_bt_attach(NULL, NULL, NULL, 0);
            bdet_stage = 1;
        }
        break;
    case 1:
        assert(m->play_state == 0u && aout_route() == AOUT_ROUTE_DAC);
        assert(strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_SPK_ONLY)) == 0);
        bdet_stage = 2;
        break;
    default:
        break;
    }
}

/* AVRCP PLAY / PAUSE semantics (field log 2026-12-03: a headset with a wear sensor sends PAUSE when taken off and
 * PLAY when put on; PAUSE taken as a toggle resumed a paused file "on its own"). PAUSE only pauses (twice in a row:
 * the second does nothing), PLAY resumes a paused file and pauses a playing one (one-button headsets). A headset that
 * registered our playback status sends RESUME for PLAY (bt_hp): it resumes too, but playing at 1x it does nothing,
 * also after the user resumed on the device while the headset was off (its put-on PLAY must not pause). The player
 * tells the headset its state (bt_hp_set_play_state): playing / paused, stopped once the file is left. Each stage
 * waits for the state the key before it made, then sends the next key. */
static int ws_stage;
static unsigned ws_pos, ws_t0;
static int ws_both;                      /* the jack in, output Headphones: route BOTH throughout */
static int ws_reg;                       /* the headset registered our playback status: PLAY arrives as RESUME */
#define WS_PLAY (ws_reg ? BT_HP_KEY_RESUME : BT_HP_KEY_PLAY)
static void ws_next(int key, int stage)
{
    pending_bt_key = key;
    ws_t0 = now_ms;
    ws_stage = stage;
}
/* the player shows `ps` and has told the headset `st` (the next pass after the key); within 200 ms */
static int ws_at(const ui_model_t *m, uint8_t ps, uint8_t st)
{
    if (m->play_state == ps && s_play_st == st) {
        return 1;
    }
    assert(now_ms - ws_t0 < 200u);
    return 0;
}
static void wear_sensor_hook(const ui_model_t *m)
{
    if (ws_both) {
        assert(aout_route() == AOUT_ROUTE_BOTH && pa_on_calls == 0u);
    } else {
        assert(aout_route() == AOUT_ROUTE_BT);
    }
    switch (ws_stage) {
    case 0:
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            assert(s_play_st == BT_HP_PLAY_PLAYING);
            ws_next(BT_HP_KEY_PAUSE, 1);                     /* taken off */
        }
        break;
    case 1:
        if (ws_at(m, 1u, BT_HP_PLAY_PAUSED)) {
            ws_pos = m->play_pos_ms;
            ws_next(BT_HP_KEY_PAUSE, 2);                     /* the sensor again (the field log's two PAUSEs) */
        }
        break;
    case 2:
        /* PAUSE while paused does nothing: still paused 300 ms later, the position held */
        assert(m->play_state == 1u && s_play_st == BT_HP_PLAY_PAUSED);
        if (now_ms - ws_t0 >= 300u) {
            assert(m->play_pos_ms == ws_pos && pending_bt_key == BT_HP_KEY_NONE);
            ws_next(WS_PLAY, 3);                             /* put on */
        }
        break;
    case 3:
        if (ws_at(m, 0u, BT_HP_PLAY_PLAYING)) {
            ws_next(BT_HP_KEY_NONE, 4);
        }
        break;
    case 4:
        assert(m->play_state == 0u);
        if (now_ms - ws_t0 >= 300u) {
            assert(m->play_pos_ms > ws_pos);                 /* resumed from where it paused */
            ws_next(WS_PLAY, 5);                             /* PLAY while playing: a one-button headset pauses */
        }
        break;
    case 5:
        if (ws_reg) {
            /* RESUME while playing: nothing (still playing 300 ms later) */
            assert(m->play_state == 0u && s_play_st == BT_HP_PLAY_PLAYING);
            if (now_ms - ws_t0 >= 300u) {
                ws_next(BT_HP_KEY_PAUSE, 9);                 /* taken off */
            }
        } else if (ws_at(m, 1u, BT_HP_PLAY_PAUSED)) {
            ws_next(BT_HP_KEY_PLAY, 6);                      /* PLAY while paused resumes */
        }
        break;
    case 6:
        if (ws_at(m, 0u, BT_HP_PLAY_PLAYING)) {
            ws_next(BT_HP_KEY_PAUSE, 7);                     /* taken off once more */
        }
        break;
    case 7:
        if (ws_at(m, 1u, BT_HP_PLAY_PAUSED)) {
            bt_push_dev_key(KEY_BACK, 1u);
            bt_push_dev_key(KEY_BACK, 0u);
            ws_stage = 8;
        }
        break;
    case 9:
        if (ws_at(m, 1u, BT_HP_PLAY_PAUSED)) {
            bt_push_dev_key(KEY_ENTER, 1u);                  /* the user resumes on the device, headset off */
            bt_push_dev_key(KEY_ENTER, 0u);
            ws_next(BT_HP_KEY_NONE, 10);
        }
        break;
    case 10:
        if (ws_at(m, 0u, BT_HP_PLAY_PLAYING)) {
            ws_next(BT_HP_KEY_RESUME, 11);                   /* put on: the sensor's PLAY although we play */
        }
        break;
    case 11:
        assert(m->play_state == 0u && s_play_st == BT_HP_PLAY_PLAYING);
        if (now_ms - ws_t0 >= 300u) {
            ws_next(BT_HP_KEY_PAUSE, 7);
        }
        break;
    default:
        break;
    }
}

static int run_file(ui_model_t *m, aout_mode_t mode, int ready, int fallback_ok);
static void jack_cleanup(void);
static void test_headset_play_pause(void)
{
    for (int run = 0; run < 4; run++) {
        int both = run & 1;
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = 12;
        jack_raw = both;
        ws_both = both;
        ws_reg = run >> 1;
        ws_stage = 0;
        s_play_st = 0xFFu;
        s_health_idle = s_health_idle_playing = 0u;
        bt_tick_hook = wear_sensor_hook;
        exit_on_eof = 0;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 0);
        assert(ws_stage == 8 && m.play_state == 1u && dac_starts == (unsigned)both && pa_on_calls == 0u);
        assert(s_play_st == BT_HP_PLAY_STOPPED);             /* the file left: nothing for the headset to resume */
        /* the paused stretches reached the HH hook as quiet passes (ev 3), never while playing */
        assert(s_health_idle > 0u && s_health_idle_playing == 0u);
        jack_cleanup();
    }
    puts("[OK] Headset PLAY / PAUSE (wear sensor: off PAUSE, on PLAY; headset alone and with the jack, route BOTH): "
         "PAUSE only pauses (a second PAUSE does nothing), PLAY resumes a paused file and pauses a playing one, RESUME "
         "(a headset that knows our state) never pauses, also after a resume on the device; the headset is told "
         "playing / paused / stopped; paused passes print no HH line");
}

/* One file, all state reset; returns openfw_play_file_ui's result. */
static int run_file(ui_model_t *m, aout_mode_t mode, int ready, int fallback_ok)
{
    exfat_vol_t vol = {0};
    now_ms = 0;
    time_limit_ms = 60000;
    ended = 0;
    stall_on = 0;
    toast_spk_only = toast_connected = saw_pause = 0;
    bt_reset_dev_keys();
    pending_bt_key = BT_HP_KEY_NONE;
    pending_bt_pev = 0u;
    pkts = src_consumed = pkt_credit = 0;
    dac_head = dac_count = dac_submitted = dac_consumed = 0;
    dac_level = dac_starved_ms = dac_writes = max_skew = dac_next = dac_skipped = dac_small_mid = 0;
    dac_running = dac_restart = 0;
    dac_restart_at = ~0u;
    dac_starts = 0;
    hp_sink_init(&sink, ring, sizeof(ring));
    hp_sink_set_out_rate(&sink, CONN_RATE);
    aout_bt_attach(&fake_tx, &sink, &k_link, 0);
    aout_set_mode(mode);
    aout_set_fallback_ok(fallback_ok);
    bt_ready = ready;
    pa_on_calls = pa_on_jack = pa_on_bt = 0;
    bt_set_vol_calls = 0;
    toast_jack_paused = toast_disconnected = 0;
    jack_skew_from = ~0u;
    jack_ahead_max = 0;
    return openfw_play_file_ui(&vol, "/record", "test.wav", m);
}

/* ---- output Headphones and the wired jack (user request 2026-12-02) ---- */
static void jack_cleanup(void)
{
    jack_raw = 0;
    jack_on_at = jack_off_at = ~0u;
    jack_glitch_until = jack_on_queued = 0;
    dac_start_cost_ms = 0;
    bt_tick_hook = NULL;
    exit_on_eof = 1;
    bt_ready = 1;
    abs_vol = 0;
    bt_vol31 = 18u;
    bt_set_vol_calls = 0;
    screen_off = 0;
    aout_bt_attach(&fake_tx, &sink, &k_link, 0);
    aout_set_src_channels(2u);
}

static void book_le32(unsigned off, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) recording[off + i] = (uint8_t)(v >> (8u * i));
}

/* Match the 16 kHz book's mono block geometry and 94-byte header.
 * The stereo fixture has no padding chunk. Both end inside a block. */
static void make_book(unsigned ch)
{
    channels = ch;
    unsigned ba = 256u * ch;
    unsigned data = ch == 1u ? 94u : 60u;
    s_cur_frames = BOOK_BLOCKS * BOOK_SPB - 131u;
    file_size = data + BOOK_BLOCKS * ba;
    memset(recording, 0, file_size);
    memcpy(recording, "RIFF", 4);
    book_le32(4, file_size - 8u);
    memcpy(recording + 8, "WAVEfmt ", 8);
    book_le32(16, 20u);
    book_le32(20, WAV_FMT_IMA_ADPCM | (ch << 16));
    book_le32(24, RATE);
    book_le32(28, RATE * ba / BOOK_SPB);
    book_le32(32, ba | (4u << 16));
    book_le32(36, 2u | (BOOK_SPB << 16));
    memcpy(recording + 40, "fact", 4);
    book_le32(44, 4u);
    book_le32(48, s_cur_frames);
    if (data > 60u) {
        memcpy(recording + 52, "JUNK", 4);
        book_le32(56, data - 68u);  /* exclude the JUNK and data headers */
    }
    memcpy(recording + data - 8u, "data", 4);
    book_le32(data - 4u, file_size - data);
    for (unsigned b = 0; b < BOOK_BLOCKS; b++) {
        unsigned off = data + ba * b;
        for (unsigned c = 0; c < ch; c++)
            book_le32(off + 4u * c, (b + c * 10000u) | (12u << 16));
        for (unsigned i = ch * 4u; i < ba; i++) recording[off + i] = (uint8_t)((i + b) & 0xBBu);
        assert(wav_decode_ima_adpcm_block(recording + off, ba, ch,
                                          book_pcm + b * BOOK_SPB * ch, BOOK_SPB) == BOOK_SPB);
    }
}

static int64_t book_now_us(void *ctx)
{
    (void)ctx;
    return UINT32_MAX - 500000ll + now_ms * 1000ll; /* cross the low-word wrap during startup */
}

static void book_hook(const ui_model_t *m)
{
    if (!book_stage && now_ms >= 1550u) {
        assert(aout_wav_running());
        if (book_event) {
            assert(dac_consumed > src_consumed + RATE && aout_wav_lead_ms() > 1000u);
        }
        book_stage++;
        if (book_event <= 1) {
            pending_bt_key = BT_HP_KEY_PAUSE;
        } else {
            bt_ready = 0;
            if (book_event == 2) pending_bt_pev = BT_HP_PEV_LINK_LOST;
            else if (book_event == 4) pending_bt_pev = BT_HP_PEV_STALLED;
            else aout_bt_attach(NULL, NULL, NULL, 0);
        }
    } else if (book_event <= 1 && book_stage == 1 && m->play_state == 1u) {
        assert(!aout_wav_running() && !dac_count && !hp_sink_queued(&sink));
        assert(m->play_pos_ms == book_pause_frame * 1000u / RATE);
        hold_until = 0;
        pending_bt_key = BT_HP_KEY_RESUME;
        book_stage++;
    }
}

static void test_wired_book(void)
{
    static ui_model_t m;
    fake_tx.ops.now_us = book_now_us;
    for (int ima = 0; ima <= 1; ima++) {
        for (unsigned ch = 1; ch <= 2; ch++) {
            book_ima = ima;
            if (ima) make_book(ch);
            else make_file(ch);
            uint32_t reference = 0;
            for (int stall = 0; stall <= 2; stall++) {
                memset(&m, 0, sizeof(m));
                unsigned start = ima ? RATE : 0u;   /* non-block-aligned seek */
                m.play_file.resume_sec = start / RATE;
                m.cfg.hp_vol = 12;
                jack_raw = 1;
                hold_from = stall == 2 ? 0 : 450;
                hold_until = stall ? 2175 : 0;
                book_delay = stall == 1 ? 95u : 0u;
                book_reads = 0;
                book_hash = 2166136261u;
                aout_stats_t before, after;
                aout_get_stats(&before);
                assert(run_file(&m, ch == 1 ? AOUT_MODE_HEADPHONES : AOUT_MODE_BOTH, 1, 0) == 2);
                aout_get_stats(&after);
                assert(ended && !saw_pause && !pa_on_calls && !aout_wav_running());
                assert(dac_restart_at == start && dac_next == s_cur_frames && !dac_skipped);
                assert(dac_consumed == s_cur_frames - start && !dac_starved_ms && !book_delay);
                assert(src_consumed == dac_consumed && !mid_pads());
                assert((after.wired_read_frames != before.wired_read_frames) == (stall != 0));
                /* One read per group of eight mono or four stereo blocks,
                 * plus the header and a possible partial final sector. */
                if (ima && !stall) assert(book_reads <= BOOK_BLOCKS * ch / 8u + 2u);
                if (!stall) reference = book_hash;
                else assert(book_hash == reference && max_skew > RATE);
                jack_cleanup();
            }
        }
    }
    book_hash = 0;
    for (unsigned torn = 0; torn <= 1; torn++) {
        book_ima = 1;
        make_book(2);
        memset(&m, 0, sizeof(m));
        m.cfg.hp_vol = 12;
        m.play_file.resume_sec = 1;
        m.play_autoplay = m.play_has_next = 1;
        jack_raw = 1;
        hold_from = 450;
        hold_until = 2175;
        if (torn) {
            /* Keep eleven bytes of the final stereo block. The eight-byte
             * header alone is legal, the incomplete stereo group is not. */
            file_size -= 512u - 11u;
        } else {
            book_fail = 1;
        }
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 0);
        assert(!book_fail && !ended && m.play_state != 2u && m.play_file.resume_sec > 0u);
        assert(!aout_wav_running() && !pa_on_calls);
        jack_cleanup();
    }
    /* A healthy pause stays fast. During trouble, pause rejoins at the
     * BT listener and requests a fresh stream. Link loss, session detach
     * and a watchdog stall keep DMA playing, even inside an IMA block. */
    for (book_event = 0; book_event <= 4; book_event++) {
        book_ima = book_event == 4;
        s_cur_frames = FRAMES;
        if (book_ima) make_book(1);
        else make_file(1);
        memset(&m, 0, sizeof(m));
        m.play_file.resume_sec = (uint32_t)book_ima;
        m.cfg.hp_vol = 12;
        jack_raw = 1;
        book_stage = pause_restarts = 0;
        hold_from = 450;
        hold_until = book_event ? 2175 : 0;
        bt_tick_hook = book_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 2);
        assert(ended && dac_next == s_cur_frames && !dac_skipped && !pa_on_calls);
        assert(pause_restarts == (book_event == 1));
        if (book_event <= 1) {
            assert(book_stage == 2 && saw_pause && src_consumed >= FRAMES);
            if (book_event) assert(src_consumed == FRAMES && dac_consumed > FRAMES + RATE);
            else assert(dac_consumed == FRAMES && src_consumed - FRAMES < PKT_FRAMES);
        } else {
            assert(book_stage == 1 && !saw_pause && dac_starts == 1 && !dac_starved_ms);
            assert(dac_consumed == s_cur_frames - (book_ima ? RATE : 0u) && toast_disconnected);
        }
        jack_cleanup();
    }
    book_ima = 0;
    s_cur_frames = FRAMES;
    hold_until = 0;
    /* A high-rate first packet can advance the BT reader farther than
     * the old tap resync threshold. The jack still starts at frame zero. */
    const uint32_t high[] = {96000u, 176400u, 192000u};
    for (unsigned i = 0; i < sizeof(high) / sizeof(high[0]); i++) {
        s_cur_rate = high[i];
        for (unsigned ch = 1; ch <= 2; ch++) {
            make_file(ch);
            assert(!wav_build_header(recording, s_cur_rate, (uint16_t)ch, 16, file_size - 44u));
            memset(&m, 0, sizeof(m));
            m.cfg.hp_vol = 12;
            jack_raw = 1;
            assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 2);
            assert(ended && !dac_restart_at && !dac_skipped && !dac_starved_ms);
            assert(dac_consumed == FRAMES && src_consumed == FRAMES && !mid_pads());
            jack_cleanup();
        }
    }
    s_cur_rate = RATE;
    fake_tx.ops.now_us = NULL;
    puts("[OK] Wired WAV under 1725 ms BT stall: mono/stereo PCM + IMA exact on both, pause rejoins, link loss keeps DMA");
}

/* 5 (review 2026-12-03 (1) #1): the jack beside the headset never lowers or saves the headset's volume. hp_vol 12, the
 * headset at 25: the jack plays at 12, the headset stays at 25; a VOL key moves the headset only (the jack stays at its
 * ceiling); the headset turned down to 8 takes the jack down with it (one volume below hp_vol), back up to 30 the
 * jack returns to 12. The next file starts at the headset's level, not at hp_vol. */
static int jv_stage;
static void jack_vol_hook(const ui_model_t *m)
{
    assert(aout_route() == AOUT_ROUTE_BOTH);
    if (jv_stage == 0 && m->play_state == 0u && m->play_pos_ms >= 500u) {
        assert(dac_level == 12u && bt_vol31 == 25u && m->play_bt_vol == 25u && seen_gain == 10851u);
        pending_bt_key = BT_HP_KEY_VOL_UP;
        jv_stage = 1;
    } else if (jv_stage == 1 && bt_vol31 != 25u) {
        assert(bt_vol31 > 25u && bt_set_vol_calls == 1u && dac_level == 12u);
        jv_stage = 2;
    } else if (jv_stage == 2 && m->play_pos_ms >= 1500u) {
        bt_vol31 = 8u;                                   /* the user turns the headset down on the headset */
        jv_stage = 3;
    } else if (jv_stage == 3 && m->play_bt_vol == 8u) {
        assert(dac_level == 8u);
        bt_vol31 = 30u;                                  /* ... and up again */
        jv_stage = 4;
    } else if (jv_stage == 4 && m->play_bt_vol == 30u) {
        assert(dac_level == 12u && bt_set_vol_calls == 1u);
        jv_stage = 5;
    }
}

/* 1. The headset streams, a jack is plugged at 1 s: after the 30 ms debounce the jack joins in place (one DAC start,
 * no flush of the headset ring, no pause) and never runs ahead of the headset; a 10 ms blip earlier changes nothing. */
static int jp_stage;
static unsigned jp_gen, jp_t0;
static void jack_plug_hook(const ui_model_t *m)
{
    switch (jp_stage) {
    case 0:
        assert(aout_route() == AOUT_ROUTE_BT && dac_starts == 0u);   /* also across the blip at 500 ms */
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            jp_gen = HP_LD(&sink.flush_gen);
            jack_raw = 1;
            jp_t0 = now_ms;
            jack_skew_from = dac_consumed;                           /* 0: the DAC never ran in this file */
            jp_stage = 1;
        }
        break;
    case 1:
        if (aout_route() == AOUT_ROUTE_BOTH) {
            assert(dac_starts == 1u && dac_start_ms >= jp_t0 + 30u && dac_start_ms <= jp_t0 + 200u);
            jp_stage = 2;
        } else {
            assert(aout_route() == AOUT_ROUTE_BT && now_ms - jp_t0 < 300u);
        }
        break;
    default:
        assert(aout_route() == AOUT_ROUTE_BOTH && dac_starts == 1u && m->play_state != 1u);
        assert(HP_LD(&sink.flush_gen) == jp_gen);                    /* the headset ring was never flushed */
        break;
    }
}

/* 3. Headset + jack, the jack pulled at 1 s: the jack stops, the headset plays on (no pause, no toast, no flush). */
static int ju_stage;
static unsigned ju_gen, ju_t0;
static void jack_unplug_hook(const ui_model_t *m)
{
    switch (ju_stage) {
    case 0:
        assert(aout_route() == AOUT_ROUTE_BOTH);
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            ju_gen = HP_LD(&sink.flush_gen);
            jack_raw = 0;
            ju_t0 = now_ms;
            ju_stage = 1;
        }
        break;
    case 1:
        if (aout_route() == AOUT_ROUTE_BT) {
            assert(!dac_running && now_ms - ju_t0 >= 30u);
            ju_stage = 2;
        } else {
            assert(aout_route() == AOUT_ROUTE_BOTH && now_ms - ju_t0 < 300u);
        }
        break;
    default:
        assert(aout_route() == AOUT_ROUTE_BT && m->play_state != 1u && !dac_running);
        assert(HP_LD(&sink.flush_gen) == ju_gen);
        break;
    }
}

/* 4. Headset + jack, the headset goes at 1 s (link lost, or the session stops: aout_bt_attach(NULL)): the jack goes on
 * alone at the heard position, never the speaker. back: the headset returns at 2 s and joins again. Otherwise the jack
 * is pulled at 2 s: pause (the route kept, muted), nothing (no speaker) for 2 s without a key, then jl_after:
 * JL_REPLUG the jack plugged again and OK on the dark display resumes it (review 2026-12-03 (1) #3: the jack alone
 * needs no permission); JL_HS_BACK the headset comes back and takes the paused file; JL_PRESS OK on the dark display
 * with no jack: refused ("Headset not connected"), never the speaker. jl_glitch (review 2026-12-03 (2) #1): back, and
 * the pin reads 0 for the pass the headset returns in (a contact glitch, hidden by the debounce): the jack restarts
 * beside it at hp_vol, never at the higher spk_vol. */
enum { JL_REPLUG = 0, JL_HS_BACK, JL_PRESS };
static int jl_stage, jl_detach, jl_back, jl_after, jl_glitch;
static unsigned jl_t0;
static void jl_back_key(void)   /* BACK needs the display on (pocket lock); its first pass flushes the keys */
{
    screen_off = 0;
    jl_stage = 98;
}
static void jack_hs_lost_hook(const ui_model_t *m)
{
    switch (jl_stage) {
    case 0:
        assert(aout_route() == AOUT_ROUTE_BOTH);
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            bt_ready = 0;
            if (jl_detach) {
                aout_bt_attach(NULL, NULL, NULL, 0);
            } else {
                pending_bt_pev = BT_HP_PEV_LINK_LOST;
            }
            jl_stage = 1;
        }
        break;
    case 1:
        assert(m->play_state == 0u && aout_route() == AOUT_ROUTE_DAC && aout_jack_only() && m->play_bt_audio == 0u);
        assert(toast_disconnected && !toast_spk_only);
        assert(dac_level == 12u);                                    /* the level the jack had with the headset */
        if (m->play_pos_ms >= 2000u) {
            if (jl_back) {
                bt_ready = 1;
                if (jl_glitch) {
                    jack_glitch_until = now_ms + 5u;                 /* every read of the next pass(es) */
                }
            } else {
                jack_raw = 0;
            }
            jl_t0 = now_ms;
            jl_stage = 2;
        }
        break;
    case 2:
        if (jl_back) {
            if (aout_route() == AOUT_ROUTE_BOTH) {
                assert(m->play_state == 0u && toast_connected);
                assert(dac_start_lvl <= 12u);                        /* the jack restarts at hp_vol at most */
                jl_stage = 3;
            }
        } else if (m->play_state == 1u) {
            /* paused, the route kept for the jack alone: muted, the amp off */
            assert(aout_jack_only() && seen_dac_muted && toast_jack_paused);
            jl_t0 = now_ms;
            jl_stage = 3;
        }
        assert(now_ms - jl_t0 < 300u || jl_stage == 3);
        break;
    case 3:
        if (jl_back) {
            assert(aout_route() == AOUT_ROUTE_BOTH);
            break;
        }
        assert(m->play_state == 1u && aout_jack_only() && seen_dac_muted);
        if (now_ms - jl_t0 >= 2000u) {
            jl_t0 = now_ms;
            screen_off = 1;                                          /* pocket lock: only VOL and OK act */
            if (jl_after == JL_REPLUG) {
                jack_raw = 1;
                jl_stage = 4;
            } else if (jl_after == JL_HS_BACK) {
                screen_off = 0;
                bt_ready = 1;
                jl_stage = 6;
            } else {
                jl_stage = 7;                                        /* OK once dark (going dark flushes keys) */
            }
        }
        break;
    case 4:                                                          /* the jack is back (debounced): OK */
        assert(m->play_state == 1u);
        if (now_ms - jl_t0 >= 100u) {
            bt_push_dev_key(KEY_ENTER, 1u);
            bt_push_dev_key(KEY_ENTER, 0u);
            jl_t0 = now_ms;
            jl_stage = 5;
        }
        break;
    case 5:
        if (m->play_state == 0u) {
            assert(aout_jack_only() && !seen_dac_muted && aout_route() == AOUT_ROUTE_DAC);
            if (now_ms - jl_t0 >= 400u) {
                jl_back_key();
            }
        } else {
            assert(now_ms - jl_t0 < 300u);
        }
        break;
    case 6:                                                          /* the headset takes the paused file */
        if (aout_route() == AOUT_ROUTE_BT) {
            assert(m->play_state == 1u && toast_connected && !dac_running);
            jl_back_key();
        } else {
            assert(now_ms - jl_t0 < 300u);
        }
        break;
    case 7:
        assert(m->play_state == 1u);
        if (now_ms - jl_t0 >= 100u) {
            bt_push_dev_key(KEY_ENTER, 1u);
            bt_push_dev_key(KEY_ENTER, 0u);
            jl_t0 = now_ms;
            jl_stage = 8;
        }
        break;
    case 8:                                                          /* OK on the dark display, no jack: refused */
        assert(m->play_state == 1u && aout_jack_only());
        if (strcmp(m->toast_msg, ui_tr_bt(UI_BT_STR_HP_NOT_CONNECTED)) == 0) {   /* dark: no render to see it */
            jl_back_key();
        } else {
            assert(now_ms - jl_t0 < 300u);
        }
        break;
    case 98:
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        jl_stage = 99;
        break;
    default:
        break;
    }
}
/* no redraw while dark: the player's tick callback drives the stages then */
static const ui_model_t *jl_m;
static void jack_hs_lost_tick(uint32_t now)
{
    (void)now;
    if (screen_off) {
        jack_hs_lost_hook(jl_m);
    }
}

/* 6 (review 2026-12-03 (2) #1 + #2): the headset alone plays, its link is lost (the file pauses, the route stays the
 * headset's), the jack is plugged (it joins at once: the file is paused, muted), then OK on the device: ja_dark on the
 * dark display (pocket lock), else with the display on. The file plays on the jack alone (aout_jack_only, never
 * speaker-capable, no fallback permission), the speaker amp never comes on. The pin reads 0 for the pass of the press (a
 * contact glitch, hidden by the debounce): the jack still starts at hp_vol, never at the higher spk_vol. */
static int ja_stage, ja_dark;
static unsigned ja_t0;
static void jack_alone_press_hook(const ui_model_t *m)
{
    switch (ja_stage) {
    case 0:
        assert(aout_route() == AOUT_ROUTE_BT);
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            bt_ready = 0;
            pending_bt_pev = BT_HP_PEV_LINK_LOST;
            ja_stage = 1;
        }
        break;
    case 1:
        if (m->play_state == 1u) {
            assert(aout_route() == AOUT_ROUTE_BT && toast_disconnected && dac_starts == 0u);
            jack_raw = 1;
            ja_t0 = now_ms;
            ja_stage = 2;
        }
        break;
    case 2:
        if (aout_route() == AOUT_ROUTE_BOTH) {                       /* paused: no wait for a refilled ring */
            assert(m->play_state == 1u && dac_starts == 1u && now_ms - ja_t0 < 100u);
            ja_t0 = now_ms;
            if (ja_dark) {
                screen_off = 1;                                      /* OK once dark (going dark flushes keys) */
            }
            ja_stage = 3;
        } else {
            assert(now_ms - ja_t0 < 100u);
        }
        break;
    case 3:
        if (now_ms - ja_t0 >= 100u) {
            assert(m->play_state == 1u);
            bt_push_dev_key(KEY_ENTER, 1u);
            bt_push_dev_key(KEY_ENTER, 0u);
            jack_glitch_until = now_ms + 5u;                         /* every read of the next pass(es) */
            ja_t0 = now_ms;
            ja_stage = 4;
        }
        break;
    case 4:
        if (m->play_state == 0u) {
            assert(aout_route() == AOUT_ROUTE_DAC && aout_jack_only() && !aout_spk_ok() && !aout_fallback_ok());
            assert(dac_starts == 2u && dac_start_lvl == 12u && dac_level == 12u && !seen_dac_muted);
            assert(pa_on_calls == 0u);
            if (now_ms - ja_t0 >= 400u) {
                screen_off = 0;                                      /* BACK needs the display on */
                ja_stage = 98;
            }
        } else {
            assert(now_ms - ja_t0 < 300u);
        }
        break;
    case 98:
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        ja_stage = 99;
        break;
    default:
        break;
    }
}
static const ui_model_t *ja_m;
static void jack_alone_press_tick(uint32_t now)
{
    (void)now;
    if (screen_off) {
        jack_alone_press_hook(ja_m);
    }
}

/* 7 (review 2026-12-03 (2) #3): the headset streams the file's tail, which nobody refills any more (the file is read
 * to its end), and the jack is plugged with ~400 ms left in the ring: the ring never gets back above 7/8, so the jack
 * waits past the 30 ms debounce and joins when the plug is 330 ms old (forced), not before. */
static int jf_stage;
static void jack_force_hook(const ui_model_t *m)
{
    (void)m;
    if (jf_stage == 0 && jack_raw) {
        jf_stage = 1;
    }
    if (jf_stage == 1) {
        if (aout_route() == AOUT_ROUTE_BOTH) {
            jf_stage = 2;
        } else {
            assert(aout_route() == AOUT_ROUTE_BT && dac_starts == 0u);
            assert(hp_sink_free(&sink) > sink.cap / 8u);             /* the gate never opened by a refill */
            assert(now_ms - jack_plug_ms < 345u);
        }
    }
}

/* Output Both is unchanged: pulling the jack pauses both (the speaker would come on otherwise). */
static int jb_stage;
static void both_jack_unplug_hook(const ui_model_t *m)
{
    if (jb_stage == 0) {
        assert(aout_route() == AOUT_ROUTE_BOTH);
        if (m->play_state == 0u && m->play_pos_ms >= 1000u) {
            jack_raw = 0;
            jb_stage = 1;
        }
    } else if (jb_stage == 1 && m->play_state == 1u) {
        assert(toast_jack_paused && aout_route() == AOUT_ROUTE_BOTH);
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        jb_stage = 2;
    }
}

static void test_headphones_jack(void)
{
    /* 1 + 5: plug mid-play, in place; mono and stereo rings; the jack at min(shared volume, hp_vol): with a headset at
     * 18 and hp_vol 12 the jack plays at 12 and the headset stays at 18; with hp_vol 25 the jack follows the headset's
     * 18 (absolute volume: the headset's gain stays at unity). audio_dac_start costs 55 ms of app time, as on
     * silicon. */
    for (int v = 0; v < 4; v++) {
        static ui_model_t m;
        unsigned ch = 1u + (unsigned)(v & 1);
        int high_hp = v >= 2;
        make_file(ch);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = high_hp ? 25 : 12;
        bt_vol31 = 18u;
        abs_vol = high_hp;
        jp_stage = 0;
        jack_on_at = 500u;                   /* a 10 ms blip: below the 30 ms debounce */
        jack_off_at = 510u;
        dac_start_cost_ms = 55u;
        bt_tick_hook = jack_plug_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 2);
        advance(50);
        printf("headphones + jack plugged (%s, hp_vol %u): headset %u/%u pads %u, jack from %u (ring wr %u at the "
               "plug) to %u, ahead max %u, level %u, bt_vol %u, gain %u\n", ch == 1 ? "mono" : "stereo",
               (unsigned)m.cfg.hp_vol, src_consumed, (unsigned)FRAMES, mid_pads(), dac_restart_at, dac_start_wr,
               dac_next, jack_ahead_max, dac_level, (unsigned)bt_vol31, (unsigned)seen_gain);
        assert(jp_stage == 2 && ended && !saw_pause && !toast_jack_paused);
        assert(src_consumed == FRAMES && mid_pads() == 0u);   /* the headset never starved, got every frame */
        assert(dac_starts == 1u && dac_restart_at == dac_start_wr && dac_next == FRAMES && dac_skipped == 0u);
        assert(jack_ahead_max == 0u);
        assert(pa_on_calls == 0u);                             /* the speaker amp never came on */
        /* the jack at min(headset, hp_vol); the headset's own level never touched (review 2026-12-03 (1) #1) */
        assert(bt_set_vol_calls == 0u && bt_vol31 == 18u && m.play_bt_vol == 18u);
        if (!high_hp) {
            assert(dac_level == 12u && seen_gain == 2988u);
        } else {
            assert(dac_level == 18u && seen_gain == 32768u);
        }
        jack_cleanup();
    }
    puts("[OK] Headphones, jack plugged mid-play: after the 30 ms debounce the jack joins in place (no headset gap, no "
         "flush, no pause), from the newest frame, never ahead; volume min(headset, hp_vol); speaker amp never on");

    /* 2: the jack already in at the start, the resume of the next file and an autoplay next file: headset + jack */
    {
        static ui_model_t m;
        make_file(2);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = 12;
        m.play_autoplay = 1u;
        m.play_has_next = 1u;
        jack_raw = 1;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == PLAYER_RC_AUTO_NEXT);
        advance(50);
        assert(seen_route == AOUT_ROUTE_BOTH && dac_starts == 1u && dac_restart_at == 0u);
        assert(src_consumed == FRAMES && mid_pads() == 0u && dac_submitted == FRAMES && dac_next == FRAMES);
        assert(dac_level == 12u && bt_vol31 == 18u && bt_set_vol_calls == 0u && pa_on_calls == 0u);
        m.play_file.resume_sec = 1u;                           /* the next one resumes at 0:01 */
        m.play_autoplay = 0u;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 2);
        assert(seen_route == AOUT_ROUTE_BOTH && dac_starts == 1u && dac_restart_at == (unsigned)RATE);
        assert(dac_next == FRAMES && pa_on_calls == 0u);
        jack_cleanup();
    }
    puts("[OK] Headphones, jack in at the start / resume / autoplay next file: headset + jack, speaker amp never on");

    /* 3: unplug while headset + jack play */
    for (unsigned ch = 1; ch <= 2; ch++) {
        static ui_model_t m;
        make_file(ch);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = 12;
        jack_raw = 1;
        ju_stage = 0;
        bt_tick_hook = jack_unplug_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 2);
        advance(50);
        assert(ju_stage == 2 && ended && !saw_pause && !toast_jack_paused && !toast_spk_only);
        assert(src_consumed == FRAMES && mid_pads() == 0u && dac_next < FRAMES);
        assert(pa_on_calls == 0u && dac_starts == 1u);
        jack_cleanup();
    }
    puts("[OK] Headphones, jack pulled while headset + jack play: the jack stops, the headset plays on (no pause, no "
         "toast, no flush), speaker amp never on");

    /* 4: the headset goes while headset + jack play: the jack goes on alone; back -> both again; unplug -> paused,
     * then the jack again + OK in the pocket -> the jack alone; the headset back -> it takes the paused file; OK in
     * the pocket without a jack -> refused */
    static const char *const after_name[] = { "jack again + pocket OK", "headset back", "pocket OK, no jack" };
    for (int c = 0; c < 5; c++) {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = c == 4 ? 20 : 10;                     /* 4: the headset back with a glitched pin read */
        m.cfg.hp_vol = 12;
        jack_raw = 1;
        jl_stage = 0;
        jl_detach = c == 1;
        jl_back = c == 0 || c == 4;
        jl_glitch = c == 4;
        jl_after = c == 1 ? JL_REPLUG : c == 2 ? JL_HS_BACK : JL_PRESS;
        bt_tick_hook = jack_hs_lost_hook;
        jl_m = &m;
        m.play_tick_cb = jack_hs_lost_tick;
        exit_on_eof = jl_back;
        int rc = run_file(&m, AOUT_MODE_HEADPHONES, 1, 0);
        m.play_tick_cb = NULL;
        printf("headphones + jack, headset lost (%s, %s): stage %d, jack to %u, level %u, speaker amp on %u\n",
               jl_detach ? "session stop" : "link lost",
               jl_glitch ? "back, glitched pin read" : jl_back ? "back" : after_name[jl_after], jl_stage, dac_next,
               dac_level, pa_on_calls);
        if (jl_back) {
            assert(rc == 2 && ended && jl_stage == 3 && !saw_pause && dac_next == FRAMES);
            assert(dac_level == 12u);                          /* the jack kept its level throughout */
        } else {
            assert(rc == 0 && jl_stage == 99 && toast_jack_paused);
        }
        assert(pa_on_calls == 0u && bt_set_vol_calls == 0u);
        jack_cleanup();
    }
    puts("[OK] Headphones, headset lost (link or session) while headset + jack play: the jack goes on alone at the "
         "level it had; the headset back -> both again; the jack then pulled -> paused (route kept); the jack again + "
         "pocket OK -> the jack alone; the headset back -> takes the paused file; pocket OK without a jack -> refused; "
         "never the speaker");

    /* 5: the volume policy: the headset's level is the user's, the jack has hp_vol as its ceiling */
    {
        static ui_model_t m;
        make_file(2);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = 12;
        m.play_autoplay = 1u;
        m.play_has_next = 1u;
        bt_vol31 = 25u;
        jack_raw = 1;
        jv_stage = 0;
        bt_tick_hook = jack_vol_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == PLAYER_RC_AUTO_NEXT);
        assert(jv_stage == 5 && bt_vol31 == 30u && m.play_bt_vol == 30u && dac_level == 12u);
        assert(bt_set_vol_calls == 1u);                        /* the one VOL key, nothing else */
        bt_tick_hook = NULL;
        m.play_autoplay = 0u;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 2);
        assert(seen_route == AOUT_ROUTE_BOTH && bt_vol31 == 30u && m.play_bt_vol == 30u && dac_level == 12u);
        assert(bt_set_vol_calls == 0u && pa_on_calls == 0u);
        jack_cleanup();
    }
    puts("[OK] Headphones + jack volume: the jack at min(headset, hp_vol); the headset's level never lowered or saved "
         "by the jack; a VOL key moves the headset, the jack follows below hp_vol; the next file keeps the headset's "
         "level");

    /* 6: the headset's link lost, the jack plugged, OK on the device (dark display / display on): the jack alone at
     * hp_vol (a glitched pin read at the press changes nothing), never the speaker */
    for (int dark = 1; dark >= 0; dark--) {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 20;                                    /* above hp_vol: a raw 0 at the press would show */
        m.cfg.hp_vol = 12;
        ja_stage = 0;
        ja_dark = dark;
        seen_dac_muted = 0;
        bt_tick_hook = jack_alone_press_hook;
        ja_m = &m;
        m.play_tick_cb = jack_alone_press_tick;
        exit_on_eof = 0;
        int rc = run_file(&m, AOUT_MODE_HEADPHONES, 1, 0);
        m.play_tick_cb = NULL;
        printf("headphones, headset link lost, jack plugged, OK (%s): stage %d, jack to %u, start level %u, level %u, "
               "speaker amp on %u\n", dark ? "dark display" : "display on", ja_stage, dac_next, dac_start_lvl,
               dac_level, pa_on_calls);
        assert(rc == 0 && ja_stage == 99);
        assert(pa_on_calls == 0u && bt_set_vol_calls == 0u && !aout_fallback_ok());
        jack_cleanup();
    }
    puts("[OK] Headphones, headset link lost then the jack plugged: OK on the dark display or with the display on plays "
         "the jack alone (not speaker-capable, no fallback permission) at hp_vol, also with a glitched pin read at the "
         "press; speaker amp never on");

    /* 7: the ring not refilled (the file's tail): the jack joins by force 330 ms after the plug. Mono: the ring holds
     * 512 ms of 16 kHz (stereo 256 ms, which ends before 330 ms); the plug with 400 ms left (6400 frames, 78 %) */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = 12;
        jf_stage = 0;
        jack_plug_ms = 0;
        jack_on_queued = 6400u;
        bt_tick_hook = jack_force_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 0) == 2);
        advance(50);
        printf("headphones + jack plugged on the file's tail: plug at %u ms, jack start at %u ms (+%u), stage %d\n",
               jack_plug_ms, dac_start_ms, dac_start_ms - jack_plug_ms, jf_stage);
        assert(jack_plug_ms != 0u && ended && !saw_pause && jf_stage == 2 && dac_starts == 1u);
        assert(dac_start_ms >= jack_plug_ms + 330u && dac_start_ms < jack_plug_ms + 345u);
        assert(pa_on_calls == 0u && src_consumed == FRAMES);
        jack_cleanup();
    }
    puts("[OK] Headphones, jack plugged on a ring nobody refills (the file's tail): no join on the debounce alone, "
         "forced 330 ms after the plug; speaker amp never on");

    /* Output Both unchanged: jack pulled -> paused */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = 12;
        jack_raw = 1;
        jb_stage = 0;
        bt_tick_hook = both_jack_unplug_hook;
        exit_on_eof = 0;
        assert(run_file(&m, AOUT_MODE_BOTH, 1, 0) == 0);
        assert(jb_stage == 2 && m.play_state == 1u && pa_on_calls == 0u);
        jack_cleanup();
    }
    puts("[OK] Both unchanged: pulling the jack pauses both outputs");
}

static int susp_prev_stage = 0;
static void bt_suspend_prev_hook(const ui_model_t *m)
{
    if (susp_prev_stage == 0 && m->play_pos_sec >= 3u && m->play_state == 0u) {
        pending_bt_pev = BT_HP_PEV_REMOTE_SUSPEND;
        pending_bt_key = BT_HP_KEY_PREV;
        susp_prev_stage = 1;
    } else if (susp_prev_stage == 1) {
        assert(m->play_state == 1u);
        assert(m->play_pos_sec >= 2u);
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        susp_prev_stage = 2;
    }
}

static int bt_rel_stage = 0;
static int bt_rel_mode = 0; /* 0: bt_ready=0 disconnect (player.c:1304), 1: REMOTE_SUSPEND (player.c:1329) */
static void bt_held_release_hook(const ui_model_t *m)
{
    if (bt_rel_stage == 0 && m->play_state == 0u) {
        bt_push_dev_key(KEY_RIGHT, 1u);
        bt_rel_stage = 1;
    } else if (bt_rel_stage == 1) {
        if (bt_rel_mode == 0) {
            bt_ready = 0;
            aout_bt_attach(NULL, NULL, NULL, 0);
            pending_bt_pev = BT_HP_PEV_LINK_LOST;
        } else {
            pending_bt_pev = BT_HP_PEV_REMOTE_SUSPEND;
        }
        bt_rel_stage = 2;
    } else if (bt_rel_stage == 2) {
        assert(m->play_state == 1u);
        bt_push_dev_key(KEY_RIGHT, 0u);
        bt_rel_stage = 3;
    } else if (bt_rel_stage == 3) {
        assert(m->play_state == 1u);
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        bt_rel_stage = 4;
    }
}

/* Jump mode (Books / Recordings, Skip: Jump) on the headset route: the headset's previous / next keys are taps
 * (10 s jumps), its volume keys step the 10 % grid on bt_vol, and a volume the headset sets itself is followed
 * and shown. Each stage checks the redraw that follows the one before. */
static int bt_jump_stage = 0;
static void bt_jump_vol_hook(const ui_model_t *m)
{
    switch (bt_jump_stage) {
    case 0:
        assert(m->play_jump == 0 && m->play_vol_hi == 0u && m->play_scrub_speed == 0);
        if (m->play_state == 0u && m->play_pos_ms >= 3000u) {
            pending_bt_key = BT_HP_KEY_PREV;        /* 10 s back from 0:03: clamped to 0:00, still playing */
            bt_jump_stage = 1;
        }
        break;
    case 1:
        assert(m->play_jump == -1 && m->play_state == 0u && m->play_scrub_speed == 0 && m->play_pos_ms < 300u);
        pending_bt_key = BT_HP_KEY_VOL_UP;          /* 18 (off the grid, 60 %) -> 22 = 70 % */
        bt_jump_stage = 2;
        break;
    case 2:
        assert(bt_vol31 == 22u && m->play_bt_vol == 22u && m->play_vol_hi == 1u);
        pending_bt_key = BT_HP_KEY_VOL_UP;          /* -> 25 = 80 % */
        bt_jump_stage = 3;
        break;
    case 3:
        assert(bt_vol31 == 25u && m->play_bt_vol == 25u && m->play_vol_hi == 1u);
        bt_vol31 = 10u;                             /* the headset sets its own volume (absolute volume) */
        bt_jump_stage = 4;
        break;
    case 4:
        assert(m->play_bt_vol == 10u && m->play_vol_hi == 1u);   /* followed, and shown like a key */
        pending_bt_key = BT_HP_KEY_VOL_DOWN;        /* 10 is off the grid and shows 30 %: one step down is 6 = 20 % */
        bt_jump_stage = 5;
        break;
    case 5:
        assert(bt_vol31 == 6u && m->play_bt_vol == 6u && m->play_vol_hi == 1u);
        pending_bt_key = BT_HP_KEY_NEXT;            /* 10 s forward in a 6 s file: End */
        bt_jump_stage = 6;
        break;
    case 6:
        assert(m->play_state == 2u && m->play_jump == 1 && m->play_scrub_speed == 0);
        bt_push_dev_key(KEY_BACK, 1u);
        bt_push_dev_key(KEY_BACK, 0u);
        bt_jump_stage = 7;
        break;
    default:
        break;
    }
}

/* Small, self-contained 44.1 kHz stereo AAC-LC fixture. An access unit
 * contains one CPE with a single nonzero spectral bin per channel and
 * gains 192 and 188, followed by END and zero padding. */
static void aac_be32(unsigned off, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) recording[off + i] = (uint8_t)(v >> (24u - 8u * i));
}

static void aac_box(unsigned off, const char tag[4], unsigned size)
{
    aac_be32(off, size);
    memcpy(recording + off + 4u, tag, 4u);
}

static void make_aac_music(void)
{
    static const uint8_t au[] = {0x21,0x00,0x46,0x00,0x84,0x29,0x78,0x21,0x0a,0x70};
    static const uint8_t es[] = {3,22,0,1,0,4,17,0x40,0x15,0,0,0,0,0,0,0,0,0,0,0,5,2,0x12,0x10};
    file_size = sizeof(recording);
    memset(recording, 0, file_size);
    aac_box(0, "ftyp", 20);
    memcpy(recording + 8, "M4A \0\0\0\0M4A ", 12);
    aac_box(20, "moov", 328);
    aac_box(28, "mvhd", 28);
    aac_be32(48, s_cur_rate);
    aac_be32(52, s_cur_frames);
    aac_box(56, "trak", 292);
    aac_box(64, "tkhd", 32);
    aac_be32(84, 1);
    aac_be32(92, s_cur_frames);
    aac_box(96, "mdia", 252);
    aac_box(104, "mdhd", 28);
    aac_be32(124, s_cur_rate);
    aac_be32(128, s_cur_frames);
    aac_box(132, "hdlr", 20);
    memcpy(recording + 148, "soun", 4);
    aac_box(152, "minf", 196);
    aac_box(160, "stbl", 188);
    aac_box(168, "stsd", 88);
    aac_be32(180, 1);
    aac_box(184, "mp4a", 72);
    aac_be32(196, 1);
    aac_be32(208, 0x00020010);
    aac_be32(216, s_cur_rate << 16);
    aac_box(220, "esds", 36);
    memcpy(recording + 232, es, sizeof(es));
    aac_box(256, "stts", 24);
    aac_be32(268, 1);
    aac_be32(272, TEST_AAC_AUS);
    aac_be32(276, 1024);
    aac_box(280, "stsc", 28);
    aac_be32(292, 1);
    aac_be32(296, 1);
    aac_be32(300, TEST_AAC_AUS);
    aac_be32(304, 1);
    aac_box(308, "stsz", 20);
    aac_be32(320, 512);
    aac_be32(324, TEST_AAC_AUS);
    aac_box(328, "stco", 20);
    aac_be32(340, 1);
    aac_be32(344, 512);
    aac_box(348, "free", 156);
    aac_box(504, "mdat", 8u + TEST_AAC_AUS * 512u);
    for (unsigned i = 0; i < TEST_AAC_AUS; i++) memcpy(recording + 512u * (i + 1u), au, sizeof(au));
}

static void aac_keys(void)
{
    if (aac_dial == 2) {
        /* Music uses track-first controls. A one-second hold goes
         * through 2x and 4x. Release must take us directly back to 1x. */
        switch (now_ms) {
        case 1000: case 3600: bt_push_dev_key(KEY_RIGHT, 1); break;
        case 2050: case 4650: bt_push_dev_key(KEY_RIGHT, 0); break;
        case 8300: bt_push_dev_key(KEY_BACK, 1); break;
        }
        return;
    }
    switch (now_ms) {
    case 1000: bt_push_dev_key(KEY_RIGHT, 1); break;  /* hold to enter 2x */
    case 1440: bt_push_dev_key(KEY_RIGHT, 0); break;
    case 3600: bt_push_dev_key(KEY_RIGHT, 1); break;  /* step to 4x */
    case 3680: bt_push_dev_key(KEY_RIGHT, 0); break;
    case 6400: bt_push_dev_key(KEY_ENTER, 1); break;  /* return to 1x */
    case 6480: bt_push_dev_key(KEY_ENTER, 0); break;
    case 8300: bt_push_dev_key(KEY_BACK, 1); break;
    case 8380: bt_push_dev_key(KEY_BACK, 0); break;
    }
}

static int run_aac(ui_model_t *m, aout_mode_t mode, int two_banks)
{
    static int16_t second[RING_BYTES / 2];
    exfat_vol_t vol = {0};
    s_cur_rate = 44100u;
    s_cur_frames = TEST_AAC_AUS * 1024u;
    make_aac_music();
    s_skip_sample_check = 1;
    s_bt_test_path = "/music/song.m4a";
    channels = 2;
    m->cfg.spk_vol = 10u;
    bt_reset_dev_keys();
    bt_ready = 1;
    screen_off = ended = stall_on = jack_raw = 0;
    bt_tick_hook = NULL;
    time_limit_ms = 30000;
    pkts = src_consumed = pkt_credit = now_ms = 0;
    dac_head = dac_count = dac_next = dac_starved_ms = 0;
    dac_submitted = dac_consumed = 0;
    hp_sink_init_banks(&sink, ring, two_banks ? second : NULL, sizeof(ring));
    hp_sink_set_out_rate(&sink, CONN_RATE);
    aout_bt_attach(&fake_tx, &sink, &k_link, 0);
    aout_set_mode(mode);
    aac_missing = aac_active = aac_speeds = 0;
    return openfw_play_file_ui(&vol, "/music", "song.m4a", m);
}

static void slow_first_save(uint32_t now)
{
    if (save_at_ms || !openfw_player_audio_started()) return;
    if (!openfw_player_save_ready(0u)) {
        save_waits++;
        return;
    }
    save_at_ms = now;
    advance(save_cost_ms);
}

static void test_aac_save(void)
{
    for (int mode = AOUT_MODE_SPEAKER; mode <= AOUT_MODE_BOTH; mode++) {
        for (int banks = 1; banks <= 2; banks++) {
            if (mode == AOUT_MODE_SPEAKER && banks == 2) continue;
            static ui_model_t m;
            memset(&m, 0, sizeof(m));
            m.play_tick_cb = slow_first_save;
            save_cost_ms = 60u;
            save_at_ms = save_waits = pending_pad = 0;
            saw_end_input = saw_refill = 0;
            assert(run_aac(&m, (aout_mode_t)mode, banks == 2) == 2);
            printf("    AAC route %d, banks %d, save at %u ms, missing %u, DAC dry %u ms\n",
                   mode, banks, save_at_ms, aac_missing, dac_starved_ms);
            assert(save_waits && save_at_ms && save_at_ms < 1200u);
            assert(!aac_missing && !dac_starved_ms);
            assert(saw_end_input == (mode != AOUT_MODE_SPEAKER));
            assert(saw_refill == (mode != AOUT_MODE_SPEAKER));
            if (mode != AOUT_MODE_SPEAKER) assert(src_consumed == s_cur_frames);
            if (mode != AOUT_MODE_HEADPHONES) assert(dac_consumed == s_cur_frames);
        }
    }
    save_cost_ms = 0u;
}

static void test_aac_dial(int track_first)
{
    static ui_model_t m;
    memset(&m, 0, sizeof(m));
    m.player_track_first = track_first;
    aac_dial = track_first ? 2 : 1;
    assert(run_aac(&m, AOUT_MODE_BOTH, 1) == 0);
    aac_dial = 0;
    printf("AAC %s 1x -> 2x -> 4x -> 1x at %u ms: pos %u ms, padded %u, nonzero %u\n",
           track_first ? "Music" : "Jump", now_ms, m.play_pos_ms, aac_missing, aac_active);
    assert(aac_speeds == 3u && !ended && m.play_scrub_speed == 0);
    if (track_first) assert(m.play_pos_ms >= 9800 && m.play_pos_ms < 11500);
    else assert(m.play_pos_ms >= 18200 && m.play_pos_ms < 20900);
    assert(!aac_missing && aac_active > 500000u);
    puts("[OK] Stereo AAC forward speed changes on Bluetooth keep the stream fed and the file clock on pace");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 16 kHz mono to the headset, app descheduled 400 ms every second: a mono ring (512 ms) covers it */
    play(AOUT_MODE_HEADPHONES, 1, 1);
    printf("mono/headset: ring ch=%u frames=%u, packets=%u, mid-stream pads=%u, src=%u/%u\n",
           (unsigned)hp_sink_channels(&sink), (unsigned)sink.cap, pkts, mid_pads(), src_consumed, (unsigned)FRAMES);
    assert(mid_pads() == 0u);                /* without the pass-through: 12 (stereo ring, 256 ms) */
    assert(src_consumed == FRAMES);
    assert(hp_sink_channels(&sink) == 1u);   /* mono pass-through: the ring keeps the source channel count */
    assert(sink.ch_mismatch == 0u);
    puts("[OK] 16 kHz mono file to the headset: mono ring, no starved packet with the app task out 400 ms/s");

    /* stereo file: stereo ring, plays complete (no stall: 256 ms of 16 kHz stereo) */
    play(AOUT_MODE_HEADPHONES, 2, 0);
    assert(hp_sink_channels(&sink) == 2u);
    assert(src_consumed == FRAMES && mid_pads() == 0u);
    puts("[OK] 16 kHz stereo file to the headset: stereo ring, complete");

    /* speaker route on a BT=1 image: the player still expands mono for the DAC */
    play(AOUT_MODE_SPEAKER, 1, 0);
    assert(dac_submitted == FRAMES && src_consumed == 0u);
    puts("[OK] 16 kHz mono file to the speaker on BT=1: expanded to stereo for the DAC");

    /* ---- output mode Both (Settings -> Audio output -> Both): speaker / jack and headset together ---- */
    for (unsigned ch = 1; ch <= 2; ch++) {
        /* headset connected: one file reaches both outputs complete, sample exact (the fake DAC checks every
         * sample, so a mono ring's tap must expand to L = R), the headset never starves, and the speaker never
         * runs ahead of the headset's ring reader */
        play(AOUT_MODE_BOTH, ch, 0);
        printf("both/%s: route=%d ring ch=%u, headset src=%u pads=%u, DAC=%u in %u writes, DAC dry %u ms, "
               "DAC ahead max %u frames, DAC level %u\n", ch == 1 ? "mono" : "stereo", (int)seen_route,
               (unsigned)hp_sink_channels(&sink), src_consumed, mid_pads(), dac_submitted, dac_writes,
               dac_starved_ms, max_skew, dac_level);
        assert(seen_route == AOUT_ROUTE_BOTH);
        assert(hp_sink_channels(&sink) == ch && sink.ch_mismatch == 0u);
        assert(src_consumed == FRAMES && mid_pads() == 0u);
        assert(dac_submitted == FRAMES && dac_consumed == FRAMES && dac_skipped == 0u);
        assert(dac_small_mid == 0u);
        assert(max_skew == 0u);
        assert(dac_level == 18u);           /* one volume for both outputs: the headset's bt_vol */
        printf("[OK] Both, %s file, headset connected: speaker and headset each get every frame\n",
               ch == 1 ? "mono" : "stereo");

        /* headset not connected: the file plays on the speaker alone, at the speaker volume, and says so (user
         * report 2026-11-25: no sign that the headset was not used) */
        bt_ready = 0;
        toast_spk_only = 0;
        play(AOUT_MODE_BOTH, ch, 0);
        bt_ready = 1;
        assert(toast_spk_only);
        assert(seen_route == AOUT_ROUTE_DAC);
        assert(dac_submitted == FRAMES && src_consumed == 0u);
        assert(dac_level == 10u);
        printf("[OK] Both, %s file, no headset: speaker only, speaker volume\n", ch == 1 ? "mono" : "stereo");
    }

    /* Both with absolute volume: the headset's PCM gain stays at unity (its own volume sets its level), the speaker
     * follows bt_vol (never taken to 31 by the unity gain) */
    abs_vol = 1;
    bt_vol31 = 12u;
    play(AOUT_MODE_BOTH, 1, 0);
    assert(seen_route == AOUT_ROUTE_BOTH && seen_gain == 32768u && dac_level == 12u);
    abs_vol = 0;
    play(AOUT_MODE_BOTH, 1, 0);
    assert(seen_route == AOUT_ROUTE_BOTH && seen_gain == 990u && dac_level == 12u);   /* level 12 Q15 */
    bt_vol31 = 18u;
    puts("[OK] Both volume: absolute volume -> headset gain unity, speaker at bt_vol; else both at bt_vol");

    /* Both, mono file, app task descheduled 400 ms/s: the headset keeps its 512 ms mono ring */
    play(AOUT_MODE_BOTH, 1, 1);
    aout_stats_t st;
    aout_get_stats(&st);
    printf("both/mono stall: headset pads=%u src=%u, DAC=%u + %u dropped (resync %u), dry %u ms\n", mid_pads(),
           src_consumed, dac_submitted, dac_skipped, (unsigned)st.dac_resync_frames, dac_starved_ms);
    assert(hp_sink_channels(&sink) == 1u && src_consumed == FRAMES);
    assert(mid_pads() == 0u);                /* without the DAC resync: 23 (the tap's backlog holds the ring) */
    assert(dac_submitted + dac_skipped == FRAMES && dac_skipped == st.dac_resync_frames);
    puts("[OK] Both, mono file, app task out 400 ms/s: the headset does not starve; the speaker drops its backlog");

    /* output Headphones, no headset stream and no play press behind the start (aout_set_fallback_ok not given: an
     * autoplay next file, a bench run): nothing plays and the player returns at once with the toast set (main.c
     * hp_player_toast_keep gives it its time on the list screen) */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 0, 0) == 0);
        assert(dac_starts == 0u && dac_submitted == 0u);
        bt_ready = 1;
        assert(strcmp(m.toast_msg, ui_tr_bt(UI_BT_STR_HP_NOT_CONNECTED)) == 0);
    }
    puts("[OK] Headphones, no headset, no play press: no playback, \"headset not connected\" toast left for the list");

    /* output Headphones, no headset, a play press (main.c hp_auto_connect_for_play gave up and allowed the fallback):
     * the file plays on the speaker (no jack plugged here), at the speaker volume, with "No headset: speaker" */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 0, 1) == 2);
        assert(ended && toast_spk_only && seen_route == AOUT_ROUTE_DAC && m.play_bt_audio == 0u);
        assert(dac_submitted == FRAMES && src_consumed == 0u && dac_level == 10u);
        assert(aout_fallback_ok());                            /* the autoplay next file may stay on the speaker */
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Headphones, no headset, play pressed: the speaker plays the file with \"No headset: speaker\"");

    /* Reach EOF -> BT disconnects -> Play pressed: the fallback plays the file again from the start */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        exit_on_eof = 0;
        eof_guard_stage = 0;
        bt_tick_hook = eof_restart_guard_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 1) == 0);
        assert(eof_guard_stage == 4);
        assert(src_consumed == FRAMES);                        /* the headset heard all of it first */
        assert(dac_restart_at == 0u && dac_next == FRAMES);   /* then Play: the speaker, from 0:00 to the end */
        bt_tick_hook = NULL;
        exit_on_eof = 1;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Headphones EOF -> disconnect -> Play: the fallback plays the file again (was: refused)");

    /* Privacy rule: link lost (or the session stopped) while the headset plays: paused, no speaker for 3 s without a
     * key; Play then starts the speaker at the heard position. Also the next file of an autoplay folder after a file
     * that reached the headset: no speaker without a key, although the first file's play press allowed it. */
    for (int via = 0; via <= 1; via++) {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        priv_stage = 0;
        priv_via_detach = via;
        bt_tick_hook = privacy_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 1) == 2);
        assert(priv_stage == 4 && ended);
        assert(dac_next == FRAMES);
        bt_tick_hook = NULL;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.play_autoplay = 1u;
        m.play_has_next = 1u;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 1) == PLAYER_RC_AUTO_NEXT);
        assert(!aout_fallback_ok());                           /* the audio reached the headset */
        bt_ready = 0;                                          /* the link is gone when the next file opens */
        exfat_vol_t vol = {0};
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(dac_starts == 0u && dac_submitted == 0u);
        assert(strcmp(m.toast_msg, ui_tr_bt(UI_BT_STR_HP_NOT_CONNECTED)) == 0);
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Privacy: link lost / session stopped while the headset plays -> paused, the speaker silent until Play; "
         "an autoplay next file never starts the speaker after the headset");

    /* the headset connects while the fallback plays: the file moves to it, position kept (every frame is heard once:
     * the speaker's part plus the headset's part is the whole file) */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        move_stage = 0;
        move_after = 0;
        bt_tick_hook = move_to_headset_hook;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 0, 1) == 2);
        assert(move_stage == 2 && move_after > 0 && ended);
        advance(50);
        printf("fallback -> headset: speaker %u + headset %u frames of %u\n", dac_consumed, src_consumed,
               (unsigned)FRAMES);
        assert(dac_consumed > 0u && src_consumed > 0u && dac_consumed + src_consumed == FRAMES);
        assert(!aout_fallback_ok());
        bt_tick_hook = NULL;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Headphones fallback -> the headset connects: the file moves to it at the heard position");

    /* output Both: link lost mid-file keeps the speaker playing; lost while paused, Play resumes on the speaker */
    for (int p = 0; p <= 1; p++) {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        both_stage = 0;
        both_pause = p;
        bt_tick_hook = both_link_hook;
        assert(run_file(&m, AOUT_MODE_BOTH, 1, 0) == 2);
        assert(both_stage == 3 && ended);
        if (!p) {
            assert(!saw_pause);                                /* the speaker side never stopped */
        }
        assert(dac_next == FRAMES);                            /* the speaker reached the end */
        bt_tick_hook = NULL;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Both: link lost mid-file -> the speaker goes on (was: paused); lost while paused -> Play resumes on the "
         "speaker (was: refused until reopened); the headset joins again when it is back");

    /* pocket lock: OK on the dark display after the link dropped does not start the speaker */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        pocket_stage = 0;
        pocket_m = &m;
        m.play_tick_cb = pocket_tick;
        exit_on_eof = 0;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 1) == 0);
        assert(pocket_stage == 5 && dac_starts == 0u);
        m.play_tick_cb = NULL;
        exit_on_eof = 1;
        screen_off = 0;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Pocket lock: OK on the dark display after a link loss keeps the file paused, no speaker");

    /* privacy, headset keys: after a link loss in Headphones mode, the headset's PLAY / PAUSE never starts the
     * speaker (PLAY gets the old "not connected" refusal, PAUSE does nothing on a paused file); only a key on the
     * device does */
    for (int k = 0; k <= 2; k++) {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        hs_stage = 0;
        hs_key = k == 2 ? BT_HP_KEY_RESUME : k ? BT_HP_KEY_PLAY : BT_HP_KEY_PAUSE;
        bt_tick_hook = hs_key_hook;
        exit_on_eof = 0;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 1, 1) == 0);
        assert(hs_stage == 3 && dac_starts == 0u && dac_submitted == 0u);
        bt_tick_hook = NULL;
        exit_on_eof = 1;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Privacy: a headset PLAY / RESUME / PAUSE after a link loss (resume on connect, a press during a stall) never "
         "starts the speaker");

    test_headset_play_pause();

    /* output Both, pocket lock: paused, link lost, display dark, OK in the pocket resumes on the speaker */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        bpk_stage = 0;
        bpk_m = &m;
        m.play_tick_cb = both_pocket_tick;
        assert(run_file(&m, AOUT_MODE_BOTH, 1, 0) == 2);
        assert(bpk_stage == 5 && ended && dac_next == FRAMES);
        m.play_tick_cb = NULL;
        screen_off = 0;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Both, pocket lock: paused, link lost, OK on the dark display resumes on the speaker at the position");

    /* output Both, headphones mode stops mid-file: the speaker goes on from what it had heard (no jump ahead) */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        bdet_stage = 0;
        bt_tick_hook = both_detach_hook;
        assert(run_file(&m, AOUT_MODE_BOTH, 1, 0) == 2);
        printf("both, session stop: speaker heard %u, restarted at %u, skipped %u\n", bdet_heard, dac_restart_at,
               dac_skipped);
        assert(bdet_stage == 2 && ended && !saw_pause && dac_next == FRAMES);
        assert(dac_skipped == 0u);                            /* no jump ahead */
        assert(dac_restart_at != ~0u && dac_restart_at >= bdet_heard && dac_restart_at <= bdet_heard + 4u * RATE / 100u);
        bt_tick_hook = NULL;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Both, headphones mode stops mid-file: the speaker restarts at its heard position (was: jumped ahead by "
         "the headset ring)");

    /* the reason main.c's connect attempt gave is the fallback's toast for that file ("Pair headset again"); the
     * next file says "No headset: speaker" again */
    {
        static ui_model_t m;
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        openfw_player_fallback_reason((int)UI_BT_STR_HP_PAIR_AGAIN);
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 0, 1) == 2);
        assert(ended && seen_route == AOUT_ROUTE_DAC && dac_submitted == FRAMES && !toast_spk_only);
        assert(toast_pair_again);
        aout_set_src_channels(2u);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        toast_pair_again = 0;
        assert(run_file(&m, AOUT_MODE_HEADPHONES, 0, 1) == 2);
        assert(toast_spk_only && !toast_pair_again);
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Fallback toast: the connect attempt's reason (\"Pair headset again\") for that file, then \"No headset: "
         "speaker\"");

    /* Active playback >= 3 s -> BT remote suspend + TRACK_PREV in same loop pass stays paused (no unmuted restart) */
    {
        static ui_model_t m;
        exfat_vol_t vol = {0};
        uint32_t frames4 = 4u * RATE;
        uint32_t bytes4 = frames4 * 2u;
        channels = 1;
        file_size = 44u + bytes4;
        assert(!wav_build_header(recording, RATE, 1, 16, bytes4));
        for (unsigned i = 0; i < frames4; i++) {
            uint16_t s = (uint16_t)sample(i, 0);
            recording[44u + i * 2u] = (uint8_t)s;
            recording[44u + i * 2u + 1u] = (uint8_t)(s >> 8);
        }
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.player_track_first = 1u;
        m.play_has_prev = 1u;
        now_ms = 0;
        time_limit_ms = 60000;
        ended = 0;
        stall_on = 0;
        exit_on_eof = 0;
        susp_prev_stage = 0;
        bt_tick_hook = bt_suspend_prev_hook;
        bt_reset_dev_keys();
        pending_bt_key = BT_HP_KEY_NONE;
        pending_bt_pev = 0u;
        pkts = src_consumed = pkt_credit = 0;
        hp_sink_init(&sink, ring, sizeof(ring));
        hp_sink_set_out_rate(&sink, CONN_RATE);
        aout_bt_attach(&fake_tx, &sink, &k_link, 0);
        aout_set_mode(AOUT_MODE_HEADPHONES);
        bt_ready = 1;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(susp_prev_stage == 2);
        assert(m.play_state == 1u);
        assert(m.play_pos_sec >= 2u);
        bt_tick_hook = NULL;
        exit_on_eof = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Headphones >= 3 s -> BT suspend + TRACK_PREV in same pass stays paused");

    /* Held KEY_RIGHT (track_first=1) across BT disconnect (mode 0) and BT remote suspend (mode 1) must NOT emit TRACK_NEXT on release */
    for (int mode = 0; mode <= 1; mode++) {
        static ui_model_t m;
        exfat_vol_t vol = {0};
        make_file(1);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.player_track_first = 1u;
        m.play_has_next = 1u;
        now_ms = 0;
        time_limit_ms = 60000;
        ended = 0;
        stall_on = 0;
        exit_on_eof = 0;
        bt_rel_stage = 0;
        bt_rel_mode = mode;
        bt_tick_hook = bt_held_release_hook;
        bt_reset_dev_keys();
        pending_bt_key = BT_HP_KEY_NONE;
        pending_bt_pev = 0u;
        pkts = src_consumed = pkt_credit = 0;
        hp_sink_init(&sink, ring, sizeof(ring));
        hp_sink_set_out_rate(&sink, CONN_RATE);
        aout_bt_attach(&fake_tx, &sink, &k_link, 0);
        aout_set_mode(AOUT_MODE_HEADPHONES);
        bt_ready = 1;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(bt_rel_stage == 4);
        assert(m.play_state == 1u);
        bt_tick_hook = NULL;
        exit_on_eof = 1;
        bt_ready = 1;
        aout_set_src_channels(2u);
    }
    puts("[OK] Headphones BT disconnect / remote suspend disarms held release-edge KEY_RIGHT (track_first=1)");

    /* Jump mode over the headset: AVRCP previous / next jump 10 s, the volume moves on the 10 % grid */
    {
        static ui_model_t m;
        exfat_vol_t vol = {0};
        uint32_t frames6 = 6u * RATE;
        uint32_t bytes6 = frames6 * 2u;
        channels = 1;
        file_size = 44u + bytes6;
        assert(file_size <= sizeof(recording));
        assert(!wav_build_header(recording, RATE, 1, 16, bytes6));
        for (unsigned i = 0; i < frames6; i++) {
            uint16_t s = (uint16_t)sample(i, 0);
            recording[44u + i * 2u] = (uint8_t)s;
            recording[44u + i * 2u + 1u] = (uint8_t)(s >> 8);
        }
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.cfg.hp_vol = 12;
        m.player_track_first = 0u;                  /* Books / Recordings with Skip: Jump */
        m.play_has_prev = 1u;
        m.play_has_next = 1u;
        now_ms = 0;
        time_limit_ms = 60000;
        ended = 0;
        stall_on = 0;
        exit_on_eof = 0;
        bt_jump_stage = 0;
        bt_vol31 = 18u;
        bt_tick_hook = bt_jump_vol_hook;
        bt_reset_dev_keys();
        pending_bt_key = BT_HP_KEY_NONE;
        pending_bt_pev = 0u;
        pkts = src_consumed = pkt_credit = 0;
        hp_sink_init(&sink, ring, sizeof(ring));
        hp_sink_set_out_rate(&sink, CONN_RATE);
        aout_bt_attach(&fake_tx, &sink, &k_link, 0);
        aout_set_mode(AOUT_MODE_HEADPHONES);
        bt_ready = 1;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);   /* BACK: neither key changed file */
        assert(bt_jump_stage == 7);
        assert(m.play_state == 2u && m.play_file.resume_sec == 0u);
        assert(m.cfg.spk_vol == 10u && m.cfg.hp_vol == 12u);                 /* the headset's volume is its own */
        assert(m.play_jump == 0 && m.play_text_hold == 0u);
        bt_tick_hook = NULL;
        exit_on_eof = 1;
        bt_vol31 = 18u;
        aout_set_src_channels(2u);
    }
    puts("[OK] Headphones, jump mode: headset previous / next jump 10 s (clamped at 0:00 and at the end), headset and "
         "player volume on the 10 % grid, a volume set by the headset is followed and shown");

    /* A headset that rounds absolute volume (to the nearest of its 16 steps, then down) cannot pin VOL+ on a step */
    for (int down = 0; down <= 1; down++) {
        static ui_model_t m;
        exfat_vol_t vol = {0};
        make_file(1u);
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10;
        m.player_track_first = 0u;
        now_ms = 0;
        time_limit_ms = 60000;
        ended = 0;
        stall_on = 0;
        exit_on_eof = 0;
        bt_round_stage = 0;
        bt_round_down = down;
        bt_vol31 = 19u;
        abs_vol = 1;
        bt_tick_hook = bt_round_hook;
        bt_reset_dev_keys();
        pending_bt_key = BT_HP_KEY_NONE;
        pending_bt_pev = 0u;
        pkts = src_consumed = pkt_credit = 0;
        hp_sink_init(&sink, ring, sizeof(ring));
        hp_sink_set_out_rate(&sink, CONN_RATE);
        aout_bt_attach(&fake_tx, &sink, &k_link, 0);
        aout_set_mode(AOUT_MODE_HEADPHONES);
        bt_ready = 1;
        assert(openfw_play_file_ui(&vol, "/record", "test.wav", &m) == 0);
        assert(bt_round_stage == 24 && m.play_bt_vol == 16u);
        bt_tick_hook = NULL;
        exit_on_eof = 1;
        abs_vol = 0;
        bt_vol31 = 18u;
        aout_set_src_channels(2u);
    }
    puts("[OK] Headphones, rounding headset: VOL+ steps 60 -> 70 -> 80 -> 90 -> 100 % from the level sent, the "
         "headset's echo is not a change, a volume the user sets on the headset is still followed");

    test_headphones_jack();
    test_wired_book();
    /* MP3 over Bluetooth A2DP headphones under 400 ms RTOS app-task stalls: mono ring, 0 starved packets */
    {
        static ui_model_t m;
        exfat_vol_t vol = {0};
        unsigned mp3_blocks = 8u; /* 8 * 6912 = 55,296 frames (~3.45 s at 16 kHz) */
        for (unsigned b = 0; b < mp3_blocks; b++) {
            memcpy(recording + b * sizeof(g_test_mp3_16k_mono), g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        }
        file_size = (unsigned)(mp3_blocks * sizeof(g_test_mp3_16k_mono));
        channels = 1u;
        s_bt_test_path = "/record/test.mp3";
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10u;
        bt_ready = 1;
        jack_raw = 0;
        jack_on_at = jack_off_at = ~0u;
        jack_glitch_until = jack_on_queued = 0u;
        exit_on_eof = 1;
        bt_tick_hook = NULL;
        bt_reset_dev_keys();
        now_ms = 0;
        time_limit_ms = 60000u;
        ended = 0;
        stall_on = 1;
        last_stall_ms = 0;
        pkts = src_consumed = pkt_credit = 0;
        hp_sink_init(&sink, ring, sizeof(ring));
        hp_sink_set_out_rate(&sink, CONN_RATE);
        aout_bt_attach(&fake_tx, &sink, &k_link, 0);
        aout_set_mode(AOUT_MODE_HEADPHONES);
        assert(openfw_play_file_ui(&vol, "/record", "test.mp3", &m) == 2);
        assert(ended);
        assert(seen_route == AOUT_ROUTE_BT);
        assert(sink.p_ch == 1u && sink.c_ch == 1u);
        assert(src_consumed == mp3_blocks * 12u * 576u);
        assert(mid_pads() == 0u);
        /* Also verify 16 kHz mono MP3 on SPEAKER puts full 576-frame MPEG-2 blocks in 1 DMA slot (not 512+64) */
        s_skip_sample_check = 1;
        s_cur_frames = mp3_blocks * 12u * 576u;
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10u;
        now_ms = 0;
        ended = 0;
        stall_on = 0;
        dac_head = dac_count = dac_submitted = dac_consumed = 0;
        dac_level = dac_starved_ms = dac_writes = max_skew = dac_next = dac_skipped = dac_small_mid = 0;
        aout_set_mode(AOUT_MODE_SPEAKER);
        assert(openfw_play_file_ui(&vol, "/record", "test.mp3", &m) == 2);
        advance(50);
        assert(dac_submitted == mp3_blocks * 12u * 576u && dac_consumed == mp3_blocks * 12u * 576u);
        assert(dac_starved_ms == 0u && dac_writes == mp3_blocks * 12u);
        s_skip_sample_check = 0;
        s_cur_frames = FRAMES;
        s_bt_test_path = "/record/test.wav";
        puts("[OK] MP3 over Bluetooth A2DP headphones & speaker: 16 kHz mono ring, 400 ms/s RTOS stall, 576-frame DAC slots");
    }
    /* 48 kHz stereo MP3 across HEADPHONES, BOTH, and SPEAKER (verifies stereo ring + 512/576-frame DAC batching) */
    {
        unsigned st_blocks = 16u; /* 16 * 8 * 1152 = 147,456 stereo frames (~3.07 s at 48 kHz) */
        assert(st_blocks * sizeof(g_test_mp3_48k_stereo) <= sizeof(recording));
        for (unsigned b = 0; b < st_blocks; b++) {
            memcpy(recording + b * sizeof(g_test_mp3_48k_stereo),
                   g_test_mp3_48k_stereo, sizeof(g_test_mp3_48k_stereo));
        }
        file_size = (unsigned)(st_blocks * sizeof(g_test_mp3_48k_stereo));
        channels = 2u;
        s_cur_rate = 48000u;
        s_cur_frames = st_blocks * 8u * 1152u;
        s_skip_sample_check = 1;
        s_bt_test_path = "/music/track48.mp3";

        aout_mode_t modes[3] = { AOUT_MODE_HEADPHONES, AOUT_MODE_BOTH, AOUT_MODE_SPEAKER };
        for (int mi = 0; mi < 3; mi++) {
            static ui_model_t m;
            exfat_vol_t vol = {0};
            memset(&m, 0, sizeof(m));
            m.cfg.spk_vol = 10u;
            bt_ready = 1;
            jack_raw = 0;
            jack_on_at = jack_off_at = ~0u;
            jack_glitch_until = jack_on_queued = 0u;
            exit_on_eof = 1;
            bt_tick_hook = NULL;
            bt_reset_dev_keys();
            now_ms = 0;
            time_limit_ms = 60000u;
            ended = 0;
            stall_on = 0;
            last_stall_ms = 0;
            pkts = src_consumed = pkt_credit = 0;
            dac_head = dac_count = dac_submitted = dac_consumed = 0;
            dac_level = dac_starved_ms = dac_writes = max_skew = dac_next = dac_skipped = dac_small_mid = 0;
            hp_sink_init(&sink, ring, sizeof(ring));
            hp_sink_set_out_rate(&sink, CONN_RATE);
            aout_bt_attach(&fake_tx, &sink, &k_link, 0);
            aout_set_mode(modes[mi]);
            assert(openfw_play_file_ui(&vol, "/music", "track48.mp3", &m) == 2);
            assert(ended);
            advance(50);
            if (modes[mi] != AOUT_MODE_SPEAKER) {
                assert(hp_sink_channels(&sink) == 2u && sink.ch_mismatch == 0u);
                assert(src_consumed == s_cur_frames && mid_pads() == 0u);
            }
            if (modes[mi] != AOUT_MODE_HEADPHONES) {
                assert(dac_submitted == s_cur_frames && dac_consumed == s_cur_frames && dac_skipped == 0u);
            }
            if (modes[mi] == AOUT_MODE_BOTH) {
                assert(dac_small_mid == 0u && max_skew == 0u);
            }
            if (modes[mi] == AOUT_MODE_SPEAKER) {
                assert(dac_starved_ms == 0u && dac_writes == st_blocks * 8u * 2u);
            }
        }
        s_cur_rate = RATE;
        s_cur_frames = FRAMES;
        s_skip_sample_check = 0;
        s_bt_test_path = "/record/test.wav";
        aout_set_src_channels(2u);
        puts("[OK] 48 kHz stereo MP3 across Bluetooth HEADPHONES, BOTH, and SPEAKER (0 starved packets, balanced 512/576-frame DAC slots)");
    }
    /* Disconnected-headset dead-route guard on 3-chapter .m4b in-file chapter NEXT/PREV skips */
    {
        static ui_model_t m;
        exfat_vol_t vol = {0};
        assert(sizeof(g_test_m4b_16k_3chap) <= sizeof(recording));
        memcpy(recording, g_test_m4b_16k_3chap, sizeof(g_test_m4b_16k_3chap));
        file_size = (unsigned)sizeof(g_test_m4b_16k_3chap);
        channels = 1u;
        s_cur_rate = 16000u;
        s_cur_frames = 77000u;
        s_skip_sample_check = 1;
        s_bt_test_path = "/audiobooks/book.m4b";
        memset(&m, 0, sizeof(m));
        m.cfg.spk_vol = 10u;
        m.player_track_first = 1u;
        m.play_has_prev = 1u;
        m.play_has_next = 1u;
        m.play_item_idx = 1u;
        m.play_item_total = 1u;
        bt_ready = 1;
        jack_raw = 0;
        jack_on_at = jack_off_at = ~0u;
        jack_glitch_until = jack_on_queued = 0u;
        exit_on_eof = 0;
        m4b_disc_stage = 0;
        bt_tick_hook = m4b_disc_chap_hook;
        bt_reset_dev_keys();
        pending_bt_key = BT_HP_KEY_NONE;
        pending_bt_pev = 0u;
        now_ms = 0;
        time_limit_ms = 60000u;
        ended = 0;
        stall_on = 0;
        dac_starts = dac_head = dac_count = dac_submitted = dac_consumed = 0;
        pkts = src_consumed = pkt_credit = 0;
        hp_sink_init(&sink, ring, sizeof(ring));
        hp_sink_set_out_rate(&sink, CONN_RATE);
        aout_bt_attach(&fake_tx, &sink, &k_link, 0);
        aout_set_mode(AOUT_MODE_HEADPHONES);
        assert(openfw_play_file_ui(&vol, "/audiobooks", "book.m4b", &m) == 0);
        assert(m4b_disc_stage == 4 && m.play_state == 1u && dac_starts == 0u);
        bt_tick_hook = NULL;
        exit_on_eof = 1;
        bt_ready = 1;
        s_skip_sample_check = 0;
        s_cur_frames = FRAMES;
        s_bt_test_path = "/record/test.wav";
        aout_set_src_channels(2u);
        puts("[OK] Disconnected headset refuses in-file M4B chapter NEXT/PREV skips and stays paused");
    }
    test_aac_save();
    test_aac_dial(0);
    test_aac_dial(1);
    /* every play / pause the player made reached the HH log hook (main.c bt_hp_health) */
    assert(s_health_pause > 0u && s_health_play > 0u && s_health_play_hs <= s_health_play);
    printf("[OK] HH hook: %u pauses, %u resumes (%u from the headset)\n", (unsigned)s_health_pause,
           (unsigned)s_health_play, (unsigned)s_health_play_hs);
    return 0;
}
