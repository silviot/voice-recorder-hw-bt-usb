/* Deterministic A2DP pacing. No transport, clock, ring or codec access.
 * The firmware caller is hp_tx.o in .bt_fast. SPDX-License-Identifier: MIT */
#ifndef OPENFW_HP_PACE_H
#define OPENFW_HP_PACE_H

#include <stdint.h>

/* Measured limits for the SL6801. See docs/measurements/2026-12-18-bluetooth-music.md. */
#define HP_PREFILL_TICKS    2u    /* allow a trimmed first AAC block to fill, then play even a tiny file */
#define HP_BP_PKT_PER_TICK  3u    /* catch-up CPU budget for the SBC encoder */
#define HP_BP_CREDIT_MS     320u  /* longer catch-up bursts overfill the receiver after a stall */
#define HP_REFILL_MIN_MS     64u  /* allow one optional read, a decode and scheduling jitter */
#define HP_REFILL_MAX_MS    144u  /* slow refill exercised alongside a completion stall */
#define HP_RECOVERY_ROOM_MS  40u  /* two nominal ticks of space to make progress while refilling */

typedef enum {
    HP_PACE_PRIMING, HP_PACE_STEADY, HP_PACE_CONGESTED, HP_PACE_RECOVERY, HP_PACE_DRAINING
} hp_pace_phase_t;
typedef enum {
    HP_PACE_SEND, HP_WAIT_TIME, HP_WAIT_PRIME, HP_WAIT_TRANSPORT, HP_WAIT_DRAIN,
    HP_WAIT_RESERVE, HP_WAIT_PARTIAL, HP_WAIT_BURST
} hp_pace_reason_t;

/* Credit is connection frames times 10^6. The producer and ring report
 * source frames. Only a configured stream (nonzero link_hz and packet)
 * reaches the scheduler. No PCM format is required for idle silence. */
typedef struct {
    uint64_t credit, normal_limit;
    uint32_t elapsed_us, tick_ms, link_hz, source_hz, packet_link;
    uint32_t capacity_src, available_src, refill_ms;
    uint32_t room, burst;
    uint8_t prefill, waited, recovery, draining, independent, two_banks, input_done, fresh;
} hp_pace_input_t;

typedef struct {
    uint64_t credit, limit;
    uint32_t cost, packet_src, reserve_src;
    uint32_t due, normal, slots;
    hp_pace_phase_t phase;
    uint8_t prefill, waited, saturated, input_done, room_limited;
} hp_pace_plan_t;

typedef struct {
    uint32_t normal, extra;
    hp_pace_reason_t reason;
} hp_pace_offer_t;

static inline uint32_t hp_pace_min(uint32_t a, uint32_t b) { return a < b ? a : b; }

static inline uint32_t hp_pace_source_frames(const hp_pace_input_t *in, uint32_t link_frames)
{
    /* A2DP limits a packet to 15 * 128 frames. Even 192 kHz fits in u32. */
    return (link_frames * in->source_hz + in->link_hz - 1u) / in->link_hz;
}

static inline hp_pace_plan_t hp_pace_plan(const hp_pace_input_t *in)
{
    uint64_t earned = (uint64_t)in->elapsed_us * in->link_hz;
    hp_pace_plan_t p = {
        .credit = in->credit + earned, .limit = in->normal_limit,
        .cost = in->packet_link * 1000000u, .packet_src = hp_pace_source_frames(in, in->packet_link),
        .prefill = in->input_done ? 0u : in->prefill, .waited = in->waited,
        .input_done = in->input_done, .phase = HP_PACE_STEADY,
    };
    /* Keep a fractional packet for cadence. No whole packet owed by
     * an earlier seek or track may be spent on the new samples. */
    if (in->fresh && in->credit >= p.cost) p.credit = in->credit % p.cost + earned;
    if (in->recovery) {
        uint64_t cap = (uint64_t)HP_BP_CREDIT_MS * 1000u * in->link_hz;
        if (p.limit < cap) p.limit = cap; /* applied after spending this tick's credit */
        p.phase = HP_PACE_RECOVERY;
    } else if (p.credit > p.limit) {
        p.credit = p.limit;
    }

    if (p.prefill && in->available_src && p.credit) {
        uint32_t target = p.packet_src + in->tick_ms * in->source_hz / 1000u;
        if (in->available_src < hp_pace_min(target, in->capacity_src)) {
            p.prefill--;
            p.waited = 1u;
            p.credit = 0u; /* no burst on the first real packet */
            p.phase = HP_PACE_PRIMING;
            return p;
        }
        p.prefill = 0u;
    }

    p.saturated = in->recovery && p.credit >= in->normal_limit;
    if (in->draining) {
        p.phase = HP_PACE_DRAINING;
        return p;
    }
    if (in->independent && p.credit > p.cost) p.credit = p.cost;
    uint32_t burst = in->burst;
    if (in->recovery && p.credit > in->normal_limit && burst < HP_BP_PKT_PER_TICK)
        burst = HP_BP_PKT_PER_TICK;
    p.slots = hp_pace_min(in->room, burst);
    p.room_limited = in->room <= burst;
    if (!in->room) p.phase = HP_PACE_CONGESTED;
    p.due = (uint32_t)(p.credit / p.cost);
    p.normal = p.due;
    if (in->recovery && p.slots && p.packet_src && p.credit >= earned + p.cost) {
        /* Service current deadlines first. Only whole packets already owed
         * before this tick count as extra. Keep the fractional deadline. */
        p.normal -= (uint32_t)((p.credit - earned) / p.cost);
        if (in->input_done) {
            p.reserve_src = 1u; /* no further refill. Drain through the last real sample. */
            return p;
        }
        uint32_t fraction = (uint32_t)(p.credit % p.cost) / 1000000u;
        uint32_t cap = in->capacity_src;
        /* Bias toward continuity after a slow block. Bound the estimate
         * by what we tested and leave space to repay debt on small rings. */
        uint32_t ms = hp_pace_min(in->refill_ms, HP_REFILL_MAX_MS);
        if (ms < HP_REFILL_MIN_MS) ms = HP_REFILL_MIN_MS;
        uint32_t refill = in->source_hz * ms / 1000u;
        p.reserve_src = p.packet_src + hp_pace_min(refill, cap * 3u / 8u);
        /* Two stereo banks let us cover most of a measured 144 ms AAC
         * refill while leaving 40 ms of headroom to regain cadence. */
        uint32_t window = in->source_hz * HP_RECOVERY_ROOM_MS / 1000u;
        if (in->two_banks && cap > p.reserve_src + window) p.reserve_src = cap - window;
        p.reserve_src = hp_pace_min(cap, p.reserve_src + hp_pace_source_frames(in, fraction));
    }
    return p;
}

/* Recheck after each successful send. Fractional resampling, its lookahead
 * and concurrent writes mean that subtracting a rounded packet size from
 * the original depth would make the next decision inaccurate. */
static inline hp_pace_offer_t hp_pace_offer(const hp_pace_plan_t *p, uint32_t sent, uint32_t queued_src)
{
    hp_pace_offer_t o = {0};
    if (p->phase == HP_PACE_PRIMING) o.reason = HP_WAIT_PRIME;
    else if (p->phase == HP_PACE_DRAINING) o.reason = HP_WAIT_DRAIN;
    else if (sent >= p->due) o.reason = HP_WAIT_TIME;
    else if (sent >= p->slots) o.reason = p->room_limited ? HP_WAIT_TRANSPORT : HP_WAIT_BURST;
    else if (sent >= p->normal && queued_src < p->reserve_src) o.reason = HP_WAIT_RESERVE;
    else if (queued_src && queued_src < p->packet_src && !p->input_done &&
             (sent || !p->waited || sent >= p->normal))
        o.reason = HP_WAIT_PARTIAL;
    else if (sent < p->normal) o.normal = hp_pace_min(p->normal, p->slots) - sent;
    else {
        uint32_t available = 1u + (queued_src - p->reserve_src) / p->packet_src;
        o.extra = hp_pace_min(available, hp_pace_min(p->due, p->slots) - sent);
    }
    return o;
}

#endif
