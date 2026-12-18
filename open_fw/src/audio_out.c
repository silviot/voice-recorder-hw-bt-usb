/* Audio output dispatch (BT=1 only; with BT=0 include/audio_out.h maps every call onto the DAC). One route per file:
 * DAC, headset (A2DP sink: bt_port/hp_sink.c ring drained by the BTC tick in bt_port/hp_tx.c) or both.
 *
 * BOTH: the ring feeds the headset (BTC consumer) and, through the ring's tap (a second, app-owned reader), the DAC.
 * The tap holds frames back so the DAC plays frame f about when the headset does: the headset hears frame
 * wr - q_bt now (q_bt = aout_queued_frames of the A2DP path: ring + encoded packets + latency estimate), the DAC hears
 * tap_rd - q_dac, so the tap may run ahead only while wr - tap_rd > q_bt - q_dac, i.e. it trails the headset's ring
 * reader by (q_bt - ring) - q_dac. That trail is capped at half the ring so the headset never starves on a full ring:
 * with the default 150 ms latency estimate a 32 KiB ring covers it for every source up to 48 kHz stereo (8192 frames,
 * 85 ms per half at 48 kHz: there the DAC runs early by the rest; best effort, docs/BT_A2DP_DESIGN.md live log).
 *
 * For a seekable WAV and a plugged jack this alignment sets the start time only. aout_wav_refill then keeps the
 * DAC clocked by DMA, using the tap as a cache. A full Bluetooth queue cannot stop the jack or advance the headset.
 *
 * Mode HEADPHONES with a wired jack (user request 2026-12-02): the same BOTH route, entered at aout_start() when the
 * jack is plugged, or in place while the headset already streams (aout_jack_follow: the DAC starts and the tap opens
 * at the newest ring frame; the headset's reader, the ring contents and the stream state are not touched, so the
 * headset hears no gap). The tap then trails the headset reader as above while that leaves the headset
 * AOUT_HP_KEEP_MS of the ring (review 2026-12-03: pinned at half the ring, a 48 kHz stereo headset kept 10-43 ms and
 * starved on every SD read over ~10-20 ms, and the DAC queue ran near empty). Where in step needs more (on the 16 KiB
 * ring roughly above 16 kHz stereo, mono above 24-32 kHz, with the headset's latency), the jack runs early instead:
 * the tap feeds the DAC as fast as it takes, so the headset keeps the whole ring and the DAC its 4 slots (two
 * listeners on two outputs: each output's continuity comes before their alignment). Output BOTH uses the same
 * reserve when half its ring is too short for the producer; otherwise it retains its original lockstep cap. An unplug closes the tap and
 * stops the DAC in place (back to BT). The speaker never plays in this mode without a play press (aout_spk_ok).
 * SPDX-License-Identifier: MIT */
#include "audio_out.h"
#include <string.h>
#include "hp_sink.h"
#include "hp_tx.h"

#if !(defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID)
#error "audio_out.c is BT=1 only"
#endif

#ifdef AOUT_HOST_TEST
#include <stdlib.h>
#define aout_alloc(n) malloc(n)
#endif

#define AOUT_EXPAND_FRAMES 128u   /* mono -> stereo for the DAC route, on the stack */
#define AOUT_TAP_FRAMES    512u   /* BOTH: DAC feed chunk */
/* BOTH: a backlog beyond what the DAC queue takes at once (4 slots of one tap chunk), found with the DAC dry, is
 * dropped instead of played late (pump_dac) */
#define AOUT_RESYNC_FRAMES    (AUDIO_DAC_QUEUE_SLOTS * AOUT_TAP_FRAMES)
/* BOTH: lockstep hysteresis (frames the DAC may drift ahead of the headset while refilling the second slot;
 * beyond this, feeding pauses so a fast DAC re-aligns cleanly in one step instead of stuttering at q_dac == 0) */
#define AOUT_LOCK_HYST_FRAMES (AOUT_TAP_FRAMES / 2u)
/* Mode HEADPHONES + jack: the tap trails the headset's ring reader (to keep the jack in step) only while the headset
 * keeps this much of the ring plus one tap chunk (pump_dac, hp_trail_max) */
#define AOUT_HP_KEEP_MS       80u
/* On 44.1 kHz stereo AAC we observed up to 143 ms between refills.
 * Keep the extra bank for the headset even when a wired tap is active. */
#define AOUT_MUSIC_KEEP_MS    160u
/* BOTH: cap transient stack in-flight packet bursts (RF retransmissions + catch-up) in pump_dac alignment so L2CAP/ACL
 * queue jitter neither flips early mode nor starves the DAC while the headset's own jitter buffer absorbs the fade */
#define AOUT_INFLIGHT_CAP_MS  90u
#define AOUT_RECENT_GAP_US    20000000ull

#ifndef AOUT_HOST_TEST
static int16_t s_tap_buf[AOUT_TAP_FRAMES * 2u] OPENFW_SRAM_HI;
#endif

/* Same Q15 curve as the DAC's digital gain (audio_dac.c): level 0 mutes, 1..31 span -48 dB .. 0 dB. */
static const uint16_t s_gain_q15[32] = {
    0, 130, 157, 189, 227, 273, 328, 394,
    474, 569, 685, 823, 990, 1190, 1430, 1720,
    2068, 2486, 2988, 3593, 4320, 5193, 6244, 7507,
    9025, 10851, 13045, 15684, 18856, 22670, 27255, 32768,
};

static struct {
    aout_mode_t           mode;
    aout_route_t          route;
    hp_tx_t              *tx;
    hp_sink_t            *sink;
    const aout_bt_link_t *link;
    uint8_t               ring_is_dac_buf;
    uint8_t               next_ch;
    uint8_t               fallback_ok;   /* aout_set_fallback_ok: a play press allows the DAC in mode HEADPHONES */
    uint8_t               jack;          /* aout_set_jack: the wired jack is plugged (debounced by the player) */
    uint8_t               dac_spk;       /* route DAC may use the speaker: 0 = mode HEADPHONES, the jack alone */
    uint8_t               muted;         /* aout_set_mute since the last start (a DAC joining in place follows it) */
    uint8_t               after_armed;   /* pump_dac: after_ref seeded once the DAC starts streaming */
    uint8_t               early_on;      /* pump_dac: HEADPHONES + jack early mode latched once BT stream starts */
    uint32_t              after_ref;     /* pump_dac: time-smoothed downstream BT frames (filters RF burst spikes) */
    uint32_t              last_pump_us;
    uint32_t              after_us;      /* pump_dac: low 32 bits of now_us at last after_ref update */
    uint32_t              arm_us;        /* pump_dac: low 32 bits of now_us when DAC first queued audio */
    uint32_t              lost_tap;      /* BOTH -> DAC by a detach: tap frames the DAC never got (still unheard on
                                          * the speaker): counted as queued until the next start / flush / stop */
    uint32_t              idle_dac_rate; /* muted, flushed and disconnected between music tracks */
    uint32_t              wav_end;       /* absolute source frame after last write to BT, 0 outside independent playback */
    uint32_t              wav_next;      /* absolute source frame for the next DAC slot */
    uint64_t              wav_deadline;  /* latest start when the headset is already stalled */
    uint64_t              gap_until;     /* a near-term user pause can repair this stream */
    uint32_t              last_pad;
    uint16_t              last_clip;
    uint8_t               bt_primed;     /* ignore padding before the first write and after a flush */
    int16_t              *tap_buf;
    aout_stats_t          st;
} g_ao = { .next_ch = 2u };
static uint8_t s_dac_was_dry = 1u;   /* pump_dac saw the DAC empty last pass (dac_dry counts the edges) */

static void reset_wired(void)
{
    g_ao.wav_end = 0u;
    g_ao.wav_deadline = 0u;
}

void aout_set_mode(aout_mode_t mode)
{
    g_ao.mode = mode;
}

aout_mode_t aout_get_mode(void)
{
    return g_ao.mode;
}

aout_route_t aout_route(void)
{
    return g_ao.route;
}

void aout_set_src_channels(uint8_t ch)
{
    g_ao.next_ch = (ch == 1u) ? 1u : 2u;
}

void aout_set_fallback_ok(int ok)
{
    g_ao.fallback_ok = ok ? 1u : 0u;
}

int aout_fallback_ok(void)
{
    return g_ao.fallback_ok;
}

int aout_bt_missing(void)
{
    return g_ao.mode != AOUT_MODE_SPEAKER && g_ao.route == AOUT_ROUTE_DAC;
}

void aout_set_jack(int plugged)
{
    g_ao.jack = plugged ? 1u : 0u;
}

int aout_jack_only(void)
{
    return g_ao.mode == AOUT_MODE_HEADPHONES && g_ao.route == AOUT_ROUTE_DAC && !g_ao.dac_spk;
}

int aout_spk_ok(void)
{
    if (g_ao.route == AOUT_ROUTE_BT) {
        return 0;
    }
    if (g_ao.mode == AOUT_MODE_HEADPHONES) {
        return g_ao.route == AOUT_ROUTE_DAC && g_ao.dac_spk;   /* the fallback a play press allowed, nothing else */
    }
    return 1;
}

void aout_bt_attach(void *tx, void *sink, const aout_bt_link_t *link, int ring_is_dac_buf)
{
    if (link == NULL || tx == NULL || sink == NULL) {
        /* the session stopped (BT off, fault) possibly while a file plays to the headset: that file has no headset
         * any more (BOTH keeps its DAC half, and the player lets it play on); a headset-only file has no route and
         * the player pauses it: never the DAC by itself (privacy rule, aout_set_fallback_ok) */
        if (g_ao.route == AOUT_ROUTE_BT) {
            g_ao.route = AOUT_ROUTE_NONE;
        } else if (g_ao.route == AOUT_ROUTE_BOTH) {
            /* the frames the tap still held for the DAC go with the sink: the player rewinds over them (they count
             * in aout_queued_frames) so the speaker does not jump ahead; the BTC tick is stopped before this */
            g_ao.lost_tap = hp_sink_tap_avail(g_ao.sink);
            g_ao.route = AOUT_ROUTE_DAC;
            if (g_ao.mode == AOUT_MODE_HEADPHONES) {
                g_ao.dac_spk = 0u;   /* that DAC was the wired jack's: still never the speaker */
            }
        }
        g_ao.tx = NULL;
        g_ao.sink = NULL;
        g_ao.link = NULL;
        return;
    }
    g_ao.tx = (hp_tx_t *)tx;
    g_ao.sink = (hp_sink_t *)sink;
    g_ao.link = link;
    g_ao.ring_is_dac_buf = ring_is_dac_buf ? 1u : 0u;
}

void aout_get_stats(aout_stats_t *out)
{
    *out = g_ao.st;
}

static int bt_usable(void)
{
    return g_ao.link && g_ao.tx && g_ao.sink && g_ao.link->stream_ready && g_ao.link->stream_ready();
}

/* BOTH can run: the ring has its own storage and the tap's DAC chunk buffer exists. Counts both_degraded if not. */
static int tap_ready(void)
{
    if (g_ao.ring_is_dac_buf) {
        g_ao.st.both_degraded++;   /* the ring lives in the DAC's buffer: the DAC cannot run */
        return 0;
    }
    if (g_ao.tap_buf == NULL) {
#ifndef AOUT_HOST_TEST
        g_ao.tap_buf = s_tap_buf;
#else
        g_ao.tap_buf = (int16_t *)aout_alloc(AOUT_TAP_FRAMES * 2u * sizeof(int16_t));
        if (g_ao.tap_buf == NULL) {
            g_ao.st.both_degraded++;
            return 0;
        }
#endif
    }
    return 1;
}

static void release_idle_dac(void)
{
    if (g_ao.idle_dac_rate) {
        audio_dac_stop();
        g_ao.idle_dac_rate = 0u;
    }
}

int aout_start(uint32_t src_rate, uint8_t vol)
{
    aout_route_t r = AOUT_ROUTE_DAC;
    g_ao.lost_tap = 0u;
    g_ao.gap_until = 0u;
    g_ao.bt_primed = 0u;
    reset_wired();
    g_ao.muted = 0u;
    g_ao.after_armed = 0u;
    g_ao.early_on = 0u;
    s_dac_was_dry = 1u;
    g_ao.dac_spk = 1u;
    if (src_rate < 8000u || src_rate > 192000u) {
        release_idle_dac();
        g_ao.route = AOUT_ROUTE_NONE;
        return -1;
    }
    if (g_ao.mode == AOUT_MODE_HEADPHONES) {
        if (bt_usable()) {
            r = (g_ao.jack && tap_ready()) ? AOUT_ROUTE_BOTH : AOUT_ROUTE_BT;   /* plus the wired jack if plugged */
        } else if (g_ao.fallback_ok) {
            g_ao.st.fallback_starts++;   /* a play press allowed the DAC: wired jack if plugged, else the speaker */
        } else if (g_ao.jack) {
            g_ao.dac_spk = 0u;           /* the wired jack alone (no headset, no press): wired headphones, never the
                                          * speaker; it stops when the jack goes (aout_jack_only, player.c) */
            g_ao.st.jack_starts++;
        } else {
            g_ao.st.start_no_bt++;
            release_idle_dac();
            g_ao.route = AOUT_ROUTE_NONE;
            return -1;   /* no stream and no play press behind this start: never the speaker by itself */
        }
    } else if (g_ao.mode == AOUT_MODE_BOTH && bt_usable()) {
        r = tap_ready() ? AOUT_ROUTE_BOTH : AOUT_ROUTE_BT;
    }
    /* Select the new route normally, including the no-speaker fallback
     * rule. A different rate or route still needs a full restart. */
    if (r == AOUT_ROUTE_BOTH && g_ao.idle_dac_rate == src_rate) {
        g_ao.idle_dac_rate = 0u;
        audio_dac_set_volume(vol, 0x1FFu);
        audio_dac_set_mute(0);
    } else {
        release_idle_dac();
        if ((r == AOUT_ROUTE_DAC || r == AOUT_ROUTE_BOTH) &&
            audio_dac_start(src_rate, vol) != 0) {
            if (g_ao.mode != AOUT_MODE_HEADPHONES || r != AOUT_ROUTE_BOTH) {
                g_ao.route = AOUT_ROUTE_NONE;
                return -1;
            }
            /* a rate the DAC refuses (wav.c takes any 8..192 kHz, the headset resamples it): the file still plays on
             * the headset, as without a jack; the jack stays out (aout_jack_follow fails the same way) */
            g_ao.st.both_degraded++;
            r = AOUT_ROUTE_BT;
        }
    }
    if (r == AOUT_ROUTE_BT || r == AOUT_ROUTE_BOTH) {
        hp_sink_set_format(g_ao.sink, src_rate, g_ao.next_ch);
        hp_sink_set_mute(g_ao.sink, 0);
        hp_sink_set_gain_q15(g_ao.sink, s_gain_q15[(vol > 31u) ? 31u : vol]);
        hp_sink_tap_enable(g_ao.sink, r == AOUT_ROUTE_BOTH);
        g_ao.link->request_start();
        g_ao.fallback_ok = 0u;   /* audio reached the headset: only a new play press may bring it to the speaker */
    }
    g_ao.route = r;
    return 0;
}

int aout_jack_follow(uint8_t dac_vol, int force)
{
    if (g_ao.mode != AOUT_MODE_HEADPHONES || g_ao.sink == NULL) {
        return 0;
    }
    if (g_ao.jack && g_ao.route == AOUT_ROUTE_BT) {
        /* the headset keeps streaming: only the DAC starts (about 50 ms of mdelay on the app task, which the ring
         * covers: the BTC tick, priority 4, preempts it and keeps draining) and the tap opens at wr. The ring must be
         * (nearly) full for that: 85 ms at 48 kHz stereo. Not yet after an SD read: the player's next write pass
         * refills it, then the jack joins (playing; paused, the headset hears silence anyway). */
        if (!tap_ready()) {
            return -1;
        }
        if (!force && !g_ao.muted && hp_sink_free(g_ao.sink) > g_ao.sink->cap / 8u) {
            return 0;
        }
        if (audio_dac_start(hp_sink_src_rate(g_ao.sink), dac_vol) != 0) {
            return -1;
        }
        g_ao.after_armed = 0u;
        g_ao.early_on = 0u;
        s_dac_was_dry = 1u;
        audio_dac_set_mute(g_ao.muted);
        hp_sink_tap_enable(g_ao.sink, 1);
        g_ao.route = AOUT_ROUTE_BOTH;
        g_ao.st.jack_adds++;
        return 1;
    }
    if (!g_ao.jack && g_ao.route == AOUT_ROUTE_BOTH) {
        /* what the tap still held for the jack is dropped with it (nobody listens there any more); the headset's
         * reader, its ring frames and the stream are untouched */
        hp_sink_tap_enable(g_ao.sink, 0);
        reset_wired();
        audio_dac_stop();
        g_ao.route = AOUT_ROUTE_BT;
        g_ao.st.jack_drops++;
        return 1;
    }
    return 0;
}

/* Mode HEADPHONES + jack: how far the tap may trail the headset's ring reader (half the ring as in BOTH, and never
 * into the headset's AOUT_HP_KEEP_MS share). */
static uint32_t hp_trail_max(const hp_sink_t *s)
{
    uint32_t rate = hp_sink_src_rate(s);
    uint32_t ms = rate >= 44100u && hp_sink_channels(s) == 2u ? AOUT_MUSIC_KEEP_MS : AOUT_HP_KEEP_MS;
    uint32_t keep = rate * ms / 1000u + AOUT_TAP_FRAMES;
    uint32_t most = s->cap > keep ? s->cap - keep : 0u;
    return most < s->cap / 2u ? most : s->cap / 2u;
}

static void note_gap(void)
{
    const hp_tx_ops_t *ops = &g_ao.tx->ops;
    if (ops->now_us) g_ao.gap_until = (uint64_t)ops->now_us(ops->ctx) + AOUT_RECENT_GAP_US;
}

static void observe_dac(uint32_t now_us, uint32_t queued, uint32_t trail, uint32_t target)
{
    g_ao.st.last_behind = target;
    g_ao.st.last_trail = trail;
    if (!queued && !g_ao.muted && !s_dac_was_dry) {
        note_gap();
        g_ao.st.dac_dry++;
        g_ao.st.last_dry_poll_us = now_us - g_ao.last_pump_us;
        g_ao.st.last_dry_trail = trail;
        g_ao.st.last_dry_target = target;
    }
    g_ao.last_pump_us = now_us;
    s_dac_was_dry = queued == 0u;
}

/* BOTH: feed the DAC from the tap while it is ahead of its target delay (see the file comment). */
static void pump_dac(void)
{
    if (g_ao.wav_end) return;   /* the player services the jack, including while the BT ring is full */
    hp_sink_t *s = g_ao.sink;
    g_ao.st.dac_pump_calls++;
    for (;;) {
        uint32_t lag = hp_sink_tap_avail(s);
        if (lag == 0u) {
            return;
        }
        /* q_bt = ring + (encoded, downstream, latency): the ring part is common to both outputs, so the tap trails
         * the headset reader by the rest minus what the DAC itself still queues, capped at half the ring.
         * Transient RF retransmission + catch-up bursts inflate q_bt - q_ring while the headset's internal jitter
         * buffer drains/refills by the same amount without shifting acoustic presentation time: cap and time-smooth
         * after while the DAC is actively playing, and decide early mode from steady-state format/latency so RF bursts
         * never thrash early 0 <-> 1 or freeze DAC top-ups into an underrun. */
        /* Lost frames belong to the pause/disconnect rewind snapshot, not
         * the presentation delay. Holding the tap behind them wedges EOF. */
        uint32_t after = hp_tx_app_downstream_frames(g_ao.tx);
        uint32_t q_ring = hp_sink_queued(s), q_dac = audio_dac_queued_frames();
        uint32_t rate = hp_sink_src_rate(s);
        uint32_t lat_src = hp_tx_lat_ms(g_ao.tx) * rate / 1000u;
        uint32_t max_after = lat_src + rate * AOUT_INFLIGHT_CAP_MS / 1000u;
        if (after > max_after) {
            after = max_after;
        }
        uint32_t now_us = g_ao.tx->ops.now_us ? (uint32_t)g_ao.tx->ops.now_us(g_ao.tx->ops.ctx) : 0u;
        if (g_ao.after_armed == 1u && now_us - g_ao.arm_us >= 400000u) {
            g_ao.after_armed = 2u;   /* latch past lat_ms warmup so 32-bit us wrap at 71.6 min never re-arms */
        }
        uint32_t spike_thr = g_ao.after_ref + rate * 28u / 1000u;
        int in_spike = (g_ao.after_armed == 2u) && after > spike_thr;
        uint32_t eff_after = in_spike ? g_ao.after_ref : after;
        if (g_ao.after_armed == 0u || (q_ring == 0u && after < g_ao.after_ref)) {
            g_ao.after_ref = after;
            g_ao.after_us = now_us;
            if (q_dac > 0u) {
                g_ao.arm_us = now_us;
                g_ao.after_armed = 1u;
            }
        } else {
            uint32_t dt = now_us - g_ao.after_us;
            if (dt >= 4000u) {
                if (dt > 250000u) {
                    dt = 250000u;
                }
                int32_t diff = (int32_t)(in_spike ? spike_thr : after) - (int32_t)g_ao.after_ref;
                int64_t tau = (g_ao.after_armed < 2u) ? 150000 : (in_spike ? 16000000 : 2000000);
                g_ao.after_ref = (uint32_t)((int32_t)g_ao.after_ref +
                                            (int32_t)((int64_t)diff * (int64_t)dt / tau));
                g_ao.after_us = now_us;
            }
        }
        uint32_t bp_src = hp_tx_app_bp_frames(g_ao.tx);
        /* Virtual unblocked ring depth ahead of (rd + bp_src): invariant across both room == 0 back-pressure stalls
         * (rd frozen while bp_src grows at 1x) and catch-up bursts (q_ring and bp_src drop together), so long RF
         * stalls (> eff_after, field bt.log 2026-12-08 t=1003 nocp=319 bh=0 tr=171 dry=39) let tap_rd advance smoothly
         * into buffered PCM instead of brick-walling at rd and starving the DAC. */
        uint32_t v_q_ring = q_ring > bp_src ? q_ring - bp_src : 0u;
        uint32_t behind = eff_after > q_dac ? eff_after - q_dac : 0u;
        uint32_t most = hp_trail_max(s);
        /* At 44.1 kHz stereo a 16 KiB ring holds 93 ms. Holding half for alignment left
         * 46 ms for the headset while real writes on this MP3 were up to 80 ms apart.
         * On deep rings BOTH still favors alignment, unlike HEADPHONES + jack. */
        int protect_share = g_ao.mode == AOUT_MODE_HEADPHONES || most < s->cap / 2u;
        uint32_t nom_after = lat_src + rate / 25u;
        uint32_t nom_behind = nom_after > 2u * AOUT_TAP_FRAMES ? nom_after - 2u * AOUT_TAP_FRAMES : 0u;
        if (protect_share && nom_behind > most && after != 0u) {
            g_ao.early_on = 1u;
        } else if (!protect_share || nom_behind <= most) {
            g_ao.early_on = 0u;
        }
        uint32_t hold;
        int early = 0;
        if (g_ao.early_on) {
            /* the jack beside the headset, in step would take the headset's share (file comment): the jack runs
             * early instead, fed as fast as the DAC takes it (the tap then leads the headset's reader, so the
             * headset has the whole ring and the DAC its 4 slots). Nothing to resync with: after a gap the jack goes
             * on where it stopped (a tap left behind the headset's reader by more than the headset can spare drops
             * the excess below, once the DAC is full). */
            hold = 0u;
            early = 1;
        } else {
            if (behind > most) {
                behind = most;
            }
            hold = v_q_ring + behind;
        }
        if ((uint8_t)early != g_ao.st.last_early) {
            g_ao.st.last_early = (uint8_t)early;
            g_ao.st.early_flips++;
        }
        uint32_t trail = lag > q_ring ? lag - q_ring : 0u;
        uint32_t v_trail = lag > v_q_ring ? lag - v_q_ring : 0u;
        observe_dac(now_us, q_dac, v_trail, behind);
        g_ao.st.last_trail = trail;
        /* At speech rates a 512-frame slot lasts >= 21 ms. Keep a third slot
         * ready for short player stalls. Moving already delayed PCM from the
         * tap to DMA preserves v_trail + q_dac and the headset ring share. */
        uint32_t refill = rate <= 24000u ? 2u * AOUT_TAP_FRAMES : AOUT_TAP_FRAMES;
        uint32_t want;
        if (lag > hold) {
            uint32_t n = lag - hold;
            if (!early && !g_ao.wav_deadline && q_dac == 0u && trail > behind + AOUT_RESYNC_FRAMES) {
                /* The DAC ran dry (the app task was out longer than its 4 slots last: silicon 300-480 ms) while the
                 * headset kept reading. Played now, the backlog would leave the speaker late for good and keep the
                 * ring occupied behind the tap, so the headset starves after a few such gaps: drop it (the speaker
                 * already had its gap) and restart in step with the headset. Checked against real trail (rd - tap_rd)
                 * so an RF stall where tap_rd already ran ahead of rd never falsely drops buffered PCM. */
                uint32_t drop = trail - behind;
                hp_sink_tap_advance(s, drop);
                g_ao.st.dac_resync_frames += drop;
                return;
            }
            if (!early && q_dac == 0u) {
                /* A jack joining in the middle of a packet can see only a
                 * few frames past the tap. Wait for one full chunk before
                 * starting its clock, unless this is the tail of the file. */
                if (g_ao.wav_deadline && v_q_ring && v_trail < AOUT_TAP_FRAMES) return;
                if (bp_src > 0u && (lag < q_ring || n < AOUT_TAP_FRAMES)) {
                    /* While draining, a few completions can shrink the delay estimate
                     * without advancing the headset reader. If the tap is already
                     * ahead, restarting from virtual credit here plays a short
                     * fragment and runs dry again. Wait for the real reader to
                     * catch up and for a full chunk, or for back-pressure to end. */
                    return;
                }
                /* Starting from dry in step (R1): feed up to a full chunk from v_trail (never past the virtual
                 * headset reader) instead of a tiny excess n, so slot 0 does not immediately underrun; the next pass
                 * then tops up slot 1 via the branch below. */
                want = v_trail < AOUT_TAP_FRAMES ? v_trail : AOUT_TAP_FRAMES;
            } else if (q_dac > 0u && v_q_ring > 0u && n < AOUT_TAP_FRAMES) {
                if (!early && q_dac <= refill && v_trail >= AOUT_TAP_FRAMES) {
                    /* At the refill threshold (R1): keep full slots queued from v_trail (moving frames from tap to
                     * DAC preserves v_trail + q_dac, i.e. alignment, and never overtakes the virtual reader). */
                    want = AOUT_TAP_FRAMES;
                } else {
                    return;   /* coalesce into full 512-frame chunks so the 4 DMA slots are not fragmented */
                }
            } else {
                want = n < AOUT_TAP_FRAMES ? n : AOUT_TAP_FRAMES;
            }
        } else if (!early && q_dac > 0u && q_dac <= refill && v_trail >= AOUT_TAP_FRAMES) {
            /* Lockstep top-up with hysteresis (R1): moving a full chunk from tap to DAC leaves trail + q_dac
             * (alignment) unchanged and keeps slots queued so a slightly fast DAC clock does not repeatedly run
             * dry at q_dac == 0; capped by behind so the tap never overtakes the headset reader. Beyond the
             * hysteresis, feeding pauses until the DAC re-aligns cleanly. */
            uint32_t hyst = behind < AOUT_LOCK_HYST_FRAMES ? behind : AOUT_LOCK_HYST_FRAMES;
            /* The optional third slot extends the time before we can
             * realign by one chunk. Allow half the drift margin for it. */
            if (q_dac > AOUT_TAP_FRAMES && hyst > AOUT_LOCK_HYST_FRAMES / 2u) {
                hyst = AOUT_LOCK_HYST_FRAMES / 2u;
            }
            if (lag + hyst < hold) {
                return;
            }
            want = AOUT_TAP_FRAMES;
        } else {
            return;
        }
        /* In early mode a 512-frame slot lasts only 11 ms at music rates.
         * The producer owns the tap until advance, and the DAC copies the
         * samples synchronously. Take a full DMA slot directly if contiguous.
         * Lockstep, mono and bank crossings keep the bounded copy path. */
        uint32_t got = 2u * AOUT_TAP_FRAMES;
        const int16_t *pcm = early && rate >= 44100u ? hp_sink_tap_stereo(s, got) : NULL;
        if (!pcm) {
            got = hp_sink_tap_peek(s, g_ao.tap_buf, want);
            pcm = g_ao.tap_buf;
        }
        int took = audio_dac_write_stereo(pcm, got);
        if (took <= 0) {
            /* DAC queue full (R2: both early and lockstep modes): if the tap has drifted behind the headset's reader
             * by more than the headset can spare (slow DAC clock, repeated app stalls), drop the excess so the
             * headset never starves. */
            if (!g_ao.wav_deadline && trail > most + AOUT_TAP_FRAMES) {
                hp_sink_tap_advance(s, trail - most);
                g_ao.st.dac_resync_frames += trail - most;
            }
            return;   /* DAC queue full */
        }
        hp_sink_tap_advance(s, (uint32_t)took);
        g_ao.st.dac_pump_frames += (uint32_t)took;
    }
}

int aout_wav_running(void)
{
    return g_ao.wav_end != 0u || g_ao.wav_deadline != 0u;
}

static uint32_t wired_heard(void)
{
    uint32_t queued = audio_dac_queued_frames();
    return g_ao.wav_next > queued ? g_ao.wav_next - queued : 0u;
}

uint32_t aout_wav_lead_ms(void)
{
    if (!g_ao.wav_end || g_ao.route != AOUT_ROUTE_BOTH) return 0u;
    uint32_t queued = hp_tx_app_queued_frames(g_ao.tx);
    uint32_t bt = g_ao.wav_end > queued ? g_ao.wav_end - queued : 0u;
    uint32_t wired = wired_heard();
    return wired > bt ? (uint32_t)((uint64_t)(wired - bt) * 1000u / hp_sink_src_rate(g_ao.sink)) : 0u;
}

static int stalled_writer(void)
{
    /* At least 125 ms of credit held back beyond the first packet. */
    return hp_tx_app_bp_frames(g_ao.tx) >= hp_sink_src_rate(g_ao.sink) / 8u;
}

int aout_pause_needs_restart(void)
{
    if (!aout_is_bt() || !g_ao.bt_primed) return 0;
    hp_tx_t *t = g_ao.tx;
    if (g_ao.gap_until && (uint64_t)t->ops.now_us(t->ops.ctx) < g_ao.gap_until) return 1;
    /* A blocked writer may not have observed the latest clip yet. Also
     * catch a stall in progress, before the 320 ms credit limit is hit. */
    if (HP_LD(&t->clip_pkts) != g_ao.last_clip || stalled_writer()) return 1;
    /* Allow the ordinary early start on shallow rings. Estimated headset
     * latency alone is no reason to restart a healthy stream. */
    return aout_wav_lead_ms() > hp_tx_lat_ms(t) + 100u;
}

/* The tap contains a suffix of [0, wav_end). Release duplicates when the
 * headset writer passes audio already on the jack. In the other direction
 * a slow DAC or a long app stall must never pin the headset's ring. Older
 * frames evicted here are still available from the file at wav_next. */
static void wav_release_tap(void)
{
    hp_sink_t *s = g_ao.sink;
    uint32_t avail = hp_sink_tap_avail(s);
    uint32_t keep = g_ao.wav_end > g_ao.wav_next ? g_ao.wav_end - g_ao.wav_next : 0u;
    if (keep) {
        uint32_t limit = hp_sink_queued(s) + hp_trail_max(s);
        if (keep > limit) keep = limit;
    }
    if (avail > keep) hp_sink_tap_advance(s, avail - keep);
}

int aout_wav_refill(uint32_t submitted, uint32_t total, int16_t *slot_lr,
                    aout_read_lr_t read_lr, void *ctx)
{
    if (g_ao.route != AOUT_ROUTE_BOTH || !g_ao.jack || g_ao.muted) return 0;
    hp_sink_t *s = g_ao.sink;
    uint32_t queued = audio_dac_queued_frames();
    uint64_t now = g_ao.tx->ops.now_us ? (uint64_t)g_ao.tx->ops.now_us(g_ao.tx->ops.ctx) : 0u;
    if (!g_ao.wav_end) {
        /* Let the normal tap choose the first presentation time, including
         * on resume or a mid-track plug. If the headset stops consuming
         * before that first slot, wait at most a second for alignment. */
        /* Arm before the first write. Neither tap resync rule may drop
         * the opening frames while the DAC starts (one 96 kHz packet
         * alone can advance the BT reader by over 2048 source frames). */
        if (!g_ao.wav_deadline) g_ao.wav_deadline = now + 1000000u;
        uint32_t avail = hp_sink_tap_avail(s);
        if (!submitted || avail > submitted) return 0;
        if (!queued && now < g_ao.wav_deadline) return 0;
        g_ao.wav_end = submitted;
        g_ao.wav_next = submitted - avail;
        HP_ST(&s->independent_dac, 1u);
    }
    if (g_ao.wav_next >= total) return 0;  /* the headset may still have minutes to play */
    observe_dac((uint32_t)now, queued, hp_sink_tap_avail(s), 0u);
    g_ao.st.dac_pump_calls++;
    /* A slow card may release a DMA slot during a read. Bound the work
     * per player pass so pause, seek and power-off still get serviced. */
    for (unsigned i = 0; i < AUDIO_DAC_QUEUE_SLOTS && g_ao.wav_next < total && audio_dac_can_write(); i++) {
        uint32_t n = total - g_ao.wav_next;
        if (n > AUDIO_DAC_SLOT_FRAMES) n = AUDIO_DAC_SLOT_FRAMES;
        uint32_t avail = hp_sink_tap_avail(s);
        int cached = avail >= n && g_ao.wav_end - avail == g_ao.wav_next;
        const int16_t *pcm = NULL;
        if (cached) {
            pcm = hp_sink_tap_stereo(s, n);
            if (!pcm) hp_sink_tap_peek(s, slot_lr, n);
        } else if (read_lr(ctx, g_ao.wav_next, n, slot_lr) != 0) {
            return -1;
        }
        int took = audio_dac_write_stereo(pcm ? pcm : slot_lr, n);
        if (took <= 0) break;
        if (!cached) g_ao.st.wired_read_frames += (uint32_t)took;
        g_ao.wav_next += (uint32_t)took;
        g_ao.st.dac_pump_frames += (uint32_t)took;
        s_dac_was_dry = 0u;
        wav_release_tap();
    }
    return 0;
}

int aout_keep_wired(uint32_t *next_frame)
{
    if (!g_ao.wav_end || !g_ao.jack) return 0;
    if (g_ao.route == AOUT_ROUTE_BOTH) {
        hp_tx_request_drop(g_ao.tx);
        hp_sink_tap_enable(g_ao.sink, 0);
        g_ao.route = AOUT_ROUTE_DAC;
        g_ao.dac_spk = g_ao.mode != AOUT_MODE_HEADPHONES;
    }
    /* A full session detach may already have removed the sink. */
    *next_frame = g_ao.wav_next;
    reset_wired();
    g_ao.lost_tap = 0u;
    return 1;
}

int aout_write(const int16_t *pcm, uint32_t n, uint8_t ch)
{
    switch (g_ao.route) {
    case AOUT_ROUTE_DAC:
        if (ch == 2u) {
            return audio_dac_write_stereo(pcm, n);
        } else {
            int16_t lr[AOUT_EXPAND_FRAMES * 2u];
            uint32_t k = n < AOUT_EXPAND_FRAMES ? n : AOUT_EXPAND_FRAMES;
            for (uint32_t i = 0; i < k; i++) {
                lr[2u * i] = lr[2u * i + 1u] = pcm[i];
            }
            g_ao.st.ch_expand++;
            return audio_dac_write_stereo(lr, k);
        }
    case AOUT_ROUTE_BT:
    case AOUT_ROUTE_BOTH: {
        uint32_t k = hp_sink_write(g_ao.sink, pcm, n, ch);
        if (k) {
            /* Count starvation only between real writes. Silence on pause,
             * before START or after EOF is expected. Statistics are never
             * cleared here and this works with logging disabled too. */
            uint32_t pad = HP_LD(&g_ao.tx->st.pad_pcm);
            uint16_t clip = HP_LD(&g_ao.tx->clip_pkts);
            if (g_ao.bt_primed && (pad != g_ao.last_pad || clip != g_ao.last_clip)) {
                g_ao.st.live_pad_pcm += pad - g_ao.last_pad;
                note_gap();
            }
            g_ao.last_pad = pad;
            g_ao.last_clip = clip;
            g_ao.bt_primed = 1u;
            g_ao.link->request_start();
            if (g_ao.wav_end) {
                g_ao.wav_end += k;
                wav_release_tap();
            }
        } else if (g_ao.bt_primed && !g_ao.muted && stalled_writer()) {
            /* A fade may end before the user presses Pause, even when
             * the controller caught up without clipping any credit. */
            note_gap();
        }
        if (g_ao.route == AOUT_ROUTE_BOTH) pump_dac();
        return (int)k;
    }
    default:
        return 0;
    }
}

void aout_report_refill(uint32_t elapsed_ms)
{
    if (aout_is_bt()) HP_ST(&g_ao.sink->refill_ms, elapsed_ms > UINT8_MAX ? UINT8_MAX : elapsed_ms);
}

int aout_drain_busy(void)
{
    if (aout_is_bt()) hp_sink_end_input(g_ao.sink);
    return aout_is_busy();
}

int aout_is_busy(void)
{
    switch (g_ao.route) {
    case AOUT_ROUTE_DAC:
        return audio_dac_is_busy();
    case AOUT_ROUTE_BT:
        return hp_tx_app_is_busy(g_ao.tx);
    case AOUT_ROUTE_BOTH:
        pump_dac();
        return hp_tx_app_is_busy(g_ao.tx) || audio_dac_is_busy() ||
               (g_ao.wav_end ? g_ao.wav_next < g_ao.wav_end : hp_sink_tap_avail(g_ao.sink) > 0u);
    default:
        return 0;
    }
}

void aout_flush(void)
{
    g_ao.lost_tap = 0u;
    g_ao.gap_until = 0u;
    g_ao.bt_primed = 0u;
    reset_wired();
    g_ao.after_armed = 0u;
    s_dac_was_dry = 1u;
    if (g_ao.route == AOUT_ROUTE_DAC || g_ao.route == AOUT_ROUTE_BOTH) {
        audio_dac_flush();
    }
    if (g_ao.route == AOUT_ROUTE_BT || g_ao.route == AOUT_ROUTE_BOTH) {
        hp_tx_request_flush(g_ao.tx);   /* ring at once (tap included), held packet and audio_tx_q at the next tick */
    }
}

uint32_t aout_queued_frames(void)
{
    switch (g_ao.route) {
    case AOUT_ROUTE_DAC:
        return audio_dac_queued_frames() + g_ao.lost_tap;
    case AOUT_ROUTE_BT:
        return hp_tx_app_queued_frames(g_ao.tx);
    case AOUT_ROUTE_BOTH: {
        /* The DAC only gets audio when pump_dac runs: do it here too, so it keeps being fed while the player writes
         * nothing (speed-dial silence, the dial's end: the player then only asks this). What is not yet heard is the
         * later of both outputs (equal while aligned); the DAC side counts its frames still held in the tap. */
        pump_dac();
        uint32_t q_bt = hp_tx_app_queued_frames(g_ao.tx);
        uint32_t q_dac;
        if (g_ao.wav_end) {
            /* Both queues must be relative to the same file position.
             * Resume at the earlier listener, even if the jack has read
             * far beyond the last frame submitted to Bluetooth. */
            uint32_t heard = wired_heard();
            q_dac = g_ao.wav_end > heard ? g_ao.wav_end - heard : 0u;
        } else {
            q_dac = hp_sink_tap_avail(g_ao.sink) + audio_dac_queued_frames();
        }
        return q_bt > q_dac ? q_bt : q_dac;
    }
    default:
        return 0u;
    }
}

int aout_has_read_slack(uint32_t dac_frames, uint32_t bt_frames)
{
    switch (g_ao.route) {
    case AOUT_ROUTE_BOTH: {
        pump_dac();
        /* High-rate lockstep (!early_on) holds the DAC queue at <= 2 x AOUT_TAP_FRAMES (1024 frames) for alignment;
         * cap dac_frames to 7/4 x AOUT_TAP_FRAMES (896 frames) so 32/44.1/48 kHz lockstep tracks can run
         * background I/O right after slot 1 refills while still preserving ~19-21 ms of DMA runway. */
        uint32_t lockstep_cap = (7u * AOUT_TAP_FRAMES) / 4u;
        uint32_t dac_need = (!g_ao.early_on && dac_frames > lockstep_cap)
                          ? lockstep_cap : dac_frames;
        return audio_dac_queued_frames() >= dac_need && hp_sink_queued(g_ao.sink) >= bt_frames;
    }
    case AOUT_ROUTE_BT:
        return hp_sink_queued(g_ao.sink) >= bt_frames;
    case AOUT_ROUTE_DAC:
        return audio_dac_queued_frames() >= dac_frames;
    default:
        return 0;
    }
}

void aout_set_mute(int muted)
{
    g_ao.muted = muted ? 1u : 0u;
    if (g_ao.route == AOUT_ROUTE_DAC || g_ao.route == AOUT_ROUTE_BOTH) {
        audio_dac_set_mute(muted);
    }
    if (g_ao.route == AOUT_ROUTE_BT || g_ao.route == AOUT_ROUTE_BOTH) {
        hp_sink_set_mute(g_ao.sink, muted);
        if (!muted) {
            g_ao.link->request_start();   /* unmute counts as demand */
        }
    }
}

void aout_set_volume_split(uint8_t dac_vol, uint8_t bt_vol, uint16_t dig)
{
    if (g_ao.route == AOUT_ROUTE_DAC || g_ao.route == AOUT_ROUTE_BOTH) {
        audio_dac_set_volume(dac_vol, dig);
    }
    if (g_ao.route == AOUT_ROUTE_BT || g_ao.route == AOUT_ROUTE_BOTH) {
        hp_sink_set_gain_q15(g_ao.sink, s_gain_q15[(bt_vol > 31u) ? 31u : bt_vol]);
    }
}

void aout_set_volume(uint8_t vol, uint16_t dig)
{
    aout_set_volume_split(vol, vol, dig);
}

static void end_file(int next_track)
{
    g_ao.lost_tap = 0u;
    reset_wired();
    g_ao.after_armed = 0u;
    g_ao.early_on = 0u;
    s_dac_was_dry = 1u;
    release_idle_dac();
    if (next_track && g_ao.route == AOUT_ROUTE_BOTH) {
        /* Preserve the clock and analog bias only. No DMA slot, tap or
         * headset sample from this file belongs to the next one. */
        audio_dac_set_mute(1);
        audio_dac_flush();
        g_ao.idle_dac_rate = hp_sink_src_rate(g_ao.sink);
    } else if (g_ao.route == AOUT_ROUTE_DAC || g_ao.route == AOUT_ROUTE_BOTH) {
        audio_dac_stop();
    }
    if (g_ao.route == AOUT_ROUTE_BT || g_ao.route == AOUT_ROUTE_BOTH) {
        /* rev 3 R-M7: BACK or REC is silent at once: drop the ring and audio_tx_q; the stream stays STARTED and the
         * tick sends silence; the session suspends on idle. */
        hp_tx_request_drop(g_ao.tx);
        hp_sink_tap_enable(g_ao.sink, 0);
    }
    g_ao.route = AOUT_ROUTE_NONE;
}

void aout_next_track(void) { end_file(1); }
void aout_stop(void) { end_file(0); }

int aout_is_bt(void)
{
    return g_ao.route == AOUT_ROUTE_BT || g_ao.route == AOUT_ROUTE_BOTH;
}
