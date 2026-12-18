/* Host tests for the headphones transmit path (bt_port/hp_tx.c + hp_sbc.c + hp_sink.c; docs/BT_A2DP_DESIGN.md
 * §4.3-4.6, §8.1) on virtual time against a fake stack: audio_tx_q with patch 0034's cap and counters, a downstream
 * (BTA/L2CAP/controller) with a link rate, NOCP completions, a "NOCP stops" stall, suspend and flushing. The peer
 * side decodes every packet with the vendored SBC decoder (external/sbc/decoder, host-only).
 *
 * Gates: pacing within +-0.1 % over 60 s at 44.1/48 kHz for fpp 7/10/11; stall recovery <= 1.05x nominal and every
 * 200 ms window <= nominal + CREDIT_MAX + one packet, burst <= HP_MAX_PKT_PER_TICK; headroom rule; queue cap; no PCM
 * lost on ESP_FAIL; pads counted apart from real frames and is_busy settling at EOF under congestion; flush with and
 * without the txq drop (RTP ts rewind); suspend with packets downstream that never complete (rebase); per-packet
 * bitpool 35 <-> 24 decoding with a fixed fpp; SBC round-trip SNR; queued_frames vs ground truth; the credit-stall
 * watchdog; units (source-rate frames).
 * SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include "hp_tx.h"
#include "hp_selftest.h"
#include "hp_test_util.h"
#include "playback_trace.h"
#include "oi_codec_sbc.h"

/* ------------------------------------------------------------------ fake stack */
#define FQ 64
typedef struct { uint8_t *data; uint32_t len; uint16_t nf; uint32_t ts; int64_t done_at; uint32_t epoch; } fpkt_t;
typedef struct { uint32_t len; uint8_t data[]; } fbuf_t;

static struct {
    int64_t now;
    fpkt_t q[FQ]; int qh, qn;            /* audio_tx_q */
    fpkt_t d[FQ]; int dh, dn;            /* downstream: a2d_list + L2CAP + controller */
    hp_txq_stat_t st;
    int cap_len;                         /* "length > cap_len" refuses (patch 0034: 3) */
    int started, flushing, nocp_stop;
    int down_max;                        /* packets downstream before BTU stops dequeuing */
    int64_t air_us;                      /* link time per packet */
    uint32_t link_Bps;                   /* optional byte-limited service, including ACL payload headers */
    int64_t first_rx, max_lag_us;
    int64_t last_done;
    uint32_t bufs_out, qmax;
    uint32_t refuse_next;                /* refuse the next N sends after can_send said yes (must not happen) */
    uint32_t alloc_fail_next;            /* fail the next N allocations */
    uint32_t mtu_over;                   /* payloads over the audio MTU (btc_a2d_src_audio_mtu_check would refuse) */
    /* peer: SBC payload as received, plus per-packet metadata */
    uint8_t *peer; size_t peer_len, peer_cap;
    uint32_t peer_pkts, peer_frames, last_ts, ts_gaps, nf_bad;
    uint16_t want_nf;
    int have_ts;
    uint32_t epoch, old_after;           /* flush epochs: old-epoch frames the peer got after a flush */
} F;

static hp_tx_t T;
static hp_sink_t S;
static int16_t g_ring[8192];
static int g_events;

static int64_t f_now(void *c) { (void)c; return F.now; }
static int f_can_send(void *c) { (void)c; return F.started && !F.flushing; }
static void *f_alloc(void *c, uint32_t len, uint8_t **data)
{
    (void)c;
    if (F.alloc_fail_next) { F.alloc_fail_next--; return NULL; }
    fbuf_t *b = malloc(sizeof(fbuf_t) + len);
    b->len = len;
    *data = b->data;
    F.bufs_out++;
    return b;
}
static void f_free(void *c, void *buf) { (void)c; free(buf); F.bufs_out--; }
static int f_send(void *c, void *buf, uint32_t len, uint16_t nf, uint32_t ts)
{
    (void)c;
    if (!F.started || F.flushing || F.qn > F.cap_len) return HP_SEND_FAIL;
    if (F.refuse_next) { F.refuse_next--; return HP_SEND_FAIL; }
    if (len > T.audio_mtu) F.mtu_over++;
    fbuf_t *b = buf;
    fpkt_t *p = &F.q[(F.qh + F.qn) % FQ];
    p->data = malloc(len);
    memcpy(p->data, b->data, len);
    p->len = len; p->nf = nf; p->ts = ts; p->epoch = F.epoch;
    F.qn++;
    if ((uint32_t)F.qn > F.qmax) F.qmax = (uint32_t)F.qn;
    F.st.enq_pkts++; F.st.enq_sbc += nf;
    free(buf);   /* the stack owns it now */
    F.bufs_out--;
    return HP_SEND_OK;
}
static void f_stat(void *c, hp_txq_stat_t *st) { (void)c; *st = F.st; st->qlen = (uint32_t)F.qn; }
static uint32_t f_drop(void *c)
{
    (void)c;
    uint32_t n = 0;
    while (F.qn) { fpkt_t *p = &F.q[F.qh]; n += p->nf; F.st.flushed_pkts++; F.st.flushed_sbc += p->nf; free(p->data); F.qh = (F.qh + 1) % FQ; F.qn--; }
    return n;
}
static void f_event(void *c, int e) { (void)c; if (e == HP_TX_EVT_STALL) g_events++; }
static const hp_tx_ops_t k_ops = { f_now, f_can_send, f_alloc, f_free, f_send, f_stat, f_drop, f_event, NULL };

static void peer_rx(const fpkt_t *p)
{
    if (F.peer_len + p->len > F.peer_cap) { F.peer_cap = (F.peer_cap + p->len) * 2; F.peer = realloc(F.peer, F.peer_cap); }
    memcpy(F.peer + F.peer_len, p->data, p->len);
    F.peer_len += p->len;
    F.peer_pkts++;
    F.peer_frames += p->nf;
    if (p->epoch < F.epoch) F.old_after += p->nf;
    if (F.want_nf && p->nf != F.want_nf) F.nf_bad++;
    if (F.have_ts && p->ts != F.last_ts) F.ts_gaps++;
    F.last_ts = p->ts + p->nf * 128u;
    F.have_ts = 1;
}

/* BTU + link + controller for one millisecond */
static void stack_step(void)
{
    while (F.qn && F.dn < F.down_max) {
        fpkt_t *p = &F.q[F.qh];
        F.qh = (F.qh + 1) % FQ; F.qn--;
        F.st.deq_pkts++; F.st.deq_sbc += p->nf;
        peer_rx(p);
        fpkt_t *d = &F.d[(F.dh + F.dn) % FQ];
        *d = *p;
        int64_t start = F.last_done > F.now ? F.last_done : F.now;
        d->done_at = start + (F.link_Bps ? (int64_t)(p->len + 17u) * 1000000 / F.link_Bps : F.air_us);
        F.last_done = d->done_at;
        F.dn++;
    }
    while (F.dn && !F.nocp_stop && F.d[F.dh].done_at <= F.now) {
        if (T.conn_rate) {
            /* How much initial playout reserve would this delivery trace need? */
            if (!F.first_rx) F.first_rx = F.now;
            int64_t lag = F.now - F.first_rx - (int64_t)F.d[F.dh].ts * 1000000 / T.conn_rate;
            if (lag > F.max_lag_us) F.max_lag_us = lag;
        }
        free(F.d[F.dh].data);
        F.dh = (F.dh + 1) % FQ; F.dn--;
        hp_tx_on_nocp(&T, 1);
    }
}

static void fake_reset(int64_t air_us, int down_max)
{
    for (int i = 0; i < F.qn; i++) free(F.q[(F.qh + i) % FQ].data);
    for (int i = 0; i < F.dn; i++) free(F.d[(F.dh + i) % FQ].data);
    free(F.peer);
    memset(&F, 0, sizeof(F));
    F.now = 1000000;
    F.cap_len = 3;
    F.started = 1;
    F.air_us = air_us;
    F.down_max = down_max;
    g_events = 0;
}

/* ------------------------------------------------------------------ source (the app task) */
static uint32_t g_src_rate, g_written;
static int g_feed = 1;
static double g_tone = 1000.0;
static int g_src_ch = 2;
static uint32_t g_feed_limit = 0xFFFFFFFFu;   /* EOF after this many frames */

static void feed(void)
{
    if (!g_feed) return;
    int16_t buf[2 * 256];
    for (;;) {
        uint32_t n = 256;
        if (g_written >= g_feed_limit) return;
        if (n > g_feed_limit - g_written) n = g_feed_limit - g_written;
        for (uint32_t i = 0; i < n; i++)
            for (int c = 0; c < g_src_ch; c++) buf[i * g_src_ch + c] = tone_sample(g_tone, g_src_rate, 0.5, g_written + i);
        uint32_t k = hp_sink_write(&S, buf, n, (uint8_t)g_src_ch);
        g_written += k;
        if (k < n) return;
    }
}

static hp_sbc_cfg_t cfg_of(uint32_t rate, uint8_t max_bp)
{
    hp_sbc_cfg_t c = { rate, HP_SBC_JOINT_STEREO, 16, 8, HP_SBC_LOUDNESS, 2, max_bp };
    return c;
}

static uint32_t mtu_for_fpp(uint32_t fpp, const hp_sbc_cfg_t *c) { return fpp * hp_sbc_frame_len(c, c->max_bp) + 5; }

static uint32_t g_tick_ms;
static int64_t g_next_tick;
static double g_jitter;   /* fraction of the period a tick may be late */
static unsigned g_seed = 1;

static void setup_banks(uint32_t src_rate, int src_ch, uint32_t conn_rate, uint32_t fpp, uint8_t max_bp,
                        const hp_tx_tun_t *tun, int64_t air_us, int down_max, int16_t *extra)
{
    fake_reset(air_us, down_max);
    hp_sink_init_banks(&S, g_ring, extra, sizeof(g_ring));
    g_src_rate = src_rate; g_src_ch = src_ch; g_written = 0; g_feed = 1; g_feed_limit = 0xFFFFFFFFu;
    hp_sink_set_format(&S, src_rate, (uint8_t)src_ch);
    hp_tx_init(&T, &k_ops, &S, tun);
    hp_sbc_cfg_t c = cfg_of(conn_rate, max_bp);
    CHECK(hp_tx_set_cfg(&T, &c, mtu_for_fpp(fpp, &c)) == 0, "set_cfg");
    feed();
    g_tick_ms = hp_tx_start(&T);
    CHECK(g_tick_ms != 0, "start");
    CHECK(T.fpp == fpp, "fpp %u want %u", T.fpp, fpp);
    F.want_nf = (uint16_t)fpp;
    g_next_tick = F.now + (int64_t)g_tick_ms * 1000;
    g_jitter = 0;
}

static void setup(uint32_t src_rate, int src_ch, uint32_t conn_rate, uint32_t fpp, uint8_t max_bp, const hp_tx_tun_t *tun,
                  int64_t air_us, int down_max)
{
    setup_banks(src_rate, src_ch, conn_rate, fpp, max_bp, tun, air_us, down_max, NULL);
}

/* advance virtual time by ms, ticking and feeding */
static void run_ms(uint32_t ms, int tick)
{
    for (uint32_t i = 0; i < ms; i++) {
        F.now += 1000;
        stack_step();
        if (tick && F.now >= g_next_tick) {
            feed();
            hp_tx_tick(&T);
            int64_t late = g_jitter > 0 ? (int64_t)((double)(rand_r(&g_seed) % 1000) / 1000.0 * g_jitter * g_tick_ms * 1000) : 0;
            g_next_tick += (int64_t)g_tick_ms * 1000;
            g_next_tick = g_next_tick + late - (late ? (int64_t)(g_jitter * g_tick_ms * 500) : 0);
        }
        if (!tick) g_next_tick = F.now + (int64_t)g_tick_ms * 1000;
    }
}

/* decode everything the peer received; returns decoded stereo frames (left in *pcm, malloc'd) */
static size_t peer_decode(int16_t **pcm)
{
    static OI_CODEC_SBC_DECODER_CONTEXT ctx;
    static OI_UINT32 data[CODEC_DATA_WORDS(2, SBC_CODEC_FAST_FILTER_BUFFERS)];
    OI_CODEC_SBC_DecoderReset(&ctx, data, sizeof(data), 2, 2, FALSE, FALSE);
    size_t cap = F.peer_frames * 128 * 2 + 256, n = 0;
    *pcm = malloc(cap * sizeof(int16_t));
    const OI_BYTE *p = F.peer;
    OI_UINT32 left = (OI_UINT32)F.peer_len;
    while (left > 0) {
        OI_UINT32 bytes = (OI_UINT32)((cap - n * 2) * sizeof(int16_t));
        OI_STATUS st = OI_CODEC_SBC_DecodeFrame(&ctx, &p, &left, *pcm + n * 2, &bytes);
        if (st != OI_OK) { CHECK(0, "decode status %d at %zu bytes left", (int)st, (size_t)left); break; }
        n += bytes / 4;
    }
    return n;
}

static double expected_frames(double secs, uint32_t rate) { return secs * rate / 128.0; }

/* ------------------------------------------------------------------ tests */

static void test_rate(void)
{
    const uint32_t rates[] = { 44100, 48000 }, fpps[] = { 7, 10, 11 };
    for (int r = 0; r < 2; r++) for (int f = 0; f < 3; f++) {
        setup(rates[r], 2, rates[r], fpps[f], 35, NULL, 600, 6);
        run_ms(1000, 1);
        uint32_t s0 = T.sent_sbc;
        run_ms(60000, 1);
        double got = T.sent_sbc - s0, want = expected_frames(60.0, rates[r]);
        double err = (got - want) / want;
        printf("  rate %u fpp %u: %.0f frames / %.0f expected (%+.4f %%), pads %u, max_burst %u, txq_max %u\n",
               rates[r], fpps[f], got, want, err * 100, T.st.pad_pcm, T.st.max_burst, F.qmax);
        CHECK(fabs(err) < 0.001, "rate error %.4f %%", err * 100);
        CHECK(T.st.pad_pcm == 0, "pads %u", T.st.pad_pcm);
        CHECK(F.qmax <= HP_TXQ_PKT_CAP, "queue %u > cap", F.qmax);
        CHECK(F.nf_bad == 0 && F.ts_gaps == 0, "nf_bad %u ts_gaps %u", F.nf_bad, F.ts_gaps);
    }
}

static void test_stall_recovery(void)
{
    const uint32_t fpps[] = { 7, 10, 11 };
    for (int f = 0; f < 3; f++) {
        setup(48000, 2, 48000, fpps[f], 35, NULL, 600, 6);
        run_ms(2000, 1);
        uint32_t before = T.st.max_burst;
        (void)before;
        run_ms(1000, 0);   /* the tick does not run for 1 s (BTC starved) */
        uint32_t s0 = T.sent_sbc;
        /* sample 200 ms windows over the 2 s after the stall */
        uint32_t win_max = 0, prev = s0;
        for (int w = 0; w < 10; w++) {
            run_ms(200, 1);
            uint32_t d = T.sent_sbc - prev;
            if (d > win_max) win_max = d;
            prev = T.sent_sbc;
        }
        double nominal2s = expected_frames(2.0, 48000), got = T.sent_sbc - s0;
        uint64_t cmax = hp_tx_credit_max(g_tick_ms, HP_CREDIT_TICKS, 48000, HP_MAX_PKT_PER_TICK, fpps[f], 128);
        double bound200 = expected_frames(0.2, 48000) + cmax / 128.0 + fpps[f];
        printf("  stall fpp %u: 2 s after = %.3fx nominal, worst 200 ms window %u frames (bound %.1f), burst %u\n",
               fpps[f], got / nominal2s, win_max, bound200, T.st.max_burst);
        CHECK(got / nominal2s <= 1.05, "recovery %.3fx", got / nominal2s);
        CHECK(win_max <= bound200, "window %u > %.1f", win_max, bound200);
        CHECK(T.st.max_burst <= HP_MAX_PKT_PER_TICK, "burst %u", T.st.max_burst);
        CHECK(T.st.tick_late >= 1, "late tick seen");
    }
}

static void test_headroom(void)
{
    CHECK(hp_tx_tick_for_headroom(30, 1, 7, 128, 48000) == 15, "cap 1, fpp 7: %u", hp_tx_tick_for_headroom(30, 1, 7, 128, 48000));
    CHECK(hp_tx_tick_for_headroom(30, 2, 7, 128, 48000) == 30, "cap 2 at 30 ms keeps it");
    CHECK(hp_tx_tick_for_headroom(40, 2, 7, 128, 48000) == 31, "cap 2, fpp 7: <= 31 ms");
    hp_tx_tun_t tun = { .tick_ms = 30, .max_pkt_per_tick = 1, .speech_bp = 0xFF, .flush_drops_txq = 0xFF };
    setup(48000, 2, 48000, 7, 35, &tun, 600, 6);
    CHECK(g_tick_ms == 15, "bench override lowered to %u", g_tick_ms);
    /* 5 % late tick jitter causes no pads with a full source */
    hp_tx_tun_t tun2 = { .speech_bp = 0xFF, .flush_drops_txq = 0xFF };
    setup(48000, 2, 48000, 7, 35, &tun2, 600, 6);
    g_jitter = 0.05;
    run_ms(20000, 1);
    CHECK(T.st.pad_pcm == 0, "jitter pads %u", T.st.pad_pcm);
    printf("  headroom: override 30 ms/1 pkt -> 15 ms; 5 %% jitter: %u pads\n", T.st.pad_pcm);
}

static void test_refusals_and_pads(void)
{
    /* the stack is flushing (suspend in progress) or out of memory: nothing is pulled, so nothing is lost */
    setup(48000, 2, 48000, 10, 35, NULL, 600, 6);
    run_ms(500, 1);
    F.flushing = 1;
    run_ms(100, 1);
    F.flushing = 0;
    F.alloc_fail_next = 3;
    run_ms(200, 1);
    CHECK(T.st.can_send_no >= 4 && T.st.alloc_fail == 3, "can_send_no %u alloc_fail %u", T.st.can_send_no, T.st.alloc_fail);
    CHECK(F.ts_gaps == 0, "ts gaps: %u", F.ts_gaps);
    g_feed = 0;
    run_ms(3000, 1);
    CHECK(T.st.real_pcm == g_written, "real %u written %u", T.st.real_pcm, g_written);
    CHECK(T.st.tx_lost_sbc == 0, "tx_lost_sbc %u", T.st.tx_lost_sbc);
    CHECK(T.st.pad_pcm > 0 && T.st.pad_pkts > 0, "pads after EOF counted apart: %u", T.st.pad_pcm);
    CHECK(F.bufs_out == 0, "buffers outstanding %u", F.bufs_out);
    /* a refusal after can_send (must not happen): counted, its real frames stay unheard so a rewind replays them,
     * and the tick goes on by itself (an already STARTED stream gets no further STARTED to resume it) */
    setup(48000, 2, 48000, 10, 35, NULL, 600, 6);
    run_ms(300, 1);
    F.refuse_next = 1;
    uint32_t pk0 = T.st.pkts;
    run_ms(100, 1);
    CHECK(T.st.tx_lost_sbc == 10 && !T.send_failing && !T.stalled, "lost %u failing %u stalled %u",
          T.st.tx_lost_sbc, T.send_failing, T.stalled);
    CHECK(T.lost_src > 0, "lost frames kept as unheard (%u)", T.lost_src);
    CHECK(T.st.pkts > pk0 + 2u, "sending again after one refusal (%u -> %u)", pk0, T.st.pkts);
    CHECK(g_events == 0, "no stall for one refusal (%d)", g_events);
    /* refusals that last: a stall after stall_ms (rewind snapshot, event), not a silent freeze */
    F.refuse_next = 1000000;
    run_ms(HP_STALL_MS + 200u, 1);
    CHECK(g_events == 1 && T.stalled && !T.started, "lasting refusal -> one stall event (%d), tick latched", g_events);
    CHECK(hp_tx_app_queued_frames(&T) > 0u, "rewind snapshot holds the unheard frames");
    F.refuse_next = 0;
    CHECK(hp_tx_start(&T) != 0 && !T.stalled && !T.send_failing, "resumes on the next STARTED");
    /* audit r3 "bug 1" (rejected): the connection's audio_mtu already excludes the RTP header and the 1-byte SBC
     * header (btc_av.c BTC_AV_AUDIO_MTU_RESERVE; the bt_host harness logs mtu 829 for a peer MTU of 842), so frames
     * may fill it exactly: an MTU that is an exact multiple of the frame length takes that many frames */
    {
        hp_sbc_cfg_t c = { 48000, HP_SBC_JOINT_STEREO, 16, 8, HP_SBC_LOUDNESS, 2, 35 };
        uint32_t fl = hp_sbc_frame_len(&c, 35);
        CHECK(fl == 83u && hp_tx_fpp(10u * fl, fl) == 10u && hp_tx_fpp(10u * fl - 1u, fl) == 9u,
              "MTU an exact multiple of the frame length: fpp %u (want 10)", hp_tx_fpp(10u * fl, fl));
        CHECK(hp_tx_fpp(fl, fl) == 1u && hp_tx_set_cfg(&T, &c, fl - 1u) != 0 && hp_tx_set_cfg(&T, &c, fl) == 0,
              "MTU = one frame");
        setup(48000, 2, 48000, 10, 35, NULL, 600, 6);
        CHECK(hp_tx_set_cfg(&T, &c, 10u * fl) == 0, "set_cfg 830");
        CHECK(hp_tx_start(&T) != 0 && T.fpp == 10u, "fpp %u at audio MTU %u", T.fpp, T.audio_mtu);
        F.want_nf = (uint16_t)T.fpp;
        uint32_t p0 = T.st.pkts;
        run_ms(300, 1);
        CHECK(T.st.pkts > p0 && F.mtu_over == 0u, "%u packets over the MTU (of %u)", F.mtu_over, T.st.pkts - p0);
    }

    /* EOF under congestion: a slow link (NOCP 50 ms per packet); is_busy must settle while pads keep flowing */
    setup(48000, 2, 48000, 10, 35, NULL, 50000, 6);
    g_feed_limit = 48000;   /* 1 s of audio */
    run_ms(200, 1);
    int settled_at = -1;
    for (int ms = 0; ms < 8000; ms += 10) {
        run_ms(10, 1);
        if (settled_at < 0 && !hp_tx_app_is_busy(&T)) settled_at = ms;
    }
    printf("  EOF under congestion: is_busy settled after %d ms, pads %u, queue max %u\n", settled_at, T.st.pad_pcm, F.qmax);
    CHECK(settled_at >= 0, "is_busy never settled");
    CHECK(T.st.pad_pcm > 0, "pads flowed");
    CHECK(hp_tx_app_queued_frames(&T) == 0, "queued 0 at the end (%u)", hp_tx_app_queued_frames(&T));
    CHECK(T.st.tx_lost_sbc == 0, "tx_lost_sbc %u", T.st.tx_lost_sbc);
}

static void test_flush(void)
{
    for (int drop = 0; drop <= 1; drop++) {
        hp_tx_tun_t tun = { .speech_bp = 0xFF, .flush_drops_txq = (uint8_t)drop };
        /* slow drain so audio_tx_q is full when the seek comes */
        setup(48000, 2, 48000, 10, 35, &tun, 30000, 2);
        run_ms(1000, 1);
        CHECK(F.qn >= 3, "queue filled (%d)", F.qn);
        uint32_t ts0 = T.ts, q0 = (uint32_t)F.qn;
        hp_tx_request_flush(&T);
        F.epoch++;
        CHECK(hp_sink_queued(&S) == 0, "ring flushed at once");
        uint32_t sent_mark = T.sent_sbc;
        run_ms(20, 1);   /* the tick applies the flush */
        if (drop) {
            /* everything still in audio_tx_q when the tick ran (at most what was there at the request) */
            CHECK(T.st.flush_drop_sbc > 0 && T.st.flush_drop_sbc <= q0 * 10u, "dropped %u (queue had %u)", T.st.flush_drop_sbc, q0 * 10u);
            CHECK(T.ts == ts0 - T.st.flush_drop_sbc * 128u + (T.sent_sbc - sent_mark) * 128u, "ts rewind");
        }
        run_ms(2000, 1);
        uint32_t old_after = F.old_after;
        uint32_t bound = drop ? 2u * 10u : (HP_TXQ_PKT_CAP + 2u) * 10u;
        printf("  flush (txq drop %d): %u old frames reached the peer after the seek (bound %u), ts gaps %u\n", drop,
               old_after, bound, F.ts_gaps);
        CHECK(old_after <= bound, "old frames %u > %u", old_after, bound);
        CHECK(F.ts_gaps == 0, "RTP timestamps contiguous across the flush (%u gaps)", F.ts_gaps);
    }
}

static void test_suspend_rebase(void)
{
    setup(48000, 2, 48000, 10, 35, NULL, 600, 6);
    run_ms(500, 1);
    /* packets downstream that will never be NOCP'd: the suspend flushes L2CAP silently */
    F.nocp_stop = 1;
    run_ms(100, 1);
    CHECK(hp_tx_down_sbc(&T) > 0, "frames downstream");
    uint32_t q_before = hp_tx_app_queued_frames(&T);
    F.flushing = 1;
    f_drop(NULL);   /* stack flushes audio_tx_q on suspend (counted) */
    for (int i = 0; i < F.dn; i++) free(F.d[(F.dh + i) % FQ].data);
    F.dn = 0;       /* ... and L2CAP / a2d_list without any count */
    F.started = 0;
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    CHECK(hp_tx_down_sbc(&T) == 0 && hp_tx_stack_sbc(&T) == 0, "rebased at stop: down %u stack %u", hp_tx_down_sbc(&T), hp_tx_stack_sbc(&T));
    uint32_t snap = hp_tx_app_queued_frames(&T);
    printf("  remote suspend: queued %u before, rewind snapshot %u (ring %u)\n", q_before, snap, hp_sink_queued(&S));
    CHECK(snap + 2u * 1280u >= q_before && snap <= q_before + 1280u, "snapshot %u vs live %u", snap, q_before);
    run_ms(1000, 1);   /* suspended: the snapshot stays frozen */
    CHECK(hp_tx_app_queued_frames(&T) == snap, "frozen");
    /* the player auto-pauses and rewinds: its flush ends the snapshot; queued is 0 like the DAC's */
    hp_tx_request_flush(&T);
    CHECK(hp_tx_app_queued_frames(&T) == 0, "0 after flush (%u)", hp_tx_app_queued_frames(&T));
    CHECK(!hp_tx_app_is_busy(&T), "not busy after flush");
    F.nocp_stop = 0;
    F.started = 1;
    F.flushing = 0;
    g_feed = 0;
    CHECK(hp_tx_start(&T) != 0, "restart");
    CHECK(hp_tx_down_sbc(&T) == 0, "down 0 after STARTED");
    run_ms(2000, 1);
    CHECK(g_events == 0, "no stall after resume (%d)", g_events);
    CHECK(!hp_tx_app_is_busy(&T), "is_busy clears after resume with an empty ring");
    CHECK(T.st.tx_lost_sbc == 0, "tx_lost_sbc %u", T.st.tx_lost_sbc);
}

/* rev 3 position model: heard = written - queued must never walk backwards while playing, pause silence and pads
 * never count, a flush gives 0, and the latency term decays during a pause. */
static void test_position(void)
{
    setup(16000, 1, 48000, 10, 35, NULL, 30000, 6);
    double last_heard = -1, worst_back = 0;
    for (int i = 0; i < 400; i++) {
        run_ms(5, 1);
        double heard = (double)g_written - hp_tx_app_queued_frames(&T);
        if (last_heard >= 0 && heard < last_heard && last_heard - heard > worst_back) worst_back = last_heard - heard;
        last_heard = heard;
    }
    /* pause: mute and stop writing; the ring drains (counts as heard, as with the DAC), then pause silence */
    hp_sink_set_mute(&S, 1);
    g_feed = 0;
    run_ms(2000, 1);
    uint32_t q_paused = hp_tx_app_queued_frames(&T);
    double heard_paused = (double)g_written - q_paused;
    CHECK(heard_paused >= last_heard, "pause walked back: %.0f < %.0f", heard_paused, last_heard);
    CHECK(q_paused == 0, "queued decays to 0 in pause silence (%u)", q_paused);
    CHECK(!hp_tx_app_is_busy(&T), "not busy in pause silence");
    /* unpause and pause repeatedly: the position must not drift */
    uint32_t w0 = g_written;
    for (int k = 0; k < 5; k++) {
        hp_sink_set_mute(&S, 0);
        g_feed = 1;
        run_ms(300, 1);
        hp_sink_set_mute(&S, 1);
        g_feed = 0;
        run_ms(600, 1);
    }
    run_ms(2000, 1);   /* let the ring and the link drain into pause silence */
    double drift = ((double)g_written - hp_tx_app_queued_frames(&T)) - g_written;
    printf("  position: worst step back %.0f frames while playing; after 5 pause/unpause cycles heard - written = %.0f\n",
           worst_back, drift);
    CHECK(worst_back <= 16.0, "heard walked back %.0f frames", worst_back);
    CHECK(fabs(drift) <= 1.0, "pause/unpause drift %.0f", drift);
    CHECK(g_written > w0, "played");
    /* a seek: queued 0 at once */
    g_feed = 1;
    hp_sink_set_mute(&S, 0);
    run_ms(300, 1);
    CHECK(hp_tx_app_queued_frames(&T) > 0, "queued while playing");
    hp_tx_request_flush(&T);
    CHECK(hp_tx_app_queued_frames(&T) == 0, "queued 0 right after a flush");
    /* link loss: the snapshot adds back the last HP_LINK_END_PKTS acked packets */
    run_ms(500, 1);
    uint32_t live = hp_tx_app_queued_frames(&T);
    hp_tx_stop(&T, HP_STOP_LINK);
    uint32_t snap = hp_tx_app_queued_frames(&T);
    printf("  link loss: live %u, snapshot %u (+ up to %u)\n", live, snap, HP_LINK_END_PKTS * 10u * 128u / 3u);
    CHECK(snap >= live && snap <= live + HP_LINK_END_PKTS * 10u * 128u / 3u + 64u, "link-loss snapshot %u live %u", snap, live);
    CHECK(T.st.tx_lost_sbc == 0, "tx_lost_sbc %u", T.st.tx_lost_sbc);
}

static void test_bitpool_switch_and_snr(void)
{
    /* 16 kHz mono source -> 48 kHz (exact 3x) with the speech bitpool, then a 48 kHz source at bitpool 35:
     * the same fpp throughout, every frame decodes. */
    hp_tx_tun_t tun = { .speech_bp = 24, .flush_drops_txq = 0xFF };
    setup(16000, 1, 48000, 10, 35, &tun, 600, 6);
    run_ms(3000, 1);
    int16_t *pcm;
    size_t n = peer_decode(&pcm);
    CHECK(n >= F.peer_frames * 128u - 128u, "decoded %zu of %u", n, F.peer_frames * 128u);
    double amp, snr = tone_snr(pcm + 48000 * 2, 48000, 2, 1000.0, 48000, &amp);
    printf("  16 kHz mono -> 48 kHz SBC bp 24: decoded %zu frames, SNR %.1f dB (L), amp %.3f\n", n, snr, amp);
    CHECK(snr >= 30.0, "speech-bitpool SNR %.1f", snr);
    free(pcm);
    /* format change to 48 kHz stereo mid-stream: bitpool goes to 35 at a packet boundary, fpp unchanged */
    g_src_rate = 48000; g_src_ch = 2; g_written = 0;
    hp_sink_set_format(&S, 48000, 2);
    run_ms(3000, 1);
    n = peer_decode(&pcm);
    CHECK(F.nf_bad == 0, "fpp changed (%u packets)", F.nf_bad);
    snr = tone_snr(pcm + (n - 48000) * 2, 48000, 2, 1000.0, 48000, &amp);
    printf("  -> 48 kHz stereo bp 35: SNR %.1f dB, amp %.3f, packets %u\n", snr, amp, F.peer_pkts);
    CHECK(snr >= 30.0, "bitpool-35 SNR %.1f", snr);
    free(pcm);
    /* 44.1 kHz round trip */
    setup(44100, 2, 44100, 7, 35, NULL, 600, 6);
    run_ms(2000, 1);
    n = peer_decode(&pcm);
    snr = tone_snr(pcm + 44100 * 2 / 2, 44100, 2, 1000.0, 44100, &amp);
    printf("  44.1 kHz stereo bp 35 round trip: SNR %.1f dB\n", snr);
    CHECK(snr >= 30.0, "44.1 SNR %.1f", snr);
    free(pcm);
}

/* A link that still moves data, but cannot sustain the normal payload rate.
 * Compare with the fixed-bitpool bench setting on the same virtual clock. */
static void test_adaptive_sbc(void)
{
    hp_tx_tun_t fixed = { .speech_bp = 24, .flush_drops_txq = 0xFF };
    for (unsigned music = 0; music <= 1; music++) {
        for (unsigned adaptive = 0; adaptive <= 1; adaptive++) {
            setup(music ? 48000 : 16000, music ? 2 : 1, 48000, 10, 35,
                  adaptive ? NULL : &fixed, 0, 6);
            F.link_Bps = 60000;
            run_ms(1000, 1);
            uint8_t normal = music ? 35 : 24;
            CHECK(hp_tx_packet_bitpool(&T) == normal, "healthy link changed quality");
            F.link_Bps = music ? 27000 : 20500;
            run_ms(6000, 1);
            printf("  %s %s: peak arrival lag %lld ms, clipped %u, bp %u\n",
                   music ? "stereo" : "speech", adaptive ? "adaptive" : "fixed",
                   (long long)(F.max_lag_us / 1000), T.clip_pkts, hp_tx_packet_bitpool(&T));
            if (!adaptive) {
                CHECK(F.max_lag_us > 500000 && T.clip_pkts, "fixed control did not saturate");
                continue;
            }
            CHECK(F.max_lag_us < 300000 && !T.clip_pkts, "congestion exhausted 300 ms playout reserve");
            CHECK(hp_tx_packet_bitpool(&T) == (music ? 24 : 18), "wrong fallback");
            F.link_Bps = 60000;
            run_ms(9000, 1);
            CHECK(hp_tx_packet_bitpool(&T) == normal, "quality never restored");
            CHECK(!F.ts_gaps && !F.nf_bad && !F.mtu_over && !T.st.pad_pcm && !g_events, "pacing changed");
            int16_t *pcm;
            size_t n = peer_decode(&pcm);
            CHECK(n == F.peer_frames * 128u, "decoder lost frames during bitpool changes");
            if (n >= 5u * 48000u) {
                double amp, snr = tone_snr(pcm + 4u * 48000u * 2u, 48000, 2, 1000.0, 48000, &amp);
                printf("  reduced bitpool tone SNR %.1f dB\n", snr);
                CHECK(snr >= 30.0, "fallback tone SNR %.1f", snr);
            }
            free(pcm);
        }
    }

    /* Downstream can hold 320 ms without a single queued packet in Bluedroid.
     * With persistent pressure the eight-second quality probes must stay bounded. */
    setup(16000, 1, 48000, 12, 35, NULL, 0, 10);
    F.link_Bps = 19500;
    run_ms(35000, 1);
    CHECK(F.max_lag_us < 200000 && !T.clip_pkts && !F.ts_gaps, "late adaptation on a deep link");
    CHECK(!g_events && !T.st.pad_pcm && !T.st.tx_lost_sbc, "sustained congestion lost audio");

    /* Below-minimum bitpools are never allowed, even during a long fade. */
    setup(16000, 1, 44100, 8, 35, NULL, 1000, 6);
    T.cfg.min_bp = 22;
    run_ms(500, 1);
    F.nocp_stop = 1;
    run_ms(100, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 24, "isolated jitter changed the bitpool");
    run_ms(600, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 22, "did not respect peer minimum");
    hp_tx_request_flush(&T);
    run_ms(g_tick_ms, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 24, "seek inherited congestion state");
}

/* Dec 15: the 10-frame speech stream still clipped at bitpool 18, then a
 * headset pause/resume retried full quality on the same congested link.
 * Model a restricted link, not an exact replay of the controller log. */
static void test_speech_congestion_resume(void)
{
    setup(16000, 1, 48000, 10, 35, NULL, 0, 6);
    F.link_Bps = 60000;
    run_ms(1000, 1);
    F.link_Bps = 17500;  /* below 19,013 B/s at 18, above 16,013 B/s at 14 */
    run_ms(3000, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 14, "missing second speech fallback");
    run_ms(4000, 1);
    printf("  severe speech congestion: lag %lld ms, clipped %u, bp %u\n",
           (long long)(F.max_lag_us / 1000), T.clip_pkts, hp_tx_packet_bitpool(&T));
    CHECK(!T.clip_pkts && F.max_lag_us < 300000, "speech exhausted playout reserve");
    CHECK(!F.ts_gaps && !T.st.pad_pcm && !T.st.tx_lost_sbc && !F.nf_bad, "speech interrupted");
    g_feed = 0;
    hp_sink_set_mute(&S, 1);
    hp_tx_request_flush(&T);
    run_ms(1000, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 14, "pause failed to react to congested silence packets");
    g_feed = 1;
    hp_sink_set_mute(&S, 0);
    run_ms(100, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 14, "resume started at full bitrate");
    /* A second pause, this time long enough to suspend the stream. */
    g_feed = 0;
    hp_sink_set_mute(&S, 1);
    hp_tx_request_flush(&T);
    run_ms(g_tick_ms, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 14, "pause reset the congested link");
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    run_ms(39000, 0);
    g_feed = 1;
    hp_sink_set_mute(&S, 0);
    g_tick_ms = hp_tx_start(&T);
    CHECK(g_tick_ms && hp_tx_packet_bitpool(&T) == 14, "suspend reset the congested link");
    F.link_Bps = 60000;
    run_ms(5000, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 18, "no intermediate recovery");
    run_ms(8000, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 24, "no recovery to normal speech");
    CHECK(!g_events && !F.mtu_over && !F.nf_bad, "transport failed");
    int16_t *pcm;
    size_t n = peer_decode(&pcm);
    CHECK(n == F.peer_frames * 128u, "decoder lost frames during speech recovery");
    free(pcm);

    /* Four downstream and four queued 7-frame packets cover just 149 ms.
     * An absolute 180 ms trigger alone cannot protect this link. */
    setup(16000, 1, 48000, 7, 35, NULL, 0, 4);
    F.link_Bps = 60000;
    run_ms(500, 1);
    F.link_Bps = 18500;
    run_ms(35000, 1);
    CHECK(!T.clip_pkts && F.max_lag_us < 300000 && !F.ts_gaps, "shallow queue exhausted reserve");
}

/* A rapid user pause / play after trouble. New PCM arrives before the
 * old stream suspends. It belongs entirely to the next START. */
static void test_pause_restart(void)
{
    setup(16000, 1, 48000, 10, 35, NULL, 0, 6);
    F.link_Bps = 13000;
    run_ms(3000, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 9, "expected saturated stream");
    g_feed = 0;
    hp_sink_set_mute(&S, 1);
    hp_tx_request_flush(&T);
    HP_ST(&S.pause_pending, HP_PAUSE_RESTART);
    run_ms(g_tick_ms, 1);
    uint32_t sent = T.sent_sbc;
    g_feed = 1;
    hp_sink_set_mute(&S, 0);
    feed();
    uint32_t q = hp_sink_queued(&S);
    run_ms(500, 1);
    CHECK(q && T.sent_sbc == sent && !T.credit && hp_sink_queued(&S) == q,
          "old stream consumed resumed audio");
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    HP_ST(&S.pause_pending, HP_PAUSE_NONE);
    CHECK(T.cfg_pending && hp_tx_packet_bitpool(&T) == 24, "no encoder restart");
    g_tick_ms = hp_tx_start(&T);
    CHECK(g_tick_ms && !T.cfg_pending && T.bp_state == HP_BP_NONE && !T.busy_ticks,
          "restart carried pacing state");
    run_ms(3000, 1);
    CHECK(T.sent_sbc > sent && hp_tx_packet_bitpool(&T) == 9, "no readaptation on slow link");
    CHECK(!g_events && !T.st.pad_pcm && !T.st.tx_lost_sbc && !T.clip_pkts && !F.ts_gaps,
          "restart lost audio");
    int16_t *pcm;
    size_t n = peer_decode(&pcm);
    CHECK(n == F.peer_frames * 128u, "decoder lost frames after restart");
    free(pcm);

    /* A second pause before the new START must still count every new
     * frame as unheard, including writes made while the tick is stopped. */
    hp_sink_set_mute(&S, 1);
    hp_tx_request_flush(&T);
    HP_ST(&S.pause_pending, HP_PAUSE_RESTART);
    hp_tx_stop(&T, HP_STOP_SUSPEND);
    HP_ST(&S.pause_pending, HP_PAUSE_NONE);
    hp_sink_set_mute(&S, 0);
    feed();
    q = hp_sink_queued(&S);
    CHECK(q && hp_tx_app_queued_frames(&T) == q, "pre-START audio counted as heard");
}

/* A byte-limited link, then a link that actually stops completing ACL
 * packets. Smaller SBC frames help only the former. */
static void test_speech_saturation(void)
{
    for (int adaptive = 0; adaptive <= 1; adaptive++) {
        hp_tx_tun_t fixed = { .speech_bp = 14, .flush_drops_txq = 0xFF };
        setup(16000, 1, 48000, 10, 35, adaptive ? NULL : &fixed, 0, 6);
        F.link_Bps = 60000;
        run_ms(1000, 1);
        F.link_Bps = 13000; /* old floor 16,013 B/s, new floor 12,263 B/s */
        run_ms(3000, 1);
        CHECK(hp_tx_packet_bitpool(&T) == (adaptive ? 9 : 14), "unexpected saturated speech bitpool");
        run_ms(13000, 1);
        printf("  13 kB/s speech %s: peak arrival lag %lld ms, clipped %u\n",
               adaptive ? "adaptive" : "fixed 14", (long long)(F.max_lag_us / 1000), T.clip_pkts);
        if (!adaptive) {
            CHECK(T.clip_pkts && F.max_lag_us > 1000000, "fixed 14 control did not saturate");
            continue;
        }
        CHECK(!T.clip_pkts && F.max_lag_us < 320000, "saturated speech failed to drain");
        F.link_Bps = 60000;
        run_ms(17000, 1);
        CHECK(hp_tx_packet_bitpool(&T) == 24, "speech quality never recovered");
        CHECK(!F.ts_gaps && !F.nf_bad && !F.mtu_over && !T.st.pad_pcm && !g_events, "speech pacing changed");
        int16_t *pcm;
        size_t n = peer_decode(&pcm);
        CHECK(n == F.peer_frames * 128u, "decoder lost frames at minimum speech bitpool");
        if (n >= 4u * 48000u) {
            double amp, snr = tone_snr(pcm + 3u * 48000u * 2u, 48000, 2, 1000.0, 48000, &amp);
            CHECK(snr >= 30.0, "saturated speech tone SNR %.1f", snr);
        }
        free(pcm);
    }
}

static void test_music_saturation(void)
{
    /* A seven-frame packet needs 23,786 B/s at bitpool 24, 19,286 B/s
     * at 18, including the 17 bytes of modeled transport overhead. */
    setup(44100, 2, 48000, 7, 35, NULL, 0, 6);
    F.link_Bps = 60000;
    run_ms(1000, 1);
    F.link_Bps = 21000;
    run_ms(1200, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 18, "music queue failed to drain at bitpool 24");
    T.cfg.min_bp = 22;
    CHECK(hp_tx_packet_bitpool(&T) == 22, "music fallback ignored peer minimum");
    T.cfg.min_bp = 2;
    run_ms(14800, 1);
    printf("  21 kB/s stereo music: peak arrival lag %lld ms, clipped %u\n",
           (long long)(F.max_lag_us / 1000), T.clip_pkts);
    CHECK(!T.clip_pkts && F.max_lag_us < 300000, "music exhausted 300 ms playout reserve");
    F.link_Bps = 60000;
    run_ms(11000, 1);
    CHECK(hp_tx_packet_bitpool(&T) == 35, "music quality never recovered");
    CHECK(!F.ts_gaps && !F.nf_bad && !F.mtu_over && !T.st.pad_pcm && !g_events, "music pacing changed");
    int16_t *pcm;
    size_t n = peer_decode(&pcm);
    CHECK(n == F.peer_frames * 128u, "decoder lost frames during music recovery");
    free(pcm);

    /* 8 s at 44.1 kHz is a fractional number of SBC frames. A normal
     * reduction must not briefly select the more severe tier. */
    setup(44100, 2, 44100, 7, 35, NULL, 0, 6);
    HP_ST(&T.relief_sbc, (8u * 44100u + 127u) / 128u);
    CHECK(hp_tx_packet_bitpool(&T) == 24, "ordinary 44.1 kHz fallback misclassified as severe");
    hp_sink_set_format(&S, 16000, 1);
    hp_sink_sync(&S);
    CHECK(hp_tx_packet_bitpool(&T) == 18, "ordinary speech fallback misclassified as severe");
}

static void test_queued_and_units(void)
{
    /* 16 kHz source on a 48 kHz link: queued_frames is in SOURCE frames and within one packet of the truth */
    setup(16000, 2, 48000, 10, 35, NULL, 20000, 6);   /* 20 ms per packet on the link: things downstream */
    uint32_t worst = 0;
    for (int i = 0; i < 300; i++) {
        run_ms(7, 1);
        /* truth: written minus heard; heard = NOCP-completed SBC frames converted to source frames, minus the
         * sink latency */
        uint32_t acked = HP_LD(&T.nocp_pkts) * 10u;
        double heard_src = acked * 128.0 * 16000 / 48000;
        double truth = g_written - heard_src + hp_tx_lat_ms(&T) * 16000 / 1000.0;
        double est = hp_tx_app_queued_frames(&T);
        uint32_t d = (uint32_t)fabs(est - truth);
        if (i > 60 && d > worst) worst = d;
    }
    uint32_t pkt_src = 10u * 128u * 16000u / 48000u;
    printf("  queued_frames vs truth: worst %u source frames (one packet = %u, plus a 64-frame chunk)\n", worst, pkt_src);
    CHECK(worst <= pkt_src + HP_SINK_CHUNK + 16u, "queued error %u", worst);
}

static void test_stall_watchdog(void)
{
    setup(48000, 2, 48000, 10, 35, NULL, 600, 6);
    run_ms(1000, 1);
    F.nocp_stop = 1;   /* link dead, no detach */
    int fired_ms = -1;
    for (int ms = 0; ms < (int)HP_STALL_MS + 1000; ms += 10) {
        run_ms(10, 1);
        if (fired_ms < 0 && g_events) fired_ms = ms;
    }
    printf("  stall watchdog fired after %d ms (HP_STALL_MS %u)\n", fired_ms, HP_STALL_MS);
    CHECK(fired_ms >= (int)HP_STALL_MS - 40 && fired_ms <= (int)HP_STALL_MS + 100, "fired at %d", fired_ms);
    CHECK(g_events == 1 && T.stalled, "one event, tick latched");
    /* no false alarm on a healthy but slow link (NOCP every 100 ms) */
    setup(48000, 2, 48000, 10, 35, NULL, 100000, 4);
    run_ms(5000, 1);
    CHECK(g_events == 0, "slow healthy link: no stall");

    /* A lost SUSPENDED callback can leave the stack refusing PCM even
     * after the media timeout. An empty transport then owes no NOCPs. */
    setup(16000, 1, 48000, 10, 35, NULL, 0, 6);
    F.flushing = 1;
    HP_ST(&S.pause_pending, HP_PAUSE_RESTART);
    run_ms(5000, 1);
    CHECK(!g_events && !T.sent_sbc, "stall during the suspend handshake");
    HP_ST(&S.pause_pending, HP_PAUSE_NONE);
    run_ms(HP_STALL_MS + 120u, 1);
    CHECK(g_events == 1 && T.stalled && !T.sent_sbc && hp_tx_app_queued_frames(&T) == g_written,
          "wedged transport with a full PCM ring did not recover");
}

static void test_cie(void)
{
    const uint8_t cie[4] = { 0x11, 0x15, 2, 35 };   /* 48 kHz, joint, 16 blocks, 8 subbands, loudness */
    hp_sbc_cfg_t c;
    CHECK(hp_sbc_cfg_from_cie(cie, &c) == 0 && c.rate == 48000 && c.ch_mode == HP_SBC_JOINT_STEREO && c.blocks == 16 &&
          c.subbands == 8 && c.alloc == HP_SBC_LOUDNESS && c.max_bp == 35, "cie parse");
    const uint8_t bad[4] = { 0x31, 0x15, 2, 35 };   /* two rates set: a capability, not a configuration */
    CHECK(hp_sbc_cfg_from_cie(bad, &c) != 0, "cie with two rates refused");
    hp_sbc_cfg_t j = cfg_of(48000, 35);
    CHECK(hp_sbc_frame_len(&j, 35) == 83 && hp_sbc_frame_len(&j, 53) == 119, "frame length");
    CHECK(hp_tx_fpp(659, 83) == 7 && hp_tx_fpp(882, 83) == 10 && hp_tx_fpp(992, 83) == 11 && hp_tx_fpp(5000, 83) == 15, "fpp");
    /* encoder output length matches the formula at every bitpool */
    hp_sbc_init(&j);
    uint8_t out[256];
    for (uint8_t bp = 2; bp <= 35; bp++) {
        memset(hp_sbc_pcm_buf(), 0, 256 * 2);
        CHECK(hp_sbc_encode(bp, out) == hp_sbc_frame_len(&j, bp), "len at bp %u", bp);
    }
}

static void test_rf_backpressure_and_watchdog(void)
{
    /* Repeated 360 ms RF retransmission stalls (10 fades over 10 s, exceeding the ~213 ms queue + old 80 ms credit cap
     * = 293 ms, matching field bt.log t=2167..2369 pk=328/375) with a full 16 kHz mono ring (speech_bp=24, fpp=10,
     * 48 kHz link): HP_BP_CREDIT_MS (240 ms) must preserve pacing credit during room==0 back-pressure so the sink's
     * jitter buffer refills after each fade instead of ratcheting down to empty. */
    hp_tx_tun_t tun = { .speech_bp = 24, .flush_drops_txq = 0xFF };
    setup(16000, 1, 48000, 10, 35, &tun, 1500, 4);
    run_ms(1000, 1);
    uint32_t pk_idle = T.st.pkts;
    CHECK(!hp_tx_needs_nudge(&T, pk_idle - 1u) && !hp_tx_needs_nudge(&T, pk_idle), "no nudge when sent or idle");
    uint32_t s0 = T.sent_sbc;
    int saw_nudge = 0;
    for (int k = 0; k < 10; k++) {
        F.nocp_stop = 1;
        run_ms(360, 1);
        if (hp_tx_needs_nudge(&T, T.st.pkts)) {
            saw_nudge = 1;
        }
        F.nocp_stop = 0;
        run_ms(640, 1);
    }
    run_ms(500, 1);   /* settle tail catch-up */
    double got = T.sent_sbc - s0, want = expected_frames(10.5, 48000);
    double err = (got - want) / want;
    printf("  RF back-pressure (10 x 360 ms fades): %.0f / %.0f SBC frames (%+.2f %%), stalls %u, pads %u\n",
           got, want, err * 100.0, T.st.stalls, T.st.pad_pcm);
    CHECK(saw_nudge, "hp_tx_needs_nudge must fire when room == 0 under back-pressure");
    CHECK(g_events == 0 && T.st.stalls == 0, "unexpected stall (%d)", g_events);
    CHECK(T.st.pad_pcm == 0, "ring starved (%u)", T.st.pad_pcm);
    CHECK(HP_LD(&T.clip_pkts) == 0u, "unexpected clipped packets (%u)", HP_LD(&T.clip_pkts));
    CHECK(fabs(err) < 0.01, "RF fades lost %.2f %% of stream (sink buffer ratcheted down)", err * 100.0);

    /* Survivable multi-fade RF episode within the sink buffer + downstream pipeline (~587 ms = 267 ms queue + 320 ms
     * credit): rapid back-to-back 500 ms + 320 ms fades must neither fire a premature 0406 stall nor clip credit. */
    setup(16000, 1, 48000, 10, 35, &tun, 1500, 6);
    run_ms(500, 1);
    s0 = T.sent_sbc;
    for (int k = 0; k < 6; k++) {
        F.nocp_stop = 1;
        run_ms(500, 1);
        F.nocp_stop = 0;
        run_ms(350, 1);
        F.nocp_stop = 1;
        run_ms(320, 1);
        F.nocp_stop = 0;
        run_ms(450, 1);
    }
    run_ms(500, 1);
    got = T.sent_sbc - s0;
    want = expected_frames(10.22, 48000);
    err = (got - want) / want;
    printf("  RF multi-fade (6 x [500 ms + 320 ms] fades): %.0f / %.0f SBC frames (%+.2f %%), stalls %u, clip %u, pads %u\n",
           got, want, err * 100.0, T.st.stalls, HP_LD(&T.clip_pkts), T.st.pad_pcm);
    CHECK(g_events == 0 && T.st.stalls == 0, "premature 0406 stall on 500 ms RF fade (%d)", g_events);
    CHECK(HP_LD(&T.clip_pkts) == 0u, "survivable multi-fade clipped %u packets", HP_LD(&T.clip_pkts));
    CHECK(T.st.pad_pcm == 0, "multi-fade starved ring (%u)", T.st.pad_pcm);
    CHECK(fabs(err) < 0.01, "multi-fade lost %.2f %% of stream", err * 100.0);

    /* A 900 ms fade clips credit and leaves ten old packets queued
     * (267 ms). An independent jack can let the headset resume at 1x.
     * Other routes retain their bounded 320 ms catch-up. */
    for (int independent = 0; independent <= 1; independent++) {
        setup(16000, 1, 48000, 10, 35, &tun, 1500, 6);
        HP_ST(&S.independent_dac, (uint8_t)independent);
        run_ms(500, 1);
        uint32_t max_excess_200ms = 0;
        for (int k = 0; k < 6; k++) {
            F.nocp_stop = 1;
            run_ms(900, 1);
            F.nocp_stop = 0;
            uint32_t sb0 = T.sent_sbc;
            run_ms(200, 1);
            uint32_t sent_200 = T.sent_sbc - sb0;
            uint32_t nom_200 = (uint32_t)expected_frames(0.20, 48000);   /* 75 SBC frames */
            uint32_t ex = sent_200 > nom_200 ? sent_200 - nom_200 : 0u;
            if (ex > max_excess_200ms) max_excess_200ms = ex;
            run_ms(200, 1);
        }
        printf("  deep multi-fade (6 x 900 ms, independent=%d): max 200 ms catch-up excess %u SBC frames (%.0f ms), clip %u, pads %u\n",
               independent, max_excess_200ms, max_excess_200ms * 128.0 * 1000.0 / 48000.0, HP_LD(&T.clip_pkts), T.st.pad_pcm);
        CHECK(g_events == 0 && T.st.stalls == 0, "premature 0406 stall on 900 ms fade (%d)", g_events);
        CHECK(HP_LD(&T.clip_pkts) > 0u, "clip_pkts must record credit clipped past HP_BP_CREDIT_MS");
        CHECK(max_excess_200ms <= (independent ? T.fpp : 135u), "catch-up burst %u SBC frames", max_excess_200ms);
        CHECK(T.st.pad_pcm == 0, "deep multi-fade injected silence pads (%u)", T.st.pad_pcm);
        g_feed = 0;
        run_ms(3000, 1);
        CHECK(T.st.real_pcm == g_written * 3u, "deep multi-fade dropped PCM frames (%u vs %u)", T.st.real_pcm, g_written * 3u);
        g_feed = 1;
        run_ms(200, 1);
    }

    /* Seek / flush while holding elevated back-pressure credit must clamp credit back to credit_max. */
    F.nocp_stop = 1;
    run_ms(400, 1);
    CHECK(T.credit > T.credit_max, "back-pressure credit accumulated above credit_max");
    hp_tx_request_flush(&T);
    F.nocp_stop = 0;
    F.now += (int64_t)g_tick_ms * 1000;
    hp_tx_tick(&T);
    CHECK(T.credit <= T.credit_max, "flush clamped elevated back-pressure credit");

    /* A user command must break the drain even with the link still blocked. */
    for (int pause = 0; pause <= 1; pause++) {
        setup(16000, 1, 48000, 10, 35, &tun, 1500, 6);
        run_ms(500, 1);
        F.nocp_stop = 1;
        run_ms(660, 1);
        CHECK(T.bp_state == HP_BP_DRAINING && hp_tx_needs_nudge(&T, T.st.pkts), "deep fade must drain and nudge BTA");
        if (pause) {
            hp_sink_set_mute(&S, 1);
        } else {
            hp_tx_request_flush(&T);
        }
        run_ms(g_tick_ms, 1);
        /* The producer can already have refilled after seek, with the link still blocked. */
        CHECK(T.bp_state != HP_BP_DRAINING && T.credit <= T.credit_max, "command left stale recovery credit");
        CHECK(!pause || T.bp_state == HP_BP_NONE, "pause retained back-pressure");
    }

    /* AVRCP signalling NOCP blind spot: an earlier signalling NOCP on the same ACL handle advances acked_sbc to
     * deq_sbc while 1 packet sits downstream (e.g. BTA a2d_list at l2c_bufs == 5), and audio_tx_q fills to txq_cap
     * without BTU dequeuing. The stall watchdog must still fire instead of being disarmed by down_sbc == 0. */
    setup(16000, 1, 48000, 10, 35, &tun, 50000, 1);
    run_ms(100, 1);
    F.down_max = 0;        /* BTU stops dequeuing from audio_tx_q (a2d_list / L2CAP blocked) */
    F.nocp_stop = 1;
    hp_tx_on_nocp(&T, 8);  /* signalling NOCPs clamp acked_sbc == deq_sbc -> down_sbc == 0 */
    int fired_ms = -1;
    for (int ms = 0; ms < (int)HP_STALL_MS + 1000; ms += 10) {
        run_ms(10, 1);
        if (fired_ms < 0 && g_events) fired_ms = ms;
    }
    printf("  full-txq stall with down_sbc == 0 (signalling NOCP): fired after %d ms\n", fired_ms);
    CHECK(fired_ms >= (int)HP_STALL_MS - 40 && fired_ms <= (int)HP_STALL_MS + 200,
          "full-txq stall missed (%d ms)", fired_ms);
}

static void test_high_rate_packets(void)
{
    /* A 192 kHz WAV after an ordinary track on the same connection.
     * The MTU can allow more PCM than an entire source ring holds. */
    static int16_t extra[8192];
    static const struct {
        unsigned link, banks, mtu_fpp, fpp, tick;
    } cases[] = {
        {48000, 1, 12, 7, 15}, /* 6,144 source frames in a 4,096-frame ring */
        {48000, 1,  7, 7, 15}, /* one packet fits but two per 20 ms cannot */
        {44100, 1, 10, 7, 16},
        {44100, 2, 15, 14, 20},
        {48000, 2, 12, 12, 20}, /* existing geometry is safe */
    };
    for (unsigned j = 0; j < sizeof(cases) / sizeof(cases[0]); j++) {
        setup_banks(44100, 2, cases[j].link, cases[j].mtu_fpp, 35, NULL, 1500, 6,
                    cases[j].banks == 2 ? extra : NULL);
        CHECK(!hp_tx_app_needs_resize(&T), "ordinary music would restart");
        hp_sink_set_format(&S, 192000, 2);
        g_src_rate = 192000;
        g_written = 0;
        int resize = hp_tx_app_needs_resize(&T);
        CHECK(resize == (cases[j].fpp != T.fpp || cases[j].tick != g_tick_ms), "format change %u", j);
        if (resize) {
            HP_ST(&S.pause_pending, HP_PAUSE_RESTART);
            hp_tx_stop(&T, HP_STOP_SUSPEND);
            HP_ST(&S.pause_pending, HP_PAUSE_NONE);
            g_tick_ms = hp_tx_start(&T);
            F.want_nf = T.fpp;
            g_next_tick = F.now + (int64_t)g_tick_ms * 1000;
        }
        CHECK(T.fpp == cases[j].fpp && g_tick_ms == cases[j].tick && !hp_tx_app_needs_resize(&T),
              "rate fit %u: fpp %u, tick %u", j, T.fpp, g_tick_ms);
        run_ms(4000, 1);
        CHECK(!T.st.pad_pcm && !T.clip_pkts && !T.st.tx_lost_sbc && !F.nf_bad && !F.ts_gaps &&
              !F.mtu_over && !g_events, "192 kHz packet did not fit (%u pads)", T.st.pad_pcm);
        CHECK(fabs(T.sent_sbc - expected_frames(4.0, T.conn_rate)) <= T.fpp,
              "192 kHz rate fell behind (%u frames)", T.sent_sbc);
        hp_sink_set_format(&S, 44100, 2);
        CHECK(!hp_tx_app_needs_resize(&T), "smaller source triggered an unnecessary restart");
    }
}

static void test_pacing_policy(void)
{
    /* A 20 ms tick earns 960 connection frames. Four complete packets
     * were already owed. Each one needs up to 824 source frames. */
    const uint64_t cost = 896000000u;
    hp_pace_input_t in = {
        .credit = 4u * cost, .normal_limit = 3840000000ull,
        .elapsed_us = 20000, .tick_ms = 20, .link_hz = 48000, .source_hz = 44100,
        .packet_link = 896, .capacity_src = 8192, .available_src = 8192, .refill_ms = 64,
        .room = 4, .burst = 2, .recovery = 1, .two_banks = 1,
    };
    hp_pace_plan_t p = hp_pace_plan(&in);
    CHECK(p.phase == HP_PACE_RECOVERY && p.saturated && p.due == 5 && p.normal == 1 &&
          p.slots == 3 && p.packet_src == 824 && p.reserve_src == 6487, "recovery at 44.1 kHz");
    CHECK(hp_pace_offer(&p, 0, 8192).normal == 1, "service the current deadline first");
    CHECK(hp_pace_offer(&p, 1, 7368).extra == 2 && hp_pace_offer(&p, 1, 6487).extra == 1,
          "bounded recovery grant");
    CHECK(hp_pace_offer(&p, 2, 6486).reason == HP_WAIT_RESERVE &&
          hp_pace_offer(&p, 3, 8192).reason == HP_WAIT_BURST, "reserve and encoder budget");
    in.two_banks = 0;
    /* A mono recording has room for a measured slow refill. Extremely
     * slow reads cannot cause arbitrarily long recovery holds. */
    in.source_hz = 16000;
    in.refill_ms = 8;
    CHECK(hp_pace_plan(&in).reserve_src == 299 + 1024 + 22, "minimum refill budget");
    in.refill_ms = 96;
    CHECK(hp_pace_plan(&in).reserve_src == 299 + 1536 + 22, "measured refill budget");
    in.refill_ms = 255;
    CHECK(hp_pace_plan(&in).reserve_src == 299 + 2304 + 22, "bounded refill budget");
    in.source_hz = 44100;
    in.capacity_src = in.available_src = 4096;
    p = hp_pace_plan(&in);
    CHECK(p.reserve_src == 824 + 1536 + 59, "single bank reserve plus fractional deadline");
    in.room = 0;
    p = hp_pace_plan(&in);
    CHECK(p.phase == HP_PACE_CONGESTED && hp_pace_offer(&p, 0, 4096).reason == HP_WAIT_TRANSPORT,
          "transport room");
    in.room = 4;
    in.draining = 1;
    p = hp_pace_plan(&in);
    CHECK(p.phase == HP_PACE_DRAINING && hp_pace_offer(&p, 0, 4096).reason == HP_WAIT_DRAIN,
          "transport draining");
    in.draining = 0;
    in.prefill = HP_PREFILL_TICKS;
    in.available_src = 448;
    p = hp_pace_plan(&in);
    CHECK(!p.credit && hp_pace_offer(&p, 0, 448).reason == HP_WAIT_PRIME, "short first block");
    in.input_done = 1;
    p = hp_pace_plan(&in);
    CHECK(!p.prefill && hp_pace_offer(&p, 0, 448).normal && hp_pace_offer(&p, 1, 448).extra == 1 &&
          hp_pace_offer(&p, 2, 0).reason == HP_WAIT_RESERVE, "no recovery silence after EOF");
    in.input_done = in.prefill = in.recovery = 0;
    in.fresh = 1;
    in.credit += cost / 4u;
    p = hp_pace_plan(&in);
    CHECK(p.phase == HP_PACE_STEADY && p.credit == 960000000u + cost / 4u && p.due == 1 &&
          hp_pace_offer(&p, 0, 448).reason == HP_WAIT_PARTIAL &&
          hp_pace_offer(&p, 1, 448).reason == HP_WAIT_TIME, "seek clears debt and keeps fractional phase");

    /* A peer can refuse the SUSPEND for a packet resize. A full ring
     * then holds only part of one packet. Never use it for an extra. */
    in.fresh = 0;
    in.recovery = in.waited = 1;
    in.available_src = in.capacity_src;
    in.packet_link = 1536;
    in.source_hz = 192000;
    in.credit = 4ull * in.packet_link * 1000000u;
    p = hp_pace_plan(&in);
    CHECK(!p.normal && p.packet_src > in.capacity_src &&
          hp_pace_offer(&p, 0, in.available_src).reason == HP_WAIT_PARTIAL, "partial recovery grant");
}

static void test_trimmed_start(void)
{
    /* A new file on an already running link. AAC priming leaves a short
     * first block. The following full blocks take a tick apiece. */
    setup(44100, 2, 48000, 7, 35, NULL, 1500, 6);
    run_ms(200, 1);
    uint32_t before = T.st.real_pcm;
    hp_sink_set_format(&S, 44100, 2);
    g_written = 0;
    g_feed_limit = 448;
    run_ms(20, 1);
    CHECK(T.st.real_pcm == before && hp_sink_queued(&S) == 448, "partial first packet consumed");
    g_feed_limit += 1024;
    run_ms(20, 1);
    g_feed_limit += 1024;
    run_ms(20, 1);
    CHECK(T.st.real_pcm > before && !T.st.pad_pcm, "trimmed start padded %u", T.st.pad_pcm);
    g_feed_limit = UINT32_MAX;
    run_ms(500, 1);
    CHECK(!T.st.pad_pcm && !F.ts_gaps && !g_events, "gap after startup");

    /* A genuine sub-packet clip must not wait for another write. */
    hp_tx_request_flush(&T);
    g_feed_limit = g_written + 448;
    before = T.st.real_pcm;
    run_ms(3u * g_tick_ms, 1);
    CHECK(T.st.real_pcm > before, "short clip waited longer than two ticks");
    run_ms(500, 1);
    CHECK(!hp_tx_app_is_busy(&T), "short clip stuck at startup");

    /* With explicit EOF even a first block this small is ready now. */
    hp_tx_request_flush(&T);
    g_feed_limit = g_written + 448;
    feed();
    hp_sink_end_input(&S);
    before = T.st.real_pcm;
    run_ms(g_tick_ms, 1);
    /* real_pcm counts resampled 48 kHz frames. The ring counts 44.1 kHz frames. */
    CHECK(T.st.real_pcm > before && !hp_sink_queued(&S), "explicit EOF waited for more data");
    hp_sink_set_format(&S, 48000, 2);
    CHECK(!HP_LD(&S.input_done), "EOF survived a format change");

    /* A delayed refill can land one tick after recovery has ended.
     * Leave half a packet in the ring at normal cadence, then resume. */
    setup(48000, 2, 48000, 7, 35, NULL, 1500, 6);
    run_ms(200, 1);
    g_feed_limit = g_written + (448u + 896u - hp_sink_queued(&S) % 896u) % 896u;
    for (unsigned ms = 0; ms < 200 && !T.short_wait; ms++) run_ms(1, 1);
    CHECK(T.short_wait && hp_sink_queued(&S) == 448u && !T.st.pad_pcm,
          "partial packet padded before the next refill");
    g_feed_limit = UINT32_MAX;
    run_ms(500, 1);
    CHECK(!T.st.pad_pcm && !g_events && !F.ts_gaps, "gap after delayed refill");
}

static void test_music_recovery(void)
{
    /* A 44.1 kHz AAC decoder delivers 1,024 frames at a time. Charge 19 ms
     * per block, starting the next decode only after the previous block
     * fits. An instant refill before every tick hides burst starvation.
     * Match the 48 kHz, seven-frame link and the 470 / 2,219 ms delays
     * observed on the recorder. Also exercise packets longer than a tick. */
    static int16_t extra[8192];
    static const struct {
        unsigned rate, fpp, cost, hold, slow_refill;
        uint64_t trace[2];
    } cases[] = {
        {44100, 7, 19, 0, 0, {0x211dfcf0576e7c44ULL, 0xd2d60e1f559f0c44ULL}},
        {44100, 7, 19, 470, 0, {0x33688b13ecf62ab7ULL, 0x16e36fbc39b245d9ULL}},
        {44100, 7, 19, 2219, 0, {0x6029044114ad1015ULL, 0x137e6c60b977a38cULL}},
        {48000, 12, 21, 470, 0, {0x736445828a624890ULL, 0xcd87bc7b94cb2b5aULL}},
        {44100, 7, 19, 470, 144, {0, 0x28cd3639ec57678cULL}}, /* slow refill overlaps catch-up */
    };
    for (unsigned j = 0; j < sizeof(cases) / sizeof(cases[0]); j++) {
        for (int banks = cases[j].slow_refill ? 2 : 1; banks <= 2; banks++) {
            setup_banks(cases[j].rate, 2, 48000, cases[j].fpp, 35, NULL, 1500, 6, banks == 2 ? extra : NULL);
            unsigned period = cases[j].hold + (cases[j].slow_refill ? 3200u : 1500u);
            unsigned duration = 1000u + 3u * period, slow_at = 1000u + cases[j].hold + 80u;
            unsigned left = cases[j].cost;
            unsigned recovering = 0, max_recovery = 0, recoveries = 0;
            uint64_t trace = PLAYBACK_TRACE_INIT;
            g_feed_limit = g_written;
            for (unsigned ms = 1; ms <= duration; ms++) {
                F.nocp_stop = ms >= 1000u && ms < duration && (ms - 1000u) % period < cases[j].hold;
                run_ms(1, 1);
                if (F.nocp_stop) recovering = ms + 1u;
                if (ms % g_tick_ms == 0) {
                    trace = playback_trace_tick(trace, ms, &T, F.qn, F.dn, 0, 0);
                    if (recovering && !F.nocp_stop && T.bp_state == HP_BP_NONE) {
                        if (ms - recovering > max_recovery) max_recovery = ms - recovering;
                        recoveries++;
                        recovering = 0;
                    }
                }
                if (left && !--left) g_feed_limit += 1024u;
                if (!left) {
                    feed();
                    if (g_written == g_feed_limit) {
                        left = cases[j].cost;
                        if (cases[j].slow_refill && ms >= slow_at) {
                            left = cases[j].slow_refill;
                            slow_at += period;
                        }
                    }
                }
            }
            printf("  stereo %u Hz x%d, fpp %u, 3 x %u ms, slow refill %u ms: %u packets, %u missing PCM frames, "
                   "peak lag %lld ms, recovered %u times (max %u ms), clipped %u, trace %016llx\n",
                   cases[j].rate, banks, T.fpp, cases[j].hold, cases[j].slow_refill, T.st.pkts, T.st.pad_pcm,
                   (long long)(F.max_lag_us / 1000), recoveries, max_recovery, T.clip_pkts, (unsigned long long)trace);
            CHECK(trace == cases[j].trace[banks - 1], "packet or queue trace changed");
            if (!cases[j].hold) {
                CHECK(!T.clip_pkts && hp_tx_packet_bitpool(&T) == 35 && F.max_lag_us < 20000,
                      "healthy music changed cadence or quality");
            }
            CHECK(!cases[j].slow_refill || slow_at > duration, "missed a slow refill");
            CHECK(!T.st.pad_pcm && !T.st.tx_lost_sbc && !F.ts_gaps && !F.nf_bad && !g_events,
                  "music recovery starved or lost audio (%u pads)", T.st.pad_pcm);
            CHECK(T.st.max_burst <= HP_BP_PKT_PER_TICK && !F.mtu_over, "invalid music burst");
            if (cases[j].rate == 44100u && cases[j].hold == 470u) {
                double expected = expected_frames(duration / 1000.0, T.conn_rate);
                CHECK(recoveries == 3 && max_recovery <= (cases[j].slow_refill ? 2000u : 1500u) &&
                      F.max_lag_us <= 490000, "music recovery exceeded its time budget");
                CHECK(!T.clip_pkts && fabs(T.sent_sbc - expected) <= T.fpp,
                      "music failed to catch up (%u vs %.1f SBC frames)", T.sent_sbc, expected);
            } else if (cases[j].hold == 2219u) {
                CHECK(T.clip_pkts && recoveries == 3 && max_recovery <= 1500u,
                      "outage should register missed deadlines and return to cadence");
            }
        }
    }

    /* The 320 ms cap is exactly twelve packets here. Finish with less
     * than one packet queued during the blackout. The tail has to play
     * even if the producer never runs again. */
    setup(48000, 2, 48000, 10, 35, NULL, 1500, 6);
    run_ms(500, 1);
    F.nocp_stop = 1;
    for (unsigned i = 0; i < 500 && F.qn < 2; i++) run_ms(1, 1);
    g_feed = 0;
    run_ms(1000, 1);
    CHECK(T.clip_pkts && hp_sink_queued(&S) && hp_sink_queued(&S) < T.fpp * T.spf,
          "short tail did not reach the full queue (%u frames)", hp_sink_queued(&S));
    F.nocp_stop = 0;
    run_ms(1000, 1);
    CHECK(!g_events && !hp_tx_app_is_busy(&T) && T.st.real_pcm == g_written,
          "short tail stranded at the credit cap (%u of %u)", T.st.real_pcm, g_written);
}

static void test_selftest_golden(void)
{
    static hp_selftest_work_t w;
    uint32_t crc = hp_selftest_crc(&w);
    printf("  hp_selftest_crc = 0x%08x (golden 0x%08x; the RTOS self-test checks the same value on the ARM model)\n",
           crc, HP_SELFTEST_GOLDEN);
    CHECK(crc == HP_SELFTEST_GOLDEN, "host CRC differs from HP_SELFTEST_GOLDEN");
}

int main(void)
{
    test_selftest_golden();
    test_cie();
    test_headroom();
    test_rate();
    test_stall_recovery();
    test_refusals_and_pads();
    test_flush();
    test_suspend_rebase();
    test_bitpool_switch_and_snr();
    test_adaptive_sbc();
    test_speech_congestion_resume();
    test_pause_restart();
    test_speech_saturation();
    test_music_saturation();
    test_queued_and_units();
    test_position();
    test_stall_watchdog();
    test_rf_backpressure_and_watchdog();
    test_high_rate_packets();
    test_pacing_policy();
    test_trimmed_start();
    test_music_recovery();
    fake_reset(0, 0);
    printf("test_hp_tx: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
