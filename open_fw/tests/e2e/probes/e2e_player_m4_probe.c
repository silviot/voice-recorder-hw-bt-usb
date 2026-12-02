/*
 * E2E Host Probe: M4 Player Keys (track_first release-edge, Hold OK .cwx toggle)
 * Exact boundary sampling at 349/350/351 ms, [480, 980, 1480] ms repeats,
 * and 499/500/501 ms Hold OK while-held + post-release transitions.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw.h"
#include "openfw_player.h"

typedef struct {
    uint32_t t_ms;
    uint8_t  pressed;
    key_id_t key;
} sim_key_ev_t;

static uint32_t     s_now_ms = 0u;
static uint32_t     s_dac_q  = 0u;
static uint8_t      s_with_cwx = 0u;
static key_id_t     s_held_key = KEY_NONE;
static sim_key_ev_t s_evs[32];
static int          s_ev_n = 0;
static int          s_ev_i = 0;

static uint8_t      s_wav_buf[44 + 320000]; /* 10 s 16 kHz mono PCM */
static uint8_t      s_cwx_buf[256];
static uint32_t     s_cwx_len = 0u;

static uint8_t      s_snap_hide[8];
static uint8_t      s_snap_pstate[8];
static uint32_t     s_snap_t[8];
static uint8_t      s_snap_done[8];
static int          s_snap_n = 0;
static uint8_t      s_last_hide = 0u;
static uint8_t      s_last_pstate = 0u;

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void init_media_buffers(void)
{
    uint32_t data_bytes = 320000u;
    memset(s_wav_buf, 0, sizeof(s_wav_buf));
    memcpy(s_wav_buf + 0, "RIFF", 4);
    put_le32(s_wav_buf + 4, 36u + data_bytes);
    memcpy(s_wav_buf + 8, "WAVEfmt ", 8);
    put_le32(s_wav_buf + 16, 16u);
    put_le16(s_wav_buf + 20, 1u);     /* PCM */
    put_le16(s_wav_buf + 22, 1u);     /* mono */
    put_le32(s_wav_buf + 24, 16000u); /* rate */
    put_le32(s_wav_buf + 28, 32000u); /* byte rate */
    put_le16(s_wav_buf + 32, 2u);     /* block align */
    put_le16(s_wav_buf + 34, 16u);    /* bits */
    memcpy(s_wav_buf + 36, "data", 4);
    put_le32(s_wav_buf + 40, data_bytes);

    /* Minimal valid CWX1 sidecar: 64B header + 1 spk (24B) + 10 seek (80B) + 1 word (16B) = 184B */
    memset(s_cwx_buf, 0, sizeof(s_cwx_buf));
    memcpy(s_cwx_buf + 0, "CWX1", 4);
    put_le16(s_cwx_buf + 4, 1u);
    put_le16(s_cwx_buf + 6, 1u);
    put_le32(s_cwx_buf + 8, 10000u);
    put_le32(s_cwx_buf + 12, 1u);
    put_le32(s_cwx_buf + 16, 64u);
    put_le32(s_cwx_buf + 20, 88u);
    put_le32(s_cwx_buf + 24, 10u);
    put_le32(s_cwx_buf + 28, 168u);
    memcpy(s_cwx_buf + 32, "Test", 4);
    put_le16(s_cwx_buf + 64, 0x465Fu);
    memcpy(s_cwx_buf + 68, "Host", 4);
    put_le32(s_cwx_buf + 168, 0u);
    put_le32(s_cwx_buf + 172, 5000u);
    s_cwx_buf[176] = 0u;
    s_cwx_buf[177] = 1u;
    s_cwx_buf[178] = 5u;
    memcpy(s_cwx_buf + 179, "Hello", 5);
    s_cwx_len = 184u;
}

static void check_snaps(void)
{
    for (int i = 0; i < s_snap_n; i++) {
        if (!s_snap_done[i] && s_now_ms >= s_snap_t[i]) {
            s_snap_hide[i]   = s_last_hide;
            s_snap_pstate[i] = s_last_pstate;
            s_snap_done[i]   = 1u;
        }
    }
}

/* Minimal stubs required by src/player.c */
int ui_poll_power_button(ui_screen_id_t s, ui_model_t *m, uint32_t now) { (void)s;(void)m;(void)now; return 1; }
int ui_screen_is_off(void) { return 0; }
void ui_render_screen(ui_screen_id_t s, const ui_model_t *m)
{
    (void)s;
    if (m) {
        s_last_hide   = m->player_hide_cwx;
        s_last_pstate = m->play_state;
    }
    check_snaps();
}
void ui_dispatch_tick(void) { }
int  ui_dispatch_is_animating(void) { return 0; }
void ui_settings_defaults(ui_settings_t *cfg) { memset(cfg, 0, sizeof(*cfg)); cfg->spk_vol = 18u; cfg->hp_vol = 18u; }
void openfw_mmio_wfi(void)
{
    s_now_ms += 1u;
    if (s_dac_q > 16u) s_dac_q -= 16u;
    else s_dac_q = 0u;
    check_snaps();
    if (s_now_ms > 10000u && s_ev_i < s_ev_n) {
        s_evs[s_ev_i].t_ms = s_now_ms;
        s_evs[s_ev_i].pressed = 1u;
        s_evs[s_ev_i].key = KEY_BACK;
    }
}
uint32_t millis(void) { return s_now_ms; }
void wdt_feed(void) { }
void mdelay(uint32_t ms) { s_now_ms += ms; }
int keys_read_rec_switch(void) { return 0; }
int keys_read_hp_detect(void) { return 0; }
uint16_t keys_read_adc(void) { return 4095u; }
key_id_t keys_decode(uint16_t raw) { (void)raw; return KEY_NONE; }
int keys_event_pending(void) { return (s_ev_i < s_ev_n && s_now_ms >= s_evs[s_ev_i].t_ms) ? 1 : 0; }
int keys_peek_event(key_event_t *o)
{
    if (s_ev_i < s_ev_n && s_now_ms >= s_evs[s_ev_i].t_ms) {
        if (o) {
            o->t_ms    = s_evs[s_ev_i].t_ms;
            o->pressed = s_evs[s_ev_i].pressed;
            o->key     = s_evs[s_ev_i].key;
        }
        return 1;
    }
    return 0;
}
int keys_pop_event(key_event_t *o)
{
    if (!keys_peek_event(o)) return 0;
    s_held_key = s_evs[s_ev_i].pressed ? s_evs[s_ev_i].key : KEY_NONE;
    s_ev_i++;
    return 1;
}
key_id_t keys_flush_events(void) { s_held_key = KEY_NONE; return KEY_NONE; }
key_id_t keys_state(uint32_t *s) { if (s) *s = s_now_ms; return s_held_key; }
void lcd_set_rotation(int r) { (void)r; }
void pmu_poll_charge_manage(void) { }
pmu_chg_state_t pmu_get_charge_state(void) { return PMU_CHG_DISCHARGING; }
uint32_t pmu_read_vbat_mv(void) { return 4000u; }
void rtc_get(rtc_datetime_t *dt) { memset(dt, 0, sizeof(*dt)); }
int audio_dac_start(uint32_t r, uint8_t l) { (void)r;(void)l; s_dac_q = 0u; return 0; }
int audio_dac_write_stereo(const int16_t *p, uint32_t f) { (void)p; s_dac_q += f; return (int)f; }
int audio_dac_is_busy(void) { return (s_dac_q > 0u) ? 1 : 0; }
void audio_dac_flush(void) { s_dac_q = 0u; }
uint32_t audio_dac_queued_frames(void) { return s_dac_q; }
void audio_pa_set(int on) { (void)on; }
void audio_dac_stop(void) { s_dac_q = 0u; }
void audio_dac_set_volume(uint8_t l, uint16_t d) { (void)l;(void)d; }
void audio_dac_set_mute(int m) { (void)m; }

int exfat_find_path(const exfat_vol_t *v, const char *p, exfat_entry_t *e)
{
    (void)v;
    if (!p || !e) return -1;
    memset(e, 0, sizeof(*e));
    if (strcmp(p, "/record/test.wav") == 0) {
        snprintf(e->name, sizeof(e->name), "test.wav");
        e->size = sizeof(s_wav_buf);
        e->valid_data_len = e->size;
        e->first_cluster = 10u;
        return 0;
    }
    if (s_with_cwx && strcmp(p, "/record/test.cwx") == 0) {
        snprintf(e->name, sizeof(e->name), "test.cwx");
        e->size = s_cwx_len;
        e->valid_data_len = s_cwx_len;
        e->first_cluster = 20u;
        return 0;
    }
    return -1;
}

int exfat_read_file(const exfat_vol_t *v, const exfat_entry_t *e, uint64_t o, void *d, uint32_t l, uint32_t *g)
{
    (void)v;
    if (!e || !d) return -1;
    const uint8_t *src = (e->first_cluster == 20u) ? s_cwx_buf : s_wav_buf;
    uint32_t tot = (e->first_cluster == 20u) ? s_cwx_len : (uint32_t)sizeof(s_wav_buf);
    uint32_t n = 0u;
    if (o < tot) {
        uint32_t avail = tot - (uint32_t)o;
        n = (l < avail) ? l : avail;
        memcpy(d, src + o, n);
    }
    if (g) *g = n;
    return 0;
}

typedef struct {
    int press_act;
    int hold_act;
    int hold_ms;
    int rel_act;
    int rel_ms;
    int rep_count;
    int rep_ts[16];
    int act_479;
    int act_480;
    int act_481;
} span_res_t;

static void run_hold_span(int track_first, key_id_t k_press, uint32_t press_ms, uint32_t rel_ms, uint32_t end_ms, span_res_t *out)
{
    player_keys_t pk;
    player_keys_init(&pk, KEY_NONE, 0u);
    pk.track_first = (uint8_t)track_first;
    memset(out, 0, sizeof(*out));
    out->hold_ms = -1;
    out->rel_ms  = -1;

    for (uint32_t t = 0u; t <= end_ms; t++) {
        key_id_t raw = (t >= press_ms && t < rel_ms) ? k_press : KEY_NONE;
        player_action_t a = player_keys_step(&pk, raw, t);
        if (t == 479u) out->act_479 = (int)a;
        if (t == 480u) out->act_480 = (int)a;
        if (t == 481u) out->act_481 = (int)a;
        if (a != PLAYER_ACT_NONE) {
            if (t < press_ms + PLAYER_KEY_DEBOUNCE_MS + 5u && out->press_act == 0) {
                out->press_act = (int)a;
            } else if (t < rel_ms) {
                if (out->hold_act == 0) {
                    out->hold_act = (int)a;
                    out->hold_ms  = (int)t;
                }
                if (out->rep_count < 16) out->rep_ts[out->rep_count] = (int)t;
                out->rep_count++;
            } else {
                out->rel_act = (int)a;
                out->rel_ms  = (int)t;
            }
        }
    }
}

static void run_ui_play_scenario(int with_cwx, const sim_key_ev_t *evs, int ev_n, const uint32_t *snap_ts, int snap_n)
{
    s_now_ms      = 0u;
    s_dac_q       = 0u;
    s_with_cwx    = (uint8_t)with_cwx;
    s_held_key    = KEY_NONE;
    s_ev_n        = ev_n;
    s_ev_i        = 0;
    s_snap_n      = snap_n;
    s_last_hide   = 0u;
    s_last_pstate = 0u;
    memcpy(s_evs, evs, (size_t)ev_n * sizeof(sim_key_ev_t));
    memset(s_snap_hide, 0, sizeof(s_snap_hide));
    memset(s_snap_pstate, 0, sizeof(s_snap_pstate));
    memset(s_snap_done, 0, sizeof(s_snap_done));
    for (int i = 0; i < snap_n; i++) s_snap_t[i] = snap_ts[i];

    exfat_vol_t vol;
    memset(&vol, 0, sizeof(vol));
    ui_model_t m;
    memset(&m, 0, sizeof(m));
    ui_settings_defaults(&m.cfg);
    openfw_play_file_ui(&vol, "/record", "test.wav", &m);
}

int main(void)
{
    init_media_buffers();

    /* 1. Tap RIGHT 150 ms (< 350 ms) in track_first=1 */
    span_res_t r_tap, r_349, r_350_exact, r_350;
    run_hold_span(1, KEY_RIGHT, 100u, 250u, 400u, &r_tap);

    /* 2. Exact boundary 349 ms vs 350/351 ms after debounce (100+30=130):
     *    - b349: press=100, raw rel=449 -> debounced release at 479ms (349ms debounced hold) = ACT_TRACK_NEXT
     *    - b350_exact: press=100, raw rel=481 -> hold fires at exact t=480ms, debounced release at 511ms = ACT_SEEK_STOP
     *    - b350: press=100, raw rel=1600 -> repeats at exact [480, 980, 1480], debounced release at 1630ms = ACT_SEEK_STOP */
    run_hold_span(1, KEY_RIGHT, 100u, 449u, 600u, &r_349);
    run_hold_span(1, KEY_RIGHT, 100u, 481u, 600u, &r_350_exact);
    run_hold_span(1, KEY_RIGHT, 100u, 1600u, 1800u, &r_350);

    /* Direct player_keys_edge/tick boundary at 349 vs 350 ms (KEY_RIGHT & KEY_LEFT) */
    player_keys_t pk_e;
    player_keys_init(&pk_e, KEY_NONE, 0u);
    pk_e.track_first = 1u;
    (void)player_keys_edge(&pk_e, KEY_RIGHT, 130u);
    int edge_t479 = (int)player_keys_tick(&pk_e, 479u);
    int edge_r479 = (int)player_keys_edge(&pk_e, KEY_NONE, 479u);
    player_keys_init(&pk_e, KEY_NONE, 0u);
    pk_e.track_first = 1u;
    (void)player_keys_edge(&pk_e, KEY_RIGHT, 130u);
    int edge2_t479 = (int)player_keys_tick(&pk_e, 479u);
    int edge2_t480 = (int)player_keys_tick(&pk_e, 480u);
    int edge2_t481 = (int)player_keys_tick(&pk_e, 481u);
    int edge2_r481 = (int)player_keys_edge(&pk_e, KEY_NONE, 481u);

    player_keys_init(&pk_e, KEY_NONE, 0u);
    pk_e.track_first = 1u;
    (void)player_keys_edge(&pk_e, KEY_LEFT, 130u);
    int prev_349 = (int)player_keys_edge(&pk_e, KEY_NONE, 479u);
    player_keys_init(&pk_e, KEY_NONE, 0u);
    pk_e.track_first = 1u;
    (void)player_keys_edge(&pk_e, KEY_LEFT, 130u);
    int prev_350 = (int)player_keys_tick(&pk_e, 480u);
    player_keys_init(&pk_e, KEY_NONE, 0u);
    pk_e.track_first = 1u;
    (void)player_keys_edge(&pk_e, KEY_LEFT, 130u);
    int prev_479 = (int)player_keys_tick(&pk_e, 479u);
    int prev_480 = (int)player_keys_tick(&pk_e, 480u);
    int prev_rel = (int)player_keys_edge(&pk_e, KEY_NONE, 481u);

    /* 3. Hold OK 499 ms vs 500/501 ms via real openfw_play_file_ui() */
    /* 3a. ok_cwx_499: press 200, rel 699 (499 ms). Snap at 698 (held) and 720 (after release) */
    static const sim_key_ev_t ev_499[] = {
        { 200u, 1u, KEY_ENTER }, { 699u, 0u, KEY_ENTER },
        { 820u, 1u, KEY_BACK },  { 860u, 0u, KEY_BACK },
    };
    static const uint32_t ts_499[] = { 698u, 720u };
    run_ui_play_scenario(1, ev_499, 4, ts_499, 2);
    uint8_t c499_held_h = s_snap_hide[0], c499_held_p = s_snap_pstate[0];
    uint8_t c499_hide   = s_snap_hide[1], c499_pst    = s_snap_pstate[1];

    /* 3b. ok_cwx_500: two >=500ms Hold OK toggles (200..750, 900..1450)
     *     Sample while-held at 699/701 (and 1399/1401) + post-release at 780/1480 */
    static const sim_key_ev_t ev_500[] = {
        { 200u, 1u, KEY_ENTER },  { 750u, 0u, KEY_ENTER },
        { 900u, 1u, KEY_ENTER },  { 1450u, 0u, KEY_ENTER },
        { 1600u, 1u, KEY_BACK },  { 1640u, 0u, KEY_BACK },
    };
    static const uint32_t ts_500[] = { 699u, 701u, 780u, 1399u, 1401u, 1480u };
    run_ui_play_scenario(1, ev_500, 6, ts_500, 6);
    uint8_t c500_h699  = s_snap_hide[0], c500_p699  = s_snap_pstate[0];
    uint8_t c500_h701  = s_snap_hide[1], c500_p701  = s_snap_pstate[1];
    uint8_t c500_h1    = s_snap_hide[2], c500_p1    = s_snap_pstate[2];
    uint8_t c500_h1399 = s_snap_hide[3], c500_p1399 = s_snap_pstate[3];
    uint8_t c500_h1401 = s_snap_hide[4], c500_p1401 = s_snap_pstate[4];
    uint8_t c500_h2    = s_snap_hide[5], c500_p2    = s_snap_pstate[5];

    /* 3c. ok_nocwx_500: no .cwx, Hold OK >= 500ms does not set player_hide_cwx */
    static const sim_key_ev_t ev_nocwx[] = {
        { 200u, 1u, KEY_ENTER }, { 750u, 0u, KEY_ENTER },
        { 900u, 1u, KEY_BACK },  { 940u, 0u, KEY_BACK },
    };
    static const uint32_t ts_nocwx[] = { 820u };
    run_ui_play_scenario(0, ev_nocwx, 4, ts_nocwx, 1);
    uint8_t nocwx_hide = s_snap_hide[0];

    printf("{\"TRACK_HOLD_MS\":%u,\"TRACK_REPEAT_MS\":%u,"
           "\"ACT_TRACK_PREV\":%d,\"ACT_TRACK_NEXT\":%d,\"ACT_SEEK_BACK\":%d,\"ACT_SEEK_FWD\":%d,"
           "\"ACT_SEEK_STOP\":%d,\"ACT_PLAY_PAUSE\":%d,"
           "\"tap150\":{\"press\":%d,\"hold\":%d,\"rel\":%d},"
           "\"b349\":{\"press\":%d,\"hold\":%d,\"rel\":%d,\"rel_ms\":%d,\"act_479\":%d},"
           "\"b350_exact\":{\"press\":%d,\"hold\":%d,\"hold_ms\":%d,\"rel\":%d,\"rel_ms\":%d,\"reps\":%d,\"act_479\":%d,\"act_480\":%d,\"act_481\":%d},"
           "\"b350\":{\"press\":%d,\"hold\":%d,\"hold_ms\":%d,\"rel\":%d,\"rel_ms\":%d,\"reps\":%d,\"act_479\":%d,\"act_480\":%d,\"act_481\":%d,\"rep_times\":[",
           (unsigned)PLAYER_TRACK_HOLD_MS, (unsigned)PLAYER_TRACK_REPEAT_MS,
           (int)PLAYER_ACT_TRACK_PREV, (int)PLAYER_ACT_TRACK_NEXT, (int)PLAYER_ACT_SEEK_BACK, (int)PLAYER_ACT_SEEK_FWD,
           (int)PLAYER_ACT_SEEK_STOP, (int)PLAYER_ACT_PLAY_PAUSE,
           r_tap.press_act, r_tap.hold_act, r_tap.rel_act,
           r_349.press_act, r_349.hold_act, r_349.rel_act, r_349.rel_ms, r_349.act_479,
           r_350_exact.press_act, r_350_exact.hold_act, r_350_exact.hold_ms, r_350_exact.rel_act, r_350_exact.rel_ms, r_350_exact.rep_count, r_350_exact.act_479, r_350_exact.act_480, r_350_exact.act_481,
           r_350.press_act, r_350.hold_act, r_350.hold_ms, r_350.rel_act, r_350.rel_ms, r_350.rep_count, r_350.act_479, r_350.act_480, r_350.act_481);
    for (int i = 0; i < r_350.rep_count; i++) {
        if (i > 0) putchar(',');
        printf("%d", r_350.rep_ts[i]);
    }
    printf("]},"
           "\"edge_boundary\":{\"t479\":%d,\"r479\":%d,\"t2_479\":%d,\"t2_480\":%d,\"t2_481\":%d,\"r2_481\":%d,"
           "\"prev_349\":%d,\"prev_350\":%d,\"prev_479\":%d,\"prev_480\":%d,\"prev_rel\":%d},"
           "\"ok_cwx_499\":{\"held_hide\":%u,\"held_pstate\":%u,\"hide\":%u,\"pstate\":%u},"
           "\"ok_cwx_500\":{\"h699\":%u,\"p699\":%u,\"h701\":%u,\"p701\":%u,\"hide_1\":%u,\"pstate_1\":%u,"
           "\"h1399\":%u,\"p1399\":%u,\"h1401\":%u,\"p1401\":%u,\"hide_2\":%u,\"pstate_2\":%u},"
           "\"ok_nocwx_500\":{\"hide\":%u}}\n",
           edge_t479, edge_r479, edge2_t479, edge2_t480, edge2_t481, edge2_r481,
           prev_349, prev_350, prev_479, prev_480, prev_rel,
           (unsigned)c499_held_h, (unsigned)c499_held_p, (unsigned)c499_hide, (unsigned)c499_pst,
           (unsigned)c500_h699, (unsigned)c500_p699, (unsigned)c500_h701, (unsigned)c500_p701, (unsigned)c500_h1, (unsigned)c500_p1,
           (unsigned)c500_h1399, (unsigned)c500_p1399, (unsigned)c500_h1401, (unsigned)c500_p1401, (unsigned)c500_h2, (unsigned)c500_p2,
           (unsigned)nocwx_hide);
    return 0;
}
