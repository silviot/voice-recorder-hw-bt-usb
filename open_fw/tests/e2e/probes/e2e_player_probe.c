/*
 * E2E Host Probe: Player Base (WAV stream parse, CWX1 seek/words, Speed-mode keys)
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw.h"
#include "openfw_player.h"
#include "openfw_wav.h"
#include "openfw_cwx.h"

/* Minimal stubs required by src/player.c */
int ui_poll_power_button(ui_screen_id_t s, ui_model_t *m, uint32_t now) { (void)s;(void)m;(void)now; return 1; }
int ui_screen_is_off(void) { return 0; }
void ui_render_screen(ui_screen_id_t s, const ui_model_t *m) { (void)s;(void)m; }
void ui_dispatch_tick(void) { }
int  ui_dispatch_is_animating(void) { return 0; }
void ui_settings_defaults(ui_settings_t *cfg) { memset(cfg, 0, sizeof(*cfg)); cfg->spk_vol = 18u; cfg->hp_vol = 18u; }
void openfw_mmio_wfi(void) { }
uint32_t millis(void) { return 0u; }
void wdt_feed(void) { }
void mdelay(uint32_t ms) { (void)ms; }
int keys_read_rec_switch(void) { return 0; }
int keys_read_hp_detect(void) { return 0; }
uint16_t keys_read_adc(void) { return 4095u; }
key_id_t keys_decode(uint16_t raw) { (void)raw; return KEY_NONE; }
int keys_event_pending(void) { return 0; }
int keys_peek_event(key_event_t *o) { (void)o; return 0; }
int keys_pop_event(key_event_t *o) { (void)o; return 0; }
key_id_t keys_flush_events(void) { return KEY_NONE; }
key_id_t keys_state(uint32_t *s) { if (s) *s = 0u; return KEY_NONE; }
void lcd_set_rotation(int r) { (void)r; }
void pmu_poll_charge_manage(void) { }
pmu_chg_state_t pmu_get_charge_state(void) { return PMU_CHG_DISCHARGING; }
uint32_t pmu_read_vbat_mv(void) { return 4000u; }
void rtc_get(rtc_datetime_t *dt) { memset(dt, 0, sizeof(*dt)); }
int audio_dac_start(uint32_t r, uint8_t l) { (void)r;(void)l; return 0; }
int audio_dac_write_stereo(const int16_t *p, uint32_t f) { (void)p; return (int)f; }
int audio_dac_is_busy(void) { return 0; }
void audio_dac_flush(void) { }
uint32_t audio_dac_queued_frames(void) { return 0u; }
void audio_pa_set(int on) { (void)on; }
void audio_dac_stop(void) { }
void audio_dac_set_volume(uint8_t l, uint16_t d) { (void)l;(void)d; }
void audio_dac_set_mute(int m) { (void)m; }
int exfat_find_path(const exfat_vol_t *v, const char *p, exfat_entry_t *e) { (void)v;(void)p;(void)e; return -1; }
int exfat_read_file(const exfat_vol_t *v, const exfat_entry_t *e, uint64_t o, void *d, uint32_t l, uint32_t *g) {
    (void)v;(void)e;(void)o;(void)d;(void)l;(void)g; return -1;
}

typedef struct {
    const uint8_t *buf;
    uint32_t       len;
} mem_cwx_t;

static int mem_cwx_read(void *user, uint32_t offset, void *dst, uint32_t len, uint32_t *out_read)
{
    mem_cwx_t *m = (mem_cwx_t *)user;
    if (offset >= m->len) {
        if (out_read) *out_read = 0u;
        return 0;
    }
    uint32_t avail = m->len - offset;
    uint32_t take = (len < avail) ? len : avail;
    memcpy(dst, m->buf + offset, take);
    if (out_read) *out_read = take;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    const char *cmd = argv[1];

    if (strcmp(cmd, "parse_wav") == 0 && argc >= 3) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) return 1;
        uint8_t hdr[4096];
        size_t n = fread(hdr, 1, sizeof(hdr), f);
        fclose(f);
        wav_stream_info_t info;
        memset(&info, 0, sizeof(info));
        int rc = wav_parse_stream(hdr, (uint32_t)n, &info);
        printf("{\"rc\":%d,\"fmt\":%u,\"ch\":%u,\"rate\":%u,\"bits\":%u,"
               "\"align\":%u,\"spb\":%u,\"data_off\":%u,\"data_bytes\":%u,"
               "\"samples\":%u,\"dur_ms\":%u}\n",
               rc, (unsigned)info.format_tag, (unsigned)info.channels,
               (unsigned)info.sample_rate, (unsigned)info.bits_per_sample,
               (unsigned)info.block_align, (unsigned)info.samples_per_block,
               (unsigned)info.data_offset, (unsigned)info.data_bytes,
               (unsigned)info.total_samples, (unsigned)info.duration_ms);
        return 0;
    }

    if (strcmp(cmd, "parse_cwx") == 0 && argc >= 3) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) return 1;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); return 1; }
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        if (!buf) { fclose(f); return 1; }
        if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return 1; }
        fclose(f);

        mem_cwx_t mc = { buf, (uint32_t)sz };
        cwx_stream_t s;
        int rc_open = cwx_open(&s, mem_cwx_read, &mc, (uint32_t)sz);
        int rc_seek = (rc_open == 0) ? cwx_seek_ms(&s, 0u) : -1;
        uint32_t n_words = 0u;
        int monotonic = 1;
        uint32_t prev_s = 0u;
        cwx_word_t w;
        if (rc_open == 0 && rc_seek == 0) {
            while (cwx_next_word(&s, &w) > 0) {
                if (w.start_ms < prev_s || w.end_ms < w.start_ms) monotonic = 0;
                prev_s = w.start_ms;
                n_words++;
            }
        }
        uint32_t mid_ms = (s.duration_ms > 1000u) ? (s.duration_ms / 2u) : 0u;
        int rc_seek_mid = (rc_open == 0) ? cwx_seek_ms(&s, mid_ms) : -1;
        cwx_word_t w_mid = {0};
        int rc_next_mid = (rc_seek_mid == 0) ? cwx_next_word(&s, &w_mid) : -1;

        printf("{\"rc_open\":%d,\"rc_seek\":%d,\"word_count\":%u,\"read_words\":%u,"
               "\"dur_ms\":%u,\"speakers\":%u,\"monotonic\":%d,"
               "\"rc_seek_mid\":%d,\"rc_next_mid\":%d,\"mid_word_start\":%u}\n",
               rc_open, rc_seek, (unsigned)s.word_count, (unsigned)n_words,
               (unsigned)s.duration_ms, (unsigned)s.speaker_count, monotonic,
               rc_seek_mid, rc_next_mid, (unsigned)w_mid.start_ms);
        free(buf);
        return 0;
    }

    if (strcmp(cmd, "speed_mode_keys") == 0) {
        /* Jump mode (track_first == 0), RIGHT down at t=100 ms, up at t=200 ms (30 ms debounce each way).
         * At 1x the press is silent and the debounced release (230 ms) is a 10 s jump; in the speed dial the
         * debounced press (130 ms) steps the dial and the release is silent. */
        player_keys_t k;
        player_keys_init(&k, KEY_NONE, 0u);
        player_keys_step(&k, KEY_NONE, 99u);
        int act_at_100 = (int)player_keys_step(&k, KEY_RIGHT, 100u);
        int act_at_129 = (int)player_keys_step(&k, KEY_RIGHT, 129u);
        int act_at_130 = (int)player_keys_step(&k, KEY_RIGHT, 130u);
        int act_rel    = (int)player_keys_step(&k, KEY_NONE, 200u);
        int rel_229    = (int)player_keys_step(&k, KEY_NONE, 229u);
        int rel_230    = (int)player_keys_step(&k, KEY_NONE, 230u);

        player_keys_init(&k, KEY_NONE, 0u);
        player_keys_set_dial(&k, 1u);
        player_keys_step(&k, KEY_NONE, 99u);
        int dial_100 = (int)player_keys_step(&k, KEY_RIGHT, 100u);
        int dial_129 = (int)player_keys_step(&k, KEY_RIGHT, 129u);
        int dial_130 = (int)player_keys_step(&k, KEY_RIGHT, 130u);
        (void)player_keys_step(&k, KEY_NONE, 200u);
        int dial_rel = (int)player_keys_step(&k, KEY_NONE, 230u);
        printf("{\"act_100\":%d,\"act_129\":%d,\"act_130\":%d,\"act_rel\":%d,\"rel_229\":%d,\"rel_230\":%d,"
               "\"dial_100\":%d,\"dial_129\":%d,\"dial_130\":%d,\"dial_rel\":%d,"
               "\"want_seek_fwd\":%d,\"want_jump_fwd\":%d}\n",
               act_at_100, act_at_129, act_at_130, act_rel, rel_229, rel_230,
               dial_100, dial_129, dial_130, dial_rel,
               (int)PLAYER_ACT_SEEK_FWD, (int)PLAYER_ACT_JUMP_FWD);
        return 0;
    }

    return 2;
}
