/*
 * Wrap-safe Idle & Auto Power-Off Policy (host-tested in tests/test_core.c)
 *
 * Compares live 32-bit SysTick timestamps with signed modular subtraction so a
 * key edge stamped inside 1 kHz SysTick_Handler after a caller sampled now_ms
 * (key_ms > now_ms) clamps elapsed idle time to 0 instead of underflowing
 * unsigned subtraction to 0xFFFFFFFF ms (~49.7 days).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_POWER_POLICY_H
#define OPENFW_POWER_POLICY_H

#include <stdint.h>

static inline uint32_t openfw_idle_elapsed_ms(uint32_t now_ms,
                                                uint32_t last_activity_ms,
                                                int has_key_ms,
                                                uint32_t key_ms)
{
    uint32_t last = last_activity_ms;
    if (has_key_ms && (int32_t)(key_ms - last) > 0) {
        last = key_ms;
    }
    int32_t idle = (int32_t)(now_ms - last);
    return (idle > 0) ? (uint32_t)idle : 0u;
}

static inline int openfw_auto_poweroff_due(uint32_t limit_ms,
                                           uint32_t now_ms,
                                           uint32_t last_activity_ms,
                                           int has_key_ms,
                                           uint32_t key_ms)
{
    if (limit_ms == 0u) {
        return 0;
    }
    return openfw_idle_elapsed_ms(now_ms, last_activity_ms, has_key_ms, key_ms) >= limit_ms;
}

/* Allow the phone four quiet seconds on an open SPP link after SYNC,0. */
typedef struct {
    uint32_t since_ms;
    uint8_t timing;
} openfw_sync_idle_t;

static inline int openfw_sync_idle_due(openfw_sync_idle_t *idle, uint32_t now_ms, int completed_and_idle)
{
    if (!completed_and_idle) {
        idle->timing = 0u;
        return 0;
    }
    if (!idle->timing) {
        idle->since_ms = now_ms;
        idle->timing = 1u;
    }
    return (uint32_t)(now_ms - idle->since_ms) >= 4000u;
}

/* Peers that already sent +XREC:SYNC in this session (sync_seq > 0) or were cut off mid-transfer keep awaiting
 * reconnect even after bt_xrec_clear_sync_done() clears sync_seen at REC transitions; only silent legacy peers
 * with no incomplete transfer use the 20 s cutoff. */
static inline int openfw_bt_bg_xfer_incomplete(uint8_t xfer_active,
                                               uint8_t xfer_upload,
                                               uint32_t xfer_done,
                                               uint32_t xfer_total)
{
    if (!xfer_active) {
        return 0;
    }
    return (xfer_upload != 0u || (xfer_total > 0u && xfer_done < xfer_total)) ? 1 : 0;
}

static inline int openfw_bt_bg_legacy_idle_due_ex(int rec_active,
                                                  uint8_t sync_seen,
                                                  uint32_t sync_seq,
                                                  uint8_t xfer_incomplete,
                                                  uint32_t now_ms,
                                                  uint32_t last_disc_ms,
                                                  uint32_t legacy_idle_ms)
{
    if (rec_active || sync_seen || sync_seq != 0u || xfer_incomplete != 0u) {
        return 0;
    }
    return (uint32_t)(now_ms - last_disc_ms) >= legacy_idle_ms;
}

static inline int openfw_bt_bg_legacy_idle_due(int rec_active,
                                               uint8_t sync_seen,
                                               uint32_t sync_seq,
                                               uint32_t now_ms,
                                               uint32_t last_disc_ms,
                                               uint32_t legacy_idle_ms)
{
    return openfw_bt_bg_legacy_idle_due_ex(rec_active, sync_seen, sync_seq, 0u,
                                            now_ms, last_disc_ms, legacy_idle_ms);
}

/* Re-arm the post-stop doorbell poke if an SPP link held across REC stop drops before sending +XREC:SYNC. */
static inline int openfw_bt_bg_rearm_poke_on_disc(uint8_t poke_on_disc, uint8_t sync_seen)
{
    return (poke_on_disc != 0u && sync_seen == 0u) ? 1 : 0;
}

/* Re-arm outbound pokes after an unexpected disconnect while work remains (open link across REC stop,
 * interrupted mid-file transfer, or explicit +XREC:SYNC pending items). Cap disconnect re-arms (< 2)
 * and ignore bare cfg_sync_pending so an unreachable/busy phone cannot trigger an endless poke storm. */
static inline int openfw_bt_bg_should_poke_after_disc(int complete,
                                                      uint8_t poke_on_disc,
                                                      uint8_t xfer_incomplete,
                                                      uint8_t sync_seen,
                                                      uint16_t sync_pending,
                                                      uint8_t disc_rearms)
{
    if (complete || disc_rearms >= 2u) {
        return 0;
    }
    if (openfw_bt_bg_rearm_poke_on_disc(poke_on_disc, sync_seen)) {
        return 1;
    }
    if (xfer_incomplete != 0u) {
        return 1;
    }
    return (sync_seen != 0u && sync_pending > 0u) ? 1 : 0;
}

/* 3-shot outbound doorbell poke schedule (+0.2 s, +15 s, +38 s) so a poke still lands after a phone's
 * 20-25 s Classic BT supervision teardown if the recorder rebooted or dropped mid-transfer. */
static inline int openfw_bt_bg_poke_due(uint8_t poke_armed,
                                        uint8_t pokes,
                                        uint32_t now_ms,
                                        uint32_t poke_ready_ms,
                                        uint32_t last_poke_ms)
{
    if (!poke_armed || pokes >= 3u) {
        return 0;
    }
    if (pokes == 0u) {
        return (poke_ready_ms != 0u && (int32_t)(now_ms - poke_ready_ms) >= 0) ? 1 : 0;
    }
    uint32_t wait_ms = (pokes == 1u) ? 15000u : 23000u;
    return ((uint32_t)(now_ms - last_poke_ms) >= wait_ms) ? 1 : 0;
}

/* Wrap-safe one-shot retry deadline check (0 = disarmed). */
static inline int openfw_bt_bg_timer_due(uint32_t retry_at_ms, uint32_t now_ms)
{
    return (retry_at_ms != 0u && (int32_t)(now_ms - retry_at_ms) >= 0) ? 1 : 0;
}

#endif /* OPENFW_POWER_POLICY_H */
