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

/* Headphones yield to a queued phone sync (BT=1, home loop only: never while the player, the headphones screen or
 * the Bluetooth menu is open). One controller owner: the background sync cannot start while headphones mode runs, and
 * headphones mode ends by itself only after 3 min WITHOUT a headset. A headset that stayed connected after playback
 * therefore held a queued sync for as long as it stayed on (hours). Rule: a sync is queued, the headset is connected
 * but its stream is suspended, no recording runs, and that has lasted OPENFW_BT_HP_YIELD_QUIET_MS -> stop headphones
 * mode; the next PLAY reconnects the headset (hp_auto_connect_for_play). A session without a headset is not touched:
 * its 3 min reconnect window stays.
 *
 * The quiet clock: 0 while the headset is not connected, streams (also the silence a closed player leaves until the
 * idle suspend) or a recording runs / the REC switch is on; else the later of the first quiet pass and the last key
 * edge (the BACK that left the player, keys while browsing: the user may be about to press PLAY). */
#define OPENFW_BT_HP_YIELD_QUIET_MS 60000u

static inline uint32_t openfw_bt_hp_quiet_since(uint32_t quiet_since_ms, int hp_connected, int hp_streaming,
                                                int rec_active, int has_key, uint32_t key_ms, uint32_t now_ms)
{
    if (!hp_connected || hp_streaming || rec_active) {
        return 0u;
    }
    if (quiet_since_ms == 0u) {
        quiet_since_ms = now_ms ? now_ms : 1u;
    }
    if (has_key && (int32_t)(key_ms - quiet_since_ms) > 0) {
        quiet_since_ms = key_ms ? key_ms : 1u;
    }
    return quiet_since_ms;
}

static inline int openfw_bt_hp_yield_due(int sync_queued, uint32_t quiet_since_ms, uint32_t now_ms)
{
    return (sync_queued && quiet_since_ms != 0u &&
            (uint32_t)(now_ms - quiet_since_ms) >= OPENFW_BT_HP_YIELD_QUIET_MS) ? 1 : 0;
}

/* Memory of the outcome (review 2026-12-02): "queued" only says that a recording waits, and every player exit re-arms
 * the sync, so with the phone away the headset was dropped after every listening break and the radio paged the
 * absent phone each time. no_phone_ms is when the last sync round ended without reaching the phone (0: it was reached,
 * or a recording was saved since). The headset is released again only once a failed-sync interval (the background
 * sync's slow retry: 5 min on external power, 20 min on battery) has passed since then, so at most once per interval;
 * a phone that answered (or a new recording) releases it after the 60 s quiet minute as before. */
static inline int openfw_bt_hp_yield_allowed(uint32_t no_phone_ms, uint32_t backoff_ms, uint32_t now_ms)
{
    return (no_phone_ms == 0u || (uint32_t)(now_ms - no_phone_ms) >= backoff_ms) ? 1 : 0;
}

/* Background phone sync is idle (not running, not requested, no retry armed) although a saved recording still waits
 * for the phone: arm the slow retry. Never while a recording runs (its own range probes apply), with no paired phone
 * to page or after a peer that authenticated left by itself (slow_off), or once the user asked to power off after the
 * sync. */
static inline int openfw_bt_bg_slow_retry_due(uint8_t requested,
                                              int retry_armed,
                                              int rec_active,
                                              uint8_t cfg_sync_pending,
                                              uint8_t slow_off,
                                              uint8_t poweroff_after_sync)
{
    if (requested || retry_armed || rec_active || slow_off || poweroff_after_sync) {
        return 0;
    }
    return cfg_sync_pending ? 1 : 0;
}

/* Recording low-battery cutoff (< 3450 mV, 100 mV hysteresis -> 3550 mV recovery, AGENTS.md).
 * Unlike bt_lowbatt.h (which clears on VBUS and debounces 3 samples), recording refuses/stops
 * immediately below 3450 mV and stays latched across the hysteresis band even with VBUS present. */
#define OPENFW_REC_LOWBATT_MV       3450u
#define OPENFW_REC_LOWBATT_CLEAR_MV 3550u

typedef struct {
    uint8_t latched;
} openfw_rec_lowbatt_t;

static inline int openfw_rec_lowbatt_step(openfw_rec_lowbatt_t *g, uint32_t mv)
{
    if (mv < OPENFW_REC_LOWBATT_MV) {
        g->latched = 1u;
    } else if (mv >= OPENFW_REC_LOWBATT_CLEAR_MV) {
        g->latched = 0u;
    }
    return g->latched ? 1 : 0;
}

/* Any un-adopted active recording (fg_rec_active == 0 && rec_is_active != 0) must
 * stop when low-battery is latched, regardless of slide-switch state. */
static inline int openfw_rec_should_stop_unadopted_bg(int fg_rec_active,
                                                      int rec_is_active,
                                                      int lowbatt_latched)
{
    return (!fg_rec_active && rec_is_active && lowbatt_latched) ? 1 : 0;
}

/* Foreground REC-switch ON refusal (!sd_mounted || lowbatt_latched || probe_blocked)
 * must also stop any active background recording cleanly before returning. */
static inline int openfw_rec_sw_on_refusal_must_stop_bg(int sd_mounted,
                                                        int lowbatt_latched,
                                                        int probe_blocked,
                                                        int rec_is_active)
{
    if (!rec_is_active) {
        return 0;
    }
    return (!sd_mounted || lowbatt_latched || probe_blocked) ? 1 : 0;
}

/* Only fast-apply a single CWX transcript badge in-memory when no prior RECSTOP
 * reload already synced disk state, fs_seq advanced by exactly 1 (no extra DEL),
 * and the Delete confirmation dialog is not open. */
static inline int openfw_bt_bg_can_fast_apply_cwx(int recstop_reloaded,
                                                  uint32_t cwx_delta,
                                                  uint32_t fs_delta,
                                                  int delete_open)
{
    return (!recstop_reloaded && cwx_delta == 1u && fs_delta == 1u && !delete_open) ? 1 : 0;
}

#define OPENFW_BT_FS_NONE   0
#define OPENFW_BT_FS_RELOAD 1
#define OPENFW_BT_FS_DEFER  2

static inline int openfw_bt_bg_fs_action(uint32_t fs_seq,
                                         uint32_t seen_fs_seq,
                                         int rec_active,
                                         int delete_open)
{
    if (fs_seq == seen_fs_seq || rec_active) {
        return OPENFW_BT_FS_NONE;
    }
    return delete_open ? OPENFW_BT_FS_DEFER : OPENFW_BT_FS_RELOAD;
}

/* A background session ends because a peer authenticated and then left without +XREC:SYNC ("idle after legacy
 * sync"). The app sends SYNC only at the end of a pass, so the same picture comes from a phone that walked out of
 * range or an app the phone killed halfway: that is not a reason to stop retrying. slow_off (no slow retry) only once
 * no saved recording waits any more (cfg_sync_pending, after the caller re-checked the files). */
static inline uint8_t openfw_bt_bg_legacy_idle_slow_off(uint8_t cfg_sync_pending)
{
    return cfg_sync_pending ? 0u : 1u;
}

/* Bluetooth after a BT hard path (fault record 0xB1, bt_xrec_fw.c bt_xrec_plat_start_allowed). The boot that follows
 * kept Bluetooth off for the whole boot, which on a charger or with auto power-off Never can last days with a
 * recording waiting. Now: off for OPENFW_BT_FAULT_HOLDOFF_MS of uptime, then allowed again (the slow retry, 5 / 20
 * min, makes the first attempt). A second 0xB1 in a row (the attempt after the hold-off faulted too) keeps it off for
 * that whole boot. A fault loop therefore costs at most one Bluetooth attempt per hour, and stops after the second
 * fault until a boot ends some other way (power-off, a normal reboot). streak = boots in a row that followed a 0xB1
 * (AON_BACKUP(OPENFW_BT_FAULT_STREAK_AON), cleared by a cold reset). */
#define OPENFW_BT_FAULT_HOLDOFF_MS 3600000u

static inline uint32_t openfw_bt_fault_streak_next(uint32_t aon_word, int prev_fault_bt, uint32_t magic)
{
    if (!prev_fault_bt) {
        return 0u;
    }
    uint32_t n = ((aon_word & 0xFFFF0000u) == magic) ? (aon_word & 0xFFFFu) : 0u;
    return (n < 0xFFFFu) ? n + 1u : n;
}

static inline int openfw_bt_fault_start_allowed(int prev_fault_bt, uint32_t streak, uint32_t uptime_ms)
{
    if (!prev_fault_bt) {
        return 1;
    }
    if (streak >= 2u) {
        return 0;
    }
    return (uptime_ms >= OPENFW_BT_FAULT_HOLDOFF_MS) ? 1 : 0;
}

/* The deferred hard path (reboot) of a Bluetooth session parked by a fault during a recording (main.c bt_bg_poll).
 * It ran on the first idle poll after REC stopped, milliseconds later: a user who slid REC off and on again to start
 * the next note lost everything said during the reboot, and the Saved screen gave way to the boot screen. Now it
 * waits until the recorder has been idle with the REC switch off (idle = no recording open, switch off; the clock
 * restarts whenever that ends) for OPENFW_BT_PARK_SETTLE_MS without a key edge, and at most
 * OPENFW_BT_PARK_MAX_WAIT_MS of idle, so keys pressed all the time cannot hold the recovery off. With the REC switch
 * left on (a low-battery or card-error stop) it does not reboot: the next boot would see the switch on and start a
 * recording that the low-battery latch, lost with the reboot, had refused. */
#define OPENFW_BT_PARK_SETTLE_MS   5000u
#define OPENFW_BT_PARK_MAX_WAIT_MS 30000u

static inline uint32_t openfw_bt_park_idle_since(uint32_t since_ms, int idle, uint32_t now_ms)
{
    if (!idle) {
        return 0u;
    }
    return since_ms ? since_ms : (now_ms ? now_ms : 1u);
}

static inline int openfw_bt_park_reboot_due(uint32_t since_ms, int has_key, uint32_t key_ms, uint32_t now_ms)
{
    if (since_ms == 0u) {
        return 0;
    }
    uint32_t idle_ms = now_ms - since_ms;
    if (idle_ms >= OPENFW_BT_PARK_MAX_WAIT_MS) {
        return 1;
    }
    if (idle_ms < OPENFW_BT_PARK_SETTLE_MS) {
        return 0;
    }
    /* a key edge stamped after now_ms (SysTick) counts as fresh: signed difference */
    if (has_key && (int32_t)(now_ms - key_ms) < (int32_t)OPENFW_BT_PARK_SETTLE_MS) {
        return 0;
    }
    return 1;
}

#endif /* OPENFW_POWER_POLICY_H */
