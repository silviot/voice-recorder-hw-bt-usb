/* Host test for the output sink abstraction (include/audio_out.h, src/audio_out.c; docs/BT_A2DP_DESIGN.md §3).
 * Built twice by `make test-bt-hp`:
 *   -DAOUT_TEST_BT0: the BT=0 macros, each aout_* call must reach exactly its audio_dac_* counterpart;
 *   BT=1: src/audio_out.c over a fake DAC (4 slots drained in virtual real time) and the real hp_sink + hp_tx on a
 *   fake stack that completes packets after a fixed delay: routes per mode, async start, no speaker fallback,
 *   mono expansion for the DAC, flush/mute/volume routing, and output mode BOTH: the DAC is delayed so that both
 *   outputs play the same source frame at about the same time.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "audio_out.h"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- fake DAC: 4 slots of up to 1024 frames, drained at the sample rate on the virtual clock ---- */
static struct {
    int running, muted, busy_calls, flushes, stops, starts, vol_calls, vol, start_vol, first_set;
    int whole_slots;
    uint32_t rate, original[4], slots[4], h, n, played, written;
    int16_t first_l[4];       /* first left sample of each slot (alignment probe) */
    uint32_t first_idx[4];
    int16_t first_val;        /* first sample written since the last start */
    int64_t frac;
} D;
/* silicon's audio_dac_start() busy-waits ~50 ms on the app task (mdelay); the jack tests run the stack meanwhile.
 * audio_dac_stop() busy-waits 15-25 ms the same way (g_dac_stop_hook). g_dac_bad_rate: a rate dac_rate_code refuses
 * (silicon: -1 before any register is touched). */
static void (*g_dac_start_hook)(void);
static void (*g_dac_stop_hook)(void);
static uint32_t g_dac_bad_rate;
static int g_dac_seq_check, g_dac_seq_primed;
static int16_t g_dac_seq_exp;
static uint32_t g_dac_seq_gaps;
int audio_dac_start(uint32_t r, uint8_t v)
{
    if (g_dac_bad_rate && r == g_dac_bad_rate) return -1;
    D.running = 1; D.rate = r; D.starts++; D.start_vol = v; D.vol = v; D.first_set = 0;
    if (g_dac_start_hook) g_dac_start_hook();
    return 0;
}
int audio_dac_can_write(void) { return D.running && D.n < AUDIO_DAC_QUEUE_SLOTS; }
int audio_dac_write_stereo(const int16_t *p, uint32_t n)
{
    if (!D.running || D.n == 4 || !n) return 0;
    if (n > 1024) n = 1024;
    if (!D.first_set) { D.first_set = 1; D.first_val = p[0]; }
    if (g_dac_seq_check) {
        for (uint32_t k = 0; k < n; k++) {
            int16_t l = p[2u * k], r = p[2u * k + 1u];
            if (!g_dac_seq_primed) {
                g_dac_seq_primed = 1;
                g_dac_seq_exp = l;
            }
            if (l != g_dac_seq_exp || r != l) {
                g_dac_seq_gaps++;
                g_dac_seq_exp = l;
            }
            g_dac_seq_exp = (int16_t)((g_dac_seq_exp + 1) & 0x7FFF);
        }
    }
    uint32_t i = (D.h + D.n) % 4;
    D.original[i] = D.slots[i] = n; D.first_l[i] = p[0]; D.first_idx[i] = D.written;
    D.n++; D.written += n;
    return (int)n;
}
int audio_dac_is_busy(void) { D.busy_calls++; return D.n != 0; }
void audio_dac_flush(void) { D.flushes++; D.n = 0; }
uint32_t audio_dac_queued_frames(void)
{
    /* Hardware counts the entire active slot until its completion IRQ. */
    const uint32_t *slots = D.whole_slots ? D.original : D.slots;
    uint32_t q = 0;
    for (uint32_t k = 0; k < D.n; k++) q += slots[(D.h + k) % 4];
    return q;
}
void audio_dac_set_mute(int m) { D.muted = m; }
void audio_dac_set_volume(uint8_t v, uint16_t d) { (void)d; D.vol = v; D.vol_calls++; }
void audio_dac_stop(void) { D.stops++; D.running = 0; D.n = 0; if (g_dac_stop_hook) g_dac_stop_hook(); }
static int64_t g_dac_slow_ppm;   /* the DAC's clock runs this much slower than the headset's pacing (drift test) */
static __attribute__((unused)) void dac_run_us(int64_t us)
{
    if (!D.running) return;
    D.frac += us * D.rate - us * D.rate * g_dac_slow_ppm / 1000000;
    uint32_t frames = (uint32_t)(D.frac / 1000000);
    D.frac -= (int64_t)frames * 1000000;
    while (frames && D.n) {
        uint32_t *s = &D.slots[D.h];
        uint32_t k = frames < *s ? frames : *s;
        *s -= k; frames -= k; D.played += k;
        if (!*s) { D.h = (D.h + 1) % 4; D.n--; }
    }
}

#ifdef AOUT_TEST_BT0
int main(void)
{
    int16_t pcm[8] = { 0 };
    CHECK(aout_start(16000, 18) == 0 && D.starts == 1 && D.rate == 16000, "start");
    CHECK(aout_write(pcm, 4, 2) == 4 && D.written == 4, "write");
    CHECK(aout_queued_frames() == 4, "queued");
    CHECK(aout_is_busy() == 1 && D.busy_calls == 1, "busy");
    aout_set_mute(1); CHECK(D.muted == 1, "mute");
    aout_set_volume(3, 0x1FF); CHECK(D.vol_calls == 1, "volume");
    aout_flush(); CHECK(D.flushes == 1 && D.n == 0, "flush");
    aout_stop(); CHECK(D.stops == 1, "stop");
    CHECK(aout_is_bt() == 0, "is_bt");
    printf("test_audio_out (BT=0 macros): %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
#else
#include "hp_sink.h"
#include "hp_tx.h"
#include "playback_trace.h"

/* ---- fake stack: every packet completes (NOCP) g_delay_us after it is sent ---- */
#define DELAY_US 60000
static int64_t g_delay_us = DELAY_US;
static int64_t g_now = 1000000;
static hp_tx_t T;
static hp_sink_t S;
static int16_t g_ring[16384];   /* 32 KiB heap-like ring (BOTH) */
static hp_txq_stat_t g_st;
static struct { int64_t done; uint16_t nf; } g_inflight[256];
static int g_ih, g_in;
static uint16_t g_txq_nf[32], g_txq_bytes[32];
static uint32_t g_link_Bps;   /* nonzero for serialized, byte-limited delivery */
static int64_t g_last_done;
static int g_qh, g_qn, g_down_cap;
static int g_ready = 1, g_start_req, g_refuse_once;
static uint32_t g_acked_sbc;
static int64_t f_now(void *c) { (void)c; return g_now; }
static void *f_alloc(void *c, uint32_t len, uint8_t **d) { (void)c; uint8_t *b = malloc(len); *d = b; return b; }
static void f_free(void *c, void *b) { (void)c; free(b); }
static void stack_deq_to_down(void)
{
    while (g_qn > 0 && (g_down_cap <= 0 || g_in < g_down_cap)) {
        uint16_t nf = g_txq_nf[g_qh];
        uint32_t bytes = g_txq_bytes[g_qh];
        g_qh = (g_qh + 1) % 32;
        g_qn--;
        g_st.deq_pkts++;
        g_st.deq_sbc += nf;
        if (g_link_Bps) {
            if (g_last_done < g_now) g_last_done = g_now;
            g_last_done += (int64_t)bytes * 1000000 / g_link_Bps;
        } else {
            g_last_done = g_now + g_delay_us;
        }
        g_inflight[(g_ih + g_in) % 256].done = g_last_done;
        g_inflight[(g_ih + g_in) % 256].nf = nf;
        g_in++;
    }
}
static int f_send(void *c, void *b, uint32_t len, uint16_t nf, uint32_t ts)
{
    (void)c; (void)ts;
    if (g_refuse_once) {
        g_refuse_once = 0;
        return HP_SEND_FAIL; /* caller frees this already-encoded packet */
    }
    free(b);
    g_st.enq_pkts++; g_st.enq_sbc += nf;
    g_txq_bytes[(g_qh + g_qn) % 32] = (uint16_t)(len + 17u);   /* L2CAP, RTP and SBC headers */
    g_txq_nf[(g_qh + g_qn) % 32] = nf;
    g_qn++;
    stack_deq_to_down();
    return HP_SEND_OK;
}
static void f_stat(void *c, hp_txq_stat_t *s) { (void)c; *s = g_st; s->qlen = (uint32_t)g_qn; }
static uint32_t f_drop(void *c)
{
    (void)c;
    uint32_t fl = 0;
    while (g_qn > 0) {
        uint16_t nf = g_txq_nf[g_qh];
        g_qh = (g_qh + 1) % 32;
        g_qn--;
        g_st.flushed_pkts++;
        g_st.flushed_sbc += nf;
        fl += nf;
    }
    return fl;
}
static const hp_tx_ops_t k_ops = { f_now, NULL, f_alloc, f_free, f_send, f_stat, f_drop, NULL, NULL };
static int link_ready(void) { return g_ready; }
static void link_start(void) { g_start_req++; }
static const aout_bt_link_t k_link = { link_ready, link_start };

static int g_nocp_hold;
static void stack_run(void)
{
    if (!g_nocp_hold) {
        while (g_in && g_inflight[g_ih].done <= g_now) {
            g_acked_sbc += g_inflight[g_ih].nf;
            hp_tx_on_nocp(&T, 1);
            g_ih = (g_ih + 1) % 256; g_in--;
        }
    }
    stack_deq_to_down();
}

/* source: a ramp so that every frame's value identifies it (index mod 32768) */
static uint32_t g_src_idx;
static void write_some(uint8_t ch)
{
    int16_t buf[2 * 160];
    for (;;) {
        for (uint32_t i = 0; i < 160; i++)
            for (uint32_t c = 0; c < ch; c++) buf[i * ch + c] = (int16_t)((g_src_idx + i) & 0x7FFF);
        int k = aout_write(buf, 160, ch);
        g_src_idx += (uint32_t)k;
        if (k < 160) return;
    }
}

static void setup_bt_ring(uint32_t ring_bytes)
{
    memset(&g_st, 0, sizeof(g_st));
    g_ih = g_in = 0; g_qh = g_qn = 0; g_acked_sbc = 0;
    hp_sink_init(&S, g_ring, ring_bytes);
    hp_tx_init(&T, &k_ops, &S, NULL);
    hp_sbc_cfg_t c = { 48000, HP_SBC_JOINT_STEREO, 16, 8, HP_SBC_LOUDNESS, 2, 35 };
    hp_tx_set_cfg(&T, &c, 900);
}

static void setup_bt(void)
{
    setup_bt_ring(sizeof(g_ring));
}

static void test_music_track_change(void)
{
    memset(&D, 0, sizeof(D));
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_src_channels(2);
    aout_set_mode(AOUT_MODE_BOTH);
    CHECK(aout_start(44100, 13) == 0 && aout_route() == AOUT_ROUTE_BOTH, "music start");
    const int16_t old[2] = { 100, -100 };
    CHECK(aout_write(old, 1, 2) == 1 && audio_dac_write_stereo(old, 1) == 1, "both queues primed");
    uint32_t drop = T.drop_req;
    aout_next_track();
    CHECK(aout_route() == AOUT_ROUTE_NONE && D.running && D.muted && !D.n && !D.stops &&
          !S.tap_on && !hp_sink_queued(&S) && T.drop_req == drop + 1u, "old track dropped on both outputs");
    CHECK(aout_start(44100, 19) == 0 && D.starts == 1 && !D.stops && !D.muted && D.vol == 19 &&
          S.tap_on && !hp_sink_tap_avail(&S), "same rate avoids both analog delays");
    aout_next_track();
    CHECK(aout_start(48000, 12) == 0 && D.stops == 1 && D.starts == 2 && D.rate == 48000,
          "rate change restarts the DAC");
    aout_next_track();
    aout_stop();
    CHECK(!D.running && D.stops == 2, "leaving shuffle before another file opens releases DAC");
    CHECK(aout_start(48000, 20) == 0, "restart after exit");
    aout_next_track();
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_jack(0);
    CHECK(aout_start(48000, 12) == 0 && aout_route() == AOUT_ROUTE_BT && !D.running && !aout_spk_ok(),
          "headset alone never retains the DAC");
    aout_stop();
    aout_set_jack(1);
    CHECK(aout_start(44100, 13) == 0 && aout_route() == AOUT_ROUTE_BOTH, "wired jack beside headset");
    aout_next_track();
    aout_set_jack(0);
    g_ready = 0;
    CHECK(aout_start(44100, 13) < 0 && !D.running && !aout_spk_ok(), "disconnect cannot start speaker");
    g_ready = 1;
    aout_stop();
}

static void test_routes(void)
{
    int16_t m[64];
    for (int i = 0; i < 64; i++) m[i] = (int16_t)i;
    /* SPEAKER: the DAC, mono expanded */
    aout_set_mode(AOUT_MODE_SPEAKER);
    CHECK(aout_start(16000, 18) == 0 && aout_route() == AOUT_ROUTE_DAC && !aout_is_bt(), "speaker route");
    CHECK(aout_write(m, 64, 1) == 64 && D.written == 64, "mono to DAC");
    aout_stop();
    CHECK(D.stops == 1 && aout_route() == AOUT_ROUTE_NONE, "stop");
    /* HEADPHONES without a headset: -1, never the speaker */
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_bt_attach(NULL, NULL, NULL, 0);
    int starts = D.starts;
    CHECK(aout_start(16000, 18) == -1 && D.starts == starts, "no headset: refused, DAC untouched");
    /* with a headset: async start, the ring accepts at once, queued counts the wait */
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 1);
    CHECK(aout_start(16000, 31) == 0 && aout_route() == AOUT_ROUTE_BT && aout_is_bt() && g_start_req == 1, "bt route");
    CHECK(aout_write(m, 64, 1) == 0, "mono write into a stereo ring refused (ch must match or be 2)");
    aout_set_src_channels(1);
    CHECK(aout_start(16000, 31) == 0, "restart mono");
    CHECK(aout_write(m, 64, 1) == 64, "mono ring");
    CHECK(g_start_req >= 3, "demand start on accepted writes (%d)", g_start_req);
    uint32_t q = aout_queued_frames();
    CHECK(q == 64u, "queued = ring before START (%u)", q);
    CHECK(aout_is_busy(), "busy while queued");
    CHECK(aout_has_read_slack(999, 64) && !aout_has_read_slack(1, 65), "BT slack uses PCM ring only");
    CHECK(!HP_LD(&S.input_done) && aout_drain_busy() && HP_LD(&S.input_done), "publish EOF while queued");
    CHECK(aout_write(m, 64, 1) == 64 && !HP_LD(&S.input_done), "a new block reopens the input");
    CHECK(aout_drain_busy(), "drain the new block");
    aout_report_refill(60000u);
    CHECK(HP_LD(&S.refill_ms) == 255, "slow refill wrapped");
    aout_report_refill(96u);
    CHECK(HP_LD(&S.refill_ms) == 96, "refill not published");
    aout_flush();
    CHECK(!HP_LD(&S.input_done) && !HP_LD(&S.refill_ms), "flush clears producer state");
    CHECK(aout_queued_frames() == 0u, "flush: 0 at once");
    aout_set_mute(1);
    CHECK(HP_LD(&S.mute) == 1 && D.muted == 0, "mute routed to the sink only");
    aout_set_volume(16, 0x1FF);
    CHECK(HP_LD(&S.gain_q15) == 2068, "volume -> Q15 gain (%u)", HP_LD(&S.gain_q15));
    aout_stop();
    /* BOTH while the ring borrows the DAC buffer: degraded to the headset */
    aout_set_mode(AOUT_MODE_BOTH);
    CHECK(aout_start(16000, 31) == 0 && aout_route() == AOUT_ROUTE_BT, "BOTH degraded");
    aout_stats_t st;
    aout_get_stats(&st);
    CHECK(st.both_degraded == 1, "counted");
    aout_stop();
    /* BOTH without a headset: just the speaker */
    g_ready = 0;
    CHECK(aout_start(16000, 31) == 0 && aout_route() == AOUT_ROUTE_DAC, "BOTH without headset = speaker");
    aout_stop();
    g_ready = 1;
    aout_set_src_channels(2);
}

/* HEADPHONES fallback (docs/BT_A2DP_HP_SESSION.md "Output follows the headset"): without a headset stream the DAC
 * (wired jack / speaker) starts only with the permission a play press gives; a start that reaches the headset takes
 * the permission back, so the next start without a headset (an autoplay next file) is refused again. */
static void test_fallback(void)
{
    aout_stats_t st0, st1;
    aout_get_stats(&st0);
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    g_ready = 0;
    int starts = D.starts;
    CHECK(aout_start(16000, 18) == -1 && aout_route() == AOUT_ROUTE_NONE && D.starts == starts,
          "headset down, no play press: refused, the DAC untouched");
    CHECK(!aout_bt_missing(), "nothing plays: no fallback");
    aout_set_fallback_ok(1);
    CHECK(aout_start(16000, 18) == 0 && aout_route() == AOUT_ROUTE_DAC && !aout_is_bt() && D.starts == starts + 1,
          "headset down, play pressed: the DAC (fallback)");
    CHECK(aout_bt_missing() && aout_fallback_ok(), "fallback route reported, permission kept for the next file");
    aout_get_stats(&st1);
    CHECK(st1.fallback_starts == st0.fallback_starts + 1u && st1.start_no_bt == st0.start_no_bt + 1u,
          "counted (fallback %u, refused %u)", st1.fallback_starts - st0.fallback_starts,
          st1.start_no_bt - st0.start_no_bt);
    aout_stop();
    /* the headset is back: the restart goes to it and the permission ends */
    g_ready = 1;
    CHECK(aout_start(16000, 18) == 0 && aout_route() == AOUT_ROUTE_BT && !aout_bt_missing(), "headset back: BT");
    CHECK(!aout_fallback_ok(), "audio reached the headset: permission cleared");
    aout_stop();
    g_ready = 0;
    CHECK(aout_start(16000, 18) == -1 && aout_route() == AOUT_ROUTE_NONE, "next start without a play press: refused");
    /* the session stopped under a headset-only file: no route, never the DAC by itself */
    g_ready = 1;
    CHECK(aout_start(16000, 18) == 0 && aout_route() == AOUT_ROUTE_BT, "BT again");
    aout_bt_attach(NULL, NULL, NULL, 0);
    CHECK(aout_route() == AOUT_ROUTE_NONE && !aout_bt_missing(), "detach: NONE, not the DAC");
    aout_stop();
    /* BOTH needs no permission (the speaker plays there anyway) and reports the missing headset */
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_BOTH);
    g_ready = 0;
    CHECK(aout_start(16000, 18) == 0 && aout_route() == AOUT_ROUTE_DAC && aout_bt_missing(), "BOTH, no headset");
    aout_stop();
    aout_set_mode(AOUT_MODE_SPEAKER);
    CHECK(aout_start(16000, 18) == 0 && !aout_bt_missing(), "SPEAKER: the DAC is no fallback");
    aout_stop();
    g_ready = 1;
}

/* BOTH: run 6 s of a 16 kHz stereo ramp; every 10 ms compare which source frame each output plays now. */
static void test_both_alignment(void)
{
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_BOTH);
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(16000, 31) == 0 && aout_route() == AOUT_ROUTE_BOTH, "both route");
    write_some(2);
    /* STARTED arrives 100 ms later (async): the ring waits, the DAC is held back meanwhile */
    for (int ms = 0; ms < 100; ms++) { g_now += 1000; dac_run_us(1000); write_some(2); }
    uint32_t tick = hp_tx_start(&T);
    CHECK(tick == 20, "start");
    int64_t next = g_now;
    int32_t worst = 0;
    double sum = 0; int nsum = 0;
    for (int ms = 0; ms < 6000; ms++) {
        g_now += 1000;
        dac_run_us(1000);
        stack_run();
        if (g_now >= next) { hp_tx_tick(&T); next += tick * 1000; }
        write_some(2);
        if (ms > 1500 && ms % 10 == 0) {
            /* headset plays: acked SBC frames (128 @ 48 kHz = 42.67 @ 16 kHz) minus its latency (150 ms) */
            double bt_heard = g_acked_sbc * 128.0 / 3.0 - 150 * 16;
            double dac_heard = D.played;
            int32_t diff = (int32_t)(dac_heard - bt_heard);
            if (abs(diff) > worst) worst = abs(diff);
            sum += diff; nsum++;
        }
    }
    aout_stats_t st;
    aout_get_stats(&st);
    printf("  BOTH at 16 kHz: DAC vs headset offset mean %.1f ms, worst %.1f ms (DAC fed %u frames in %u calls)\n",
           sum / nsum / 16.0, worst / 16.0, st.dac_pump_frames, st.dac_pump_calls);
    CHECK(worst <= 16 * 40, "alignment worst %d frames (> 40 ms)", worst);
    CHECK(D.played > 16000 * 5, "DAC played (%u)", D.played);
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
}

/* BOTH, merge review r3 #1: the player stops writing (speed dial at 8x+, or at its end) and only asks
 * aout_queued_frames. The DAC must keep being fed until it has every frame the headset got, and the output must not
 * count as drained (the dial's end flushes then) while the DAC still holds some. */
static void test_both_drain(int refuse)
{
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_BOTH);
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(16000, 31) == 0 && aout_route() == AOUT_ROUTE_BOTH, "both route");
    uint32_t tick = hp_tx_start(&T);
    int64_t next = g_now;
    unsigned small_mid_writes = 0;
    for (int ms = 0; ms < 1000; ms++) {   /* 1 s of normal playback */
        if (refuse && ms == 500) g_refuse_once = 1;
        g_now += 1000; dac_run_us(1000); stack_run();
        if (g_now >= next) { hp_tx_tick(&T); next += tick * 1000; }
        uint32_t w0 = D.h, n0 = D.n;
        (void)w0;
        write_some(2);
        if (n0 > 0u && D.n > n0 && hp_sink_queued(&S) > 0u) {
            for (uint32_t k = n0; k < D.n; k++) {
                if (D.slots[(D.h + k) % 4u] < 512u) small_mid_writes++;
            }
        }
    }
    CHECK(small_mid_writes == 0u, "BOTH fragmented DAC slots mid-stream (%u small writes)", small_mid_writes);
    uint32_t total = g_src_idx;
    CHECK(D.written < total, "the tap holds frames back while writing (%u of %u)", D.written, total);
    int drained_ms = -1, early = 0;
    for (int ms = 0; ms < 2000; ms++) {   /* no more writes */
        g_now += 1000; dac_run_us(1000); stack_run();
        if (g_now >= next) { hp_tx_tick(&T); next += tick * 1000; }
        if ((refuse ? !aout_is_busy() : aout_queued_frames() == 0u) && drained_ms < 0) {
            drained_ms = ms;
            early = D.n != 0 || hp_sink_tap_avail(&S) != 0u;
        }
    }
    printf("  BOTH drain (refusal %d): finished after %d ms, DAC got %u of %u frames\n", refuse, drained_ms, D.written, total);
    CHECK(D.written == total, "the DAC got every frame (%u of %u)", D.written, total);
    CHECK(drained_ms >= 0 && !early, "queued 0 only once the DAC played everything (at %d ms, early %d)", drained_ms,
          early);
    if (refuse) {
        CHECK(T.lost_src != 0 && aout_queued_frames() == T.lost_src, "rewind debt retained after DAC drains");
        CHECK(!aout_has_read_slack(0, 1) && !aout_has_read_slack(1, 0), "neither output can play rewind debt");
    }
    /* volume, audit r3 bug 2: an absolute-volume headset at unity must not take the DAC to 31 */
    aout_set_volume_split(9, 31, 0x1FF);
    CHECK(D.vol == 9 && HP_LD(&S.gain_q15) == 32768u, "split volume: DAC %d, headset gain %u", D.vol,
          HP_LD(&S.gain_q15));
    aout_set_volume(12, 0x1FF);
    CHECK(D.vol == 12 && HP_LD(&S.gain_q15) == 990u, "same volume on both: DAC %d, gain %u", D.vol, HP_LD(&S.gain_q15));
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
}

/* ---- output mode HEADPHONES and the wired jack (user request 2026-12-02) ---- */
static uint32_t g_tick_ms;
static int64_t g_next_tick;
static uint32_t g_dac_dry_ms;   /* ms the running DAC had nothing queued (the jack / speaker heard a gap) */
static uint32_t g_min_ring = ~0u;   /* the headset's ring share right after the player's writes, lowest seen */
static uint8_t g_jch = 2;
static int g_wav;
static int16_t wav_slot[2u * AUDIO_DAC_SLOT_FRAMES];
static int read_wav_ramp(void *ctx, uint32_t frame, uint32_t n, int16_t *lr)
{
    (void)ctx;
    CHECK(audio_dac_can_write() && n <= AUDIO_DAC_SLOT_FRAMES, "speculative WAV read");
    for (uint32_t i = 0; i < n; i++) lr[2u * i] = lr[2u * i + 1u] = (int16_t)((frame + i) & 0x7FFFu);
    return 0;
}

static void run_ms(int ms, int app)   /* the clock, the stack and the BTC tick; app: the player writes every ms */
{
    for (int i = 0; i < ms; i++) {
        g_now += 1000;
        dac_run_us(1000);
        if (D.running && D.n == 0) g_dac_dry_ms++;
        stack_run();
        if (g_now >= g_next_tick) { hp_tx_tick(&T); g_next_tick += g_tick_ms * 1000; }
        if (app) {
            if (g_wav) CHECK(!aout_wav_refill(g_src_idx, UINT32_MAX, wav_slot, read_wav_ramp, NULL), "WAV refill");
            write_some(g_jch);
            if (hp_sink_queued(&S) < g_min_ring) g_min_ring = hp_sink_queued(&S);
        }
    }
}
static void dac_start_cost(void) { run_ms(55, 0); }   /* the app task busy in audio_dac_start, the BTC tick runs */

/* Routes and the speaker guard: the jack plays with the headset (BOTH) or alone (no headset, no press), never makes
 * the speaker eligible; the fallback a press allowed still may; modes SPEAKER and BOTH ignore the jack state. */
static void test_jack_routes(void)
{
    aout_stats_t s0, s1;
    aout_get_stats(&s0);
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    aout_set_jack(0);
    g_ready = 1;
    CHECK(aout_start(16000, 18) == 0 && aout_route() == AOUT_ROUTE_BT && !aout_spk_ok(), "HP, no jack: BT, no PA");
    aout_stop();
    aout_set_jack(1);
    int starts = D.starts;
    CHECK(aout_start(16000, 12) == 0 && aout_route() == AOUT_ROUTE_BOTH && D.starts == starts + 1 && D.start_vol == 12,
          "HP + jack at the start: headset and jack (BOTH), the DAC at the level given");
    CHECK(!aout_spk_ok() && !aout_jack_only() && !aout_bt_missing() && aout_is_bt(), "HP BOTH: never the speaker");
    CHECK(aout_jack_follow(12, 0) == 0, "already in line: nothing to do");
    aout_bt_attach(NULL, NULL, NULL, 0);
    CHECK(aout_route() == AOUT_ROUTE_DAC && aout_jack_only() && !aout_spk_ok(),
          "the session stops under HP BOTH: the jack's DAC goes on, still never the speaker");
    aout_stop();
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    g_ready = 0;
    starts = D.starts;
    CHECK(aout_start(16000, 12) == 0 && aout_route() == AOUT_ROUTE_DAC && aout_jack_only() && !aout_spk_ok() &&
          aout_bt_missing() && D.starts == starts + 1, "HP, no headset, no press, jack: the jack alone, no PA");
    aout_stop();
    aout_set_fallback_ok(1);
    CHECK(aout_start(16000, 12) == 0 && aout_route() == AOUT_ROUTE_DAC && !aout_jack_only() && aout_spk_ok(),
          "HP, no headset, a play press: the fallback (speaker eligible once the jack goes)");
    aout_stop();
    aout_set_fallback_ok(0);
    aout_set_jack(0);
    CHECK(aout_start(16000, 12) == -1 && aout_route() == AOUT_ROUTE_NONE && !aout_spk_ok(),
          "HP, no headset, no press, no jack: refused as before");
    aout_get_stats(&s1);
    CHECK(s1.jack_starts == s0.jack_starts + 1u, "jack-alone start counted (%u)", s1.jack_starts - s0.jack_starts);
    /* the ring in the DAC's buffer: no BOTH, the jack is not added */
    g_ready = 1;
    aout_bt_attach(&T, &S, &k_link, 1);
    aout_set_jack(1);
    CHECK(aout_start(16000, 12) == 0 && aout_route() == AOUT_ROUTE_BT, "HP + jack, ring in the DAC buffer: BT");
    CHECK(aout_jack_follow(12, 0) == -1 && aout_route() == AOUT_ROUTE_BT, "the jack cannot join: -1, route kept");
    aout_stop();
    aout_bt_attach(&T, &S, &k_link, 0);
    /* modes BOTH and SPEAKER: the jack state changes nothing */
    aout_set_mode(AOUT_MODE_BOTH);
    aout_set_jack(1);
    CHECK(aout_start(16000, 12) == 0 && aout_route() == AOUT_ROUTE_BOTH && aout_spk_ok(), "BOTH as before");
    aout_set_jack(0);
    CHECK(aout_jack_follow(12, 0) == 0 && aout_route() == AOUT_ROUTE_BOTH, "BOTH: no jack follow");
    aout_stop();
    aout_set_mode(AOUT_MODE_SPEAKER);
    aout_set_jack(1);
    CHECK(aout_start(16000, 12) == 0 && aout_route() == AOUT_ROUTE_DAC && aout_spk_ok() && !aout_jack_only(),
          "SPEAKER as before");
    CHECK(aout_jack_follow(12, 0) == 0, "SPEAKER: no jack follow");
    aout_stop();
    aout_set_jack(0);
    /* the mute state carries to a DAC that joins in place (a plug while paused stays silent) */
    aout_set_mode(AOUT_MODE_HEADPHONES);
    CHECK(aout_start(16000, 12) == 0 && aout_route() == AOUT_ROUTE_BT, "BT");
    aout_set_mute(1);
    aout_set_jack(1);
    D.muted = 0;
    CHECK(aout_jack_follow(12, 0) == 1 && aout_route() == AOUT_ROUTE_BOTH && D.muted == 1, "plug while muted: DAC muted");
    aout_stop();
    aout_set_jack(0);
    aout_set_mode(AOUT_MODE_SPEAKER);
}

/* The jack joins and leaves a file that streams to the headset, in place: no flush of the ring, no START / drop, no
 * starved headset packet although the app task spends 55 ms in audio_dac_start (48 kHz stereo on the 16 KiB
 * firmware ring: 85 ms, the tightest case); the jack starts at the newest ring frame. */
static void test_jack_inplace(void)
{
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    aout_set_jack(0);
    aout_set_src_channels(2);
    g_jch = 2;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    aout_stats_t s0, s1;
    aout_get_stats(&s0);
    CHECK(aout_start(48000, 20) == 0 && aout_route() == AOUT_ROUTE_BT, "BT");
    write_some(2);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    uint32_t pad0 = T.st.pad_pcm, gen0 = HP_LD(&S.flush_gen), drop0 = T.drop_req, flush0 = T.flush_req;
    uint32_t acked0 = g_acked_sbc;
    CHECK(T.started && pad0 == 0u, "streaming, no pad yet (%u)", pad0);
    aout_set_jack(1);
    uint32_t wr_at = g_src_idx;
    g_dac_start_hook = dac_start_cost;
    CHECK(aout_jack_follow(9, 0) == 1 && aout_route() == AOUT_ROUTE_BOTH, "plug: BOTH in place");
    g_dac_start_hook = NULL;
    CHECK(D.starts == 1 && D.start_vol == 9 && D.rate == 48000, "the DAC started once at the level given (%d)",
          D.start_vol);
    run_ms(2000, 1);
    CHECK(T.st.pad_pcm == pad0, "plug: the headset never starved (%u pad PCM frames)", T.st.pad_pcm - pad0);
    CHECK(HP_LD(&S.flush_gen) == gen0 && T.drop_req == drop0 && T.flush_req == flush0 && T.started,
          "plug: the headset stream and ring untouched (no flush, drop or restart)");
    CHECK(g_acked_sbc - acked0 > 600u && D.played > 48000u, "both outputs played (acked %u SBC frames, "
          "jack %u)", g_acked_sbc - acked0, D.played);
    CHECK(D.first_set && D.first_val == (int16_t)(wr_at & 0x7FFFu), "the jack starts at the newest frame at the plug "
          "(%d, want %d)", D.first_val, (int)(wr_at & 0x7FFFu));
    aout_set_jack(0);
    int stops = D.stops;
    uint32_t pad1 = T.st.pad_pcm;
    CHECK(aout_jack_follow(9, 0) == 1 && aout_route() == AOUT_ROUTE_BT && D.stops == stops + 1 && !S.tap_on,
          "unplug: BT in place, the DAC stopped, the tap closed");
    CHECK(aout_jack_follow(9, 0) == 0, "unplug: in line");
    run_ms(1000, 1);
    CHECK(T.st.pad_pcm == pad1 && HP_LD(&S.flush_gen) == gen0 && T.drop_req == drop0 && T.flush_req == flush0,
          "unplug: the headset plays on untouched (pads %u)", T.st.pad_pcm - pad1);
    aout_get_stats(&s1);
    CHECK(s1.jack_adds == s0.jack_adds + 1u && s1.jack_drops == s0.jack_drops + 1u, "counted");
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
}

/* A jack plugged mid-stream joins in step with the headset (16 kHz mono on the 16 KiB firmware ring). */
static void test_jack_alignment(void)
{
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_jack(0);
    aout_set_src_channels(1);
    g_jch = 1;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(16000, 20) == 0 && aout_route() == AOUT_ROUTE_BT, "BT");
    write_some(1);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    aout_set_jack(1);
    uint32_t f0 = g_src_idx;
    CHECK(aout_jack_follow(20, 0) == 1, "plug");
    int32_t worst = 0;
    double sum = 0;
    int nsum = 0;
    for (int ms = 0; ms < 4000; ms++) {
        run_ms(1, 1);
        if (ms > 1500 && ms % 10 == 0) {
            double bt_heard = g_acked_sbc * 128.0 / 3.0 - 150 * 16;
            double dac_heard = (double)f0 + D.played;
            int32_t diff = (int32_t)(dac_heard - bt_heard);
            if (abs(diff) > worst) worst = abs(diff);
            sum += diff;
            nsum++;
        }
    }
    printf("  HEADPHONES + jack plugged mid-stream at 16 kHz mono: jack vs headset offset mean %.1f ms, worst %.1f ms\n",
           sum / nsum / 16.0, worst / 16.0);
    CHECK(worst <= 16 * 40, "alignment worst %d frames (> 40 ms)", worst);
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    aout_set_jack(0);
    aout_set_src_channels(2);
    g_jch = 2;
}

/* Review 2026-12-03 (2) #1: with the jack in, the headset must keep enough of the ring to ride out the player task's
 * pauses (SD reads, UI) at 44.1 / 48 kHz stereo on the 16 KiB firmware ring (4096 frames = 85 ms). The tap trails the
 * headset reader; at half the ring (output Both's cap) the headset kept 10-43 ms. 48 kHz stereo, 20 pauses of pause_ms
 * one every 200 ms (the BTC tick and the DAC run on, nothing is written): the headset's pad PCM frames (dropouts).
 * mode: HEADPHONES or BOTH; jack: the jack plugged (HEADPHONES) at the start. unplug_ms: in HEADPHONES + jack, also
 * pull and plug the jack again at every pause, audio_dac_stop() costing unplug_ms of app time. */
static void dac_stop_cost_15(void) { run_ms(15, 0); }
static void dac_stop_cost_25(void) { run_ms(25, 0); }
static uint32_t share_pads(aout_mode_t mode, int jack, int pause_ms, int unplug_ms, uint32_t *dry_ms)
{
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(mode);
    aout_set_fallback_ok(0);
    aout_set_jack(jack);
    aout_set_src_channels(2);
    g_jch = 2;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(48000, 20) == 0 && aout_route() == ((jack || mode == AOUT_MODE_BOTH) ? AOUT_ROUTE_BOTH
                                                                                          : AOUT_ROUTE_BT), "route");
    write_some(2);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    uint32_t pad0 = T.st.pad_pcm;
    g_dac_dry_ms = 0;
    g_min_ring = ~0u;
    for (int k = 0; k < 20; k++) {
        run_ms(200 - pause_ms, 1);
        if (unplug_ms) {
            g_dac_stop_hook = unplug_ms > 15 ? dac_stop_cost_25 : dac_stop_cost_15;
            aout_set_jack(0);
            CHECK(aout_jack_follow(20, 0) == 1 && aout_route() == AOUT_ROUTE_BT, "unplug %d", k);
            g_dac_stop_hook = NULL;
            run_ms(pause_ms, 1);
            aout_set_jack(1);
            CHECK(aout_jack_follow(20, 0) == 1 && aout_route() == AOUT_ROUTE_BOTH, "plug %d", k);
        } else {
            run_ms(pause_ms, 0);
        }
    }
    run_ms(500, 1);
    uint32_t pads = T.st.pad_pcm - pad0;
    if (dry_ms) *dry_ms = g_dac_dry_ms;
    CHECK(D.played > 48000u * (unplug_ms ? 2u : 4u) || !jack, "the jack played (%u)", D.played);
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    aout_set_jack(0);
    return pads;
}

/* Worst measured gaps between successful AAC submissions in eight playback
 * windows, rounded up to ms. Keep BTC and the hardware DAC clock running. */
static void test_music_refills(void)
{
    static const int gaps[] = {144, 102, 91, 73, 69, 72, 118, 71};
    static int16_t extra[8192];
    for (unsigned i = 0; i < 2; i++) {
        uint32_t rate = i ? 48000u : 44100u;
        setup_bt_ring(sizeof(extra));
        hp_sink_init_banks(&S, g_ring, extra, sizeof(extra));
        aout_bt_attach(&T, &S, &k_link, 0);
        aout_set_mode(AOUT_MODE_BOTH);
        aout_set_src_channels(2);
        g_jch = 2;
        g_ready = 1;
        memset(&D, 0, sizeof(D));
        D.whole_slots = 1;
        g_src_idx = 0;
        CHECK(aout_start(rate, 20) == 0 && aout_route() == AOUT_ROUTE_BOTH, "music route");
        write_some(2);
        g_tick_ms = hp_tx_start(&T);
        g_next_tick = g_now;
        run_ms(1000, 1);
        uint32_t pads = T.st.pad_pcm;
        g_dac_dry_ms = 0;
        for (unsigned j = 0; j < 20; j++) {
            run_ms(140, 1);
            run_ms(55, 0);
        }
        CHECK(!g_dac_dry_ms, "%u Hz DAC empty for %u ms under 55 ms stalls", rate, g_dac_dry_ms);
        for (unsigned j = 0; j < sizeof(gaps) / sizeof(gaps[0]); j++) {
            run_ms(500, 1);
            run_ms(gaps[j], 0);
        }
        run_ms(500, 1);
        CHECK(T.st.pad_pcm == pads, "%u Hz music refill stalls padded %u frames", rate, T.st.pad_pcm - pads);
        printf("  %u Hz stereo, 2 banks, up to 144 ms between refills: %u padded frames\n",
               rate, T.st.pad_pcm - pads);
        aout_stop();
        hp_tx_stop(&T, HP_STOP_SUSPEND);
    }
}

/* Four 1,024-frame DAC slots and six packets downstream. Use whole
 * source blocks, keeping the unfinished part across partial writes. */
static void trace_feed_music(void)
{
    int16_t block[2 * AUDIO_DAC_SLOT_FRAMES];
    for (;;) {
        unsigned n = AUDIO_DAC_SLOT_FRAMES - g_src_idx % AUDIO_DAC_SLOT_FRAMES;
        for (unsigned i = 0; i < n; i++)
            block[2 * i] = block[2 * i + 1] = (int16_t)((g_src_idx + i) & 0x7fffu);
        unsigned k = aout_write(block, n, 2);
        g_src_idx += k;
        if (k < n) return;
    }
}

static void test_output_traces(void)
{
    static int16_t extra[8192];
    static const struct {
        unsigned banks, hold, read;
        uint64_t trace;
    } cases[] = {
        {0, 0, 60, 0x1df58cdc4e0e6dcfULL}, /* wired alone */
        {1, 250, 30, 0xd4350ad0c482d423ULL},
        {2, 320, 30, 0xc9992881a6bbb6a8ULL},
    };
    for (unsigned j = 0; j < sizeof(cases) / sizeof(cases[0]); j++) {
        unsigned banks = cases[j].banks;
        setup_bt_ring(sizeof(extra));
        hp_sink_init_banks(&S, g_ring, banks == 2 ? extra : NULL, sizeof(extra));
        hp_sbc_cfg_t cfg = {48000, HP_SBC_JOINT_STEREO, 16, 8, HP_SBC_LOUDNESS, 2, 35};
        CHECK(!hp_tx_set_cfg(&T, &cfg, 659), "trace SBC config");
        aout_bt_attach(&T, &S, &k_link, 0);
        aout_set_mode(banks ? AOUT_MODE_HEADPHONES : AOUT_MODE_SPEAKER);
        aout_set_jack(1);
        aout_set_src_channels(2);
        memset(&D, 0, sizeof(D));
        D.whole_slots = g_dac_seq_check = g_ready = 1;
        g_src_idx = g_dac_seq_primed = g_dac_seq_gaps = g_dac_dry_ms = 0;
        g_down_cap = 6;
        g_delay_us = 1500;
        CHECK(aout_start(44100, 20) == 0 && aout_route() == (banks ? AOUT_ROUTE_BOTH : AOUT_ROUTE_DAC),
              "unexpected trace route");
        trace_feed_music();
        if (banks) CHECK(hp_tx_start(&T) == 20 && T.fpp == 7, "trace packet geometry");
        uint64_t trace = PLAYBACK_TRACE_INIT;
        for (unsigned ms = 1; ms <= 5000; ms++) {
            unsigned phase = ms % 2000;
            g_nocp_hold = ms < 5000 && phase >= 1000 && phase < 1000 + cases[j].hold;
            g_now += 1000;
            dac_run_us(1000);
            if (D.played && !D.n) g_dac_dry_ms++;
            if (banks) {
                stack_run();
                if (!(ms % 20)) hp_tx_tick(&T);
            }
            /* A slow card read in the quiet interval and a second one
             * during recovery, with the DAC and BTC clocks still running. */
            if (ms - 500u >= cases[j].read && ms - (3040u + cases[j].hold) >= cases[j].read)
                trace_feed_music();
            if (!(ms % 20))
                trace = playback_trace_tick(trace, ms, banks ? &T : NULL, g_qn, g_in,
                                            audio_dac_queued_frames(), D.played);
        }
        printf("  route banks=%u hold=%u read=%u dry=%u skips=%u pad=%u trace %016llx\n",
               banks, cases[j].hold, cases[j].read, g_dac_dry_ms, g_dac_seq_gaps,
               T.st.pad_pcm, (unsigned long long)trace);
        CHECK(trace == cases[j].trace, "wired or shared queue trace changed");
        CHECK(D.first_set && !D.first_val && D.played > 4u * 44100u && !g_dac_dry_ms && !g_dac_seq_gaps,
              "wired playback lost continuity");
        CHECK(!T.st.pad_pcm && !T.st.tx_lost_sbc && !T.st.stalls && !T.clip_pkts,
              "headset playback lost continuity");
        aout_stop();
        if (banks) hp_tx_stop(&T, HP_STOP_SUSPEND);
    }
    aout_set_jack(0);
    g_dac_seq_check = g_nocp_hold = g_down_cap = 0;
    g_delay_us = DELAY_US;
}

static void test_jack_share(void)
{
    static const int pauses[] = { 20, 45, 60 };
    for (int i = 0; i < 3; i++) {
        uint32_t jack_dry = 0, both_dry = 0;
        uint32_t alone = share_pads(AOUT_MODE_HEADPHONES, 0, pauses[i], 0, NULL);
        uint32_t jack = share_pads(AOUT_MODE_HEADPHONES, 1, pauses[i], 0, &jack_dry);
        uint32_t both = share_pads(AOUT_MODE_BOTH, 0, pauses[i], 0, &both_dry);
        printf("  48 kHz stereo, 16 KiB ring, 20 app pauses of %d ms: headset pad frames alone %u, + jack %u "
               "(output Both: %u); DAC dry %u ms (Both %u ms)\n", pauses[i], alone, jack, both, jack_dry,
               both_dry);
        CHECK(alone == 0u, "headset alone starved at %d ms pauses (%u)", pauses[i], alone);
        CHECK(jack == 0u, "headset + jack starved at %d ms pauses (%u pad frames)", pauses[i], jack);
        CHECK(both == 0u, "output Both starved at %d ms pauses (%u pad frames)", pauses[i], both);
        /* the DAC's own slots (up to 4 x 512 frames = 42.7 ms, often a chunk less) ride out what they can: the jack's
         * gaps are the pauses' excess over ~30 ms (pinned behind the headset, it was 1366 ms at 45 ms pauses) */
        uint32_t excess = pauses[i] > 30 ? 20u * (uint32_t)(pauses[i] - 30) : 0u;
        CHECK(jack_dry <= excess + 60u && both_dry <= excess + 60u, "the jack ran dry %u ms (pauses' excess %u ms, "
              "Both %u ms)", jack_dry, excess, both_dry);
    }
    uint32_t unplug = share_pads(AOUT_MODE_HEADPHONES, 1, 20, 25, NULL);
    printf("  48 kHz stereo: 20 unplugs (audio_dac_stop 25 ms) + replugs: headset pad frames %u\n", unplug);
    CHECK(unplug == 0u, "an unplug starved the headset (%u pad frames)", unplug);
}

/* Headset + jack from the start at 48 kHz stereo (the jack runs early there): the jack plays the file from its first
 * frame, nothing is dropped while the headset's START is pending or after, and neither output has a gap. */
static void test_jack_start_early(void)
{
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    aout_set_jack(1);
    aout_set_src_channels(2);
    g_jch = 2;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    aout_stats_t s0, s1;
    aout_get_stats(&s0);
    CHECK(aout_start(48000, 20) == 0 && aout_route() == AOUT_ROUTE_BOTH, "BOTH");
    write_some(2);
    g_tick_ms = 0;
    for (int ms = 0; ms < 100; ms++) { g_now += 1000; dac_run_us(1000); write_some(2); }   /* START pending */
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(300, 1);
    uint32_t pad0 = T.st.pad_pcm;
    g_dac_dry_ms = 0;
    run_ms(2000, 1);
    aout_get_stats(&s1);
    printf("  HEADPHONES + jack from the start, 48 kHz stereo: jack from frame %d, dropped %u, dry %u ms, headset pads "
           "%u\n", D.first_val, s1.dac_resync_frames - s0.dac_resync_frames, g_dac_dry_ms, T.st.pad_pcm - pad0);
    CHECK(D.first_set && D.first_val == 0, "the jack starts at the file's first frame (%d)", D.first_val);
    CHECK(s1.dac_resync_frames == s0.dac_resync_frames, "nothing dropped (%u)", s1.dac_resync_frames - s0.dac_resync_frames);
    CHECK(g_dac_dry_ms == 0u && T.st.pad_pcm == pad0, "no gap: jack dry %u ms, headset pads %u", g_dac_dry_ms,
          T.st.pad_pcm - pad0);
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    aout_set_jack(0);
}

/* The jack running early leads the headset's reader; a DAC clock slower than the headset's pacing would make the tap
 * fall behind it and take the headset's share over time: the excess is dropped on the jack's side instead. 48 kHz
 * stereo, the DAC 2 % slow (an exaggerated drift), 5.5 s: the headset never starves. */
static void test_jack_drift(void)
{
    aout_stats_t s0, s1;
    aout_get_stats(&s0);
    g_dac_slow_ppm = 20000;
    uint32_t pads = share_pads(AOUT_MODE_HEADPHONES, 1, 0, 0, NULL);
    g_dac_slow_ppm = 0;
    aout_get_stats(&s1);
    printf("  48 kHz stereo, the DAC 2 %% slow: headset pad frames %u, its ring share >= %u of 4096 frames, jack "
           "frames dropped %u\n", pads, g_min_ring, s1.dac_resync_frames - s0.dac_resync_frames);
    CHECK(pads == 0u && g_min_ring >= 4096u - 2u * 512u, "drift: pads %u, the headset's share down to %u", pads,
          g_min_ring);
}

/* Review 2026-12-03 (2) #2: a rate the DAC refuses (wav.c takes 8000..192000, the headset resamples any) still plays
 * on the headset when the jack is in: the jack is left out, not the file. Output Both keeps its old behaviour. */
static void test_jack_bad_rate(void)
{
    setup_bt();
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    g_ready = 1;
    g_dac_bad_rate = 20000u;
    memset(&D, 0, sizeof(D));
    aout_set_jack(0);
    CHECK(aout_start(20000, 18) == 0 && aout_route() == AOUT_ROUTE_BT, "20 kHz, no jack: the headset");
    aout_stop();
    aout_set_jack(1);
    CHECK(aout_start(20000, 18) == 0 && aout_route() == AOUT_ROUTE_BT && !D.running && !S.tap_on && !aout_spk_ok(),
          "20 kHz + jack: still the headset (route %d), the jack left out", (int)aout_route());
    CHECK(aout_jack_follow(18, 1) == -1 && aout_route() == AOUT_ROUTE_BT, "the jack cannot join: -1, headset kept");
    aout_stop();
    aout_set_mode(AOUT_MODE_BOTH);
    CHECK(aout_start(20000, 18) == -1 && aout_route() == AOUT_ROUTE_NONE, "output Both: as before");
    aout_stop();
    g_dac_bad_rate = 0u;
    aout_set_jack(0);
    aout_set_mode(AOUT_MODE_SPEAKER);
}

/* Review 2026-12-03 (2) #6: the jack joins only once the ring is refilled (the app task then spends ~50 ms in
 * audio_dac_start while the headset lives on the ring), unless the player forces it (it waited long enough) or the
 * file is paused (the headset hears silence anyway). 48 kHz stereo on the 16 KiB ring. */
static void test_jack_refill_gate(void)
{
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    aout_set_jack(0);
    aout_set_src_channels(2);
    g_jch = 2;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(48000, 20) == 0 && aout_route() == AOUT_ROUTE_BT, "BT");
    write_some(2);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    uint32_t pad0 = T.st.pad_pcm;
    run_ms(40, 0);                                   /* an SD read: the ring half drained */
    aout_set_jack(1);
    g_dac_start_hook = dac_start_cost;
    CHECK(aout_jack_follow(9, 0) == 0 && aout_route() == AOUT_ROUTE_BT && D.starts == 0,
          "ring not refilled: the jack waits (no DAC start)");
    write_some(2);
    CHECK(aout_jack_follow(9, 0) == 1 && aout_route() == AOUT_ROUTE_BOTH && D.starts == 1, "refilled: the jack joins");
    run_ms(1000, 1);
    CHECK(T.st.pad_pcm == pad0, "the headset never starved (%u)", T.st.pad_pcm - pad0);
    aout_set_jack(0);
    CHECK(aout_jack_follow(9, 0) == 1 && aout_route() == AOUT_ROUTE_BT, "unplug: never gated");
    run_ms(40, 0);
    aout_set_jack(1);
    CHECK(aout_jack_follow(9, 1) == 1 && aout_route() == AOUT_ROUTE_BOTH, "forced: joins with the ring low");
    aout_set_jack(0);
    CHECK(aout_jack_follow(9, 0) == 1, "unplug");
    aout_set_mute(1);
    run_ms(40, 0);
    aout_set_jack(1);
    CHECK(aout_jack_follow(9, 0) == 1 && aout_route() == AOUT_ROUTE_BOTH, "paused (muted): joins at once");
    g_dac_start_hook = NULL;
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    aout_set_jack(0);
}

/* Lockstep R1/R2 and dac_dry reset:
 * - R1 (fast DAC clock in lockstep): 16 kHz mono on 16 KiB ring, DAC 0.5 % fast (-5000 ppm) for 8 s: hysteresis keeps
 *   2 slots queued instead of stuttering at q_dac == 0 (at most a couple of clean re-alignments, alignment stays <= 40 ms).
 * - R2 (slow DAC clock in lockstep): 16 kHz mono on 16 KiB ring, DAC 2 % slow (+20000 ppm) for 20 s: when the DAC
 *   queue fills, lockstep trims the tap trail so the headset never starves (pad_pcm == 0).
 * - dac_dry counter: intentional aout_flush() and in-place unplug+replug (aout_jack_follow) never count as a dry gap. */
static void test_lockstep_drift_and_dry(void)
{
    /* R1: fast DAC clock in lockstep */
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    aout_set_jack(1);
    aout_set_src_channels(1);
    g_jch = 1;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(16000, 20) == 0 && aout_route() == AOUT_ROUTE_BOTH, "R1 start");
    write_some(1);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    aout_stats_t s0, s1;
    aout_get_stats(&s0);
    uint32_t pad0 = T.st.pad_pcm;
    g_dac_dry_ms = 0;
    g_dac_slow_ppm = -5000;   /* DAC 0.5 % fast: 80 frames/s */
    int32_t worst = 0;
    for (int ms = 0; ms < 8000; ms++) {
        run_ms(1, 1);
        if (ms % 10 == 0) {
            double bt_heard = g_acked_sbc * 128.0 / 3.0 - 150 * 16;
            int32_t diff = (int32_t)((double)D.played - bt_heard);
            if (abs(diff) > worst) worst = abs(diff);
        }
    }
    g_dac_slow_ppm = 0;
    aout_get_stats(&s1);
    printf("  lockstep R1 (16 kHz mono, DAC 0.5 %% fast, 8 s): dry edges %u (%u ms), worst offset %.1f ms, pads %u\n",
           s1.dac_dry - s0.dac_dry, g_dac_dry_ms, worst / 16.0, T.st.pad_pcm - pad0);
    CHECK(s1.dac_dry - s0.dac_dry <= 4u, "R1: too many dry edges (%u; stutter without hysteresis)",
          s1.dac_dry - s0.dac_dry);
    CHECK(worst <= 16 * 40, "R1: alignment worst %d frames (> 40 ms)", worst);
    CHECK(T.st.pad_pcm == pad0, "R1: headset starved (%u)", T.st.pad_pcm - pad0);

    D.whole_slots = 1;
    aout_flush();
    /* Short player stalls while the headset keeps reading. Sweep DMA phases. */
    run_ms(1000, 1);
    aout_get_stats(&s0);
    g_dac_dry_ms = 0;
    for (int i = 0; i < 32; ++i) {
        run_ms(55, 0);
        run_ms(202, 1);
    }
    aout_get_stats(&s1);
    CHECK(!g_dac_dry_ms && s1.dac_dry == s0.dac_dry,
          "55 ms player stalls emptied wired queue for %u ms", g_dac_dry_ms);
    CHECK(T.st.pad_pcm == pad0 && s1.dac_resync_frames == s0.dac_resync_frames,
          "55 ms player stalls caused padding or a wired skip");

    D.whole_slots = 0;
    /* dac_dry reset on aout_flush() and aout_jack_follow() unplug+replug */
    run_ms(500, 1);
    aout_get_stats(&s0);
    aout_flush();
    run_ms(500, 1);
    aout_get_stats(&s1);
    CHECK(s1.dac_dry == s0.dac_dry, "aout_flush falsely incremented dac_dry (%u)", s1.dac_dry - s0.dac_dry);
    aout_set_jack(0);
    CHECK(aout_jack_follow(20, 0) == 1 && aout_route() == AOUT_ROUTE_BT, "unplug");
    aout_set_jack(1);
    CHECK(aout_jack_follow(20, 1) == 1 && aout_route() == AOUT_ROUTE_BOTH, "replug");
    run_ms(500, 1);
    aout_get_stats(&s0);
    CHECK(s0.dac_dry == s1.dac_dry, "jack replug falsely incremented dac_dry (%u)", s0.dac_dry - s1.dac_dry);
    run_ms(1000, 1);   /* let the new tap catch up to the old queued audio */
    CHECK(D.n && !aout_pause_needs_restart(), "healthy jack replug appears faulty");
    pad0 = T.st.pad_pcm;
    run_ms(165, 0);   /* longer than all four 512-frame slots, shorter than this mono ring */
    run_ms(120, 1);
    aout_get_stats(&s1);
    CHECK(s1.dac_dry > s0.dac_dry && T.st.pad_pcm == pad0 && !T.clip_pkts && aout_pause_needs_restart(),
          "isolated wired underrun dry %u pad %u clip %u recovery %d", s1.dac_dry - s0.dac_dry,
          T.st.pad_pcm - pad0, T.clip_pkts, aout_pause_needs_restart());
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);

    /* R2: slow DAC clock in lockstep (early == 0) must trim trail and never starve the headset */
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_jack(1);
    aout_set_src_channels(1);
    g_jch = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(16000, 20) == 0 && aout_route() == AOUT_ROUTE_BOTH, "R2 start");
    write_some(1);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    aout_get_stats(&s0);
    pad0 = T.st.pad_pcm;
    g_min_ring = ~0u;
    g_dac_slow_ppm = 20000;   /* DAC 2 % slow: 320 frames/s -> 6400 frames over 20 s (> half of 8192-frame ring) */
    run_ms(20000, 1);
    g_dac_slow_ppm = 0;
    aout_get_stats(&s1);
    printf("  lockstep R2 (16 kHz mono, DAC 2 %% slow, 20 s): early %u, headset pads %u, min ring %u, resync %u\n",
           s1.last_early, T.st.pad_pcm - pad0, g_min_ring, s1.dac_resync_frames - s0.dac_resync_frames);
    CHECK(s1.last_early == 0u, "R2: stayed in lockstep (early %u)", s1.last_early);
    CHECK(T.st.pad_pcm == pad0, "R2: lockstep slow DAC starved headset (%u pad frames)", T.st.pad_pcm - pad0);
    CHECK(s1.dac_resync_frames > s0.dac_resync_frames, "R2: lockstep trimmed trail");
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    aout_set_jack(0);
    aout_set_src_channels(2);
    g_jch = 2;

    /* R3: 44.1 kHz (150 ms headset delay) and 48 kHz (60 ms low-latency headset delay report) mono lockstep
     * (route BOTH, early == 0) hold DAC queue below 32 ms (1411 / 1536 frames); aout_has_read_slack(32 ms, 64 ms)
     * must still become true regularly. */
    for (int ri = 0; ri < 2; ri++) {
        uint32_t sr = ri ? 48000u : 44100u;
        uint32_t need_dac = (sr * 32u) / 1000u;
        uint32_t need_bt  = (sr * 64u) / 1000u;
        setup_bt_ring(16384u);
        if (ri) hp_tx_set_delay_report(&T, 600u);
        aout_bt_attach(&T, &S, &k_link, 0);
        aout_set_mode(AOUT_MODE_BOTH);
        aout_set_jack(0);
        aout_set_src_channels(1);
        g_jch = 1;
        g_ready = 1;
        memset(&D, 0, sizeof(D));
        g_src_idx = 0;
        CHECK(aout_start(sr, 20) == 0 && aout_route() == AOUT_ROUTE_BOTH, "R3 %u Hz start", (unsigned)sr);
        write_some(1);
        g_tick_ms = hp_tx_start(&T);
        g_next_tick = g_now;
        run_ms(400, 1);
        uint32_t slack_hits = 0u, max_qdac = 0u;
        for (int ms = 0; ms < 200; ms++) {
            run_ms(1, 1);
            uint32_t qd = audio_dac_queued_frames();
            if (qd > max_qdac) max_qdac = qd;
            if (aout_has_read_slack(need_dac, need_bt)) slack_hits++;
        }
        aout_get_stats(&s1);
        CHECK(s1.last_early == 0u, "R3 %u Hz mono BOTH should be in lockstep (early=%u)", (unsigned)sr, s1.last_early);
        CHECK(max_qdac > 0u && max_qdac < need_dac,
              "R3 %u Hz lockstep holds DAC queue at %u < %u", (unsigned)sr, (unsigned)max_qdac, (unsigned)need_dac);
        CHECK(slack_hits >= 20u,
              "R3 %u Hz lockstep deadlocked aout_has_read_slack(%u, %u): hits=%u",
              (unsigned)sr, (unsigned)need_dac, (unsigned)need_bt, (unsigned)slack_hits);
        aout_stop();
        hp_tx_stop(&T, HP_STOP_SUSPEND);
        hp_tx_set_delay_report(&T, 0u);
    }
    aout_set_mode(AOUT_MODE_SPEAKER);
    aout_set_src_channels(2);
    g_jch = 2;
}

static void test_pause_recovery(void)
{
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_jack(0);
    aout_set_src_channels(1);
    g_jch = 1;
    g_ready = 1;
    g_src_idx = 0;
    g_down_cap = 6;
    g_delay_us = 15000;
    g_now = (g_now | 0xffffffffll) - 3000000;
    CHECK(aout_start(16000, 20) == 0 && aout_route() == AOUT_ROUTE_BT, "pause test start");
    write_some(1);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    CHECK(!aout_pause_needs_restart(), "healthy stream would restart");
    g_nocp_hold = 1;
    run_ms(250, 1);
    g_nocp_hold = 0;
    run_ms(500, 1);
    CHECK(hp_tx_packet_bitpool(&T) < 24 && !aout_pause_needs_restart(),
          "bitrate reduction alone caused a restart");
    g_nocp_hold = 1;
    run_ms(465, 1);
    CHECK(!T.clip_pkts && aout_pause_needs_restart(), "stall before credit clipping missed");
    g_nocp_hold = 0;
    run_ms(1000, 1);
    CHECK(!T.clip_pkts && !hp_tx_app_bp_frames(&T) && aout_pause_needs_restart(),
          "forgot sustained stall as soon as the link recovered");
    g_nocp_hold = 1;
    run_ms(1065, 1);
    g_nocp_hold = 0;
    run_ms(1000, 1);
    CHECK(T.clip_pkts && aout_pause_needs_restart(), "recent clipping missed");
    run_ms(20500, 1);
    CHECK(!aout_pause_needs_restart(), "old glitch still forcing a restart");
    aout_stats_t before, starved, resumed;
    aout_get_stats(&before);
    uint32_t pad0 = T.st.pad_pcm;
    run_ms(700, 0);
    run_ms(100, 1);
    aout_get_stats(&starved);
    CHECK(T.st.pad_pcm > pad0 && aout_pause_needs_restart(), "PCM starvation missed");
    CHECK(starved.live_pad_pcm - before.live_pad_pcm == T.st.pad_pcm - pad0, "live padding miscounted");
    pad0 = T.st.pad_pcm;
    aout_set_mute(1);
    aout_flush();
    run_ms(500, 0);
    aout_set_mute(0);
    run_ms(500, 1);
    aout_get_stats(&resumed);
    CHECK(T.st.pad_pcm > pad0 && resumed.live_pad_pcm == starved.live_pad_pcm, "pause counted as starvation");
    CHECK(!aout_pause_needs_restart(), "intentional silence forced a restart");
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    g_jch = 2;
    aout_set_src_channels(2);
    g_delay_us = DELAY_US;
    g_down_cap = 0;
}

/* Field bt.log 2026-12-07 t=2167..2369: 16 kHz mono audiobook in HEADPHONES + jack (route BOTH) over 16 KiB ring.
 * Repeated 250 ms RF retransmission bursts spike p.inflight to ~8-9 packets (~3600 source frames) before NOCPs burst
 * back. pump_dac must NOT flip early 0 -> 1 -> 0 (fl=132 in field log) or starve the DAC (dry=16 in field log). */
static void test_rf_jitter_case(int64_t delay_us, int hold_ms, int down_cap)
{
    g_delay_us = delay_us;
    g_down_cap = down_cap;
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_HEADPHONES);
    aout_set_fallback_ok(0);
    aout_set_jack(1);
    aout_set_src_channels(1);
    g_jch = 1;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    g_src_idx = 0;
    CHECK(aout_start(16000, 20) == 0 && aout_route() == AOUT_ROUTE_BOTH, "RF jitter start");
    write_some(1);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    aout_stats_t s0, s1;
    aout_get_stats(&s0);
    uint32_t pad0 = T.st.pad_pcm;
    g_dac_dry_ms = 0;
    for (int k = 0; k < 10; k++) {
        g_nocp_hold = 1;
        run_ms(hold_ms, 1);
        g_nocp_hold = 0;
        run_ms(1000 - hold_ms, 1);
    }
    aout_get_stats(&s1);
    printf("  RF jitter (16 kHz mono, link %d ms, down_cap %d, 10 x %d ms NOCP holds): early_flips %u, dac_dry %u (%u ms), pads %u\n",
           (int)(delay_us / 1000), down_cap, hold_ms, s1.early_flips - s0.early_flips, s1.dac_dry - s0.dac_dry,
           g_dac_dry_ms, T.st.pad_pcm - pad0);
    CHECK(s1.early_flips == s0.early_flips, "RF jitter flipped early (%u flips)", s1.early_flips - s0.early_flips);
    CHECK(s1.dac_dry == s0.dac_dry, "RF jitter ran DAC dry (%u edges, %u ms)", s1.dac_dry - s0.dac_dry, g_dac_dry_ms);
    CHECK(T.st.pad_pcm == pad0, "RF jitter starved headset (%u)", T.st.pad_pcm - pad0);
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    aout_set_jack(0);
    aout_set_src_channels(2);
    g_jch = 2;
    g_delay_us = DELAY_US;
    g_down_cap = 0;
}

static void test_rf_deep_multifade_no_fastforward(int wav)
{
    /* Field bt.log 2026-12-10 t=1048..1056 (16 kHz mono audiobook in route BOTH = Jabra + wired, 16 KiB ring):
     * ~9 s episode of deep RF fades + intermittent 1-packet trickle completions (pk=268, cl=61, nocp=319 ms).
     * Old 1000 ms / 4-pkt burst dropped rs=2475 frames on the wired DAC ("choppy fast-forward") and sputtered dry=8.
     * With bounded back-pressure credit (320 ms) and dry-restart coalescing, the wired DAC must drop ZERO samples
     * (dac_resync_frames == 0, g_dac_seq_gaps == 0) and avoid single-packet dry chatter. */
    g_delay_us = 15000;
    g_down_cap = 6;
    setup_bt_ring(16384u);
    aout_bt_attach(&T, &S, &k_link, 0);
    aout_set_mode(AOUT_MODE_BOTH);
    aout_set_fallback_ok(0);
    aout_set_jack(1);
    aout_set_src_channels(1);
    g_jch = 1;
    g_wav = wav;
    g_ready = 1;
    memset(&D, 0, sizeof(D));
    D.whole_slots = wav;  /* DMA counts the active slot until completion */
    g_src_idx = 0;
    g_dac_seq_check = 1;
    g_dac_seq_primed = 0;
    g_dac_seq_gaps = 0;
    CHECK(aout_start(16000, 20) == 0 && aout_route() == AOUT_ROUTE_BOTH, "deep RF BOTH start");
    write_some(1);
    g_tick_ms = hp_tx_start(&T);
    g_next_tick = g_now;
    run_ms(1000, 1);
    aout_stats_t s0, s1;
    aout_get_stats(&s0);
    uint32_t pad0 = T.st.pad_pcm;
    /* Dec 15: a restricted link for the first 17 seconds of speech after
     * resume. Unlike an outage, a smaller SBC payload can keep both running. */
    g_link_Bps = 17500u;
    g_dac_dry_ms = 0;
    run_ms(17000, 1);
    g_link_Bps = 60000u;
    run_ms(14000, 1);
    g_link_Bps = 0u;
    aout_get_stats(&s1);
    CHECK(!g_dac_dry_ms && s1.dac_dry == s0.dac_dry, "restricted link ran DAC dry for %u ms", g_dac_dry_ms);
    CHECK(!T.clip_pkts && T.st.pad_pcm == pad0 && !g_dac_seq_gaps, "restricted link interrupted speech");
    CHECK(hp_tx_packet_bitpool(&T) == 24u, "normal speech quality not restored");

    if (wav) {
        /* Dec 18: a 96 ms player gap with healthy packet completions, then
         * a sustained bandwidth limit. Both used to empty the wired DAC. */
        for (int i = 0; i < 8; i++) {
            run_ms(115, 0);
            run_ms(142, 1);
        }
        aout_get_stats(&s1);
        CHECK(s1.wired_read_frames == s0.wired_read_frames, "healthy ring needed a second file read");
        g_link_Bps = 13000u;
        g_last_done = 0;
        run_ms(16000, 1);
        g_link_Bps = 0;
        run_ms(1000, 1);
        CHECK(!T.clip_pkts && !g_dac_dry_ms && T.st.pad_pcm == pad0, "limited link interrupted speech");

        /* Push the DAC behind the shared ring and back through it again.
         * The slower listener determines the position even when it is wired. */
        g_dac_slow_ppm = 40000;
        run_ms(20000, 1);
        CHECK(g_src_idx - aout_queued_frames() == D.written - audio_dac_queued_frames(),
              "slower jack lost its listening position");
        g_dac_slow_ppm = -40000;
        run_ms(20000, 1);
        g_dac_slow_ppm = 0;
    }

    for (int k = 0; k < 4; k++) {
        g_nocp_hold = 1;
        uint32_t dry_ms = g_dac_dry_ms;
        int hold_ms = wav && k == 0 ? 1725 : (k & 1 ? 900 : 660);
        run_ms(hold_ms, 1);
        uint32_t sent = T.sent_sbc;
        /* First a clean recovery, then isolated completions spaced 180 ms apart. */
        int trickles = k == 0 ? 0 : k == 1 ? 3 : 7;
        for (int tr = 0; tr < trickles; tr++) {
            if (g_in > 0) {
                g_acked_sbc += g_inflight[g_ih].nf;
                hp_tx_on_nocp(&T, 1);
                g_ih = (g_ih + 1) % 256;
                g_in--;
                stack_deq_to_down();
            }
            run_ms(180, 1);
        }
        CHECK(T.sent_sbc == sent, "trickle consumed %u new SBC frames", T.sent_sbc - sent);
        g_nocp_hold = 0;
        run_ms(400, 1);     /* brief clear window: catch-up refills buffer without fast-forward skipping */
        CHECK(T.sent_sbc > sent && D.n, "both outputs must resume when the link clears");
        printf("  %d trickles, wired pause %u ms\n", trickles, g_dac_dry_ms - dry_ms);
        if (!trickles) {
            CHECK(g_dac_dry_ms - dry_ms <= 200u, "clean recovery took too long");
        }
    }
    aout_get_stats(&s1);
    uint32_t d_rs = s1.dac_resync_frames - s0.dac_resync_frames;
    uint32_t d_dry = s1.dac_dry - s0.dac_dry;
    uint32_t d_fl = s1.early_flips - s0.early_flips;
    printf("  deep RF multi-fade + trickle (route BOTH, 16 kHz mono): clip %u, dac_dry %u, resync %u, seq_gaps %u, pads %u\n",
           HP_LD(&T.clip_pkts), d_dry, d_rs, g_dac_seq_gaps, T.st.pad_pcm - pad0);
    CHECK(HP_LD(&T.clip_pkts) > 0u, "deep RF episode must exercise credit clipping");
    if (wav) {
        CHECK(!d_dry && !g_dac_dry_ms, "WAV jack starved %u times (%u ms)", d_dry, g_dac_dry_ms);
        CHECK(s1.wired_read_frames - s0.wired_read_frames > 16000u, "did not use independent WAV position");
        CHECK(D.played > g_src_idx + 16000u, "jack held back by stalled BT");
        CHECK(aout_queued_frames() == hp_tx_app_queued_frames(&T), "rewind past the earlier listener");
        CHECK(HP_LD(&S.independent_dac), "BT still catching up to the jack");
        aout_flush();
        CHECK(!aout_wav_running() && !HP_LD(&S.independent_dac) && !aout_queued_frames() && !D.n,
              "flush retained the wired lead");
    } else {
        CHECK(d_dry == 4u, "expected one pause per outage, got %u", d_dry);
    }
    CHECK(d_fl == 0u, "deep RF flipped early (%u)", d_fl);
    CHECK(d_rs == 0u, "deep RF skipped %u frames on wired DAC (choppy fast-forward)", d_rs);
    CHECK(g_dac_seq_gaps == 0u, "wired DAC PCM sample discontinuity (%u gaps)", g_dac_seq_gaps);
    CHECK(T.st.pad_pcm == pad0, "deep RF starved headset (%u)", T.st.pad_pcm - pad0);
    aout_stop();
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    g_dac_seq_check = 0;
    g_wav = 0;
    aout_set_jack(0);
    aout_set_src_channels(2);
    g_jch = 2;
    g_delay_us = DELAY_US;
    g_down_cap = 0;
}

static void test_rf_jitter_no_flip_or_dry(void)
{
    test_rf_jitter_case(60000, 250, 0);   /* 60 ms link + 250 ms RF bursts */
    test_rf_jitter_case(15000, 320, 0);   /* 15 ms silicon link (q=6144/8970) + 320 ms RF bursts */
    /* Field bt.log 2026-12-08 t=1003..1013: bounded downstream (1 a2d_list + 5 L2CAP = 6) + 4-pkt audio_tx_q fills to
     * room == 0 during 480 ms NOCP stalls (bp_src > eff_after; old pump_dac hit bh=0 tr=171 and dry=39). */
    test_rf_jitter_case(15000, 480, 6);
    test_rf_deep_multifade_no_fastforward(0);
    test_rf_deep_multifade_no_fastforward(1);
}

int main(void)
{
    test_routes();
    test_both_alignment();
    test_both_drain(0);
    test_both_drain(1);
    test_fallback();
    test_jack_routes();
    test_jack_inplace();
    test_jack_alignment();
    test_jack_share();
    test_music_refills();
    test_jack_start_early();
    test_jack_drift();
    test_jack_bad_rate();
    test_jack_refill_gate();
    test_lockstep_drift_and_dry();
    test_rf_jitter_no_flip_or_dry();
    test_pause_recovery();
    test_music_track_change();
    test_output_traces();
    aout_set_mode(AOUT_MODE_SPEAKER);
    printf("test_audio_out (BT=1): %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
#endif
