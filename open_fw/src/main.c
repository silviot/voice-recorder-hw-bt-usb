/*
 * Cassini OpenFW — Standalone Open-Source Firmware (Layer 4)
 *
 * Runs 100% standalone from Stage-1 HLKJ Bootloader via a <= 4 KiB .ram_boot
 * trampoline at 0x00804C00 that boosts CPU/PLL0 to 96 MHz and maps SPI NOR
 * XIP at 0x00C0F430+:
 *   - UART0 early boot banner & microSD diagnostic output
 *   - 1-bit PD4/PD5/PD6 SDIO block driver -> exFAT reader & writer
 *   - 160x80 landscape anti-aliased Cassini UI (Home, Recording + 128-pt FFT
 *     Mel spectrogram, Saved, Files, Player + CWX captions, Delete, Settings,
 *     About, USB Disk, Bluetooth Sync, Power Off)
 *   - PB6 Record slide switch -> instant 16 kHz / 16-bit WAV recording into
 *     /record/REC_NNNN.wav via DMAC CH1 (IRQ 61) 4-slot ring buffer
 *   - Clean-room Full-Speed Mentor MUSB + SCSI BOT USB Mass Storage (+ 0xE0
 *     vendor SCSI / SRAM experiment runner API)
 *   - Classic BT SPP + +XREC v5 wireless sync service
 *   - 2-second Cassini boot animation & 2-second soft power-off
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include "sl6801_regs.h"
#include "openfw.h"
#include "openfw_ui.h"
#include "openfw_browse_filter.h"
#include "openfw_bt_ui_pace.h"            /* BT phone-mode screen pacing (pure, host-tested in test_core) */
#include "openfw_power_policy.h"
#include "ui/ui_port.h"
#include "openfw_exp.h"
#include "openfw_wav.h"
#include "openfw_mp3.h"
#include "openfw_m4a.h"
#include "openfw_player.h"
#include "openfw_apmem.h"
#include "openfw_hsprobe.h"
#include "openfw_mode_scratch.h"
#include "cassini_splash.h"
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID && !(defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE)
#include "../bt_port/bt_xrec_bluedroid.h" /* plan M2.3: pairing-window gate feedback (bt_xrec_get_debug) */
#include "../bt_port/bt_hp.h"             /* headphones mode (docs/BT_A2DP_DESIGN.md §6, §9) */
#include "audio_out.h"
#include "openfw_i18n_bt.h"               /* BT UI strings, 18 languages (BT=1 only) */
#include "../bt_port/bt_lowbatt.h"        /* low-battery rule for BT (plan step 8) */
#define OPENFW_BT_HP 1
#define BT_HP_POLL() bt_hp_poll()
#else
#define OPENFW_BT_HP 0
#define BT_HP_POLL() ((void)0)
#endif
/* Phone mode (run_bt_xrec_mode, the bt_xrec_* API): Bluedroid phone images (bt_port/bt_xrec_bluedroid.c) and the web
 * emulator (wasm/wasm_platform.c simulates bt_xrec_*). A BT=0 image has no Bluetooth at all and the HCI probe image
 * is diagnostic only: neither links bt_xrec_*, and the Bluetooth tile shows a toast instead. */
#if OPENFW_BT_HP || (defined(OPENFW_WASM) && OPENFW_WASM)
#define OPENFW_BT_PHONE 1
#else
#define OPENFW_BT_PHONE 0
#endif

#define MENU_MAX_FILES    OPENFW_MENU_MAX_FILES
#define MENU_MAX_CWX      OPENFW_MENU_MAX_CWX
#define MENU_DIR_CAP      OPENFW_MENU_DIR_CAP
#define MENU_VISIBLE_ROWS OPENFW_MENU_VISIBLE_ROWS
#define LIST_SCROLL_DELAY_MS  400u
#define LIST_SCROLL_REPEAT_MS 100u

typedef openfw_wav_loc_t wav_loc_t;
_Static_assert(sizeof(wav_loc_t) == 12u, "wav_loc_t must be 12 bytes");

extern volatile uint8_t g_openfw_boot_strike_counted;

static sd_card_t        g_sd_card;
static blkdev_t         g_sd_blkdev;
static blkdev_t         g_null_blkdev = { 0, 0, 0u, 0 };
static exfat_vol_t      g_exfat_vol;
static int              g_sd_mounted = 0;
static int              g_boot_strikes_cleared = 0;
static int              g_usb_cfg_dirty = 0;
static uint8_t          g_cfg_dirty = 0u;
#define CFG_DIRTY_SETTINGS 0x01u
#define CFG_DIRTY_LOC      0x02u
static int              g_cached_vbus = 0;
static uint32_t         g_vbus_poll_ms = 0u;
static int              g_vbus_cache_valid = 0;
#if defined(OPENFW_WASM) && OPENFW_WASM
static volatile uint8_t g_wasm_sd_ext_dirty = 0u;
static volatile uint8_t g_wasm_sd_safe_idle = 0u;

__attribute__((export_name("wasm_sd_can_import")))
uint32_t wasm_sd_can_import(void)
{
    return (uint32_t)g_wasm_sd_safe_idle;
}

__attribute__((export_name("wasm_notify_sd_changed")))
void wasm_notify_sd_changed(void)
{
    g_wasm_sd_ext_dirty = 1u;
}
#endif

static int  save_persisted_state(void);
static int  save_loc_v2_only(void);
static void sync_files_sel_counts(void);
static void apm_flush(void);
static void apm_commit_started(void);
static void apm_save_focus_sel(void);
static void apm_power_off(int screen);
static void update_loc_v2_cursor(const char *dir, const ui_file_entry_t *entry,
                                 uint16_t item_idx, uint16_t item_total, uint8_t shuffle);
static const char *loc_active_dir(void);

volatile uint32_t       g_ui_screen = UI_SCR_HOME;
static ui_model_t       g_ui;
static ui_spectrogram_t g_spec;
#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
openfw_mode_scratch_t   g_openfw_mode_scratch;
#endif
static ui_file_entry_t  g_files[MENU_MAX_FILES] OPENFW_SRAM_HI;
static wav_loc_t        g_scan_locs[MENU_MAX_FILES] OPENFW_SRAM_HI;
static uint64_t         g_scan_cwx_hashes[MENU_MAX_CWX] OPENFW_SRAM_HI;
static uint32_t         g_music_album_loc[OPENFW_MUSIC_ALBUM_CAP] OPENFW_SRAM_HI;
static uint16_t         g_music_album_n[OPENFW_MUSIC_ALBUM_CAP] OPENFW_SRAM_HI;
static openfw_persist_loc_v2_t g_loc_v2 = {
    .magic      = OPENFW_PERSIST_LOC_MAGIC,
    .version    = OPENFW_PERSIST_LOC_VERSION,
    .active_lib = OPENFW_LIB_FILES,
};
static char             g_browse_dir[MENU_DIR_CAP] = "";
static char             g_browse_root[16] = "";
/* One-entry cache of "does this folder contain .autoplay" (-1 = unknown) */
static uint64_t         g_autoplay_dir_hash = 0ULL;
static int8_t           g_autoplay_state = -1;
static uint16_t         g_music_album_cnt = 0u;
static music_shuffle_t  g_music_shuffle;
static uint8_t          g_browse_loose_only = 0u;
static uint8_t          g_browse_dir_truncated = 0u;
static uint8_t          g_libs_stats_valid  = 0u;
static uint8_t          g_wav_probe_pending = 0u;
static uint32_t         g_wav_probe_deadline = 0u;
static uint8_t          g_bg_fs_dirty       = 0u;
static uint8_t          g_delete_dialog_open = 0u;
static uint8_t          g_fg_rec_active     = 0u;
static uint8_t          g_boot_scan_deferred = 0u;
static uint8_t          g_saved_hp_vol      = 18u;
static uint8_t          g_saved_spk_vol     = 18u;
#define PENDING_CRASH_MAGIC 0x50435248u /* "PCRH" */
#define PENDING_CRASH_GUARD 0xC3A5u

typedef struct {
    volatile uint32_t     magic;
    volatile uint16_t     guard;
    uint16_t              reserved;
    openfw_crash_report_t rep;
} pending_crash_t;

static openfw_crash_bc_t     g_crash_bc OPENFW_NOINIT;
static pending_crash_t       g_pending_crash OPENFW_NOINIT;
static openfw_crash_report_t g_cpu1_crash_rep;
static uint8_t               g_crash_write_tries   = 0u;
static uint8_t               g_cpu1_crash_captured = 0u;
static uint8_t               g_cpu1_crash_logged   = 0u;
static uint8_t               g_cpu1_crash_tries    = 0u;
static void                  flush_pending_boot_crash(void);
static void                  capture_cpu1_crash_if_needed(void);
static void                  flush_cpu1_crash_if_needed(void);
#define APM_FLAG_DONE_SYNCED    0x01u
#define APM_FLAG_COMMIT_PENDING 0x02u
#define APM_FLAG_WAS_DONE       0x04u
#define APM_MAX_FAILS           3u

/* Autoplay-folder memory (.autoplay.state): the track in the player and any
 * position write deferred while a recording owns the card (isolated from
 * active track state so a failed flush never aliases onto the next track). */
static struct {
    char          dir[MENU_DIR_CAP];
    char          name[64];
    uint32_t      tag;      /* low 32 bits of the WAV size: detects a replaced file */
    uint8_t       active;   /* the player's track lives in an autoplay folder */
    uint8_t       failed;   /* a write failed (read-only/full card): quiet until reload */
    uint8_t       done_synced; /* bit 0: summary done_chapters synced; bit 1: start commit pending; bit 2: was done */
    apmem_sched_t sched;
} g_apm;

static struct {
    char     dir[MENU_DIR_CAP];
    char     name[64];
    uint32_t tag;
    uint32_t pos;
    uint16_t item_idx;
    uint8_t  pending;     /* pos not written yet */
    uint8_t  failed;
    uint8_t  done_synced; /* bit 0: summary done_chapters synced; bit 2: was done */
} g_apm_pend;

int openfw_is_fg_rec_active(void)
{
    return g_fg_rec_active ? 1 : 0;
}
static int              g_rec_file_sel = 0;
static int              g_rec_file_scroll = 0;
static int              g_books_file_sel = 0;
static int              g_books_file_scroll = 0;
static int              g_music_file_sel = 0;
static int              g_music_file_scroll = 0;
static uint8_t          g_books_root_restored = 0u;
static uint8_t          g_music_root_restored = 0u;
static uint32_t         g_sd_free_mb   = 0u;
static uint32_t         g_sd_total_mb  = 0u;

static const uint8_t    k_brt_pct[5]       = { 20u, 40u, 60u, 80u, 100u };
#if !OPENFW_UNATTENDED_DEV
static const uint32_t   k_scr_off_ms[5]    = { 15000u, 30000u, 60000u, 300000u, 0u };
#endif
static uint8_t          g_cur_bl_pct       = 255u;
static uint32_t         g_backlight_activity_ms;
#if !OPENFW_UNATTENDED_DEV
static uint32_t         g_poweroff_activity_ms;
#endif
enum screen_sleep_state {
    SCREEN_AWAKE,
    SCREEN_IDLE_TIMEOUT,
    SCREEN_MANUALLY_OFF
};
static enum screen_sleep_state g_screen_off = SCREEN_AWAKE;
static uint32_t         g_toast_until_ms   = 0u;
static int              g_cpu1_booted      = 0;

static void auto_poweroff_poll(ui_screen_id_t scr, int rec_active, int bench_active);

static void sweep_stale_xrec_temps(void)
{
    if (!g_sd_mounted || recorder_is_active()) {
        return;
    }
    (void)exfat_delete_file(&g_exfat_vol, "/record", ".xrec_rec.tmp");
    (void)exfat_delete_file(&g_exfat_vol, "/cassini", ".xrec_cas.tmp");
    (void)exfat_delete_file(&g_exfat_vol, "/", ".xrec_ota.tmp");
}

#if OPENFW_BT_HP
static bt_phone_cfg_t   g_phone_cfg;
static uint8_t          g_phone_cfg_dirty;
static uint8_t          g_poweroff_after_sync;
static uint8_t          g_record_unsynced_count;
#define UNSYNCED_KNOWN_BIT  0x80u
#define UNSYNCED_COUNT_MASK 0x7Fu
static void             refresh_record_unsynced_count(void);
static struct {
    uint8_t  active;
    uint8_t  requested;
    uint8_t  ever_connected;
    uint8_t  was_spp_open;
    uint8_t  poke_on_disc;
    uint8_t  poke_armed;
    uint8_t  xfer_incomplete;
    uint8_t  rec_reprobe;
    uint8_t  fault_retries;
    uint8_t  idle_retries;
    uint8_t  disc_rearms;
    uint8_t  pokes;
    uint8_t  poke_busy_retries;
    uint8_t  suppress_until_rec;
    uint8_t  slow_off;           /* no slow retry until new work or a re-arm (no paired phone; peer left by itself) */
    uint32_t no_phone_ms;        /* the last round ended without reaching the phone (0: reached / new recording since):
                                  * gates the idle headset release (openfw_bt_hp_yield_allowed) */
    uint32_t start_ms;
    uint32_t ready_ms;
    uint32_t poke_ready_ms;
    uint32_t poke_ms;
    uint32_t retry_at_ms;
    uint32_t last_stop_ms;
    openfw_sync_idle_t sync_idle;
    uint32_t last_conn_ms;
    uint32_t last_disc_ms;
    uint32_t seen_cwx_seq;
    uint32_t seen_fs_seq;
} g_bt_bg;
static uint32_t g_hp_idle_since_ms;
static uint32_t g_hp_quiet_since_ms;   /* headset connected, nothing streaming, since (0 = not): home loop */

/* Persistent Bluetooth session log, SD:/cassini/bt.log (persist.c openfw_bt_log_append). The 4 KiB log ring is all
 * that tells what a Bluetooth session did, and the next session overwrites it: a phone link that failed in the field
 * left no trace. What the ring gained is appended when a session has ended (main loop, leaving the Phone screen),
 * before USB disk mode and at power-off, and during a long session before the ring wraps. App task (CPU0) only, from
 * the top of the loop (not from inside bt_bg_stop: stack depth); never while a recording is open or the REC switch is
 * on, never while audio plays. */
#if OPENFW_LOGS
#define BT_LOG_MIDSESSION_BYTES 2048u
static openfw_bt_log_pos_t g_btlog_pos;   /* the ring position already in bt.log */
static openfw_bt_log_keep_t g_btlog_keep OPENFW_NOINIT;   /* g_btlog_pos, kept across a soft reboot */
static uint8_t  g_btlog_dirty;       /* a Bluetooth session ran since the last append */

static void bt_log_flush(void)
{
    if (!g_btlog_dirty || !g_sd_mounted || !g_sd_card.initialized ||
        recorder_is_active() || keys_read_rec_switch()) {
        return;
    }
    g_btlog_dirty = 0u;
    rtc_datetime_t dt;
    rtc_get(&dt);
    exfat_set_timestamp(&g_exfat_vol, rtc_to_dos_timestamp(&dt));
    wdt_feed();
    if (openfw_bt_log_append(&g_exfat_vol, &g_openfw_log, &g_btlog_pos, &dt, millis()) != 0) {
        /* one try per call site: a card that fails is not written on every pass of the loop */
        g_btlog_pos.widx = g_openfw_log.write_idx;
        g_btlog_pos.gen  = g_openfw_log.reset_gen;
        openfw_log_puts("BT log not saved (SD)\n");
    }
    openfw_bt_log_keep_set(&g_btlog_keep, &g_btlog_pos);
    wdt_feed();
}

static void bt_log_service(int rec_active)
{
    if (g_bt_bg.active || bt_hp_active()) {
        g_btlog_dirty = 1u;
        if ((uint32_t)(g_openfw_log.write_idx - g_btlog_pos.widx) >= BT_LOG_MIDSESSION_BYTES &&
            !rec_active && !bt_hp_streaming() && !audio_dac_is_busy()) {
            /* the ring is about to wrap in a long session (a 10 min wait for transcripts, an idle headset). Not
             * while the phone's SPP link is open: an XREC upload may hold a file open on the card. */
            bt_status_t st;
            bt_xrec_get_status(&st);
            if (!st.spp_open && !st.xfer_active) {
                bt_log_flush();
                g_btlog_dirty = 1u;
            }
        }
    } else if (!rec_active) {
        bt_log_flush();
    }
}

static void bt_log_track_boundary(void)
{
    if ((g_bt_bg.active || bt_hp_active()) &&
        (uint32_t)(g_openfw_log.write_idx - g_btlog_pos.widx) >= BT_LOG_MIDSESSION_BYTES &&
        !recorder_is_active() && !keys_read_rec_switch() && !audio_dac_is_busy()) {
        bt_status_t st;
        bt_xrec_get_status(&st);
        if (!st.spp_open && !st.xfer_active) {
            g_btlog_dirty = 1u;
            bt_log_flush();
            g_btlog_dirty = 1u;
        }
    }
}
#else
static void bt_log_flush(void) {}
static void bt_log_service(int rec_active) { (void)rec_active; }
static void bt_log_track_boundary(void) {}
#endif

static int bt_bg_busy_for_poweroff(uint32_t now_ms)
{
    if (!g_bt_bg.active) {
        return 0;
    }
    bt_status_t st;
    bt_xrec_sync_info_t si;
    bt_xrec_get_status(&st);
    bt_xrec_get_sync_info(&si);
    if (st.spp_open || st.xfer_active || si.poke_busy) {
        return 1;
    }
    if (si.sync_seen && si.sync_pending > 0u) {
        return 1;
    }
    return (uint32_t)(now_ms - g_bt_bg.start_ms) < 12000u ? 1 : 0;
}

#define BT_BG_DISC_POKE_DELAY_MS    3000u
static uint32_t bt_bg_deadline(uint32_t base_ms, uint32_t delta_ms);
static uint8_t count_untranscribed_recordings(void);
static int has_untranscribed_recording(void);
static void bt_bg_stop(const char *why);
static void bt_bg_ensure_started(uint32_t now_ms, int *dirty);
static void bt_bg_rearm_if_needed(void);
static void bt_bg_rearm_on_user_wake(uint32_t now_ms);
static void bt_bg_apply_cwx(const char *cwx_name, uint8_t tr_state, int *dirty);
static void bt_ui_sync_refresh(int *dirty);
static void bt_bg_poll(uint32_t now_ms, int rec_active, int usb_busy, int bench_block_bt, int *dirty);
#endif

static void copy_cstr(char *dst, int cap, const char *src);
static void append_str(char *dst, int *pos, int max, const char *src);

#if OPENFW_BT_HP
/* bt_shutdown() for an exit that must not reboot (power-off, USB disk mode, update mode). A parked session (a fault
 * during a recording, F8) takes its deferred hard path, a reboot, in bt_shutdown() once the recorder stopped, and that
 * skipped the rest of the exit: the state save, the auto-resume commit and exfat_sync() at power-off, which then
 * turned into a restart. Parked, RW-BT is already silenced (hard stop, IRQ 26 masked) and the BT tasks are blocked:
 * nothing to tear down. After a power cycle the pending recovery is moot; in USB disk mode it waits for the main
 * loop (bt_bg_poll). */
static void bt_shutdown_for_exit(void)
{
    if (bt_xrec_plat_parked()) {
        openfw_log_puts("BT parked: shutdown skipped, no deferred reboot on this exit\n");
        return;
    }
    (void)bt_shutdown();
}
#endif

static void perform_clean_poweroff(ui_screen_id_t screen)
{
    int      was_active_po = recorder_is_active();
    uint8_t  po_rec_ch     = recorder_get_channels();
    int      po_stop_rc    = recorder_stop();
    audio_capture_stop();
    uint32_t po_rec_s      = recorder_get_seconds();
    char     po_name[32];
    copy_cstr(po_name, (int)sizeof(po_name), recorder_get_filename());
    lcd_shutdown();
    if (screen == UI_SCR_PLAYER && openfw_player_audio_started()) {
        (void)openfw_player_calibrate_pos_now(&g_ui);
    }
#if OPENFW_BT_HP
    g_bt_bg.active      = 0u;
    g_bt_bg.requested   = 0u;
    g_ui.bt_bg_syncing  = 0u;
    if (screen == UI_SCR_PLAYER) {
        aout_stop();                        /* the headset route too (design §3.1 R-14) */
    }
    bt_shutdown_for_exit();                 /* phone or headphones mode, whichever runs (design §6.7) */
    bt_log_flush();
#endif

    if (screen == UI_SCR_USB) {
        usb_msc_stop();
#if OPENFW_BT_PHONE
    } else if (screen == UI_SCR_BT) {
#if OPENFW_BT_HP
        bt_shutdown_for_exit();             /* bt_xrec_stop() is bt_shutdown() */
#else
        bt_xrec_stop();                     /* web emulator */
#endif
#endif
    } else if (screen == UI_SCR_PLAYER) {
        audio_dac_stop();
        if (openfw_player_audio_started()) {
            apm_commit_started();
            if (g_ui.play_state == 2u || openfw_player_pos_calibrated()) {
                /* last_file is the track being played (committed once audio started) */
                g_ui.last_file.resume_sec = (g_ui.play_state == 2u) ? 0u : g_ui.play_pos_sec;
                uint8_t act_lib = (g_loc_v2.active_lib < OPENFW_LIB_COUNT) ? g_loc_v2.active_lib : OPENFW_LIB_FILES;
                g_loc_v2.lib[act_lib].resume_sec = (act_lib == OPENFW_LIB_MUSIC || g_ui.play_state == 2u)
                                                 ? 0u
                                                 : g_ui.play_pos_sec;
                g_cfg_dirty |= CFG_DIRTY_LOC;
            }
        }
    }
    if (screen != UI_SCR_PLAYER) {
        audio_dac_stop();
    }
    uint32_t po_committed = recorder_get_committed_bytes();
    uint32_t po_splits    = recorder_get_split_count();
    int saved_rec_po = (was_active_po &&
                        (po_committed > 44u || po_splits > 0u) &&
                        po_name[0] != '\0');
    if (saved_rec_po && po_stop_rc != 0) {
        char po_path[48];
        int  pp = 0;
        append_str(po_path, &pp, (int)sizeof(po_path), "/record/");
        append_str(po_path, &pp, (int)sizeof(po_path), po_name);
        po_path[pp] = '\0';
        exfat_entry_t po_ent;
        if (!g_sd_mounted || exfat_find_path(&g_exfat_vol, po_path, &po_ent) != 0 ||
            po_ent.is_dir || po_ent.size <= 44u) {
            saved_rec_po = 0;
        } else {
            po_committed = (po_ent.size <= 0xFFFFFFFFull) ? (uint32_t)po_ent.size : 0xFFFFFFFFu;
        }
    }
    if (saved_rec_po) {
        copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), po_name);
        g_ui.last_file.dt             = rtc_from_dos_timestamp(recorder_get_created_timestamp());
        g_ui.last_file.duration_sec   = ((po_stop_rc != 0 || po_splits > 0u) && po_committed > 44u)
                                      ? ((po_committed - 44u) /
                                         (32000u * (uint32_t)(po_rec_ch ? po_rec_ch : 1u)))
                                      : po_rec_s;
        g_ui.last_file.resume_sec     = 0u;
        g_ui.last_file.unplayed       = 1u;
        g_ui.last_file.has_transcript = 0u;
        g_ui.last_file.channels       = po_rec_ch ? po_rec_ch : 1u;
        g_ui.last_file.is_dir         = 0u;
        g_ui.last_file.in_record_dir  = 1u;
        g_ui.last_file.in_record_ns   = 0u;
        g_ui.has_last                 = 1;
        update_loc_v2_cursor("/record", &g_ui.last_file, 0u, 0u, 0u);
#if OPENFW_BT_HP
        g_phone_cfg.sync_pending      = 1u;
        g_phone_cfg_dirty             = 1u;
#endif
    }
    keys_pause_scan(0);
    apm_power_off((int)screen);
    if (g_ui.cfg.hp_vol != g_saved_hp_vol || g_ui.cfg.spk_vol != g_saved_spk_vol) {
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
    }
    if (screen == UI_SCR_SETTINGS || (screen == UI_SCR_PLAYER && openfw_player_audio_started()) ||
        g_cfg_dirty || saved_rec_po
#if OPENFW_BT_HP
        || g_phone_cfg_dirty
#endif
       ) {
        save_persisted_state();
    }
    capture_cpu1_crash_if_needed();
    flush_pending_boot_crash();
    flush_cpu1_crash_if_needed();
    if (g_sd_mounted) {
        /* VolumeDirty: every writer is closed by now, so the driver already cleared it. This repeats a clear that
         * failed, and changes nothing when the flag must stay (found set at mount, or a failed metadata change). */
        (void)exfat_sync(&g_exfat_vol);
    }
    (void)sd_flush(&g_sd_card);
    pmu_soft_poweroff();
}

static void clear_boot_strikes_once(void)
{
    if (!g_boot_strikes_cleared) {
        openfw_mmio_wr32(AON_BACKUP_ADDR(7u), OPENFW_BOOT_STRIKE_MAGIC);
        g_openfw_boot_strike_counted = 0u;
        g_boot_strikes_cleared = 1;
    }
}

static void wfi_sleep_ms(uint32_t ms)
{
    uint32_t start = millis();
    while ((uint32_t)(millis() - start) < ms) {
        wdt_feed();
        if (keys_event_pending()) {
            break;
        }
        OPENFW_TASK_WAIT();
    }
    wdt_feed();
}

static uint8_t user_bl_pct(void)
{
    uint8_t idx = g_ui.cfg.brightness_idx;
    return (idx < 5u) ? k_brt_pct[idx] : 80u;
}

static void backlight_apply(uint8_t pct)
{
    if (pct != g_cur_bl_pct) {
        g_cur_bl_pct = pct;
        lcd_backlight_set(pct);
    }
}

/*
 * Screen sleep/wake fades (ramp runs in the SysTick ISR, see lcd_st7735s.c).
 * Sleep: fade to 0 over BL_FADE_OUT_MS while g_screen_off stays AWAKE, so the
 * UI keeps drawing and keys act normally; backlight_service() then performs the
 * real off-actions. Any wake during the fade cancels it at full brightness.
 * Wake: CPU1 restarts and the (black) OFF frame is still on the panel, then the
 * backlight ramps up over BL_FADE_IN_MS while the caller renders the new frame.
 */
#define BL_FADE_OUT_MS 200u
#define BL_FADE_IN_MS  100u
static enum screen_sleep_state g_fade_out_reason = SCREEN_AWAKE;

/* User activity restarts both clocks. Audio and USB can keep the device
 * powered while the backlight still times out. */
static void backlight_note_activity(uint32_t now_ms)
{
    g_backlight_activity_ms = now_ms;
#if !OPENFW_UNATTENDED_DEV
    g_poweroff_activity_ms = now_ms;
#endif
}

static void backlight_wake(uint32_t now_ms)
{
    backlight_note_activity(now_ms);
    if (g_fade_out_reason != SCREEN_AWAKE) {
        g_fade_out_reason = SCREEN_AWAKE;
        backlight_apply(user_bl_pct()); /* cancels the ramp */
        return;
    }
    int was_off        = (g_screen_off != SCREEN_AWAKE);
    g_screen_off       = SCREEN_AWAKE;
    if (was_off) {
        keys_ignore_held();
        if (g_cpu1_booted && !cpu1_ui_is_active()) {
            (void)cpu1_ui_start();
        }
        g_cur_bl_pct = user_bl_pct();
        lcd_backlight_fade(0u, g_cur_bl_pct, BL_FADE_IN_MS);
#if OPENFW_BT_HP
        if (!keys_read_rec_switch() && g_ui_screen != UI_SCR_USB &&
            g_ui_screen != UI_SCR_POWER && g_ui_screen != UI_SCR_BT &&
            g_ui_screen != UI_SCR_PLAYER) {
            bt_bg_rearm_on_user_wake(now_ms);
        }
#endif
    } else {
        backlight_apply(user_bl_pct());
    }
}

static void backlight_sleep_now(enum screen_sleep_state reason)
{
    if (g_screen_off != SCREEN_AWAKE) {
        return;
    }
    if (g_fade_out_reason == SCREEN_AWAKE) {
        keys_ignore_held(); /* suppress the press that requested sleep */
        lcd_backlight_fade((g_cur_bl_pct > 100u) ? 100u : g_cur_bl_pct, 0u, BL_FADE_OUT_MS);
        g_cur_bl_pct = 0u;
    }
    g_fade_out_reason = reason; /* a manual off may upgrade an idle fade */
}

static int screen_manually_off(void)
{
    return g_screen_off == SCREEN_MANUALLY_OFF || g_fade_out_reason == SCREEN_MANUALLY_OFF;
}

/* Task context, called from every UI loop: finish a completed fade-out. */
static void backlight_service(void)
{
    if (g_fade_out_reason == SCREEN_AWAKE || lcd_backlight_fading()) {
        return;
    }
    g_screen_off      = g_fade_out_reason;
    g_fade_out_reason = SCREEN_AWAKE;
    lcd_backlight_set(0u); /* disconnect the PWM from the pad */
    ui_render_screen(UI_SCR_OFF, &g_ui);
    cpu1_ui_sync(300u);
    /* When hardware IPC Mailbox WFE is active, CPU1 is already halted in
     * zero-power WFE sleep; only park CPU1 in reset when WFE is unavailable. */
    if (!cpu1_ui_wfe_active()) {
        cpu1_ui_stop();
    }
}

static void copy_cstr(char *dst, int cap, const char *src);

int ui_poll_power_button(ui_screen_id_t screen, ui_model_t *model, uint32_t now)
{
    /* USB and audio service loops can run many times in a millisecond.
     * The PMU latches edges until acknowledged. */
    static uint32_t last_poll;
    static int      seen_press_after_boot;
    backlight_service();
    if (now - last_poll >= 16u) {
        last_poll = now;
        uint8_t ev = key_onoff_poll();
        if (ev & KEY_ONOFF_PRESS) {
            seen_press_after_boot = 1;
        }
        /* Ignore residual PMU LK from the power-on hold during early boot */
        if (!seen_press_after_boot && now < 3000u) {
            ev &= (uint8_t)~KEY_ONOFF_LONG;
        }
        uint8_t progress = 0;
        power_button_action_t action = power_button_update(ev, now,
                                                           g_screen_off != SCREEN_AWAKE ||
                                                           g_fade_out_reason != SCREEN_AWAKE,
                                                           &progress);
        switch (action) {
        case POWER_BUTTON_SLEEP:
            backlight_sleep_now(SCREEN_MANUALLY_OFF);
            break;
        case POWER_BUTTON_WAKE:
        case POWER_BUTTON_CANCEL:
            backlight_wake(now);
            g_ui_screen = screen;
            ui_render_screen(screen, model);
            break;
        case POWER_BUTTON_PROGRESS:
            if (g_ui_screen != UI_SCR_POWER || progress != model->power_hold_pct) {
                backlight_wake(now);
                model->power_hold_pct = progress;
                g_ui_screen = UI_SCR_POWER;
                ui_render_screen(UI_SCR_POWER, model);
            }
            break;
        case POWER_BUTTON_SHUTDOWN:
#if OPENFW_BT_HP
            if (!g_poweroff_after_sync && bt_bg_busy_for_poweroff(now)) {
                g_poweroff_after_sync = 1u;
                openfw_log_puts("Power-off deferred until background sync finishes (hold again to force)\n");
                backlight_wake(now);
                copy_cstr(model->toast_msg, (int)sizeof(model->toast_msg),
                          ui_tr_bt_lang(model->cfg.lang, UI_BT_STR_SYNC_DEFER_OFF));
                model->toast_col = UI_COL_CYAN;
                g_toast_until_ms = now + 4000u;
                g_ui_screen      = screen;
                ui_render_screen(screen, model);
                break;
            }
#endif
            perform_clean_poweroff(screen);
            break;
        case POWER_BUTTON_IDLE:
            break;
        }
    }
    return !g_screen_off && g_ui_screen != UI_SCR_POWER;
}

int ui_screen_is_off(void)
{
    return g_screen_off != SCREEN_AWAKE;
}

static void backlight_update(void)
{
    backlight_service();
    if (g_fade_out_reason != SCREEN_AWAKE) {
        return;
    }
    if (g_screen_off) {
        backlight_apply(0u);
        return;
    }
#if OPENFW_UNATTENDED_DEV
    backlight_apply(user_bl_pct());
#else
    uint8_t idx = g_ui.cfg.screen_off_idx;
    uint32_t off_ms = (idx < 5u) ? k_scr_off_ms[idx] : 30000u;
    if (off_ms == 0u) {
        backlight_apply(user_bl_pct());
        return;
    }
    /* Any debounced key edge is activity, including presses consumed by loops
     * that never call backlight_wake()/backlight_update() (the player): without
     * this, BACK out of a long playback left an idle time of the whole playback
     * and the very first backlight_update() blacked the screen out. */
    uint32_t last = g_backlight_activity_ms;
    uint32_t key_ms;
    if (keys_last_activity(&key_ms) && (int32_t)(key_ms - last) > 0) {
        last = key_ms;
    }
    /* millis() (not the loop's sampled clock): a queued key may be newer. */
    uint8_t pct = 0u;
    if (screen_idle_level(millis(), last, off_ms, user_bl_pct(), &pct) == SCREEN_IDLE_SLEEP) {
        backlight_sleep_now(SCREEN_IDLE_TIMEOUT);
    } else {
        backlight_apply(pct);
    }
#endif
}

static void copy_cstr(char *dst, int cap, const char *src)
{
    int i = 0;
    if (cap <= 0) {
        return;
    }
    while (src && src[i] != '\0' && (i + 1) < cap) {
        dst[i] = src[i];
        i++;
    }
    /* cut at a UTF-8 character boundary: half a character draws as garbage (a 40-byte Cyrillic toast) */
    while (i > 0 && src[i] != '\0' && ((uint8_t)src[i] & 0xC0u) == 0x80u) {
        i--;
    }
    dst[i] = '\0';
}

static void append_str(char *dst, int *pos, int max, const char *src)
{
    while (src && *src != '\0' && *pos < (max - 1)) {
        dst[(*pos)++] = *src++;
    }
}

static int name_ends_with_ci(const char *s, const char *sfx)
{
    int sl = 0, xl = 0;
    while (s && s[sl] != '\0') sl++;
    while (sfx && sfx[xl] != '\0') xl++;
    if (xl == 0 || sl < xl) {
        return 0;
    }
    for (int i = 0; i < xl; i++) {
        char a = s[sl - xl + i];
        char b = sfx[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

static void ui_show_toast(const char *msg, uint16_t col, uint32_t now_ms, uint32_t dur_ms)
{
    copy_cstr(g_ui.toast_msg, (int)sizeof(g_ui.toast_msg), msg);
    g_ui.toast_col   = col;
    g_toast_until_ms = now_ms + dur_ms;
}

/* A toast the player left when it could not start (output Headphones with no headset stream: aout_start fails and
 * the player returns at once): give it its time on the list screen, which expires toasts by g_toast_until_ms
 * (user report 2026-11-25: Play did nothing visible). BT=1 only: the default image is unchanged. */
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
static void hp_player_toast_keep(void)
{
    if (g_ui.toast_msg[0] != '\0' && (int32_t)(millis() - g_toast_until_ms) >= 0) {
        g_toast_until_ms = millis() + 2000u;
    }
}
#else
#define hp_player_toast_keep() do { } while (0)
#endif

static int ui_poll_toast_expire(uint32_t now_ms)
{
    if (g_ui.toast_msg[0] != '\0' && (int32_t)(now_ms - g_toast_until_ms) >= 0) {
        g_ui.toast_msg[0] = '\0';
        return 1;
    }
    return 0;
}

#if OPENFW_BT_HP
/* Low battery and Bluetooth (plan step 8; rule and thresholds: bt_port/bt_lowbatt.h). bt_lowbatt_poll() samples VBAT
 * every 0.5 s (also called by player.c); bt_lowbatt_refuse_now() decides a start from one fresh sample. */
static bt_lowbatt_t g_bt_lowbatt;
static uint32_t     g_bt_lowbatt_at;
#if OPENFW_LOGS
static uint32_t     g_bt_vbat_log_at, g_bt_vbat_min;
static uint32_t     g_bt_vbat_said_at, g_bt_vbat_said_mv;   /* last vbat line printed (time, last mV) */
static int          g_bt_vbat_said_vbus = -1;
#endif

int bt_lowbatt_poll(uint32_t now)
{
    if (g_bt_lowbatt_at == 0u || (uint32_t)(now - g_bt_lowbatt_at) >= BT_LOWBATT_PERIOD_MS) {
        g_bt_lowbatt_at = now ? now : 1u;
        int vbus = pmu_is_vbus_present();
        if (bt_lowbatt_step(&g_bt_lowbatt, pmu_read_vbat_mv(), vbus) && g_bt_lowbatt.low_n == BT_LOWBATT_SAMPLES) {
            openfw_log_puts("BT low battery mV ");
            openfw_log_u32(g_bt_lowbatt.last_mv);
            openfw_log_putc('\n');
        }
#if OPENFW_LOGS
        /* Exp 5: VBAT under BT load (the thresholds are the recorder's, not measured with the radio on) */
        if (g_bt_vbat_min == 0u || g_bt_lowbatt.last_mv < g_bt_vbat_min) {
            g_bt_vbat_min = g_bt_lowbatt.last_mv;
        }
        if (g_bt_vbat_log_at == 0u || (uint32_t)(now - g_bt_vbat_log_at) >= 30000u) {
            g_bt_vbat_log_at = now ? now : 1u;
            /* only when it moved (28 mV, two ADC steps), VBUS changed or every 10 min: identical lines every 30 s
             * wrapped a long playback's log away (2026-12-03) */
            uint32_t dmv = g_bt_lowbatt.last_mv > g_bt_vbat_said_mv ? g_bt_lowbatt.last_mv - g_bt_vbat_said_mv
                                                                     : g_bt_vbat_said_mv - g_bt_lowbatt.last_mv;
            if (g_bt_vbat_said_at != 0u && dmv < 28u && vbus == g_bt_vbat_said_vbus &&
                (uint32_t)(now - g_bt_vbat_said_at) < 600000u) {
                return g_bt_lowbatt.latched;   /* the min keeps accumulating for the next line */
            }
            g_bt_vbat_said_at   = now ? now : 1u;
            g_bt_vbat_said_mv   = g_bt_lowbatt.last_mv;
            g_bt_vbat_said_vbus = vbus;
            openfw_log_puts("BT vbat mV last ");
            openfw_log_u32(g_bt_lowbatt.last_mv);
            openfw_log_puts(" min ");
            openfw_log_u32(g_bt_vbat_min);
            openfw_log_puts(" vbus ");
            openfw_log_u32((uint32_t)vbus);
            openfw_log_putc('\n');
            g_bt_vbat_min = 0u;
        }
#endif
    }
    return g_bt_lowbatt.latched;
}

/* Headset session health (field diagnostics, 2026-12-03: a stutter after a pause/resume left no trace). One "HH"
 * line in the log ring: at every player pause / resume (ev, and whether the key came from the headset), and on the
 * player's loop every 10 s while the counters that mean an audible gap moved, else every 5 min while streaming.
 * While the player is paused or at the end (ev 3) the stream carries silence pads by design: those passes only move
 * the baselines (the second field session's paused "tick" lines wrapped its start out of the 4 KiB ring), so the
 * line at the resume counts from the last paused pass.
 * Deltas since the last line: pk packets sent, pad silence packets (the ring ran dry: the headset hears a gap), late
 * ticks, cs refused sends, lost frames never aired, dry DAC-empty edges (a gap on the wired jack), rs tap frames
 * dropped (pump_dac resync / skip), fl lockstep <-> early switches. Then the state now: nocp longest ack gap ms, lat
 * the headset's latency ms, q ring / headset-queued frames, e early, bh frames the jack trails by, tr tap frames
 * held behind the headset's reader. App task only (the player's loop); the hp_tx reads race the BTC tick, harmless
 * for a log line. */
#if OPENFW_LOGS
#include "../bt_port/hp_tx_bd.h"
static struct {
    uint32_t at, hb_at;
    uint32_t pkts, pads, late, cs, lost, dry, rs, fl, nocp;
    uint16_t clip;
} g_hh;

void bt_hp_health(uint32_t now, int ev, int hs)
{
    if (!bt_hp_active()) {
        return;
    }
    if (ev == 0 && g_hh.at != 0u && (uint32_t)(now - g_hh.at) < 10000u) {
        return;
    }
    hp_tx_t *t = hp_tx_bd();
    aout_stats_t a;
    aout_get_stats(&a);
    if (t->st.pkts < g_hh.pkts || t->st.pad_pkts < g_hh.pads || t->st.tick_late < g_hh.late ||
        t->st.can_send_no < g_hh.cs || t->st.tx_lost_sbc < g_hh.lost || t->st.nocp_gap_max_ms < g_hh.nocp) {
        g_hh.pkts = g_hh.pads = g_hh.late = g_hh.cs = g_hh.lost = g_hh.nocp = 0u;
        g_hh.clip = 0u;   /* a new session reset hp_tx's counters */
    }
    uint32_t d_pk = t->st.pkts - g_hh.pkts, d_pad = t->st.pad_pkts - g_hh.pads, d_late = t->st.tick_late - g_hh.late;
    uint32_t d_cs = t->st.can_send_no - g_hh.cs, d_lost = t->st.tx_lost_sbc - g_hh.lost;
    uint32_t d_clip = (uint16_t)(HP_LD(&t->clip_pkts) - g_hh.clip);
    uint32_t d_dry = a.dac_dry - g_hh.dry, d_rs = a.dac_resync_frames - g_hh.rs, d_fl = a.early_flips - g_hh.fl;
    int nocp_up = t->st.nocp_gap_max_ms > g_hh.nocp && t->st.nocp_gap_max_ms >= 250u;
    if (ev == 3) {
        g_hh.at = now ? now : 1u;     /* the first tick after the resume waits its 10 s */
        goto baselines;
    }
    if (ev == 0) {
        g_hh.at = now ? now : 1u;
        int trouble = (d_pad | d_late | d_cs | d_lost | d_clip | d_dry | d_rs | d_fl) != 0u || nocp_up;
        int beat = bt_hp_streaming() && (g_hh.hb_at == 0u || (uint32_t)(now - g_hh.hb_at) >= 300000u);
        if (!trouble && !beat) {
            g_hh.pkts = t->st.pkts;   /* quiet stretch: the next line counts from here */
            g_hh.nocp = t->st.nocp_gap_max_ms;
            return;
        }
    }
    g_hh.hb_at = now ? now : 1u;
    openfw_log_puts("HH t=");
    openfw_log_u32(now / 1000u);
    openfw_log_puts(ev == 1 ? " pause" : ev == 2 ? " play" : " tick");
    if (ev != 0) {
        openfw_log_puts(hs ? " hs" : " key");
    }
    openfw_log_puts(" rt=");
    openfw_log_u32((uint32_t)aout_route());
    openfw_log_puts(" pk=");    openfw_log_u32(d_pk);
    openfw_log_puts(" pad=");   openfw_log_u32(d_pad);
    openfw_log_puts(" late=");  openfw_log_u32(d_late);
    openfw_log_puts(" cs=");    openfw_log_u32(d_cs);
    openfw_log_puts(" lost=");  openfw_log_u32(d_lost);
    openfw_log_puts(" cl=");    openfw_log_u32(d_clip);
    openfw_log_puts(" dry=");   openfw_log_u32(d_dry);
    openfw_log_puts(" rs=");    openfw_log_u32(d_rs);
    openfw_log_puts(" fl=");    openfw_log_u32(d_fl);
    openfw_log_puts(" nocp=");  openfw_log_u32(t->st.nocp_gap_max_ms);
    openfw_log_puts(" lat=");   openfw_log_u32(t->lat_ms);
    openfw_log_puts(" q=");     openfw_log_u32(t->sink ? hp_sink_queued(t->sink) : 0u);
    openfw_log_putc('/');       openfw_log_u32(t->sink ? hp_tx_app_queued_frames(t) : 0u);
    openfw_log_puts(" e=");     openfw_log_u32(a.last_early);
    openfw_log_puts(" bh=");    openfw_log_u32(a.last_behind);
    openfw_log_puts(" tr=");    openfw_log_u32(a.last_trail);
    openfw_log_putc('\n');
baselines:
    g_hh.pkts = t->st.pkts;
    g_hh.pads = t->st.pad_pkts;
    g_hh.late = t->st.tick_late;
    g_hh.cs   = t->st.can_send_no;
    g_hh.lost = t->st.tx_lost_sbc;
    g_hh.clip = HP_LD(&t->clip_pkts);
    g_hh.nocp = t->st.nocp_gap_max_ms;
    g_hh.dry  = a.dac_dry;
    g_hh.rs   = a.dac_resync_frames;
    g_hh.fl   = a.early_flips;
}
#else
void bt_hp_health(uint32_t now, int ev, int hs)
{
    (void)now;
    (void)ev;
    (void)hs;
}
#endif

static int bt_lowbatt_refuse_now(uint32_t now)
{
    uint32_t mv = pmu_read_vbat_mv();
    int vbus = pmu_is_vbus_present();
    (void)bt_lowbatt_step(&g_bt_lowbatt, mv, vbus);   /* a fresh sample: clears a latch left from before a charge */
    if (!bt_lowbatt_refuse(&g_bt_lowbatt, mv, vbus)) {
        return 0;
    }
    openfw_log_puts("BT start refused, low battery mV ");
    openfw_log_u32(mv);
    openfw_log_putc('\n');
    ui_show_toast(ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_LOWBATT_BT_OFF), UI_COL_AMBER, now, 2500u);
    return 1;
}

/* Background headphones mode (home loop, Bluetooth choice, headphones screen): stop it at low battery. 1 = stopped. */
static int bt_lowbatt_service(uint32_t now)
{
    if (bt_lowbatt_poll(now) && bt_hp_active()) {
        openfw_log_puts("BT headphones stopped: low battery\n");
        (void)bt_hp_stop();
        ui_show_toast(ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_LOWBATT_BT_OFF), UI_COL_AMBER, now, 2500u);
        backlight_wake(now);
        return 1;
    }
    return 0;
}
#endif

static openfw_rec_lowbatt_t g_rec_lowbatt;

int openfw_rec_lowbatt_check(void)
{
    return openfw_rec_lowbatt_step(&g_rec_lowbatt, pmu_read_vbat_mv());
}

static uint8_t vbat_mv_to_pct(uint32_t mv)
{
    if (mv <= 3400u) return 0u;
    if (mv >= 4180u) return 100u;
    return (uint8_t)(((mv - 3400u) * 100u) / (4180u - 3400u));
}

static void sanitize_rtc(rtc_datetime_t *dt)
{
    if (dt->year < 2000u || dt->year > 2099u) dt->year = 2026u;
    if (dt->month < 1u || dt->month > 12u)   dt->month = 1u;
    if (dt->day < 1u || dt->day > 31u)       dt->day = 1u;
    if (dt->hour > 23u)                      dt->hour = 0u;
    if (dt->minute > 59u)                    dt->minute = 0u;
    if (dt->second > 59u)                    dt->second = 0u;
}

static int vbus_present_cached(uint32_t now_ms)
{
    if (!g_vbus_cache_valid || (uint32_t)(now_ms - g_vbus_poll_ms) >= 100u) {
        g_cached_vbus      = pmu_is_vbus_present();
        g_vbus_poll_ms     = now_ms;
        g_vbus_cache_valid = 1;
    }
    return g_cached_vbus;
}

#if defined(__GNUC__) || defined(__clang__)
#define CRASH_BC_BARRIER() __asm__ volatile ("" ::: "memory")
#else
#define CRASH_BC_BARRIER() do { } while (0)
#endif

static void crash_bc_set_tag(const char *src)
{
    if (!src || src[0] == '\0') {
        g_crash_bc.tag[0] = '\0';
        return;
    }
    int len = 0;
    while (src[len] != '\0') {
        len++;
    }
    const char *p = (len > 15) ? (src + (len - 15)) : src;
    copy_cstr(g_crash_bc.tag, (int)sizeof(g_crash_bc.tag), p);
}

static void crash_bc_update_ex(ui_screen_id_t scr, const char *override_tag)
{
    uint8_t flg = 0u;
    if (recorder_is_active()) {
        flg |= OPENFW_CRASH_FLG_REC;
    }
    if (scr == UI_SCR_PLAYER && g_ui.play_state == 0u) {
        flg |= OPENFW_CRASH_FLG_PLAY;
    }
    if (usb_msc_is_active()) {
        flg |= OPENFW_CRASH_FLG_USB;
    }
#if OPENFW_BT_HP
    if (bt_hp_active()) {
        flg |= OPENFW_CRASH_FLG_BT_HP;
    }
    if (g_bt_bg.active || scr == UI_SCR_BT) {
        flg |= OPENFW_CRASH_FLG_BT_PHONE;
    }
#endif
    /* Invalidate sentinel before mutating fields so faults never see torn state */
    *(volatile uint32_t *)&g_crash_bc.magic = 0u;
    *(volatile uint16_t *)&g_crash_bc.guard = 0u;
    CRASH_BC_BARRIER();

    g_crash_bc.uptime_ms  = millis();
    g_crash_bc.screen     = (uint8_t)scr;
    g_crash_bc.active_lib = (g_loc_v2.active_lib < OPENFW_LIB_COUNT)
                          ? g_loc_v2.active_lib
                          : OPENFW_LIB_FILES;
    g_crash_bc.flags      = flg;
    g_crash_bc.reserved   = 0u;
    g_crash_bc.vbat_mv    = g_ui.batt_mv;
    if (recorder_is_active()) {
        crash_bc_set_tag(recorder_get_filename());
    } else if (override_tag && override_tag[0] != '\0') {
        crash_bc_set_tag(override_tag);
    } else if (scr == UI_SCR_PLAYER) {
        crash_bc_set_tag(g_ui.play_file.filename);
    } else if (scr == UI_SCR_FILES && g_browse_dir[0] != '\0') {
        crash_bc_set_tag(g_browse_dir);
    } else if (scr == UI_SCR_USB) {
        crash_bc_set_tag("USB_MSC");
    } else if (scr == UI_SCR_BT) {
        crash_bc_set_tag("BT_PHONE");
    } else {
        g_crash_bc.tag[0] = '\0';
    }

    CRASH_BC_BARRIER();
    *(volatile uint16_t *)&g_crash_bc.guard = OPENFW_CRASH_BC_GUARD;
    *(volatile uint32_t *)&g_crash_bc.magic = OPENFW_CRASH_BC_MAGIC;
}

static void crash_bc_update(ui_screen_id_t scr)
{
    crash_bc_update_ex(scr, 0);
}

static int pending_crash_is_valid(void)
{
    return (g_pending_crash.magic == PENDING_CRASH_MAGIC &&
            g_pending_crash.guard == PENDING_CRASH_GUARD) ? 1 : 0;
}

static void flush_pending_boot_crash(void)
{
#if !OPENFW_LOGS
    if (pending_crash_is_valid()) {
        g_pending_crash.magic = 0u;
        g_pending_crash.guard = 0u;
        g_crash_write_tries   = 0u;
    }
#else
    if (!pending_crash_is_valid() || !g_sd_mounted || recorder_is_active() ||
        g_crash_write_tries >= 2u) {
        return;
    }
    g_crash_write_tries++;
    g_pending_crash.rep.fw_ver = BOARD_FW_VERSION_STR;
    uint32_t f_code = g_pending_crash.rep.fault_code;
    uint32_t f_pc   = g_pending_crash.rep.pc;
    uint32_t f_lr   = g_pending_crash.rep.lr;
    int rc = openfw_crash_log_append(&g_exfat_vol, &g_pending_crash.rep, &g_openfw_log);
    if (rc == 0) {
        g_pending_crash.magic = 0u;
        g_pending_crash.guard = 0u;
        g_crash_write_tries   = 0u;
        openfw_log_set_frozen(0);
        (void)sd_flush(&g_sd_card);
        openfw_log_puts("\nPREV_FAULT=");
        openfw_log_hex(f_code);
        openfw_log_puts(" PC=");
        openfw_log_hex(f_pc);
        openfw_log_puts(" LR=");
        openfw_log_hex(f_lr);
        openfw_log_puts(" CRASH_LOG=saved\n");
    } else if (g_crash_write_tries >= 2u) {
        openfw_log_set_frozen(0);
        openfw_log_puts("CRASH_LOG: /cassini/crash.log write failed\n");
    }
#endif
}

static void capture_cpu1_crash_if_needed(void)
{
#if !OPENFW_LOGS
    if (g_cpu1_faulted && !g_cpu1_crash_captured) {
        g_cpu1_crash_captured = 1u;
        g_cpu1_crash_logged   = 1u;
    }
    (void)g_cpu1_crash_rep;
#else
    if (!g_cpu1_faulted || g_cpu1_crash_captured) {
        return;
    }
    g_cpu1_crash_captured = 1u;
    openfw_crash_report_t rep = { 0 };
    rtc_get(&rep.dt);
    sanitize_rtc(&rep.dt);
    rep.fw_ver       = BOARD_FW_VERSION_STR;
    rep.fault_code   = OPENFW_FAULT_CPU1_BASE | (g_cpu1_faulted & 0xFFu);
    rep.pc           = g_cpu1_fault_pc;
    rep.cfsr         = g_cpu1_fault_cfsr;
    rep.vbat_mv      = g_ui.batt_mv ? g_ui.batt_mv : (uint16_t)pmu_read_vbat_mv();
    rep.pmu_pon0     = pmu_read_reg(0x27u);
    rep.pmu_pon1     = pmu_read_reg(0x28u);
    rep.pmu_poff     = pmu_read_reg(0x29u);
    rep.pmu_24       = pmu_read_reg(0x24u);
    rep.pmu_26       = pmu_read_reg(0x26u);
    rep.ring_wrapped = (uint8_t)openfw_log_has_wrapped();
    rep.has_bc       = (uint8_t)openfw_crash_bc_is_valid(&g_crash_bc);
    if (rep.has_bc) {
        rep.bc = g_crash_bc;
    }
    g_cpu1_crash_rep = rep;
#endif
}

static void flush_cpu1_crash_if_needed(void)
{
    capture_cpu1_crash_if_needed();
#if !OPENFW_LOGS
    (void)g_cpu1_crash_tries;
#else
    if (!g_cpu1_crash_captured || g_cpu1_crash_logged || !g_sd_mounted || recorder_is_active() ||
        g_cpu1_crash_tries >= 2u) {
        return;
    }
    g_cpu1_crash_tries++;
    g_cpu1_crash_rep.fw_ver = BOARD_FW_VERSION_STR;
    if (openfw_crash_log_append(&g_exfat_vol, &g_cpu1_crash_rep, &g_openfw_log) == 0) {
        g_cpu1_crash_logged = 1u;
        g_cpu1_crash_tries  = 0u;
        (void)sd_flush(&g_sd_card);
        openfw_log_puts("CRASH_LOG: CPU1 saved\n");
    } else {
        openfw_log_puts("CRASH_LOG: CPU1 write failed\n");
    }
#endif
}

static void refresh_telemetry(void)
{
    capture_cpu1_crash_if_needed();
    rtc_get(&g_ui.now);
    sanitize_rtc(&g_ui.now);
    uint32_t mv = pmu_read_vbat_mv();
    pmu_chg_state_t chg = pmu_get_charge_state();
    int vbus            = (chg != PMU_CHG_DISCHARGING) ? 1 : 0;
    g_cached_vbus       = vbus;
    g_vbus_poll_ms      = millis();
    g_vbus_cache_valid  = 1;
    g_ui.batt_mv      = (uint16_t)mv;
    g_ui.batt_pct     = vbat_mv_to_pct(mv);
    g_ui.charging     = (chg == PMU_CHG_CHARGING) ? 1 : 0;
    g_ui.vbus_present = (uint8_t)vbus;
    g_ui.hp_plugged   = keys_read_hp_detect();
    g_ui.sd_ok      = g_sd_mounted ? 1 : 0;
    g_ui.sd_total_mb = g_sd_total_mb;
    if (g_sd_mounted && g_exfat_vol.free_valid) {
        uint64_t free_bytes = (uint64_t)g_exfat_vol.free_clusters *
                              (uint64_t)g_exfat_vol.sectors_per_cluster * 512ULL;
        uint64_t bps        = (g_ui.cfg.channels == 1u) ? 32000ULL : 64000ULL;
        uint64_t secs       = free_bytes / bps;
        g_sd_free_mb        = (uint32_t)(free_bytes >> 20);
        g_ui.sd_free_sec    = (secs > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)secs;
    } else {
        uint32_t sec_per_mb = (g_ui.cfg.channels == 1u) ? 33u : 16u;
        g_ui.sd_free_sec    = g_sd_free_mb * sec_per_mb;
    }
    crash_bc_update((ui_screen_id_t)g_ui_screen);
}

static void apply_cfg_to_recorder(void)
{
    recorder_enable_auto_gain();
    recorder_set_dsp_profile((audio_dsp_profile_t)g_ui.cfg.sound_mode);
    recorder_set_channels(g_ui.cfg.channels);
    recorder_set_vor((int)g_ui.cfg.vor_enabled);
}

static int str_eq_ci(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a != '\0' && *b != '\0') {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static uint8_t lib_from_dir(const char *dir)
{
    if (openfw_browse_starts_with_ci(dir, "/audiobooks")) return OPENFW_LIB_BOOKS;
    if (openfw_browse_starts_with_ci(dir, "/music"))      return OPENFW_LIB_MUSIC;
    return OPENFW_LIB_FILES;
}

static const char *loc_active_dir(void)
{
    uint8_t lib = (g_loc_v2.active_lib < OPENFW_LIB_COUNT) ? g_loc_v2.active_lib : OPENFW_LIB_FILES;
    return g_loc_v2.lib[lib].dir;
}

static void entry_dir(int idx, char *out, int cap)
{
    openfw_entry_dir(g_files, g_ui.file_count, g_browse_dir, g_browse_root, idx, out, cap);
}

static int resolve_grouped_root_sel(int is_music_root, int total_count)
{
    if (total_count <= 0) {
        return 0;
    }
    const openfw_lib_cursor_t *cur =
        &g_loc_v2.lib[is_music_root ? OPENFW_LIB_MUSIC : OPENFW_LIB_BOOKS];
    if (!cur->valid) {
        return 0;
    }
    if (is_music_root && cur->shuffle) {
        for (int i = 0; i < total_count; i++) {
            if (g_files[i].mark == UI_MARK_SHUFFLE) {
                return i;
            }
        }
        return 0;
    }
    if (cur->dir[0] == '\0') {
        return 0;
    }
    const char *root_ref = (g_browse_root[0] != '\0') ? g_browse_root : g_browse_dir;
    for (int i = 0; i < total_count; i++) {
        if (g_files[i].is_header || g_files[i].mark == UI_MARK_SHUFFLE) {
            continue;
        }
        char ed[MENU_DIR_CAP];
        openfw_entry_dir(g_files, total_count, g_browse_dir, root_ref, i, ed, (int)sizeof(ed));
        if (!str_eq_ci(ed, cur->dir)) {
            continue;
        }
        if (!g_files[i].is_dir && cur->filename[0] != '\0' &&
            !str_eq_ci(g_files[i].filename, cur->filename)) {
            continue;
        }
        return i;
    }
    return 0;
}

static void sync_home_resume_models(void)
{
    uint8_t act = (g_loc_v2.active_lib < OPENFW_LIB_COUNT) ? g_loc_v2.active_lib : OPENFW_LIB_FILES;
    g_ui.last_lib      = act;
    g_ui.last_in_books = (g_ui.has_last && act == OPENFW_LIB_BOOKS) ? 1u : 0u;

    const openfw_lib_cursor_t *bc = &g_loc_v2.lib[OPENFW_LIB_BOOKS];
    if (bc->valid && bc->dir[0] != '\0') {
        openfw_format_browse_title(g_ui.books_resume_title, (int)sizeof(g_ui.books_resume_title), bc->dir);
        g_ui.books_resume_idx   = bc->item_idx;
        g_ui.books_resume_total = bc->item_total;
    } else {
        g_ui.books_resume_title[0] = '\0';
        g_ui.books_resume_idx      = 0u;
        g_ui.books_resume_total    = 0u;
    }

    const openfw_lib_cursor_t *mc = &g_loc_v2.lib[OPENFW_LIB_MUSIC];
    if (mc->valid && mc->dir[0] != '\0') {
        if (str_eq_ci(mc->dir, "/music")) {
            copy_cstr(g_ui.music_resume_title, (int)sizeof(g_ui.music_resume_title), "Loose tracks");
        } else {
            openfw_format_browse_title(g_ui.music_resume_title, (int)sizeof(g_ui.music_resume_title), mc->dir);
        }
        g_ui.music_resume_idx     = mc->item_idx;
        g_ui.music_resume_total   = mc->item_total;
        g_ui.music_resume_shuffle = mc->shuffle ? 1u : 0u;
    } else {
        g_ui.music_resume_title[0] = '\0';
        g_ui.music_resume_idx      = 0u;
        g_ui.music_resume_total    = 0u;
        g_ui.music_resume_shuffle  = 0u;
    }
}

static void update_loc_v2_cursor(const char *dir, const ui_file_entry_t *entry,
                                 uint16_t item_idx, uint16_t item_total, uint8_t shuffle)
{
    uint8_t lib = lib_from_dir(dir);
    g_loc_v2.magic      = OPENFW_PERSIST_LOC_MAGIC;
    g_loc_v2.version    = OPENFW_PERSIST_LOC_VERSION;
    g_loc_v2.active_lib = lib;
    openfw_lib_cursor_t *c = &g_loc_v2.lib[lib];
    copy_cstr(c->dir, (int)sizeof(c->dir), dir ? dir : "");
    copy_cstr(c->filename, (int)sizeof(c->filename), entry ? entry->filename : "");
    c->resume_sec = (lib == OPENFW_LIB_MUSIC || !entry) ? 0u : entry->resume_sec;
    c->item_idx   = item_idx;
    c->item_total = item_total;
    c->valid      = (entry && entry->filename[0] != '\0') ? 1u : 0u;
    c->shuffle    = (lib == OPENFW_LIB_MUSIC && shuffle) ? 1u : 0u;
    if (lib == OPENFW_LIB_MUSIC) {
        if (c->valid && c->shuffle) {
            uint32_t seed24 = g_music_shuffle.seed & 0x00FFFFFFu;
            if (seed24 == 0u) seed24 = 1u;
            c->reserved        = g_music_shuffle.cursor;
            g_loc_v2.reserved1 = (uint16_t)(seed24 & 0xFFFFu);
            g_loc_v2.reserved0 = (uint8_t)((seed24 >> 16) & 0xFFu);
        } else {
            c->reserved        = 0u;
            g_loc_v2.reserved0 = 0u;
            g_loc_v2.reserved1 = 0u;
        }
    }
    g_cfg_dirty |= CFG_DIRTY_LOC;
    sync_home_resume_models();
}

static int main_load_book_summary(const exfat_vol_t *vol, const char *dir,
                                  uint16_t *total_ch, uint16_t *done_ch, uint16_t *cur_ch)
{
    apmem_book_summary_t sum;
    if (apmem_load_book_summary((exfat_vol_t *)vol, dir, &sum) != 0) {
        return -1;
    }
    if (total_ch) *total_ch = sum.total_chapters;
    if (done_ch)  *done_ch  = sum.done_chapters;
    if (cur_ch)   *cur_ch   = sum.cur_chapter_1based;
    return 0;
}

static void invalidate_exfat_vol(void)
{
    g_exfat_vol.dev              = &g_sd_blkdev;
    g_exfat_vol.free_valid       = 0u;
    g_exfat_vol.fat_cache_valid  = 0u;
    g_exfat_vol.root_dir_cluster = 0u;
    g_exfat_vol.cluster_count    = 0u;
    for (int i = 0; i < 4; i++) {
        g_exfat_vol.rd_cache[i].first_cluster = 0u;
        g_exfat_vol.rd_cache[i].cluster_idx   = 0u;
        g_exfat_vol.rd_cache[i].cluster       = 0u;
    }
    apmem_invalidate_cache();
}

static void sync_sd_fault_if_uninit(void)
{
    if (g_sd_mounted && !g_sd_card.initialized) {
        g_sd_mounted       = 0;
        g_libs_stats_valid = 0u;
        invalidate_exfat_vol();
    }
}

static void rescan_media_libraries(void)
{
    g_books_root_restored = 0u;
    g_music_root_restored = 0u;
    sync_sd_fault_if_uninit();
    if (!g_sd_mounted) {
        g_ui.books_count    = 0u;
        g_ui.books_authors  = 0u;
        g_ui.music_count    = 0u;
        g_ui.music_albums   = 0u;
        g_ui.music_tracks   = 0u;
        g_music_album_cnt   = 0u;
        g_libs_stats_valid  = 0u;
        return;
    }
    uint16_t b_tracks = 0u;
    int b_rc = openfw_scan_library_stats(&g_exfat_vol, "/audiobooks", 0,
                                         &g_ui.books_count, &g_ui.books_authors, &b_tracks,
                                         0, 0, 0u, 0, wdt_feed);
    uint16_t m_authors = 0u;
    int m_rc = openfw_scan_library_stats(&g_exfat_vol, "/music", 1,
                                         &g_ui.music_albums, &m_authors, &g_ui.music_tracks,
                                         g_music_album_loc, g_music_album_n, OPENFW_MUSIC_ALBUM_CAP,
                                         &g_music_album_cnt, wdt_feed);
    sync_sd_fault_if_uninit();
    if (!g_sd_mounted || b_rc < 0 || m_rc < 0) {
        g_ui.books_count   = 0u;
        g_ui.books_authors = 0u;
        g_ui.music_count   = 0u;
        g_ui.music_albums  = 0u;
        g_ui.music_tracks  = 0u;
        g_music_album_cnt  = 0u;
        g_libs_stats_valid = 0u;
        return;
    }
    g_ui.music_count   = g_ui.music_albums;
    g_libs_stats_valid = 1u;
}

static int save_loc_v2_only(void)
{
    if (!g_sd_mounted) {
        return -1;
    }
    rtc_datetime_t now;
    rtc_get(&now);
    sanitize_rtc(&now);
    exfat_set_timestamp(&g_exfat_vol, rtc_to_dos_timestamp(&now));
    g_loc_v2.lib[OPENFW_LIB_MUSIC].resume_sec = 0u;
    if (ui_persist_save_loc_v2(&g_exfat_vol, &g_loc_v2) == 0) {
        g_cfg_dirty &= (uint8_t)~CFG_DIRTY_LOC;
        return 0;
    }
    return -1;
}

static void sync_saved_vols(void)
{
    g_saved_hp_vol  = g_ui.cfg.hp_vol;
    g_saved_spk_vol = g_ui.cfg.spk_vol;
}

static void check_vol_dirty(void)
{
    if (g_ui.cfg.hp_vol != g_saved_hp_vol || g_ui.cfg.spk_vol != g_saved_spk_vol) {
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
    }
}

static int save_persisted_state(void)
{
    if (!g_sd_mounted) {
        return -1;
    }
    rtc_datetime_t now;
    rtc_get(&now);
    sanitize_rtc(&now);
    exfat_set_timestamp(&g_exfat_vol, rtc_to_dos_timestamp(&now));
    int rc = 0;
    uint8_t dirty = g_cfg_dirty;
    if ((dirty & CFG_DIRTY_SETTINGS) != 0u || dirty == 0u) {
        if (ui_persist_save(&g_exfat_vol, &g_ui.cfg,
                            g_ui.has_last ? g_ui.last_file.filename : "",
                            g_ui.has_last ? g_ui.last_file.resume_sec : 0u,
                            g_ui.has_last) == 0) {
            g_cfg_dirty &= (uint8_t)~CFG_DIRTY_SETTINGS;
            sync_saved_vols();
        } else {
            rc = -1;
        }
    }
    g_loc_v2.lib[OPENFW_LIB_MUSIC].resume_sec = 0u;
    if ((dirty & CFG_DIRTY_LOC) != 0u || dirty == 0u) {
        if (ui_persist_save_loc_v2(&g_exfat_vol, &g_loc_v2) == 0) {
            g_cfg_dirty &= (uint8_t)~CFG_DIRTY_LOC;
        } else {
            rc = -1;
        }
    }
#if OPENFW_BT_HP
    if (g_phone_cfg_dirty) {
        if (bt_phone_cfg_save(&g_phone_cfg) == 0) {
            g_phone_cfg_dirty = 0u;
        } else {
            rc = -1;
        }
    }
#endif
    return rc;
}

static rtc_datetime_t file_datetime(const exfat_entry_t *entry)
{
    rtc_datetime_t modified = rtc_from_dos_timestamp(entry->modified_timestamp);
    return modified.year ? modified : rtc_from_dos_timestamp(entry->created_timestamp);
}

static int main_mp3_read_cb(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    const exfat_entry_t *ent = (const exfat_entry_t *)user;
    return exfat_read_file(&g_exfat_vol, ent, offset, dst, len, out_got);
}

static void fill_wav_metadata(const exfat_entry_t *entry, ui_file_entry_t *dst)
{
    dst->channels       = 1u;
    dst->duration_sec   = 0u;
    dst->duration_known = 0u;

    /* Fast path: parse standard WAV headers within the first 512 B sector.
     * Fall back to scanning RIFF chunks up to 4096 B or probing MPEG/MP3 streams with zero .bss growth. */
    uint8_t hdr[512];
    uint32_t got = 0u;
    if (entry->size < 24u ||
        exfat_read_file(&g_exfat_vol, entry, 0u, hdr,
                        (entry->size < sizeof(hdr)) ? (uint32_t)entry->size : (uint32_t)sizeof(hdr), &got) != 0 ||
        got < 24u) {
        return;
    }
    if (got >= 44u) {
        wav_stream_info_t wi;
        if (wav_parse_stream(hdr, got, &wi) == 0) {
            dst->duration_sec   = (wi.duration_ms + 500u) / 1000u;
            dst->channels       = (uint8_t)(wi.channels ? wi.channels : 1u);
            dst->duration_known = 1u;
            return;
        }
    }
    if (got < 12u || hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
        hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') {
        m4a_stream_info_t m4i;
        if (m4a_probe_stream(main_mp3_read_cb, (void *)(uintptr_t)entry, entry->size,
                             hdr, (uint32_t)sizeof(hdr), &m4i) == 0) {
            dst->duration_sec   = (m4i.duration_ms + 500u) / 1000u;
            dst->channels       = (uint8_t)(m4i.channels ? m4i.channels : 1u);
            dst->duration_known = 1u;
            return;
        }
        mp3_stream_info_t mi;
        if (mp3_probe_stream(main_mp3_read_cb, (void *)(uintptr_t)entry, entry->size,
                             hdr, (uint32_t)sizeof(hdr), &mi) == 0) {
            dst->duration_sec   = (mi.duration_ms + 500u) / 1000u;
            dst->channels       = (uint8_t)(mi.channels ? mi.channels : 1u);
            dst->duration_known = mi.duration_exact ? 1u : 0u;
        }
        return;
    }
    if (entry->size <= 512u) {
        return;
    }
    wav_stream_info_t wi;
    uint8_t synth[64];
    for (uint32_t i = 0u; i < 12u; i++) {
        synth[i] = hdr[i];
    }
    uint32_t spos = 12u;
    int      have_fmt  = 0;
    int      have_data = 0;
    uint64_t pos = 12ull;
    uint64_t lim = (entry->size > 4096ull) ? 4096ull : entry->size;
    for (int ch = 0; ch < 32 && pos + 8ull <= lim; ch++) {
        uint8_t chdr[8];
        uint32_t cg = 0u;
        if (exfat_read_file(&g_exfat_vol, entry, pos, chdr, 8u, &cg) != 0 || cg != 8u) {
            break;
        }
        uint32_t csize = (uint32_t)chdr[4] | ((uint32_t)chdr[5] << 8) |
                         ((uint32_t)chdr[6] << 16) | ((uint32_t)chdr[7] << 24);
        if (!have_fmt && chdr[0] == 'f' && chdr[1] == 'm' && chdr[2] == 't' && chdr[3] == ' ') {
            if (csize < 16u || pos + 8ull + (uint64_t)csize > entry->size) {
                break;
            }
            uint32_t cp = (csize > 24u) ? 24u : csize;
            if (spos + 8u + cp > (uint32_t)sizeof(synth)) {
                break;
            }
            for (uint32_t i = 0u; i < 4u; i++) synth[spos + i] = chdr[i];
            synth[spos + 4u] = (uint8_t)cp;
            synth[spos + 5u] = (uint8_t)(cp >> 8);
            synth[spos + 6u] = (uint8_t)(cp >> 16);
            synth[spos + 7u] = (uint8_t)(cp >> 24);
            if (exfat_read_file(&g_exfat_vol, entry, pos + 8ull, synth + spos + 8u, cp, &cg) != 0 ||
                cg != cp) {
                break;
            }
            spos     += 8u + cp;
            have_fmt  = 1;
        } else if (!have_data && chdr[0] == 'd' && chdr[1] == 'a' && chdr[2] == 't' && chdr[3] == 'a') {
            if (spos + 8u > (uint32_t)sizeof(synth)) {
                break;
            }
            for (uint32_t i = 0u; i < 8u; i++) synth[spos + i] = chdr[i];
            spos     += 8u;
            have_data = 1;
            break;
        } else if (chdr[0] == 'f' && chdr[1] == 'a' && chdr[2] == 'c' && chdr[3] == 't' &&
                   csize >= 4u && pos + 12ull <= entry->size &&
                   spos + 12u <= (uint32_t)sizeof(synth)) {
            for (uint32_t i = 0u; i < 4u; i++) synth[spos + i] = chdr[i];
            synth[spos + 4u] = 4u;
            synth[spos + 5u] = 0u;
            synth[spos + 6u] = 0u;
            synth[spos + 7u] = 0u;
            if (exfat_read_file(&g_exfat_vol, entry, pos + 8ull, synth + spos + 8u, 4u, &cg) == 0 &&
                cg == 4u) {
                spos += 12u;
            }
        }
        uint64_t step = 8ull + (uint64_t)csize + ((uint64_t)csize & 1ull);
        if (step <= 8ull && csize > 0u) break;
        pos += step;
    }
    if (have_fmt && have_data && wav_parse_stream(synth, spos, &wi) == 0) {
        dst->duration_sec   = (wi.duration_ms + 500u) / 1000u;
        dst->channels       = (uint8_t)(wi.channels ? wi.channels : 1u);
        dst->duration_known = 1u;
    }
}

static uint32_t clamp_resume_if_known(uint32_t resume_sec, const ui_file_entry_t *f)
{
    if (!f || !f->duration_known) {
        return resume_sec;
    }
    return (resume_sec < f->duration_sec) ? resume_sec : 0u;
}

static void probe_file_slot_if_needed(int idx)
{
    if (!g_sd_mounted || idx < 0 || idx >= g_ui.file_count) {
        return;
    }
    ui_file_entry_t *f = &g_files[idx];
    if (f->is_dir || f->is_header || f->mark == UI_MARK_SHUFFLE || f->wav_probed) {
        return;
    }
    exfat_entry_t wav_ent = {0};
    openfw_wav_loc_to_exfat(&g_scan_locs[idx], &wav_ent);
    fill_wav_metadata(&wav_ent, f);
    f->wav_probed = 1u;
}

static void probe_selected_wav_now(void)
{
    if (!g_sd_mounted || g_ui.file_count <= 0) {
        return;
    }
    probe_file_slot_if_needed(g_ui.file_sel);
}

static int swap_audio_companion_name(char *dst, int cap, const char *name)
{
    if (!dst || cap <= 0 || !name) {
        return 0;
    }
    int len = (int)openfw_browse_strlen(name);
    if (len < 5 || len + 1 > cap || !openfw_is_playable_audio_name(name)) {
        return 0;
    }
    copy_cstr(dst, cap, name);
    if (name_ends_with_ci(name, ".wav")) {
        dst[len - 3] = 'm';
        dst[len - 2] = 'p';
        dst[len - 1] = '3';
        return 1;
    }
    dst[len - 3] = 'w';
    dst[len - 2] = 'a';
    dst[len - 1] = 'v';
    return 1;
}

/* Tri-state audio companion check in dir: 1 = present, 0 = absent, -1 = storage lookup error */
static int dir_audio_entry_state(const char *dir, const char *filename, exfat_entry_t *out_ent)
{
    exfat_entry_t dir_ent;
    if (!g_sd_mounted || !dir || !filename ||
        exfat_find_path(&g_exfat_vol, dir, &dir_ent) != 0 || !dir_ent.is_dir) {
        return -1;
    }
    exfat_dir_pos_t pos = {0};
    exfat_entry_t tmp;
    exfat_entry_t *dst = out_ent ? out_ent : &tmp;
    int rc = exfat_find_in_dir_resume(&g_exfat_vol, &dir_ent, filename, &pos, 0, 0, dst);
    if (rc == 0) {
        return (!dst->is_dir && !dst->name_lossy) ? 1 : 0;
    }
    return (rc == 1) ? 0 : -1;
}

typedef struct {
    const char    *target_name;
    exfat_entry_t *out_ent;
    int            found;
} find_exact_file_ctx_t;

static int find_exact_file_cb(const exfat_entry_t *entry, void *user)
{
    find_exact_file_ctx_t *ctx = (find_exact_file_ctx_t *)user;
    wdt_feed();
    if (!entry->is_dir && !entry->name_lossy && entry->name[0] != '.' &&
        str_eq_ci(entry->name, ctx->target_name)) {
        *ctx->out_ent = *entry;
        ctx->found    = 1;
        return 1;
    }
    return 0;
}

static int find_file_under_root(const char *root_dir, const char *filename,
                                exfat_entry_t *out_ent, char *out_dir, int out_dir_cap)
{
    exfat_entry_t root_ent;
    if (!g_sd_mounted || !root_dir || !filename || filename[0] == '\0' ||
        exfat_find_path(&g_exfat_vol, root_dir, &root_ent) != 0 || !root_ent.is_dir) {
        return 0;
    }
    {
        find_exact_file_ctx_t fctx = { filename, out_ent, 0 };
        (void)exfat_list_dir_entry(&g_exfat_vol, &root_ent, find_exact_file_cb, &fctx);
        if (fctx.found) {
            copy_cstr(out_dir, out_dir_cap, root_dir);
            return 1;
        }
    }
    int root_len = (int)openfw_browse_strlen(root_dir);
    exfat_dir_pos_t pos1;
    for (size_t z = 0u; z < sizeof(pos1); z++) ((uint8_t *)&pos1)[z] = 0u;
    for (;;) {
        openfw_dir_batch_item_t b1[4];
        openfw_dir_batch_ctx_t ctx1 = {
            .batch        = b1,
            .cnt          = 0,
            .cap          = 4,
            .next_pos     = pos1,
            .prefix_len   = root_len,
            .max_path_cap = MENU_DIR_CAP,
            .wdt_fn       = wdt_feed,
        };
        int rc1 = exfat_list_dir_resume(&g_exfat_vol, &root_ent, &pos1, openfw_dir_batch_cb, 0, &ctx1);
        for (int i = 0; i < ctx1.cnt; i++) {
            char p1[MENU_DIR_CAP];
            if (!openfw_browse_join_path(p1, (int)sizeof(p1), root_dir, b1[i].name)) continue;
            exfat_entry_t d1_ent = {
                .size          = b1[i].size,
                .first_cluster = b1[i].first_cluster,
                .no_fat_chain  = b1[i].no_fat_chain,
                .is_dir        = 1u,
            };
            find_exact_file_ctx_t fctx1 = { filename, out_ent, 0 };
            (void)exfat_list_dir_entry(&g_exfat_vol, &d1_ent, find_exact_file_cb, &fctx1);
            if (fctx1.found) {
                copy_cstr(out_dir, out_dir_cap, p1);
                return 1;
            }
            int p1_len = (int)openfw_browse_strlen(p1);
            exfat_dir_pos_t pos2;
            for (size_t z = 0u; z < sizeof(pos2); z++) ((uint8_t *)&pos2)[z] = 0u;
            for (;;) {
                openfw_dir_batch_item_t b2[4];
                openfw_dir_batch_ctx_t ctx2 = {
                    .batch        = b2,
                    .cnt          = 0,
                    .cap          = 4,
                    .next_pos     = pos2,
                    .prefix_len   = p1_len,
                    .max_path_cap = MENU_DIR_CAP,
                    .wdt_fn       = wdt_feed,
                };
                int rc2 = exfat_list_dir_resume(&g_exfat_vol, &d1_ent, &pos2, openfw_dir_batch_cb, 0, &ctx2);
                for (int j = 0; j < ctx2.cnt; j++) {
                    char p2[MENU_DIR_CAP];
                    if (!openfw_browse_join_path(p2, (int)sizeof(p2), p1, b2[j].name)) continue;
                    exfat_entry_t d2_ent = {
                        .size          = b2[j].size,
                        .first_cluster = b2[j].first_cluster,
                        .no_fat_chain  = b2[j].no_fat_chain,
                        .is_dir        = 1u,
                    };
                    find_exact_file_ctx_t fctx2 = { filename, out_ent, 0 };
                    (void)exfat_list_dir_entry(&g_exfat_vol, &d2_ent, find_exact_file_cb, &fctx2);
                    if (fctx2.found) {
                        copy_cstr(out_dir, out_dir_cap, p2);
                        return 1;
                    }
                }
                if (rc2 != 1) break;
                pos2 = ctx2.next_pos;
            }
        }
        if (rc1 != 1) break;
        pos1 = ctx1.next_pos;
    }
    return 0;
}

static void reconcile_files_cursor_in_list(void)
{
    openfw_lib_cursor_t *fc = &g_loc_v2.lib[OPENFW_LIB_FILES];
    if (g_browse_dir[0] != '\0' || !fc->valid || fc->filename[0] == '\0') {
        return;
    }
    int match_idx = -1;
    int stem_idx  = -1;
    for (int i = 0; i < g_ui.file_count; i++) {
        char ed[MENU_DIR_CAP];
        entry_dir(i, ed, (int)sizeof(ed));
        if (!g_files[i].is_dir && !g_files[i].is_header && str_eq_ci(ed, fc->dir)) {
            if (str_eq_ci(g_files[i].filename, fc->filename)) {
                match_idx = i;
                break;
            }
            if (stem_idx < 0 &&
                openfw_is_playable_audio_name(g_files[i].filename) &&
                openfw_is_playable_audio_name(fc->filename) &&
                openfw_stem_eq_ci(g_files[i].filename, fc->filename)) {
                stem_idx = i;
            }
        }
    }
    if (match_idx < 0 && stem_idx >= 0) {
        match_idx = stem_idx;
        copy_cstr(fc->filename, (int)sizeof(fc->filename), g_files[match_idx].filename);
    }
    if (match_idx >= 0) {
        probe_file_slot_if_needed(match_idx);
        g_files[match_idx].resume_sec = clamp_resume_if_known(fc->resume_sec, &g_files[match_idx]);
        g_files[match_idx].unplayed   = 0u;
    }
}

static void select_default_last_from_files(void)
{
    if (g_ui.file_count <= 0 || g_ui.has_last || g_browse_dir[0] != '\0') {
        return;
    }
    for (int i = 0; i < g_ui.file_count; i++) {
        if (!g_files[i].is_dir && !g_files[i].is_header && g_files[i].mark != UI_MARK_SHUFFLE) {
            char ed[MENU_DIR_CAP];
            entry_dir(i, ed, (int)sizeof(ed));
            g_ui.last_file = g_files[i];
            update_loc_v2_cursor(ed, &g_ui.last_file, 0u, 0u, 0u);
            g_ui.has_last = 1;
            break;
        }
    }
}

static void load_persisted_state(void)
{
    g_books_root_restored = 0u;
    g_music_root_restored = 0u;
    if (!g_sd_mounted) {
        return;
    }
    char     leg_name[64];
    uint32_t leg_resume = 0u;
    int      leg_has    = 0;
    leg_name[0] = '\0';
    int cfg_ok = (ui_persist_load(&g_exfat_vol, &g_ui.cfg, leg_name, &leg_resume, &leg_has) == 0);
    if (cfg_ok) {
        sync_saved_vols();
    }
    int loc_ok = (ui_persist_load_loc_v2(&g_exfat_vol, &g_loc_v2) == 0);
    if (!loc_ok) {
        for (size_t z = 0u; z < sizeof(g_loc_v2); z++) ((uint8_t *)&g_loc_v2)[z] = 0u;
        g_loc_v2.magic      = OPENFW_PERSIST_LOC_MAGIC;
        g_loc_v2.version    = OPENFW_PERSIST_LOC_VERSION;
        g_loc_v2.active_lib = OPENFW_LIB_FILES;
        if (leg_has && leg_name[0] != '\0') {
            copy_cstr(g_loc_v2.lib[OPENFW_LIB_FILES].dir, (int)sizeof(g_loc_v2.lib[0].dir), "/record");
            copy_cstr(g_loc_v2.lib[OPENFW_LIB_FILES].filename, (int)sizeof(g_loc_v2.lib[0].filename), leg_name);
            g_loc_v2.lib[OPENFW_LIB_FILES].resume_sec = leg_resume;
            g_loc_v2.lib[OPENFW_LIB_FILES].valid      = 1u;
            loc_ok = 1;
        } else {
            g_ui.has_last = 0;
        }
    }
    g_loc_v2.lib[OPENFW_LIB_MUSIC].resume_sec = 0u;
    if (g_loc_v2.active_lib >= OPENFW_LIB_COUNT) {
        g_loc_v2.active_lib = OPENFW_LIB_FILES;
    }

    if (!cfg_ok && !loc_ok) {
        select_default_last_from_files();
        sync_home_resume_models();
        return;
    }

    apply_cfg_to_recorder();
    ui_i18n_set_lang(g_ui.cfg.lang);
    backlight_apply(user_bl_pct());

    g_ui.has_last = 0;
    openfw_lib_cursor_t *act = &g_loc_v2.lib[g_loc_v2.active_lib];
    const char *last_name   = act->filename;
    const char *loc_dir     = act->dir;
    uint32_t    last_resume = (g_loc_v2.active_lib == OPENFW_LIB_MUSIC) ? 0u : act->resume_sec;
    int         has_last    = (act->valid && last_name[0] != '\0') ? 1 : 0;

    if (has_last && last_name[0] != '.') {
        int bad_path = openfw_browse_starts_with_ci(loc_dir, "/cassini");
        for (uint32_t k = 0u; !bad_path && last_name[k] != '\0'; k++) {
            if (last_name[k] == '/' || last_name[k] == '\\') bad_path = 1;
        }
        for (uint32_t k = 0u; !bad_path && loc_dir[k] != '\0'; k++) {
            if (loc_dir[k] == '\\' ||
                (loc_dir[k] == '/' && loc_dir[k + 1u] == '.' && loc_dir[k + 2u] == '.' &&
                 (loc_dir[k + 3u] == '/' || loc_dir[k + 3u] == '\0'))) {
                bad_path = 1;
            }
        }
        int found = 0;
        if (!bad_path && loc_dir[0] != '\0') {
            int match_idx = -1;
            int stem_idx  = -1;
            for (int i = 0; i < g_ui.file_count; i++) {
                char ed[MENU_DIR_CAP];
                entry_dir(i, ed, (int)sizeof(ed));
                if (!g_files[i].is_dir && !g_files[i].is_header && str_eq_ci(ed, loc_dir)) {
                    if (str_eq_ci(g_files[i].filename, last_name)) {
                        match_idx = i;
                        break;
                    }
                    if (stem_idx < 0 &&
                        openfw_is_playable_audio_name(g_files[i].filename) &&
                        openfw_is_playable_audio_name(last_name) &&
                        openfw_stem_eq_ci(g_files[i].filename, last_name)) {
                        stem_idx = i;
                    }
                }
            }
            if (match_idx < 0 && stem_idx >= 0) {
                char full_exact[MENU_DIR_CAP + 64];
                exfat_entry_t exact_ent;
                if (!openfw_browse_join_path(full_exact, (int)sizeof(full_exact), loc_dir, last_name) ||
                    exfat_find_path(&g_exfat_vol, full_exact, &exact_ent) != 0 || exact_ent.is_dir) {
                    match_idx = stem_idx;
                    copy_cstr(act->filename, (int)sizeof(act->filename), g_files[match_idx].filename);
                    last_name = act->filename;
                }
            }
            if (match_idx >= 0) {
                probe_file_slot_if_needed(match_idx);
                g_files[match_idx].resume_sec = clamp_resume_if_known(last_resume, &g_files[match_idx]);
                g_files[match_idx].unplayed   = 0u;
                g_ui.last_file                = g_files[match_idx];
                g_ui.has_last                 = 1;
                found = 1;
            }
            if (!found) {
                char cand_name[64];
                copy_cstr(cand_name, (int)sizeof(cand_name), last_name);
                for (int pass = 0; pass < 2 && !found; pass++) {
                    char full[MENU_DIR_CAP + 64];
                    if (openfw_browse_join_path(full, (int)sizeof(full), loc_dir, cand_name)) {
                        exfat_entry_t ent;
                        if (exfat_find_path(&g_exfat_vol, full, &ent) == 0 && !ent.is_dir) {
                            if (pass == 1) {
                                copy_cstr(act->filename, (int)sizeof(act->filename), cand_name);
                                last_name = act->filename;
                            }
                            for (size_t z = 0u; z < sizeof(g_ui.last_file); z++) ((uint8_t *)&g_ui.last_file)[z] = 0u;
                            copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), cand_name);
                            g_ui.last_file.dt             = file_datetime(&ent);
                            fill_wav_metadata(&ent, &g_ui.last_file);
                            g_ui.last_file.resume_sec     = clamp_resume_if_known(last_resume, &g_ui.last_file);
                            g_ui.last_file.unplayed       = 0u;
                            g_ui.last_file.in_record_dir  = str_eq_ci(loc_dir, "/record") ? 1u : 0u;
                            g_ui.last_file.in_record_ns   = str_eq_ci(loc_dir, "/record-ns") ? 1u : 0u;
                            g_ui.last_file.loose_root     = str_eq_ci(loc_dir, "/music") ? 1u : 0u;
                            g_ui.last_file.wav_probed     = 1u;
                            g_ui.has_last = 1;
                            found = 1;
                        }
                    }
                    if (!found && !swap_audio_companion_name(cand_name, (int)sizeof(cand_name), last_name)) {
                        break;
                    }
                }
            }
        } else if (!bad_path && loc_dir[0] == '\0') {
            for (int i = 0; i < g_ui.file_count && !found; i++) {
                if (!g_files[i].is_dir && !g_files[i].is_header &&
                    (str_eq_ci(g_files[i].filename, last_name) ||
                     (openfw_is_playable_audio_name(g_files[i].filename) &&
                      openfw_is_playable_audio_name(last_name) &&
                      openfw_stem_eq_ci(g_files[i].filename, last_name)))) {
                    char ed[MENU_DIR_CAP];
                    entry_dir(i, ed, (int)sizeof(ed));
                    probe_file_slot_if_needed(i);
                    g_files[i].resume_sec = clamp_resume_if_known(last_resume, &g_files[i]);
                    g_files[i].unplayed   = 0u;
                    g_ui.last_file        = g_files[i];
                    update_loc_v2_cursor(ed, &g_ui.last_file, act->item_idx, act->item_total, act->shuffle);
                    g_ui.has_last         = 1;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                exfat_entry_t ab_ent;
                char found_dir[MENU_DIR_CAP];
                char cand_name[64];
                copy_cstr(cand_name, (int)sizeof(cand_name), last_name);
                for (int pass = 0; pass < 2 && !found; pass++) {
                    if (find_file_under_root("/audiobooks", cand_name, &ab_ent, found_dir, (int)sizeof(found_dir))) {
                        for (size_t z = 0u; z < sizeof(g_ui.last_file); z++) ((uint8_t *)&g_ui.last_file)[z] = 0u;
                        copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), cand_name);
                        g_ui.last_file.dt             = file_datetime(&ab_ent);
                        fill_wav_metadata(&ab_ent, &g_ui.last_file);
                        g_ui.last_file.resume_sec     = clamp_resume_if_known(last_resume, &g_ui.last_file);
                        g_ui.last_file.unplayed       = 0u;
                        g_ui.last_file.wav_probed     = 1u;
                        update_loc_v2_cursor(found_dir, &g_ui.last_file, act->item_idx, act->item_total, 0u);
                        g_ui.has_last = 1;
                        found = 1;
                    }
                    if (!found && !swap_audio_companion_name(cand_name, (int)sizeof(cand_name), last_name)) {
                        break;
                    }
                }
            }
            if (!found) {
                char cand_name[64];
                copy_cstr(cand_name, (int)sizeof(cand_name), last_name);
                for (int pass = 0; pass < 2 && !found; pass++) {
                    char full[MENU_DIR_CAP + 64];
                    if (openfw_browse_join_path(full, (int)sizeof(full), "/record", cand_name)) {
                        exfat_entry_t ent;
                        if (exfat_find_path(&g_exfat_vol, full, &ent) == 0 && !ent.is_dir) {
                            for (size_t z = 0u; z < sizeof(g_ui.last_file); z++) ((uint8_t *)&g_ui.last_file)[z] = 0u;
                            copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), cand_name);
                            g_ui.last_file.dt             = file_datetime(&ent);
                            fill_wav_metadata(&ent, &g_ui.last_file);
                            g_ui.last_file.resume_sec     = clamp_resume_if_known(last_resume, &g_ui.last_file);
                            g_ui.last_file.unplayed       = 0u;
                            g_ui.last_file.in_record_dir  = 1u;
                            g_ui.last_file.wav_probed     = 1u;
                            update_loc_v2_cursor("/record", &g_ui.last_file, 0u, 0u, 0u);
                            g_ui.has_last = 1;
                            found = 1;
                        }
                    }
                    if (!found && !swap_audio_companion_name(cand_name, (int)sizeof(cand_name), last_name)) {
                        break;
                    }
                }
            }
        }
    }
    if (!g_ui.has_last &&
        !(g_loc_v2.active_lib == OPENFW_LIB_MUSIC &&
          g_loc_v2.lib[OPENFW_LIB_MUSIC].valid &&
          g_loc_v2.lib[OPENFW_LIB_MUSIC].shuffle)) {
        select_default_last_from_files();
    }
    reconcile_files_cursor_in_list();
    if (g_loc_v2.lib[OPENFW_LIB_MUSIC].valid && g_loc_v2.lib[OPENFW_LIB_MUSIC].shuffle) {
        uint32_t saved_seed = ((uint32_t)g_loc_v2.reserved0 << 16) |
                              (uint32_t)g_loc_v2.reserved1;
        uint16_t indexed_tot = openfw_shuffle_indexed_total(g_music_album_n, g_music_album_cnt);
        uint16_t shuf_tot    = (g_ui.music_tracks > indexed_tot) ? g_ui.music_tracks : indexed_tot;
        uint16_t saved_cur  = g_loc_v2.lib[OPENFW_LIB_MUSIC].reserved;
        if (saved_seed != 0u && shuf_tot > 0u && saved_cur < shuf_tot) {
            openfw_shuffle_init(&g_music_shuffle, shuf_tot, saved_seed);
            g_music_shuffle.cursor = saved_cur;
        }
    }
    sync_home_resume_models();
    refresh_telemetry();
}

/* Fast boot-to-record settings load: reads free-cluster count, settings.bin and last_loc.bin (~2 ms) without walking
 * /audiobooks, /music or /record so UI_SCR_REC lights up immediately after ST7735S SLPOUT; complete_deferred_boot_scan()
 * runs the full library & directory scan once recording ends. */
static void load_persisted_state_fast_rec(void)
{
    g_books_root_restored = 0u;
    g_music_root_restored = 0u;
    g_sd_free_mb          = 0u;
    g_sd_total_mb         = 0u;
    g_ui.files            = g_files;
    g_ui.file_count       = 0;
    if (!g_sd_mounted) {
        return;
    }
    (void)exfat_stat_fs(&g_exfat_vol, &g_sd_free_mb, &g_sd_total_mb);

    char     leg_name[64];
    uint32_t leg_resume = 0u;
    int      leg_has    = 0;
    leg_name[0] = '\0';
    int cfg_ok = (ui_persist_load(&g_exfat_vol, &g_ui.cfg, leg_name, &leg_resume, &leg_has) == 0);
    if (cfg_ok) {
        sync_saved_vols();
    }
    int loc_ok = (ui_persist_load_loc_v2(&g_exfat_vol, &g_loc_v2) == 0);
    if (!loc_ok) {
        for (size_t z = 0u; z < sizeof(g_loc_v2); z++) ((uint8_t *)&g_loc_v2)[z] = 0u;
        g_loc_v2.magic      = OPENFW_PERSIST_LOC_MAGIC;
        g_loc_v2.version    = OPENFW_PERSIST_LOC_VERSION;
        g_loc_v2.active_lib = OPENFW_LIB_FILES;
        if (leg_has && leg_name[0] != '\0') {
            copy_cstr(g_loc_v2.lib[OPENFW_LIB_FILES].dir, (int)sizeof(g_loc_v2.lib[0].dir), "/record");
            copy_cstr(g_loc_v2.lib[OPENFW_LIB_FILES].filename, (int)sizeof(g_loc_v2.lib[0].filename), leg_name);
            g_loc_v2.lib[OPENFW_LIB_FILES].resume_sec = leg_resume;
            g_loc_v2.lib[OPENFW_LIB_FILES].valid      = 1u;
        }
    }
    g_loc_v2.lib[OPENFW_LIB_MUSIC].resume_sec = 0u;
    if (g_loc_v2.active_lib >= OPENFW_LIB_COUNT) {
        g_loc_v2.active_lib = OPENFW_LIB_FILES;
    }
    openfw_lib_cursor_t *act = &g_loc_v2.lib[g_loc_v2.active_lib];
    if (act->valid && act->filename[0] != '\0') {
        copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), act->filename);
        g_ui.last_file.resume_sec = (g_loc_v2.active_lib == OPENFW_LIB_MUSIC) ? 0u : act->resume_sec;
        g_ui.has_last = 1;
    } else {
        g_ui.has_last = 0;
    }
    apply_cfg_to_recorder();
    ui_i18n_set_lang(g_ui.cfg.lang);
}

static uint64_t hash_dir_stem_ci(const char *dir, const char *name)
{
    uint64_t h = 14695981039346656037ULL;
    if (dir) {
        for (const char *p = dir; *p != '\0'; p++) {
            uint8_t c = (uint8_t)*p;
            if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
            h ^= c;
            h *= 1099511628211ULL;
        }
    }
    h ^= 0xFFu;
    h *= 1099511628211ULL;
    int len = 0;
    while (name && name[len] != '\0') {
        len++;
    }
    int stem_len = (len >= 4) ? (len - 4) : len;
    for (int i = 0; i < stem_len; i++) {
        uint8_t c = (uint8_t)name[i];
        if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

static void sort_file_range_nat_asc(ui_file_entry_t *items, wav_loc_t *locs, int lo, int hi)
{
    for (int i = lo + 1; i <= hi; i++) {
        ui_file_entry_t kf = items[i];
        wav_loc_t kl = locs[i];
        int j = i - 1;
        while (j >= lo && openfw_str_natcmp_ci(items[j].filename, kf.filename) > 0) {
            items[j + 1] = items[j];
            locs[j + 1] = locs[j];
            j--;
        }
        items[j + 1] = kf;
        locs[j + 1] = kl;
    }
}

typedef struct {
    ui_file_entry_t *items;
    wav_loc_t       *locs;
    uint64_t        *cwx_hashes;
    int              cwx_count;
    int              cwx_cap;
    int              cwx_overflow;
    int              count;
    int              max_items;
    const exfat_entry_t *dir_ent;
    const char      *dir_path;
    uint8_t          has_apmem;
    uint8_t          truncated;
} folder_wav_ctx_t;

static int folder_collect_wav_cb(const exfat_entry_t *entry, void *user)
{
    folder_wav_ctx_t *ctx = (folder_wav_ctx_t *)user;
    wdt_feed();
    if (entry->is_dir) {
        return 0;
    }
    if (str_eq_ci(entry->name, APMEM_STATE_NAME)) {
        ctx->has_apmem = 1u;
        return 0;
    }
    if (entry->name[0] == '.') {
        return 0;
    }
    if (name_ends_with_ci(entry->name, ".cwx")) {
        if (ctx->cwx_count < ctx->cwx_cap) {
            ctx->cwx_hashes[ctx->cwx_count++] = hash_dir_stem_ci(ctx->dir_path, entry->name);
        } else {
            ctx->cwx_overflow = 1;
        }
        return 0;
    }
    if (!openfw_is_listable_wav_entry(entry)) {
        return 0;
    }
    if (!openfw_wav_loc_can_pack(entry)) {
        ctx->truncated = 1u;
        return 0;
    }
    int is_mp3 = name_ends_with_ci(entry->name, ".mp3");
    for (int k = 0; k < ctx->count; k++) {
        if (!ctx->items[k].is_dir && !ctx->items[k].is_header &&
            openfw_is_playable_audio_name(ctx->items[k].filename) &&
            openfw_stem_eq_ci(ctx->items[k].filename, entry->name)) {
            if (!is_mp3 && name_ends_with_ci(ctx->items[k].filename, ".mp3")) {
                ui_file_entry_t *dst = &ctx->items[k];
                for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
                copy_cstr(dst->filename, (int)sizeof(dst->filename), entry->name);
                dst->dt             = file_datetime(entry);
                dst->duration_sec   = openfw_unprobed_duration_sec(entry);
                dst->unplayed       = 1u;
                dst->channels       = 1u;
                dst->in_record_dir  = str_eq_ci(ctx->dir_path, "/record") ? 1u : 0u;
                dst->in_record_ns   = str_eq_ci(ctx->dir_path, "/record-ns") ? 1u : 0u;
                dst->parent_hdr_idx = 0xFFu;
                openfw_wav_loc_pack(&ctx->locs[k], entry);
            }
            return 0;
        }
    }
    if (is_mp3 && ctx->count >= ctx->max_items && ctx->dir_ent &&
        openfw_dir_has_wav_sibling(&g_exfat_vol, ctx->dir_ent, entry->name)) {
        return 0;
    }
    int idx;
    if (ctx->count >= ctx->max_items) {
        ctx->truncated = 1u;
        int worst = 0;
        for (int k = 1; k < ctx->count; k++) {
            if (openfw_str_natcmp_ci(ctx->items[k].filename, ctx->items[worst].filename) > 0) {
                worst = k;
            }
        }
        if (openfw_str_natcmp_ci(entry->name, ctx->items[worst].filename) >= 0) {
            return 0;
        }
        idx = worst;
    } else {
        idx = ctx->count++;
    }
    ui_file_entry_t *dst = &ctx->items[idx];
    for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
    copy_cstr(dst->filename, (int)sizeof(dst->filename), entry->name);
    dst->dt             = file_datetime(entry);
    dst->duration_sec   = openfw_unprobed_duration_sec(entry);
    dst->unplayed       = 1u;
    dst->channels       = 1u;
    dst->in_record_dir  = str_eq_ci(ctx->dir_path, "/record") ? 1u : 0u;
    dst->in_record_ns   = str_eq_ci(ctx->dir_path, "/record-ns") ? 1u : 0u;
    dst->parent_hdr_idx = 0xFFu;
    openfw_wav_loc_pack(&ctx->locs[idx], entry);
    return 0;
}

static void format_browse_title(char *dst, int cap, const char *path)
{
    openfw_format_browse_title(dst, cap, path);
}

static int dir_has_autoplay_cached(const char *dir);

/* Step up one folder toward tile root ("" for Files, "/audiobooks" for Books, "/music" for Music). */
static int step_up_browse_dir(char *dir, const char *root)
{
    if (!dir || dir[0] == '\0') {
        return 0;
    }
    if (g_browse_loose_only) {
        g_browse_loose_only = 0u;
        copy_cstr(dir, MENU_DIR_CAP, "/music");
        return 1;
    }
    if (root && root[0] != '\0') {
        if (str_eq_ci(dir, root)) {
            return 0;
        }
        copy_cstr(dir, MENU_DIR_CAP, root);
        return 1;
    }
    int last_slash = -1;
    for (int i = 0; dir[i] != '\0'; i++) {
        if (dir[i] == '/') last_slash = i;
    }
    if (last_slash <= 0) {
        dir[0] = '\0';
    } else {
        dir[last_slash] = '\0';
        if (str_eq_ci(dir, "/record") || str_eq_ci(dir, "/record-ns") ||
            str_eq_ci(dir, "/audiobooks") || str_eq_ci(dir, "/music")) {
            dir[0] = '\0';
        }
    }
    return 1;
}

static uint8_t home_find_tile_index(const ui_model_t *m, uint8_t tile_id)
{
    uint8_t tiles[UI_HOME_MAX_TILES];
    uint8_t n = ui_home_build_tiles(m, tiles);
    uint8_t fallback = 1u; /* UI_HOME_TILE_FILES */
    for (uint8_t i = 0u; i < n; i++) {
        if (tiles[i] == tile_id) {
            return i;
        }
        if (tiles[i] == (uint8_t)UI_HOME_TILE_FILES) {
            fallback = i;
        }
    }
    return fallback;
}

static void sync_files_sel_counts(void)
{
    int ord = 0, tot = 0;
    if (g_ui.file_count > 0) {
        openfw_list_sel_counts(g_files, g_ui.file_count, g_ui.file_sel, &ord, &tot);
    }
    g_ui.file_sel_ord   = (uint16_t)ord;
    g_ui.file_sel_total = (uint16_t)tot;
}

static void handle_sd_unmounted_state(uint8_t focused_tile_id)
{
    g_sd_mounted            = 0;
    g_libs_stats_valid      = 0u;
    invalidate_exfat_vol();

    g_sd_free_mb            = 0u;
    g_sd_total_mb           = 0u;
    g_ui.sd_ok              = 0;
    g_ui.sd_total_mb        = 0u;
    g_ui.sd_free_sec        = 0u;
    g_ui.has_last           = 0;
    g_ui.last_in_books      = 0u;
    g_ui.rec_count          = 0u;
    g_ui.rec_count_valid    = 1u;
    g_ui.books_count        = 0u;
    g_ui.books_authors      = 0u;
    g_ui.music_count        = 0u;
    g_ui.music_albums       = 0u;
    g_ui.music_tracks       = 0u;
    g_music_album_cnt       = 0u;
    g_ui.books_resume_title[0] = '\0';
    g_ui.books_resume_idx      = 0u;
    g_ui.books_resume_total    = 0u;
    g_ui.music_resume_title[0] = '\0';
    g_ui.music_resume_idx      = 0u;
    g_ui.music_resume_total    = 0u;
    g_ui.music_resume_shuffle  = 0u;
    g_apm.active            = 0u;
    g_apm.failed            = 0u;
    g_apm_pend.pending      = 0u;
    g_apm_pend.failed       = 0u;
    g_autoplay_state        = -1;
    g_browse_dir[0]         = '\0';
    g_browse_root[0]        = '\0';
    g_browse_loose_only     = 0u;
    g_browse_dir_truncated  = 0u;
    g_books_root_restored   = 0u;
    g_music_root_restored   = 0u;
    g_rec_file_sel          = 0;
    g_rec_file_scroll       = 0;
    g_books_file_sel        = 0;
    g_books_file_scroll     = 0;
    g_music_file_sel        = 0;
    g_music_file_scroll     = 0;
    g_ui.files              = g_files;
    g_ui.file_count         = 0;
    g_ui.file_sel           = 0;
    g_ui.file_scroll        = 0;
    g_ui.file_sel_ord       = 0u;
    g_ui.file_sel_total     = 0u;
    g_ui.files_title[0]     = '\0';
    g_ui.files_is_grouped   = 0u;
    g_wav_probe_pending     = 0u;
#if OPENFW_BT_HP
    g_record_unsynced_count = 0u;
    bt_ui_sync_refresh(0);
#endif
    g_ui.home_focus         = home_find_tile_index(&g_ui, focused_tile_id);
}

static void reload_files_and_sd_stats(void)
{
    g_bg_fs_dirty = 0u;
    uint8_t old_tiles[UI_HOME_MAX_TILES];
    uint8_t old_n = ui_home_build_tiles(&g_ui, old_tiles);
    uint8_t focused_tile_id = (g_ui.home_focus < old_n) ? old_tiles[g_ui.home_focus] : (uint8_t)UI_HOME_TILE_FILES;

    g_sd_free_mb        = 0u;
    g_sd_total_mb       = 0u;
    g_ui.files          = g_files;
    g_ui.file_count     = 0;
    g_ui.files_title[0] = '\0';
    g_ui.files_is_grouped = 0u;
    g_browse_dir_truncated = 0u;
    g_wav_probe_pending = 0u;
    g_autoplay_state    = -1; /* USB/BT may have added or removed a .autoplay marker */
    g_apm.failed        = 0u; /* card may have been swapped, freed or unlocked */
    g_apm_pend.failed   = 0u;

    sync_sd_fault_if_uninit();
    if (!g_sd_mounted) {
        handle_sd_unmounted_state(focused_tile_id);
        return;
    }

    wdt_feed();
    (void)exfat_stat_fs(&g_exfat_vol, &g_sd_free_mb, &g_sd_total_mb);

    wav_loc_t *locs       = g_scan_locs;
    uint64_t  *cwx_hashes = g_scan_cwx_hashes;
    int total_count  = 0;
    int cwx_count    = 0;
    int cwx_overflow = 0;

    exfat_entry_t browse_ent;
    if (g_browse_dir[0] != '\0' &&
        (exfat_find_path(&g_exfat_vol, g_browse_dir, &browse_ent) != 0 || !browse_ent.is_dir)) {
        copy_cstr(g_browse_dir, (int)sizeof(g_browse_dir), g_browse_root);
        g_browse_loose_only = 0u;
        if (g_browse_dir[0] != '\0' &&
            (exfat_find_path(&g_exfat_vol, g_browse_dir, &browse_ent) != 0 || !browse_ent.is_dir)) {
            g_browse_dir[0]  = '\0';
            g_browse_root[0] = '\0';
        }
    }
    if (!g_sd_card.initialized) {
        handle_sd_unmounted_state(focused_tile_id);
        return;
    }

    int is_books_root = (str_eq_ci(g_browse_dir, "/audiobooks") && !g_browse_loose_only) ? 1 : 0;
    int is_music_root = (str_eq_ci(g_browse_dir, "/music") && !g_browse_loose_only) ? 1 : 0;

    if (is_books_root || is_music_root) {
        g_ui.files_is_grouped = 1u;
        copy_cstr(g_ui.files_title, (int)sizeof(g_ui.files_title),
                  is_books_root ? ui_tr_lang(g_ui.cfg.lang, UI_STR_AUDIOBOOKS)
                                : ui_tr_lang(g_ui.cfg.lang, UI_STR_TILE_MUSIC));
        total_count = openfw_scan_library_root(&g_exfat_vol, g_browse_dir, is_music_root,
                                               g_files, locs, MENU_MAX_FILES,
                                               is_music_root ? g_ui.music_tracks : 0u,
                                               is_books_root ? main_load_book_summary : 0,
                                               wdt_feed);
        g_ui.file_count = total_count;
        if (is_books_root && total_count > 0) {
            exfat_entry_t ap_ent;
            if (exfat_find_path(&g_exfat_vol, "/audiobooks/.autoplay.state", &ap_ent) == 0 &&
                !ap_ent.is_dir) {
                int         lidx[32];
                const char *bnames[32];
                uint32_t    btags[32];
                uint32_t    bpos[32];
                int         chunk = 0;
                for (int i = 0; i <= total_count; i++) {
                    int flush = (i == total_count || chunk == 32);
                    if (!flush && !g_files[i].is_dir && !g_files[i].is_header && g_files[i].loose_root) {
                        lidx[chunk]   = i;
                        bnames[chunk] = g_files[i].filename;
                        btags[chunk]  = locs[i].size;
                        bpos[chunk]   = 0u;
                        chunk++;
                        if (chunk < 32) {
                            continue;
                        }
                        flush = 1;
                    }
                    if (flush && chunk > 0) {
                        int brc = apmem_load_book_batch(&g_exfat_vol, "/audiobooks",
                                                        bnames, btags, (uint32_t)chunk, bpos);
                        if (brc == 0) {
                            for (int k = 0; k < chunk; k++) {
                                uint32_t saved = bpos[k];
                                int ri = lidx[k];
                                if (saved == APMEM_POS_DONE) {
                                    g_files[ri].mark       = UI_MARK_DONE;
                                    g_files[ri].unplayed   = 0u;
                                    g_files[ri].resume_sec = 0u;
                                } else if (saved > 0u) {
                                    g_files[ri].mark       = UI_MARK_PLAY;
                                    g_files[ri].unplayed   = 0u;
                                    g_files[ri].resume_sec = saved;
                                }
                            }
                        }
                        chunk = 0;
                    }
                }
            }
        } else if (is_music_root && total_count > 0 &&
                   g_loc_v2.lib[OPENFW_LIB_MUSIC].valid &&
                   g_loc_v2.lib[OPENFW_LIB_MUSIC].dir[0] != '\0') {
            for (int i = 0; i < total_count; i++) {
                if (g_files[i].is_dir && !g_files[i].is_header) {
                    char ed[MENU_DIR_CAP];
                    entry_dir(i, ed, (int)sizeof(ed));
                    if (str_eq_ci(ed, g_loc_v2.lib[OPENFW_LIB_MUSIC].dir)) {
                        g_files[i].mark     = UI_MARK_PLAY;
                        g_files[i].unplayed = 0u;
                    }
                }
            }
        }
        if (is_books_root && !g_books_root_restored) {
            g_ui.file_sel         = resolve_grouped_root_sel(0, total_count);
            g_ui.file_scroll      = 0;
            g_books_root_restored = 1u;
        } else if (is_music_root && !g_music_root_restored) {
            g_ui.file_sel         = resolve_grouped_root_sel(1, total_count);
            g_ui.file_scroll      = 0;
            g_music_root_restored = 1u;
        }
    } else if (g_browse_dir[0] != '\0') {
        if (g_browse_loose_only) {
            copy_cstr(g_ui.files_title, (int)sizeof(g_ui.files_title), "Loose tracks");
        } else {
            format_browse_title(g_ui.files_title, (int)sizeof(g_ui.files_title), g_browse_dir);
        }

        folder_wav_ctx_t ctx = {
            .items        = g_files,
            .locs         = locs,
            .cwx_hashes   = cwx_hashes,
            .cwx_count    = 0,
            .cwx_cap      = MENU_MAX_CWX,
            .cwx_overflow = 0,
            .count        = 0,
            .max_items    = MENU_MAX_FILES,
            .dir_ent      = &browse_ent,
            .dir_path     = g_browse_dir,
            .has_apmem    = 0u,
            .truncated    = 0u,
        };
        int list_rc = exfat_list_dir_entry(&g_exfat_vol, &browse_ent, folder_collect_wav_cb, &ctx);
        g_browse_dir_truncated = ctx.truncated ? 1u : 0u;
        if (ctx.count > 1) {
            sort_file_range_nat_asc(g_files, locs, 0, ctx.count - 1);
        }
        cwx_count    = ctx.cwx_count;
        cwx_overflow = ctx.cwx_overflow;
        total_count  = ctx.count;
        g_ui.file_count = total_count;

        openfw_compute_title_strips(g_files, total_count, g_ui.files_title);

        if (cwx_overflow && total_count > 0 && total_count <= MENU_MAX_CWX) {
            openfw_match_dir_cwx(&g_exfat_vol, &browse_ent, g_browse_dir,
                                 g_files, total_count, cwx_hashes, -1, wdt_feed);
        }

        int in_books   = openfw_browse_starts_with_ci(g_browse_dir, "/audiobooks");
        int in_music   = openfw_browse_starts_with_ci(g_browse_dir, "/music");
        uint16_t done_ch = 0u;
        int pos_io_err = 0;
        for (int i = 0; i < total_count; i++) {
            if (!cwx_overflow) {
                int has_cwx = 0;
                if (cwx_count > 0) {
                    uint64_t h = hash_dir_stem_ci(g_browse_dir, g_files[i].filename);
                    for (int c = 0; c < cwx_count; c++) {
                        if (cwx_hashes[c] == h) {
                            has_cwx = 1;
                            break;
                        }
                    }
                }
                g_files[i].has_transcript = has_cwx ? 1u : 0u;
            }
        }
        if (in_music && g_loc_v2.lib[OPENFW_LIB_MUSIC].valid &&
            str_eq_ci(g_browse_dir, g_loc_v2.lib[OPENFW_LIB_MUSIC].dir) &&
            g_loc_v2.lib[OPENFW_LIB_MUSIC].filename[0] != '\0') {
            for (int i = 0; i < total_count; i++) {
                if (!g_files[i].is_dir && !g_files[i].is_header &&
                    str_eq_ci(g_files[i].filename, g_loc_v2.lib[OPENFW_LIB_MUSIC].filename)) {
                    g_files[i].mark     = UI_MARK_PLAY;
                    g_files[i].unplayed = 0u;
                    break;
                }
            }
        }
        if (in_books && ctx.has_apmem && total_count > 0) {
            for (int base = 0; base < total_count; base += 32) {
                int chunk = total_count - base;
                if (chunk > 32) chunk = 32;
                const char *bnames[32];
                uint32_t    btags[32];
                uint32_t    bpos[32];
                for (int k = 0; k < chunk; k++) {
                    bnames[k] = g_files[base + k].filename;
                    btags[k]  = locs[base + k].size;
                    bpos[k]   = 0u;
                }
                int brc = apmem_load_book_batch(&g_exfat_vol, g_browse_dir,
                                                bnames, btags, (uint32_t)chunk, bpos);
                if (brc == -2) {
                    pos_io_err = 1;
                    break;
                }
                if (brc == 0) {
                    for (int k = 0; k < chunk; k++) {
                        uint32_t saved = bpos[k];
                        if (saved == APMEM_POS_DONE) {
                            g_files[base + k].mark       = UI_MARK_DONE;
                            g_files[base + k].unplayed   = 0u;
                            g_files[base + k].resume_sec = 0u;
                            done_ch++;
                        } else if (saved > 0u) {
                            g_files[base + k].mark       = UI_MARK_PLAY;
                            g_files[base + k].unplayed   = 0u;
                            g_files[base + k].resume_sec = saved;
                        }
                    }
                }
            }
        }
        if (in_books && ctx.has_apmem && !recorder_is_active() && total_count > 0 &&
            list_rc == 0 && !ctx.truncated && !pos_io_err && g_sd_card.initialized) {
            apmem_book_summary_t sum = {0};
            int sum_rc  = apmem_load_book_summary(&g_exfat_vol, g_browse_dir, &sum);
            if (sum_rc != -2) {
                int sum_ok  = (sum_rc == 0);
                int bad_cur = (sum.cur_chapter_1based == 0u || sum.cur_chapter_1based > (uint16_t)total_count);
                if (!sum_ok || sum.total_chapters != (uint16_t)total_count ||
                    sum.done_chapters != done_ch || bad_cur) {
                    sum.total_chapters = (uint16_t)total_count;
                    sum.done_chapters  = done_ch;
                    if (bad_cur) {
                        uint16_t first_play = 0u;
                        for (int i = 0; i < total_count; i++) {
                            if (g_files[i].mark == UI_MARK_PLAY) {
                                first_play = (uint16_t)(i + 1);
                                break;
                            }
                        }
                        sum.cur_chapter_1based = first_play ? first_play : 1u;
                    }
                    (void)apmem_save_book_summary(&g_exfat_vol, g_browse_dir, &sum);
                }
            }
        }
    } else {
        /* Top-level Files view: flat /record + /record-ns sorted strictly by dt descending */
        total_count = openfw_scan_merged_files(&g_exfat_vol, g_files, locs, MENU_MAX_FILES,
                                               cwx_hashes, MENU_MAX_CWX, &cwx_count, &cwx_overflow,
                                               wdt_feed);
        g_ui.file_count = total_count;
        for (int i = 0; i < total_count; i++) {
            wdt_feed();
            exfat_entry_t wav_ent = {0};
            openfw_wav_loc_to_exfat(&locs[i], &wav_ent);
            fill_wav_metadata(&wav_ent, &g_files[i]);
            g_files[i].wav_probed = 1u;
        }
        reconcile_files_cursor_in_list();
    }

    if (!g_sd_card.initialized) {
        handle_sd_unmounted_state(focused_tile_id);
        return;
    }

    g_ui.file_count = total_count;
    if (g_ui.file_sel >= total_count) {
        g_ui.file_sel = (total_count > 0) ? (total_count - 1) : 0;
    }
    if (g_ui.file_sel < 0) {
        g_ui.file_sel = 0;
    }
    if (total_count > 0 && g_files[g_ui.file_sel].is_header) {
        int stepped = openfw_list_step_item(g_files, total_count, g_ui.file_sel, 1);
        if (!g_files[stepped].is_header) {
            g_ui.file_sel = stepped;
        }
    }
    g_ui.file_scroll = openfw_list_frame_sel(g_files, total_count, g_ui.file_sel,
                                             g_ui.file_scroll, MENU_VISIBLE_ROWS,
                                             g_ui.files_is_grouped ? 1 : 0);
    sync_files_sel_counts();
    if (is_books_root) {
        g_books_file_sel    = g_ui.file_sel;
        g_books_file_scroll = g_ui.file_scroll;
    } else if (is_music_root) {
        g_music_file_sel    = g_ui.file_sel;
        g_music_file_scroll = g_ui.file_scroll;
    }

    if (g_browse_dir[0] != '\0' && !g_ui.files_is_grouped) {
        probe_selected_wav_now();
    }

    if (g_apm_pend.pending && !dir_has_autoplay_cached(g_apm_pend.dir)) {
        g_apm_pend.pending = 0u;
    }
    if (g_ui.has_last && g_browse_dir[0] == '\0') {
        const char *ldir = loc_active_dir();
        int last_ok = 0;
        int match_idx = -1;
        int stem_idx  = -1;
        for (int i = 0; i < total_count; i++) {
            char ed[MENU_DIR_CAP];
            entry_dir(i, ed, (int)sizeof(ed));
            if (!g_files[i].is_dir && !g_files[i].is_header && str_eq_ci(ed, ldir)) {
                if (str_eq_ci(g_files[i].filename, g_ui.last_file.filename)) {
                    match_idx = i;
                    break;
                }
                if (stem_idx < 0 &&
                    openfw_is_playable_audio_name(g_files[i].filename) &&
                    openfw_is_playable_audio_name(g_ui.last_file.filename) &&
                    openfw_stem_eq_ci(g_files[i].filename, g_ui.last_file.filename)) {
                    stem_idx = i;
                }
            }
        }
        if (match_idx < 0 && stem_idx >= 0) {
            char exact_p[MENU_DIR_CAP + 64];
            exfat_entry_t exact_e;
            if (!openfw_browse_join_path(exact_p, (int)sizeof(exact_p), ldir, g_ui.last_file.filename) ||
                exfat_find_path(&g_exfat_vol, exact_p, &exact_e) != 0 || exact_e.is_dir) {
                match_idx = stem_idx;
                copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), g_files[match_idx].filename);
                g_ui.last_file.duration_sec   = g_files[match_idx].duration_sec;
                g_ui.last_file.duration_known = g_files[match_idx].duration_known;
                g_ui.last_file.channels       = g_files[match_idx].channels;
                copy_cstr(g_loc_v2.lib[g_loc_v2.active_lib].filename,
                          (int)sizeof(g_loc_v2.lib[0].filename),
                          g_files[match_idx].filename);
            }
        }
        if (match_idx >= 0) {
            g_ui.last_file.has_transcript = g_files[match_idx].has_transcript;
            if (g_loc_v2.active_lib == OPENFW_LIB_FILES) {
                g_ui.last_file.resume_sec = g_files[match_idx].resume_sec;
            }
            last_ok = 1;
        }
        if (!last_ok && ldir[0] != '\0') {
            char cand_name[64];
            copy_cstr(cand_name, (int)sizeof(cand_name), g_ui.last_file.filename);
            for (int pass = 0; pass < 2 && !last_ok; pass++) {
                char lpath[MENU_DIR_CAP + 64];
                if (openfw_browse_join_path(lpath, (int)sizeof(lpath), ldir, cand_name)) {
                    exfat_entry_t lent;
                    if (exfat_find_path(&g_exfat_vol, lpath, &lent) == 0 && !lent.is_dir) {
                        if (pass == 1) {
                            copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), cand_name);
                            fill_wav_metadata(&lent, &g_ui.last_file);
                            g_ui.last_file.resume_sec = clamp_resume_if_known(g_ui.last_file.resume_sec, &g_ui.last_file);
                            copy_cstr(g_loc_v2.lib[g_loc_v2.active_lib].filename,
                                      (int)sizeof(g_loc_v2.lib[0].filename),
                                      cand_name);
                        }
                        last_ok = 1;
                        int lp = (int)openfw_browse_strlen(lpath);
                        if (lp >= 5 && lpath[lp - 4] == '.') {
                            lpath[lp - 3] = 'c';
                            lpath[lp - 2] = 'w';
                            lpath[lp - 1] = 'x';
                            exfat_entry_t cent;
                            g_ui.last_file.has_transcript =
                                (exfat_find_path(&g_exfat_vol, lpath, &cent) == 0 && !cent.is_dir) ? 1u : 0u;
                        }
                    }
                }
                if (!last_ok && !swap_audio_companion_name(cand_name, (int)sizeof(cand_name), g_ui.last_file.filename)) {
                    break;
                }
            }
        }
        if (!last_ok) {
            g_ui.has_last = 0;
        }
    }
    select_default_last_from_files();
    if (g_browse_dir[0] == '\0') {
        g_ui.rec_count       = (uint16_t)total_count;
        g_ui.rec_count_valid = 1u;
    }
    if (!g_libs_stats_valid) {
        rescan_media_libraries();
    }
    if (!g_sd_card.initialized || !g_sd_mounted) {
        handle_sd_unmounted_state(focused_tile_id);
        return;
    }
    sync_home_resume_models();
    g_ui.home_focus = home_find_tile_index(&g_ui, focused_tile_id);
    refresh_telemetry();
#if OPENFW_BT_HP
    refresh_record_unsynced_count();
    if (!g_sd_card.initialized) {
        handle_sd_unmounted_state(focused_tile_id);
        return;
    }
    bt_ui_sync_refresh(0);
#endif
}

static void complete_deferred_boot_scan(void)
{
    if (!g_boot_scan_deferred) {
        return;
    }
    g_boot_scan_deferred = 0u;
    rescan_media_libraries();
    reload_files_and_sd_stats();
    load_persisted_state();
#if OPENFW_BT_HP
    bt_bg_rearm_if_needed();
    bt_ui_sync_refresh(0);
#endif
}

static int stop_and_reload_bg_rec(int *dirty)
{
    int was_saving = recorder_is_saving();
    int had_file   = (recorder_get_filename()[0] != '\0');
    int stop_rc    = recorder_stop();
    if (was_saving || had_file ||
        recorder_get_committed_bytes() > 44u ||
        recorder_get_split_count() > 0u) {
#if OPENFW_BT_HP
        bt_xrec_clear_sync_done();
        g_phone_cfg.sync_pending = 1u;
        g_phone_cfg_dirty        = 1u;
#endif
        if (g_ui_screen == UI_SCR_DELETE || g_delete_dialog_open) {
            g_bg_fs_dirty = 1u;
        } else {
            reload_files_and_sd_stats();
#if OPENFW_BT_HP
            if ((g_record_unsynced_count & UNSYNCED_KNOWN_BIT) != 0u &&
                !has_untranscribed_recording() && g_phone_cfg.sync_pending) {
                g_phone_cfg.sync_pending = 0u;
                g_phone_cfg_dirty        = 1u;
            }
            bt_ui_sync_refresh(dirty);
#endif
            if (dirty) {
                *dirty = 1;
            }
        }
    }
    return stop_rc;
}

static void probe_microsd_mount_only(int log_uart, uint32_t *out_sd_us, uint32_t *out_mnt_us)
{
    g_sd_mounted = 0;
    uint64_t t0 = us_timer_now();
    if (sd_init(&g_sd_card) != 0) {
        if (out_sd_us) *out_sd_us = (uint32_t)(us_timer_now() - t0);
        if (out_mnt_us) *out_mnt_us = 0u;
        if (log_uart) {
            uart0_puts("SD: NONE (sd_init failed)\n");
        }
        return;
    }
    uint64_t t1 = us_timer_now();
    if (out_sd_us) *out_sd_us = (uint32_t)(t1 - t0);

    g_sd_blkdev = sd_as_blkdev(&g_sd_card);
    apmem_invalidate_cache();
    if (exfat_mount(&g_exfat_vol, &g_sd_blkdev) != 0) {
        if (out_mnt_us) *out_mnt_us = (uint32_t)(us_timer_now() - t1);
        if (log_uart) {
            uart0_puts("SD: RAW (card ready, no exFAT partition)\n");
        }
        return;
    }
    if (out_mnt_us) *out_mnt_us = (uint32_t)(us_timer_now() - t1);
    g_sd_mounted        = 1;
    g_crash_write_tries = 0u;
    g_cpu1_crash_tries  = 0u;
    sweep_stale_xrec_temps();
}

static void probe_microsd_internal(int log_uart)
{
    probe_microsd_mount_only(log_uart, 0, 0);
    rescan_media_libraries();
    reload_files_and_sd_stats();
    if (log_uart && g_sd_mounted) {
        uart0_puts("SD: OK ");
        uart0_put_u32((uint32_t)g_ui.file_count);
        uart0_puts("f\n");
    }
}

static void prepend_saved_recording_fast(const char *saved_name, uint32_t rec_s,
                                         uint8_t rec_ch, uint32_t committed_bytes)
{
    if (g_browse_dir[0] != '\0') {
        apm_save_focus_sel();
        g_browse_dir[0]     = '\0';
        g_browse_root[0]    = '\0';
        g_browse_loose_only = 0u;
        g_ui.file_sel       = g_rec_file_sel;
        g_ui.file_scroll    = g_rec_file_scroll;
        reload_files_and_sd_stats();
        for (int i = 0; i < g_ui.file_count; i++) {
            char ed[MENU_DIR_CAP];
            entry_dir(i, ed, (int)sizeof(ed));
            if (!g_files[i].is_dir && str_eq_ci(ed, "/record") &&
                str_eq_ci(g_files[i].filename, saved_name)) {
                g_ui.last_file = g_files[i];
                update_loc_v2_cursor("/record", &g_ui.last_file, 0u, 0u, 0u);
                g_ui.has_last  = 1;
                break;
            }
        }
        return;
    }

    ui_file_entry_t nf = {0};
    copy_cstr(nf.filename, (int)sizeof(nf.filename), saved_name);
    nf.dt             = rtc_from_dos_timestamp(recorder_get_modified_timestamp());
    nf.duration_sec   = rec_s;
    nf.resume_sec     = 0u;
    nf.unplayed       = 1u;
    nf.has_transcript = 0u;
    nf.channels       = rec_ch ? rec_ch : 1u;
    nf.is_dir         = 0u;
    nf.in_record_dir  = 1u;
    nf.wav_probed     = 1u;
    nf.parent_hdr_idx = 0xFFu;

    /* Remove any pre-existing entry with the same name in /record */
    int existing = -1;
    for (int i = 0; i < g_ui.file_count; i++) {
        char ed[MENU_DIR_CAP];
        entry_dir(i, ed, (int)sizeof(ed));
        if (!g_files[i].is_dir && str_eq_ci(ed, "/record") &&
            str_eq_ci(g_files[i].filename, saved_name)) {
            existing = i;
            break;
        }
    }
    if (existing >= 0) {
        for (int i = existing; i + 1 < g_ui.file_count; i++) {
            g_files[i]     = g_files[i + 1];
            g_scan_locs[i] = g_scan_locs[i + 1];
        }
        g_ui.file_count--;
    }

    /* Insert at dt-descending position */
    int insert_at = 0;
    while (insert_at < g_ui.file_count &&
           openfw_files_entry_cmp_desc(&g_files[insert_at], &nf) <= 0) {
        insert_at++;
    }
    if (insert_at < MENU_MAX_FILES) {
        int shift_end = g_ui.file_count;
        if (shift_end >= MENU_MAX_FILES) {
            shift_end = MENU_MAX_FILES - 1;
        } else {
            g_ui.file_count++;
        }
        for (int i = shift_end; i > insert_at; i--) {
            g_files[i]     = g_files[i - 1];
            g_scan_locs[i] = g_scan_locs[i - 1];
        }
        uint32_t loc_bytes = (committed_bytes > 0u) ? committed_bytes : 44u;
        g_files[insert_at]     = nf;
        g_scan_locs[insert_at] = (wav_loc_t){
            .size              = loc_bytes,
            .valid_data_len    = loc_bytes,
            .cluster_and_flags = recorder_get_first_cluster() & 0x7FFFFFFFu,
        };
    }

    uint32_t used_mb = (committed_bytes + 0xFFFFFu) >> 20;
    if (g_sd_free_mb > used_mb) {
        g_sd_free_mb -= used_mb;
    } else {
        g_sd_free_mb = 0u;
    }
    g_ui.files           = g_files;
    g_ui.rec_count       = (uint16_t)g_ui.file_count;
    g_ui.rec_count_valid = 1u;
    g_ui.last_file       = nf;
    update_loc_v2_cursor("/record", &g_ui.last_file, 0u, 0u, 0u);
    g_ui.has_last        = 1;
    refresh_telemetry();
#if OPENFW_BT_HP
    if (existing < 0) {
        uint8_t c = (uint8_t)(g_record_unsynced_count & UNSYNCED_COUNT_MASK);
        if (c < 99u) {
            c++;
        }
        g_record_unsynced_count = (uint8_t)((g_record_unsynced_count & UNSYNCED_KNOWN_BIT) | c);
    }
    bt_ui_sync_refresh(0);
#endif
}

static int main_usb_audio_cfg_cb(int set, uint8_t cfg[4], int16_t *rms_x10, uint16_t *clips)
{
    if (set) {
        if (cfg[0] != 0xFFu) {
            recorder_set_dsp_profile((audio_dsp_profile_t)cfg[0]);
            g_ui.cfg.sound_mode = (uint8_t)recorder_get_dsp_profile();
            g_usb_cfg_dirty = 1;
        }
        if (cfg[1] != 0xFFu) {
            recorder_set_gain(cfg[1]);
            g_ui.cfg.mic_gain = recorder_get_gain();
            g_usb_cfg_dirty = 1;
        }
        if (cfg[2] != 0xFFu) {
            recorder_set_channels(cfg[2]);
            g_ui.cfg.channels = recorder_get_channels();
            g_usb_cfg_dirty = 1;
        }
        if (cfg[3] != 0xFFu) {
            recorder_set_vor((int)cfg[3]);
            g_ui.cfg.vor_enabled = (uint8_t)(recorder_get_vor() ? 1u : 0u);
            g_usb_cfg_dirty = 1;
        }
    }
    cfg[0] = (uint8_t)recorder_get_dsp_profile();
    cfg[1] = recorder_get_gain();
    cfg[2] = recorder_get_channels();
    cfg[3] = (uint8_t)(recorder_get_vor() ? 1u : 0u);
    if (rms_x10) *rms_x10 = recorder_get_rms_dbfs_x10();
    if (clips)   *clips   = (uint16_t)recorder_get_clip_events();
    return 0;
}

static int run_usb_msc_mode(int auto_mode)
{
    /* Recorder and USB MSC share g_openfw_mode_scratch on ARM; always stop any active recorder first. */
    (void)recorder_stop();
    apm_flush();
#if OPENFW_BT_HP
    if (g_bt_bg.active) {
        bt_bg_stop("usb");
    }
    g_bt_bg.active     = 0u;
    g_bt_bg.requested  = 0u;
    g_bt_bg.retry_at_ms = 0u;
    g_ui.bt_bg_syncing = 0u;
    g_ui.bt_bg_state   = UI_BT_BG_OFF;
    g_ui.bt_sync_pending = 0u;
    bt_shutdown_for_exit();   /* headphones/phone mode must not flush bonds while the host owns the card (§6.7) */
    bt_log_flush();           /* before the host owns the card: the sessions of this boot are in SD:/cassini/bt.log */
#endif
    sweep_stale_xrec_temps();
    if (g_cfg_dirty
#if OPENFW_BT_HP
        || g_phone_cfg_dirty
#endif
       ) {
        save_persisted_state();
    }
    keys_flush_events();
    g_ui_screen        = UI_SCR_USB;
    g_ui.usb_read_act  = 0u;
    g_ui.usb_write_act = 0u;
    g_usb_cfg_dirty    = 0;
    refresh_telemetry();
    ui_render_screen(UI_SCR_USB, &g_ui);

    usb_msc_set_diag_info((uint8_t)(g_sd_mounted ? 1u : 0u),
                          (uint8_t)(recorder_is_active() ? 1u : 0u),
                          recorder_get_gain());

    blkdev_t *msc_dev = g_sd_card.initialized ? &g_sd_blkdev : &g_null_blkdev;
    if (g_sd_mounted) {
        /* The clean unmount of the MSC boundary (AGENTS.md): the recorder is stopped and the settings are saved, so
         * the driver already cleared VolumeDirty and the host mounts a volume that reads "properly unmounted". This
         * repeats a clear that failed. A flag that was set at mount (the host left it) is not ours to clear. */
        (void)exfat_sync(&g_exfat_vol);
        (void)sd_flush(&g_sd_card);
        g_sd_mounted       = 0;
        g_libs_stats_valid = 0u;
        invalidate_exfat_vol();
    }
    if (usb_msc_start(msc_dev) != 0) {
        if (g_sd_card.initialized) {
            apmem_invalidate_cache();
            g_sd_mounted = (exfat_mount(&g_exfat_vol, &g_sd_blkdev) == 0) ? 1 : 0;
            if (!g_sd_mounted) {
                probe_microsd_internal(0);
            }
            rescan_media_libraries();
            reload_files_and_sd_stats();
        }
        keys_ignore_held();
        return 0;
    }
    if (g_sd_card.initialized) {
        usb_msc_enable_sd_async(&g_sd_card);
    }

    backlight_wake(millis());

    uint32_t last_ui         = millis();
#if OPENFW_UNATTENDED_DEV
    uint32_t vbus_miss       = 0u;
#else
    uint16_t last_frame      = 0u;
    uint32_t stale_ticks     = 0u;
    int      seen_sof        = 0;
#endif
    uint32_t prev_rxp        = 0u;
    uint32_t prev_txp        = 0u;
    uint32_t rd_blink_until  = 0u;
    uint32_t wr_blink_until  = 0u;
    uint32_t back_press_ms   = 0u;
    int      back_down       = 0;
    int      manual_exit     = 0;

    uint32_t last_render = 0u;
    while (1) {
        wdt_feed();
        for (int burst = 0; burst < 32; burst++) {
            usb_msc_poll();
        }

        uint32_t now = millis();
        int show_usb = ui_poll_power_button(UI_SCR_USB, &g_ui, now);
        key_event_t kev;
        if (!show_usb) {
            while (keys_pop_event(&kev)) {
                /* Screen is off (or power-off hold active): button presses are no-ops. */
            }
            back_down = 0;
        } else {
            while (keys_pop_event(&kev)) {
                if (kev.pressed) {
                    backlight_wake(kev.t_ms);
                }
                if (kev.key == KEY_BACK) {
                    if (kev.pressed) {
                        back_down = 1;
                        back_press_ms = kev.t_ms;
                    } else {
                        manual_exit = back_down && (int32_t)(kev.t_ms - back_press_ms) >= 600;
                        back_down = 0;
                        if (manual_exit) break;
                    }
                }
            }
            now = millis();
            if (keys_state(NULL) != KEY_BACK && !keys_event_pending()) back_down = 0;
            if (manual_exit || (back_down && (int32_t)(now - back_press_ms) >= 600)) {
                manual_exit = 1;
                break;
            }
        }

        if ((uint32_t)(now - last_ui) >= 100u) {
            last_ui = now;

#if OPENFW_UNATTENDED_DEV
            if (auto_mode) {
                if (!pmu_is_vbus_present()) {
                    vbus_miss++;
                    if (vbus_miss >= 30u) { /* >= 3.0 s debounce against transient PMU glitch */
                        break;
                    }
                } else {
                    vbus_miss = 0u;
                }
            }
#else
            if (auto_mode) {
                if (!pmu_is_vbus_present()) {
                    break;
                }
                uint16_t frame = usb_musb_frame();
                if (!seen_sof) {
                    if (frame != 0u) {
                        seen_sof    = 1;
                        last_frame  = frame;
                        stale_ticks = 0u;
                    }
                } else if (frame == last_frame) {
                    stale_ticks++;
                    if (stale_ticks >= 8u) { /* >= 800 ms without SOF */
                        break;
                    }
                } else {
                    last_frame  = frame;
                    stale_ticks = 0u;
                }
            }
#endif

            uint32_t rxp = 0u, txp = 0u;
            usb_msc_get_stats(&rxp, &txp);
            usb_msc_get_bytes(&g_ui.usb_rx_bytes, &g_ui.usb_tx_bytes);
            if (rxp > 0u || txp > 0u || now >= 3000u) {
                clear_boot_strikes_once();
            }
            if ((txp != prev_txp || rxp != prev_rxp) && !screen_manually_off()) {
                backlight_wake(now);
            }
            if (txp != prev_txp) {
                prev_txp       = txp;
                uint32_t dl    = now + 250u;
                rd_blink_until = dl ? dl : 1u;
            }
            if (rxp != prev_rxp) {
                prev_rxp       = rxp;
                uint32_t dl    = now + 250u;
                wr_blink_until = dl ? dl : 1u;
            }
            backlight_update();

            if (rd_blink_until != 0u && (int32_t)(now - rd_blink_until) >= 0) {
                rd_blink_until = 0u;
            }
            if (wr_blink_until != 0u && (int32_t)(now - wr_blink_until) >= 0) {
                wr_blink_until = 0u;
            }
            g_ui.usb_read_act  = (rd_blink_until != 0u) ? 1u : 0u;
            g_ui.usb_write_act = (wr_blink_until != 0u) ? 1u : 0u;
            uint32_t render_period = (g_ui.usb_read_act || g_ui.usb_write_act) ? 500u : 300u;
            if ((uint32_t)(now - last_render) >= render_period) {
                last_render = now;
                pmu_poll_charge_manage();
                refresh_telemetry();
                if (show_usb && !g_screen_off) {
                    ui_render_screen(UI_SCR_USB, &g_ui);
                }
            }
        }
#ifdef OPENFW_HOST_MMIO
        OPENFW_WFI();
#endif
    }

    keys_ignore_held();
    usb_msc_stop();
    (void)sd_flush(&g_sd_card);
    backlight_wake(millis());

    /* Remount exFAT because USB host may have written or deleted files;
     * if mount fails (e.g. card state changed), re-initialize SDIO cleanly. */
    if (g_sd_card.initialized) {
        apmem_invalidate_cache();
        g_sd_mounted = (exfat_mount(&g_exfat_vol, &g_sd_blkdev) == 0) ? 1 : 0;
        if (g_sd_mounted) {
            g_crash_write_tries = 0u;
            g_cpu1_crash_tries  = 0u;
        } else {
            probe_microsd_internal(0);
        }
    }
    if (g_usb_cfg_dirty && g_sd_mounted) {
        g_usb_cfg_dirty = 0;
        g_cfg_dirty    |= CFG_DIRTY_SETTINGS;
        (void)save_persisted_state();
    }
    g_vbus_cache_valid = 0;
    rescan_media_libraries();
    reload_files_and_sd_stats();
    return manual_exit;
}

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID && !(defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE) && \
    defined(OPENFW_BT_BENCH_IMAGE) && OPENFW_BT_BENCH_IMAGE
/* bt_port/bt_bench_fw.c: one-shot SD:/BTBENCH.RUN unattended phone-mode run (bench images only: make BT=1 BENCH=1;
 * bt_bench.h). A release BT=1 image never reads the file. */
#define OPENFW_BT_BENCH 1
#include "../bt_port/bt_bench.h"   /* headphones run hooks (bt_bench_hp_*) */
int  bt_bench_boot(exfat_vol_t *vol, int sd_mounted);
void bt_bench_begin(void);
int  bt_bench_tick(uint32_t now_ms);
int  bt_bench_end(exfat_vol_t *vol, int sd_mounted);
/* Player stage: the player blocks, so its UI tick drives the bench (stats, time limit); at the limit BACK is injected
 * once and the player returns (silicon 2026-11-25: the run outlived secs inside a 120 min recording). */
static uint8_t s_bench_back_sent;
static void bench_hp_play_tick(uint32_t now_ms)
{
    char p[4];
    (void)now_ms;   /* the player's loop-top time can be hundreds of ms old here: stats intervals use the clock */
    int a = bt_bench_hp_tick(millis(), p, (uint32_t)sizeof(p));
    if ((a & BT_BENCH_HP_ACT_EXIT) && !s_bench_back_sent) {
        s_bench_back_sent = 1u;
        openfw_log_puts("BENCH hp play: time limit, BACK\n");
        keys_inject(KEY_BACK, 1u);
        keys_inject(KEY_BACK, 0u);
    }
}
/* Phone-mode loop profile and the ui=0 knob (sync-throughput investigation, docs/BT_SYNC_THROUGHPUT.md). */
#define BT_PROF_T(v)         uint32_t v = (uint32_t)us_timer_now()
#define BT_PROF_ADD(slot, v) bt_bench_prof_add((slot), (uint32_t)us_timer_now() - (v))
#define BT_BENCH_UI_ON()     bt_bench_ui()
#else
#define OPENFW_BT_BENCH 0
#define BT_PROF_T(v)         do { } while (0)
#define BT_PROF_ADD(slot, v) do { } while (0)
#define BT_BENCH_UI_ON()     1
#endif

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID && !(defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE)
/* BT=1 phone mode: SSP numeric-comparison prompt on the BT screen (plan M4; bt_xrec_get_ui / bt_xrec_ssp_answer). */
#include "../bt_port/bt_xrec_bluedroid.h"
#define OPENFW_BT_PROMPT 1

static uint32_t g_bt_gate_seen;     /* bt_xrec_debug_t.ssp_gate_refused already shown */
static uint32_t g_bt_gate_toast_at; /* when "Pairing unavailable" went up (the XREC PIN toast waits 2.5 s) */
static uint8_t  g_bt_gate_toast;

static void bt_prompt_ui_update(uint32_t now)
{
    /* Plan M2.3: the window's SSP part was refused (no credited entropy / ROM key not replaced; reason logged). Also
     * when the gate was deferred to READY (window opened during bring-up, e.g. by the SD bench run). */
    bt_xrec_debug_t gate;
    bt_xrec_get_debug(&gate);
    if (gate.ssp_gate_refused != g_bt_gate_seen) {
        g_bt_gate_seen     = gate.ssp_gate_refused;
        g_bt_gate_toast    = 1u;
        g_bt_gate_toast_at = now;
        ui_show_toast(ui_tr_bt(UI_BT_STR_PAIR_UNAVAIL), UI_COL_AMBER, now, 2500u);
    } else if (g_bt_gate_toast && (uint32_t)(now - g_bt_gate_toast_at) >= 2500u) {
        g_bt_gate_toast = 0u;
    }
    bt_xrec_ui_t bu;
    bt_xrec_get_ui(&bu);
    if (bu.prompt && !screen_manually_off()) {
        backlight_wake(now); /* the value must stay readable for the whole prompt */
    }
    g_ui.bt_prompt   = bu.prompt;
    g_ui.bt_prompt_s = bu.prompt_s_left;
    g_ui.bt_bonded   = bu.bonded;
    g_ui.bt_window_s = bu.window_s_left;
    copy_cstr(g_ui.bt_digits, (int)sizeof(g_ui.bt_digits), bu.digits);
    if (bu.peer[0] == '\0') {
        g_ui.bt_peer[0] = '\0'; /* bind_bt shows the translated "Phone" */
    } else if (bu.prompt || bu.peer_is_name) {
        copy_cstr(g_ui.bt_peer, (int)sizeof(g_ui.bt_peer), bu.peer);
    } else {
        copy_cstr(g_ui.bt_peer, (int)sizeof(g_ui.bt_peer), &bu.peer[9]); /* "44:55:66": fits "Connected · %s" */
    }
}
#else
#define OPENFW_BT_PROMPT 0
#endif

#if OPENFW_BT_PHONE
/* Percent of a file transfer for the BT screen's bar (total 0 = unknown: 0). No 64-bit division. */
static uint8_t bt_xfer_pct(uint32_t done, uint32_t total)
{
    if (total == 0u) {
        return 0u;
    }
    if (done >= total) {
        return 100u;
    }
    uint32_t pct = (total > 0xFFFFFFFFu / 100u) ? done / (total / 100u) : (done * 100u) / total;
    return (uint8_t)((pct > 100u) ? 100u : pct);
}

static void run_bt_xrec_mode(void)
{
    int adopted_bg = 0;
#if OPENFW_BT_HP
    /* Adopt an already-running background phone session seamlessly without resetting RW-BT / RF clocks. */
    if (g_bt_bg.active) {
        bt_status_t st0;
        bt_xrec_get_status(&st0);
        if (st0.active) {
            adopted_bg         = 1;
            g_bt_bg.active     = 0u;
            g_bt_bg.requested  = 0u;
            g_ui.bt_bg_syncing = 0u;
            g_ui.bt_bg_state   = UI_BT_BG_OFF;
        } else {
            bt_bg_stop("stale bg");
        }
    }
#endif
    refresh_telemetry();
#if OPENFW_BT_HP
    if (!adopted_bg && bt_lowbatt_refuse_now(millis())) {
        backlight_wake(millis());
        return;                          /* toast "Low battery: BT off" on the screen we came from */
    }
#endif
    g_ui_screen   = UI_SCR_BT;
    crash_bc_update(UI_SCR_BT);
#if OPENFW_BT_HP && OPENFW_LOGS
    g_btlog_dirty = 1u;
#endif
    g_ui.bt_state = 0u;
    g_ui.bt_xfer_name[0] = '\0';
    g_ui.bt_xfer_done    = 0u;
    g_ui.bt_xfer_total   = 0u;
    g_ui.bt_pct          = 0u;
    copy_cstr(g_ui.bt_peer, (int)sizeof(g_ui.bt_peer), "Phone");
#if OPENFW_BT_PROMPT
    /* The previous session may have ended with a prompt or a window up (REC slide, bench time-up, BT stop): its digits
     * must not show while this one starts (mic collection, key generation, RF calibration: up to ~1.7 s). */
    g_ui.bt_prompt       = 0u;
    g_ui.bt_prompt_s     = 0u;
    g_ui.bt_bonded       = 0u;
    g_ui.bt_window_s     = 0u;
    g_ui.bt_digits[0]    = '\0';
    g_ui.bt_sync_pending = 0u;
#endif
    uint32_t last_ui     = 0u;
    uint32_t last_chg    = 0u;
#if OPENFW_BT_PROMPT
    uint32_t prev_ui_sig = bt_xrec_ui_sig();
#endif
    uint8_t  prev_acl    = 0u;
    uint8_t  prev_spp    = 0u;
#if OPENFW_BT_HP
    uint32_t seen_cwx_seq = 0u;
    uint32_t entry_fs_seq = 0u;
#endif
    if (adopted_bg) {
        bt_status_t st0;
        openfw_log_puts("BT bg sync adopted by phone screen\n");
        bt_xrec_get_status(&st0);
        if (st0.dev_name[0] != '\0') {
            copy_cstr(g_ui.bt_name, (int)sizeof(g_ui.bt_name), st0.dev_name);
        }
        prev_acl = st0.acl_connected;
        prev_spp = st0.spp_open;
        if (st0.xrec_auth && st0.xfer_active) {
            g_ui.bt_state = 2u;
            g_ui.bt_xfer_up = st0.xfer_upload;
            copy_cstr(g_ui.bt_xfer_name, (int)sizeof(g_ui.bt_xfer_name), st0.xfer_name);
            g_ui.bt_xfer_done  = st0.xfer_done;
            g_ui.bt_xfer_total = st0.xfer_total;
            g_ui.bt_pct = bt_xfer_pct(st0.xfer_done, st0.xfer_total);
        } else if (st0.xrec_auth || st0.spp_open || st0.acl_connected) {
            g_ui.bt_state = 1u;
        }
#if OPENFW_BT_HP
        {
            bt_xrec_sync_info_t si0;
            bt_xrec_get_sync_info(&si0);
            seen_cwx_seq = si0.cwx_seq;
            g_ui.bt_sync_pending = (si0.sync_seen && si0.sync_pending > 0u)
                                 ? (uint8_t)(si0.sync_pending > 99u ? 99u : si0.sync_pending)
                                 : 0u;
        }
#endif
#if OPENFW_BT_PROMPT
        bt_prompt_ui_update(millis());
#endif
    }
    ui_render_screen(UI_SCR_BT, &g_ui);
    backlight_wake(millis());

    if (!adopted_bg) {
        wdt_feed();
        (void)bt_rf_init_calibrated(0x53u, 32000000u);
        (void)bt_xrec_start(&g_exfat_vol, g_sd_mounted);
#if OPENFW_BT_BENCH
        bt_bench_begin(); /* SD:/BTBENCH.RUN run only (no-op otherwise): pairing schedule, autoconfirm */
#endif
    }
#if OPENFW_BT_PROMPT
    {
        /* Snapshot, not 0: a start that failed early ("no memory") keeps the previous session's counters. */
        bt_xrec_debug_t d0;
        bt_xrec_get_debug(&d0);
        g_bt_gate_seen = d0.ssp_gate_refused;
    }
    g_bt_gate_toast = 0u;
#endif

    uint32_t iter_rx     = 0u;
    uint32_t iter_tx     = 0u;
    uint8_t  cfg_save_deferred = 0u;   /* g_ui.cfg changed by XREC during a recording: saved after it */
    int      exit_by_back      = 0;
#if OPENFW_BT_HP
    {
        bt_xrec_sync_info_t si_entry;
        bt_xrec_get_sync_info(&si_entry);
        entry_fs_seq = si_entry.fs_seq;
    }
#endif
#if OPENFW_BT_HP
    int      lowbatt_exit = 0;
    uint8_t  rec_fs_dirty = 0u;
#endif
    /* Home consumed the opening ENTER edge. Keep subsequent queued taps. */
    while (1) {
        BT_PROF_T(pf_loop);
        wdt_feed();
        /* Recorder first (docs/BT_SYNC_SPEED_AND_RECORDING.md F1): the audio ring is drained before XREC runs (xrec_proto
         * reads the card for GETS / LS only while it stays drained, within a 5 ms budget and the rate cap), and again
         * right after any XREC work. */
        recorder_poll();
        if (!keys_read_rec_switch() && recorder_is_active() && recorder_has_error()) {
            int was_saving_err = recorder_is_saving();
            int had_file_err   = (recorder_get_filename()[0] != '\0');
            (void)recorder_stop();
#if OPENFW_BT_HP
            if (was_saving_err || had_file_err || recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u) {
                rec_fs_dirty = 1u;
                bt_xrec_clear_sync_done();
            }
#else
            (void)was_saving_err;
            (void)had_file_err;
#endif
        }
#if OPENFW_BT_HP
        bt_xrec_sync_info_t si_pre_bt;
        bt_xrec_get_sync_info(&si_pre_bt);
#endif
        int      rec_was_active_bt = recorder_is_active();
        uint32_t rec_seq_before_bt = recorder_get_session_seq();
        BT_PROF_T(pf_xrec);
        bt_xrec_poll();
        BT_PROF_ADD(BT_BENCH_PROF_XREC, pf_xrec);
#if OPENFW_BT_HP
        if ((rec_was_active_bt || recorder_get_session_seq() != rec_seq_before_bt) && !recorder_is_active()) {
            rec_fs_dirty = 1u;
            bt_xrec_sync_info_t si_post_bt;
            bt_xrec_get_sync_info(&si_post_bt);
            if (si_post_bt.sync_seq == si_pre_bt.sync_seq) {
                bt_xrec_clear_sync_done();
            }
        }
#else
        (void)rec_was_active_bt;
        (void)rec_seq_before_bt;
#endif
        BT_PROF_T(pf_rec);
        recorder_poll();
        if (!keys_read_rec_switch() && recorder_is_active() && recorder_has_error()) {
            int was_saving_err = recorder_is_saving();
            int had_file_err   = (recorder_get_filename()[0] != '\0');
            (void)recorder_stop();
#if OPENFW_BT_HP
            if (was_saving_err || had_file_err || recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u) {
                rec_fs_dirty = 1u;
                bt_xrec_clear_sync_done();
            }
#else
            (void)was_saving_err;
            (void)had_file_err;
#endif
        }
        BT_PROF_ADD(BT_BENCH_PROF_REC, pf_rec);

        /* Keep remote settings when the REC switch hands control to the menu. */
        if (
#if OPENFW_BT_BENCH
            !bt_bench_rec_cfg_held() && /* a bench recording's rec_* settings (BTBENCH.RUN) are never saved */
#endif
            (g_ui.cfg.mic_gain != recorder_get_gain() ||
             g_ui.cfg.sound_mode != (uint8_t)recorder_get_dsp_profile() ||
             g_ui.cfg.channels != recorder_get_channels() ||
             g_ui.cfg.vor_enabled != (uint8_t)recorder_get_vor())) {
            g_ui.cfg.mic_gain = recorder_get_gain();
            g_ui.cfg.sound_mode = (uint8_t)recorder_get_dsp_profile();
            g_ui.cfg.channels = recorder_get_channels();
            g_ui.cfg.vor_enabled = (uint8_t)recorder_get_vor();
            cfg_save_deferred = 1u;
        }
        /* F6 (docs/BT_SYNC_SPEED_AND_RECORDING.md): an XREC GAIN / DSP / VOR / CH during a recording applies live, but
         * the settings file is rewritten only once the recording stopped (the REC-stop path saves it too). */
        if (cfg_save_deferred && !recorder_is_active()) {
            cfg_save_deferred = 0u;
            save_persisted_state();
        }

        /* Sliding REC ON exits BT immediately so main loop starts recording */
        if (keys_read_rec_switch()) {
            backlight_wake(millis());
            break;
        }

        uint32_t now = millis();
        int show_bt = ui_poll_power_button(UI_SCR_BT, &g_ui, now);
        int bt_exit = 0;
        key_event_t kev;
        if (!show_bt) {
            while (keys_pop_event(&kev)) {
                /* Screen is off (or power-off hold active): button presses are no-ops. */
            }
        } else {
            while (keys_pop_event(&kev)) {
                if (kev.pressed) {
                    backlight_wake(kev.t_ms);
                    last_ui = 0u;        /* a key redraws at once, whatever the pacing (bt_ui_due) */
#if OPENFW_BT_PROMPT
                    /* A pairing prompt is up: ENTER accepts, BACK rejects (and does not leave BT mode); a key in its
                     * first 0.5 s (-2) or within 1 s after it ended by itself or was answered (-3) is swallowed. */
                    if ((kev.key == KEY_BACK || kev.key == KEY_ENTER) &&
                        bt_xrec_ssp_answer(kev.key == KEY_ENTER) != -1) {
                        last_ui = 0u;
                        continue;
                    }
#endif
                    if (kev.key == KEY_BACK) {
                        bt_exit = 1;
                        break;
                    } else if (kev.key == KEY_ENTER) {
                        bt_xrec_open_pairing(60000u);
#if OPENFW_BT_PROMPT
                        last_ui = 0u; /* M2.3 gate refusal -> "Pairing unavailable" (bt_prompt_ui_update) */
#endif
                    }
                }
            }
        }
        if (bt_exit) {
            exit_by_back = 1;
            break;
        }
#if OPENFW_BT_HP
        if (bt_lowbatt_poll(now)) {
            openfw_log_puts("BT phone mode left: low battery\n");
            lowbatt_exit = 1;            /* coordinated stop below (bt_xrec_stop = bt_shutdown, 2 s deadline) */
            break;
        }
#endif
#if OPENFW_BT_BENCH
        if (bt_bench_tick(now)) { /* bench time up: leave as if BACK was pressed */
            break;
        }
#endif
        BT_PROF_T(pf_ui);
#if OPENFW_BT_PROMPT
        {
            /* a pairing prompt appearing or ending, the window opening or closing, a gate refusal: redraw at once,
             * not at the next paced pass (up to 500 ms during a transfer) */
            uint32_t sig = bt_xrec_ui_sig();
            if (sig != prev_ui_sig) {
                prev_ui_sig = sig;
                last_ui = 0u;
            }
        }
#endif
        if ((uint32_t)(now - last_chg) >= BT_UI_PERIOD_MS || last_chg == 0u) {
            last_chg = now;                  /* charge management keeps its 150 ms tick whatever the screen does */
            pmu_poll_charge_manage();
            if (openfw_rec_lowbatt_check() && !keys_read_rec_switch() && recorder_is_active()) {
                int was_saving_lb = recorder_is_saving();
                int had_file_lb   = (recorder_get_filename()[0] != '\0');
                (void)recorder_stop();
#if OPENFW_BT_HP
                if (was_saving_lb || had_file_lb || recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u) {
                    rec_fs_dirty = 1u;
                    bt_xrec_clear_sync_done();
                }
#else
                (void)was_saving_lb;
                (void)had_file_lb;
#endif
                ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_LOW_BATTERY), UI_COL_AMBER, now, 2500u);
                backlight_wake(now);
                last_ui = 0u;
            }
        }
        /* UI block: every 150 ms, every 500 ms while a transfer is shown, at once after a key or a prompt / pairing
         * window change (openfw_bt_ui_pace.h); bench ui=0 skips it (charge management only) */
        if (BT_BENCH_UI_ON() && bt_ui_due(now, last_ui, g_ui.bt_state)) {
            last_ui = now;

            bt_status_t st;
            bt_xrec_get_status(&st);
#if OPENFW_BT_PROMPT
            bt_prompt_ui_update(now);
#endif
#if OPENFW_BT_HP
            {
                bt_xrec_sync_info_t si_ui;
                bt_xrec_get_sync_info(&si_ui);
                if (si_ui.last_peer_valid &&
                    (!g_phone_cfg.phone_valid ||
                     __builtin_memcmp(g_phone_cfg.phone_bda, si_ui.last_peer_bda, 6u) != 0)) {
                    g_phone_cfg.phone_valid = 1u;
                    for (int i = 0; i < 6; i++) {
                        g_phone_cfg.phone_bda[i] = si_ui.last_peer_bda[i];
                    }
                    g_phone_cfg_dirty = 1u;
                }
                if (si_ui.cwx_seq != seen_cwx_seq) {
                    seen_cwx_seq = si_ui.cwx_seq;
                    bt_bg_apply_cwx(si_ui.last_cwx_name, si_ui.last_cwx_state, 0);
                }
                g_ui.bt_sync_pending = (si_ui.sync_seen && si_ui.sync_pending > 0u)
                                     ? (uint8_t)(si_ui.sync_pending > 99u ? 99u : si_ui.sync_pending)
                                     : 0u;
            }
#endif

            if (st.dev_name[0] != '\0') {
                copy_cstr(g_ui.bt_name, (int)sizeof(g_ui.bt_name), st.dev_name);
            }

            if (st.acl_connected != prev_acl || st.spp_open != prev_spp) {
                prev_acl = st.acl_connected;
                prev_spp = st.spp_open;
                if (!screen_manually_off()) {
                    backlight_wake(now);
                }
            }
            backlight_update();
#if !OPENFW_UNATTENDED_DEV
            if (st.pair_active ||
#if OPENFW_BT_PROMPT
                g_ui.bt_prompt ||
#endif
                st.acl_connected || st.spp_open || st.xfer_active) {
                g_poweroff_activity_ms = now;
            } else {
                auto_poweroff_poll(UI_SCR_BT, recorder_is_active(), OPENFW_BT_BENCH);
            }
#endif

            if (st.xrec_auth && st.xfer_active) {
                /* a real file transfer (xrec_get_xfer): held ~2 s after its last chunk, so bursts do not flicker */
                g_ui.bt_state = 2u;
                g_ui.bt_xfer_up = st.xfer_upload;
                copy_cstr(g_ui.bt_xfer_name, (int)sizeof(g_ui.bt_xfer_name), st.xfer_name);
                g_ui.bt_xfer_done  = st.xfer_done;
                g_ui.bt_xfer_total = st.xfer_total;
                g_ui.bt_pct = bt_xfer_pct(st.xfer_done, st.xfer_total);
            } else if (st.xrec_auth || st.spp_open || st.acl_connected) {
                g_ui.bt_state = 1u;
            } else {
                g_ui.bt_state = 0u;
            }

#if OPENFW_BT_PROMPT
            if (g_ui.bt_prompt) {
                g_ui.toast_msg[0] = '\0'; /* the prompt's own digits only: no XREC PIN toast over them */
            } else if (g_bt_gate_toast) {
                (void)ui_poll_toast_expire(now); /* "Pairing unavailable" first, then the XREC PIN (if any) */
            } else
#endif
            if (st.pair_active && st.pair_pin[0] != '\0') {
                char pmsg[24];
                int p = 0;
                append_str(pmsg, &p, (int)sizeof(pmsg), "PIN ");
                append_str(pmsg, &p, (int)sizeof(pmsg), st.pair_pin);
                pmsg[p] = '\0';
                ui_show_toast(pmsg, UI_COL_CYAN, now, 300u);
            } else {
                (void)ui_poll_toast_expire(now);
            }

            refresh_telemetry();
            if (bt_ui_render_ok(show_bt, g_screen_off != SCREEN_AWAKE, g_fade_out_reason != SCREEN_AWAKE)) {
                ui_render_screen(UI_SCR_BT, &g_ui);
            }
        }
        BT_PROF_ADD(BT_BENCH_PROF_UI, pf_ui);

        /* Sleep via WFI when idle (woken immediately by RW-BT IRQ or 1 ms SysTick) */
        if (keys_event_pending()) {
            /* a key to handle: loop at once */
        } else if (recorder_is_active()) {
            /* F1d: while recording, one tick (or a BT wake-up) per pass instead of spinning: the ring holds 384 ms
             * (stereo) / 896 ms (mono), the GETS pump is paced anyway (F1b), and the CPU is left to the BT tasks */
            OPENFW_TASK_WAIT();
        } else {
            bt_status_t cur_st;
            bt_xrec_get_status(&cur_st);
            if (cur_st.rx_acl_pkts == iter_rx && cur_st.tx_acl_pkts == iter_tx) {
                BT_PROF_T(pf_wait);
                OPENFW_TASK_WAIT();
                BT_PROF_ADD(BT_BENCH_PROF_WAIT, pf_wait);
            } else {
                iter_rx = cur_st.rx_acl_pkts;
                iter_tx = cur_st.tx_acl_pkts;
            }
        }
        BT_PROF_ADD(BT_BENCH_PROF_LOOP, pf_loop);
    }

#if OPENFW_BT_BENCH
    bt_bench_loop_exit();                /* the sampler reads Bluedroid state: stopped before the stack goes */
#endif
    keys_ignore_held();
    if (recorder_is_active()) {
        int was_saving_exit = recorder_is_saving();
        int had_file_exit   = (recorder_get_filename()[0] != '\0');
        (void)recorder_stop();
#if OPENFW_BT_HP
        if (was_saving_exit || had_file_exit || recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u) {
            rec_fs_dirty = 1u;
            bt_xrec_clear_sync_done();
        }
#else
        (void)was_saving_exit;
        (void)had_file_exit;
#endif
    }
#if OPENFW_BT_HP
    {
        bt_status_t st_end;
        bt_xrec_debug_t dbg_end;
        bt_xrec_sync_info_t si;
        bt_xrec_get_status(&st_end);
        bt_xrec_get_debug(&dbg_end);
        bt_xrec_get_sync_info(&si);
        if (si.last_peer_valid &&
            (!g_phone_cfg.phone_valid ||
             __builtin_memcmp(g_phone_cfg.phone_bda, si.last_peer_bda, 6u) != 0)) {
            g_phone_cfg.phone_valid = 1u;
            for (int i = 0; i < 6; i++) {
                g_phone_cfg.phone_bda[i] = si.last_peer_bda[i];
            }
            g_phone_cfg_dirty = 1u;
        }
        if (si.sync_seen && si.sync_pending == 0u && g_phone_cfg.sync_pending) {
            g_phone_cfg.sync_pending = 0u;
            g_phone_cfg_dirty        = 1u;
        }
        if ((si.fs_seq != entry_fs_seq || rec_fs_dirty) && !recorder_is_active()) {
            reload_files_and_sd_stats();
            rec_fs_dirty = 0u;
            entry_fs_seq = si.fs_seq;
        }
        int work_left = st_end.spp_open || st_end.xfer_active ||
                        (si.sync_seen ? (si.sync_pending > 0u)
                                      : (g_phone_cfg.sync_pending || has_untranscribed_recording()));
        if (exit_by_back && !lowbatt_exit && g_phone_cfg.auto_sync && !recorder_is_active() &&
            st_end.active && dbg_end.state == BT_XREC_ST_READY &&
            !st_end.pair_active && !g_ui.bt_prompt && work_left) {
            uint32_t end_ms = millis();
            g_bt_bg.active             = 1u;
            g_bt_bg.requested          = 0u;
            g_bt_bg.suppress_until_rec = 0u;
            g_bt_bg.slow_off           = 0u;
            g_bt_bg.rec_reprobe        = 0u;
            g_bt_bg.fault_retries      = 0u;
            g_bt_bg.idle_retries       = 0u;
            g_bt_bg.retry_at_ms        = 0u;
            if (!adopted_bg) {
                g_bt_bg.start_ms       = end_ms;
                g_bt_bg.pokes          = 0u;
                g_bt_bg.poke_ms        = 0u;
                g_bt_bg.ever_connected = (st_end.xrec_auth || si.sync_seen || si.cwx_seq > 0u) ? 1u : 0u;
            } else if (st_end.xrec_auth || si.sync_seen || si.cwx_seq > 0u) {
                g_bt_bg.ever_connected = 1u;
            }
            if (g_bt_bg.ever_connected) {
                g_bt_bg.no_phone_ms = 0u;
            }
            g_bt_bg.disc_rearms        = 0u;
            g_bt_bg.poke_busy_retries  = 0u;
            g_bt_bg.xfer_incomplete = openfw_bt_bg_xfer_incomplete(st_end.xfer_active, st_end.xfer_upload,
                                                                   st_end.xfer_done, st_end.xfer_total);
            g_bt_bg.sync_idle.timing = 0u;
            g_bt_bg.poke_on_disc     = (st_end.spp_open && !si.sync_seen) ? 1u : 0u;
            g_bt_bg.poke_armed       = (!st_end.spp_open && work_left) ? 1u : 0u;
            if (g_bt_bg.poke_armed) {
                g_bt_bg.pokes         = 0u;
                g_bt_bg.poke_ms       = 0u;
                g_bt_bg.poke_ready_ms = bt_bg_deadline(end_ms, BT_BG_DISC_POKE_DELAY_MS);
            } else {
                g_bt_bg.poke_ready_ms = 0u;
            }
            g_bt_bg.ready_ms         = end_ms ? end_ms : 1u;
            g_bt_bg.last_conn_ms     = end_ms;
            g_bt_bg.last_disc_ms     = end_ms;
            g_bt_bg.was_spp_open     = st_end.spp_open;
            g_bt_bg.seen_cwx_seq     = si.cwx_seq;
            g_bt_bg.seen_fs_seq      = si.fs_seq;
            if (cfg_save_deferred || g_phone_cfg_dirty) {
                save_persisted_state();
            }
            bt_ui_sync_refresh(0);
            g_ui.toast_msg[0] = '\0';
            backlight_wake(end_ms);
            openfw_log_puts("BT bg sync handed back on exit\n");
            return;
        }
    }
#endif
    if (cfg_save_deferred
#if OPENFW_BT_HP
        || g_phone_cfg_dirty
#endif
       ) {
        save_persisted_state();                 /* settings an XREC command changed during the recording */
    }
    bt_xrec_stop();
    g_ui.toast_msg[0] = '\0';
#if OPENFW_BT_HP
    bt_log_flush();
    if (lowbatt_exit) {
        ui_show_toast(ui_tr_bt(UI_BT_STR_LOWBATT_BT_OFF), UI_COL_AMBER, millis(), 2500u);
    }
#endif
    backlight_wake(millis());
    reload_files_and_sd_stats();
#if OPENFW_BT_HP
    if (exit_by_back && !lowbatt_exit) {
        bt_bg_rearm_if_needed();
    }
#else
    (void)adopted_bg;
    (void)exit_by_back;
#endif
}
#else
/* BT=0 / HCI probe image: the Bluetooth tile only says so. */
static void run_bt_unavailable(void)
{
    ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_NO_BT), UI_COL_AMBER, millis(), 2000u);
}
#endif

/* Settings > Headset button test (diagnostic, see hsprobe.c). Modal. */
#if OPENFW_LOGS
static int hsprobe_poll_cb(uint32_t now_ms)
{
    BT_HP_POLL(); /* BT=1: a headphones session left running keeps being driven during the 30 s probe */
    int show = ui_poll_power_button(UI_SCR_HSPROBE, &g_ui, now_ms);
    /* Key scanning is paused during the probe, so keep the idle timer fresh
     * (but never cancel a manual POWER sleep or its fade-out). */
    if (g_screen_off == SCREEN_AWAKE && g_fade_out_reason == SCREEN_AWAKE) {
        backlight_note_activity(now_ms);
    }
    backlight_update();
    return show;
}

static void hsprobe_render_cb(uint8_t secs_left, uint8_t phase, uint8_t prompt, int8_t plug)
{
    g_ui.hsp_secs_left = secs_left;
    g_ui.hsp_phase     = phase;
    g_ui.hsp_prompt    = prompt;
    g_ui.hsp_plug      = plug;
    if (!g_screen_off && g_ui_screen != UI_SCR_POWER) {
        g_ui_screen = UI_SCR_HSPROBE;
        ui_render_screen(UI_SCR_HSPROBE, &g_ui);
    }
}

static void run_headset_probe(uint32_t now_ms)
{
#if OPENFW_BT_HP
    if (g_bt_bg.active) {
        bt_bg_stop("hsprobe");
    }
#endif
    if (!g_fg_rec_active && recorder_is_active()) {
        (void)stop_and_reload_bg_rec(0);
    }
    hsprobe_ctx_t ctx;
    ctx.vol        = &g_exfat_vol;
    ctx.sd_mounted = g_sd_mounted;
    ctx.poll       = hsprobe_poll_cb;
    ctx.render     = hsprobe_render_cb;

    g_ui.toast_msg[0] = '\0';
    backlight_wake(now_ms);
    hsprobe_render_cb((uint8_t)(HSP_T_END / 1000u), 1u, 0u, (int8_t)keys_read_hp_detect());
    int rc = hsprobe_run(&ctx);
    if (rc == HSP_RC_SAVED) {
        (void)sd_flush(&g_sd_card);
    }
    keys_ignore_held();
    refresh_telemetry();
    backlight_wake(millis());
#if OPENFW_BT_HP
    if (!keys_read_rec_switch()) {
        bt_bg_rearm_if_needed();
    }
#endif
    /* TODO(i18n): probe toasts are English-only */
    switch (rc) {
    case HSP_RC_SAVED:
        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_HSP_SAVED), UI_COL_GREEN, millis(), 3000u);
        break;
    case HSP_RC_NO_SD:
        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_HSP_NO_SD), UI_COL_RED, millis(), 3000u);
        break;
    case HSP_RC_BUSY:
        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_HSP_BUSY), UI_COL_AMBER, millis(), 2000u);
        break;
    default:
        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_SAVE_FAILED), UI_COL_RED, millis(), 3000u);
        break;
    }
}
#endif

#if OPENFW_BT_HP
/* ======================== Bluetooth: mode choice and headphones (BT=1; docs/BT_A2DP_DESIGN.md §9) ==================
 * Text from include/openfw_i18n_bt.h (18 languages). The screens reuse the Settings layout through UI_SCR_LIST. The
 * headphones session keeps running in the background when the screen is left (the player streams to it); the
 * home loop and the player poll it. */
enum { HPR_POWER = 0, HPR_STATUS, HPR_DISCONNECT, HPR_SEARCH, HPR_FORGET, HPR_DEV };

static uint8_t g_hp_row_kind[UI_LIST_ROWS];
static uint8_t g_hp_row_arg[UI_LIST_ROWS];
static uint32_t g_hp_msg_seen;

static void hp_addr_text(char *out, int cap, const uint8_t b[6])
{
    static const char hx[] = "0123456789ABCDEF";
    int o = 0;
    for (int i = 0; i < 6 && o + 3 < cap; i++) {
        out[o++] = hx[b[i] >> 4];
        out[o++] = hx[b[i] & 0xFu];
        if (i < 5) {
            out[o++] = ':';
        }
    }
    out[o] = '\0';
}

static void hp_u32_text(char *out, int *p, int cap, uint32_t v)
{
    char b[10];
    int n = 0;
    do {
        b[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v && n < 10);
    while (n > 0 && *p < cap - 1) {
        out[(*p)++] = b[--n];
    }
    out[*p] = '\0';
}

static const char *hp_msg_text(uint8_t msg)
{
    uint8_t lang = g_ui.cfg.lang;
    switch (msg) {
    case BT_HP_MSG_SCAN_DONE:           return ui_tr_bt_lang(lang, UI_BT_STR_SEARCH_DONE);
    case BT_HP_MSG_SCAN_FAIL:           return ui_tr_bt_lang(lang, UI_BT_STR_SEARCH_FAILED);
    case BT_HP_MSG_PAIRED:              return ui_tr_bt_lang(lang, UI_BT_STR_BONDED);
    case BT_HP_MSG_PAIR_FAIL:           return ui_tr_bt_lang(lang, UI_BT_STR_PAIR_FAILED);
    case BT_HP_MSG_PAIR_REFUSED:        return ui_tr_bt_lang(lang, UI_BT_STR_PAIR_REFUSED);
    case BT_HP_MSG_CONNECTED:           return ui_tr_bt_lang(lang, UI_BT_STR_HP_CONNECTED);
    case BT_HP_MSG_CONNECT_FAIL:        return ui_tr_bt_lang(lang, UI_BT_STR_CONNECT_FAILED);
    case BT_HP_MSG_DISCONNECTED:        return ui_tr_bt_lang(lang, UI_BT_STR_HP_DISCONNECTED);
    case BT_HP_MSG_RECONNECTING:        return ui_tr_bt_lang(lang, UI_BT_STR_RECONNECTING);
    case BT_HP_MSG_FORGOTTEN:           return ui_tr_bt_lang(lang, UI_BT_STR_HP_FORGOTTEN);
    case BT_HP_MSG_PAIRING_UNAVAILABLE: return ui_tr_bt_lang(lang, UI_BT_STR_PAIR_UNAVAIL);
    case BT_HP_MSG_STALLED:             return ui_tr_bt_lang(lang, UI_BT_STR_LINK_STALLED_RECONN);
    case BT_HP_MSG_START_FAILED:        return ui_tr_bt_lang(lang, UI_BT_STR_HP_NOT_READY);
    case BT_HP_MSG_UNSUPPORTED:         return ui_tr_bt_lang(lang, UI_BT_STR_NOT_IN_BUILD);
    case BT_HP_MSG_PAIR_AGAIN:          return ui_tr_bt_lang(lang, UI_BT_STR_HP_PAIR_AGAIN);
    default:                            return "";
    }
}

/* Fill the list model from the session; keeps the selection on the same kind of row. */
static void hp_build(const bt_hp_ui_t *u)
{
    uint8_t sel_kind = g_ui.list_sel < g_ui.list_n ? g_hp_row_kind[g_ui.list_sel] : HPR_POWER;
    uint8_t sel_arg = g_ui.list_sel < g_ui.list_n ? g_hp_row_arg[g_ui.list_sel] : 0u;
    int n = 0;
    int active = u->state == BT_HP_ST_UP || u->state == BT_HP_ST_CONFIG || u->state == BT_HP_ST_READY;
    uint8_t lang = g_ui.cfg.lang;
    copy_cstr(g_ui.list_title, (int)sizeof(g_ui.list_title), ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES));
    g_ui.list_sub[0] = '\0';
#define HP_ROW(kind, arg, lbl, val, col)                                                                          \
    do {                                                                                                          \
        if (n < UI_LIST_ROWS) {                                                                                   \
            g_hp_row_kind[n] = (kind);                                                                            \
            g_hp_row_arg[n] = (uint8_t)(arg);                                                                     \
            copy_cstr(g_ui.list_lbl[n], (int)sizeof(g_ui.list_lbl[n]), (lbl));                                    \
            copy_cstr(g_ui.list_val[n], (int)sizeof(g_ui.list_val[n]), (val));                                    \
            g_ui.list_val_col[n] = (uint8_t)(col);                                                                \
            n++;                                                                                                  \
        }                                                                                                         \
    } while (0)
    HP_ROW(HPR_POWER, 0, ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES), ui_tr_lang(lang, active ? UI_STR_ON : UI_STR_OFF), active ? 2 : 0);
    char lbl[32], val[16];
    int p = 0;
    if (active && u->state != BT_HP_ST_READY) {
        HP_ROW(HPR_STATUS, 0, ui_tr_bt_lang(lang, UI_BT_STR_STARTING), "", 1);
    } else if (u->link == BT_HP_LINK_OPEN || u->link == BT_HP_LINK_STARTED) {
        copy_cstr(lbl, (int)sizeof(lbl), u->target_name[0] ? u->target_name : ui_tr_bt_lang(lang, UI_BT_STR_HEADPHONES));
        p = 0;
        val[0] = '\0';
#if OPENFW_BT_BENCH
        if (u->rate) {      /* bench images: sample rate and SBC bitpool ("44.1k bp53") */
            hp_u32_text(val, &p, (int)sizeof(val), u->rate / 1000u);
            append_str(val, &p, (int)sizeof(val), u->rate == 44100u ? ".1k bp" : "k bp");
            hp_u32_text(val, &p, (int)sizeof(val), u->bp_max);
        }
#else
        (void)p;
        copy_cstr(val, (int)sizeof(val), "\xE2\x9C\x93");   /* connected: the row is for the headset's name */
#endif
        HP_ROW(HPR_STATUS, 0, lbl, val, 2);
        HP_ROW(HPR_DISCONNECT, 0, ui_tr_bt_lang(lang, UI_BT_STR_DISCONNECT), "", 0);
    } else if (u->link == BT_HP_LINK_CONNECTING) {
        HP_ROW(HPR_STATUS, 0, ui_tr_bt_lang(lang, u->pairing ? UI_BT_STR_PAIRING : UI_BT_STR_CONNECTING), "", 3);
    } else if (u->link == BT_HP_LINK_STALLED) {
        HP_ROW(HPR_STATUS, 0, ui_tr_bt_lang(lang, UI_BT_STR_LINK_STALLED), "", 3);
    } else if (u->reconnecting && u->has_last) {
        p = 0;
        val[0] = '\0';
        hp_u32_text(val, &p, (int)sizeof(val), u->reconnect_s);
        append_str(val, &p, (int)sizeof(val), " s");
        HP_ROW(HPR_STATUS, 0, ui_tr_bt_lang(lang, UI_BT_STR_RECONNECTING), val, 3);
    } else if (active) {
        HP_ROW(HPR_STATUS, 0, ui_tr_bt_lang(lang, UI_BT_STR_NOT_CONNECTED), "", 0);
    }
    int can_pick = u->state == BT_HP_ST_READY && u->link == BT_HP_LINK_NONE;
    if (can_pick || (u->state == BT_HP_ST_READY && u->link == BT_HP_LINK_OPEN)) {
        val[0] = '\0';
        if (u->scanning) {
            p = 0;
            hp_u32_text(val, &p, (int)sizeof(val), u->scan_s_left);
            append_str(val, &p, (int)sizeof(val), " s");
        }
        HP_ROW(HPR_SEARCH, u->scanning, ui_tr_bt_lang(lang, u->scanning ? UI_BT_STR_SEARCHING : UI_BT_STR_SEARCH), val, 1);
    }
    if (u->has_last && u->state == BT_HP_ST_READY) {   /* the bond is removed by the running stack (STEP10 C8) */
        p = 0;
        lbl[0] = '\0';
        append_str(lbl, &p, (int)sizeof(lbl), ui_tr_bt_lang(lang, UI_BT_STR_FORGET_PREFIX));
        if (u->last_name[0]) {
            append_str(lbl, &p, (int)sizeof(lbl), u->last_name);
        } else {
            char a[20];
            hp_addr_text(a, (int)sizeof(a), u->last);
            append_str(lbl, &p, (int)sizeof(lbl), a);
        }
        HP_ROW(HPR_FORGET, 0, lbl, "", 0);
    }
    for (uint32_t i = 0u; can_pick && i < u->n_found; i++) {
        const bt_hp_found_t *f = &u->found[i];
        if (f->named) {
            copy_cstr(lbl, (int)sizeof(lbl), f->name);
        } else {
            hp_addr_text(lbl, (int)sizeof(lbl), f->bda);
        }
        p = 0;
        val[0] = '\0';
        if (f->has_rssi) {
            append_str(val, &p, (int)sizeof(val), "-");
            hp_u32_text(val, &p, (int)sizeof(val), (uint32_t)(f->rssi < 0 ? -f->rssi : f->rssi));
            append_str(val, &p, (int)sizeof(val), " dBm");
        } else {
            append_str(val, &p, (int)sizeof(val), ui_tr_bt_lang(lang, f->is_audio ? UI_BT_STR_AUDIO : UI_BT_STR_OTHER));
        }
        HP_ROW(HPR_DEV, i, lbl, val, f->is_audio ? 1 : 0);
    }
#undef HP_ROW
    g_ui.list_n = (uint8_t)n;
    int sel = 0;
    for (int i = 0; i < n; i++) {
        if (g_hp_row_kind[i] == sel_kind && (sel_kind != HPR_DEV || g_hp_row_arg[i] == sel_arg)) {
            sel = i;
            break;
        }
    }
    g_ui.list_sel = (uint8_t)sel;
    if (g_ui.list_sel < g_ui.list_scroll) {
        g_ui.list_scroll = g_ui.list_sel;
    } else if (g_ui.list_sel >= g_ui.list_scroll + 3u) {
        g_ui.list_scroll = (uint8_t)(g_ui.list_sel - 2u);
    }
    if (g_ui.list_scroll + 3u > g_ui.list_n) {
        g_ui.list_scroll = g_ui.list_n > 3u ? (uint8_t)(g_ui.list_n - 3u) : 0u;
    }
    const char *foot = ui_tr_bt_lang(lang, UI_BT_STR_HP_FOOT);
    if (u->state == BT_HP_ST_FAULTED) {
        foot = ui_tr_bt_lang(lang, UI_BT_STR_BT_FAULT);
    } else if (u->msg != BT_HP_MSG_NONE && u->msg_seq != 0u) {
        foot = hp_msg_text(u->msg);
    }
    if (g_hp_row_kind[g_ui.list_sel] == HPR_SEARCH && u->state == BT_HP_ST_READY && !u->scanning) {
        foot = ui_tr_bt_lang(lang, UI_BT_STR_HP_PAIR_HINT);
    }
    copy_cstr(g_ui.list_foot, (int)sizeof(g_ui.list_foot), foot);
}

/* The session changes the output mode itself (a new pairing -> Headphones, Forget -> Speaker; bt_hp_bluedroid.c
 * on_auth / bt_hp_forget, saved in SD:/bt_hp_cfg.bin): follow it in the Settings row and in audio_out. */
static void hp_out_mode_sync(void)
{
    uint8_t mode = bt_hp_out_mode();
    if (mode != g_ui.bt_out_mode) {
        g_ui.bt_out_mode = mode;
        aout_set_mode((aout_mode_t)mode);
    }
}

static int hp_start_session(void)
{
    if (bt_hp_active()) {
        return 0;
    }
    if (bt_lowbatt_refuse_now(millis())) {
        return -1;
    }
    if (g_bt_bg.active) {
        bt_bg_stop("headphones");
    }
    g_bt_bg.requested = 0u;
#if OPENFW_LOGS
    g_btlog_dirty     = 1u;
#endif
    if (!bt_xrec_plat_start_allowed()) {
        ui_show_toast(ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_BT_FAULT), UI_COL_AMBER, millis(), 2500u);
        return -1;
    }
    wdt_feed();
    (void)bt_rf_init_calibrated(0x53u, 32000000u);
    int rc = bt_hp_start(&g_exfat_vol, g_sd_mounted);
    if (rc != 0) {
        ui_show_toast(ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_HP_NOT_READY), UI_COL_AMBER, millis(), 2500u);
    }
    return rc;
}

static void hp_act(uint8_t kind, uint8_t arg)
{
    switch (kind) {
    case HPR_POWER:
        if (bt_hp_active()) {
            (void)bt_hp_stop();
            g_hp_idle_since_ms = 0u;
            bt_ui_sync_refresh(0);
        } else {
            (void)hp_start_session();
        }
        break;
    case HPR_STATUS:
        if (bt_hp_active()) {
            bt_hp_ui_t u;
            bt_hp_get_ui(&u);
            if (u.state == BT_HP_ST_READY && u.link == BT_HP_LINK_NONE && u.has_last) {
                (void)bt_hp_connect_addr(u.last, 0);
            }
        }
        break;
    case HPR_DISCONNECT:
        (void)bt_hp_disconnect();
        break;
    case HPR_SEARCH:
        if (arg) {
            bt_hp_scan_cancel();
        } else {
            (void)bt_hp_scan(BT_HP_SCAN_SECS_DEF);
        }
        break;
    case HPR_FORGET:
        (void)bt_hp_forget();
        break;
    case HPR_DEV:
        (void)bt_hp_pick(arg, 1);   /* pairing window for this device only (design §6.3) */
        break;
    default:
        break;
    }
}

/* The headphones screen. bench != 0: SD:/BTBENCH.RUN mode=hp (bt_bench_hp_tick drives the session). */
static void run_bt_hp_screen(int bench)
{
    (void)bench;                       /* release images: no bench run */
    g_ui_screen     = UI_SCR_LIST;
    ui_model_nav(&g_ui, UI_NAV_FORWARD); /* Bluetooth choice -> Headphones: same layout, push the new page */
    g_ui.list_sel   = 0u;
    g_ui.list_scroll = 0u;
    g_ui.list_n     = 0u;
    backlight_wake(millis());
    refresh_telemetry();
#if OPENFW_BT_BENCH
    if (bench) {
        bt_bench_hp_prepare();
        (void)hp_start_session();
        bt_bench_hp_begin();
    }
#endif
    bt_hp_ui_t u;
    bt_hp_get_ui(&u);
    hp_build(&u);
    g_hp_msg_seen = u.msg_seq;
    uint32_t last_ui = 0u;
    for (;;) {
        wdt_feed();
        bt_hp_poll();
        recorder_poll();
        if (!keys_read_rec_switch() && recorder_is_active() && recorder_has_error()) {
            int rec_dirty = 0;
            (void)stop_and_reload_bg_rec(&rec_dirty);
            if (rec_dirty) {
                last_ui = 0u;
            }
        }
        if (keys_read_rec_switch()) {
            backlight_wake(millis());
            break;
        }
        uint32_t now = millis();
        if (g_bt_bg.active) {
            int bg_dirty = 0;
            bt_bg_poll(now, recorder_is_active(), 0, bench, &bg_dirty);
            if (bg_dirty) {
                last_ui = 0u;
            }
        }
        if (bt_lowbatt_service(now)) {
            last_ui = 0u;
        }
        int show = ui_poll_power_button(UI_SCR_LIST, &g_ui, now);
        int leave = 0;
        key_event_t kev;
        while (keys_pop_event(&kev)) {
            if (!show || !kev.pressed) {
                continue;
            }
            backlight_wake(kev.t_ms);
            if (kev.key == KEY_BACK) {
                leave = 1;
                break;
            } else if (kev.key == KEY_LEFT && g_ui.list_sel > 0u) {
                g_ui.list_sel--;
            } else if (kev.key == KEY_RIGHT && g_ui.list_sel + 1u < g_ui.list_n) {
                g_ui.list_sel++;
            } else if (kev.key == KEY_ENTER && g_ui.list_sel < g_ui.list_n) {
                hp_act(g_hp_row_kind[g_ui.list_sel], g_hp_row_arg[g_ui.list_sel]);
            }
            if (g_ui.list_sel < g_ui.list_scroll) {
                g_ui.list_scroll = g_ui.list_sel;
            } else if (g_ui.list_sel >= g_ui.list_scroll + 3u) {
                g_ui.list_scroll = (uint8_t)(g_ui.list_sel - 2u);
            }
            last_ui = 0u;
        }
        if (leave) {
            break;
        }
#if OPENFW_BT_BENCH
        if (bench) {
            char path[BT_BENCH_HP_FILE_MAX + 1u];
            int a = bt_bench_hp_tick(now, path, (uint32_t)sizeof(path));
            if (a & BT_BENCH_HP_ACT_PLAY) {
                /* player stage: hp_file, or the first recording of the list */
                char dir[MENU_DIR_CAP];
                const char *name = NULL;
                if (path[0] != '\0') {
                    int cut = 0;
                    for (int i = 0; path[i] != '\0'; i++) {
                        if (path[i] == '/') {
                            cut = i;
                        }
                    }
                    int k = 0;
                    for (; k < cut && k < (int)sizeof(dir) - 1; k++) {
                        dir[k] = path[k];
                    }
                    dir[k] = '\0';
                    if (k == 0) {
                        dir[0] = '/';
                        dir[1] = '\0';
                    }
                    name = &path[cut + 1];
                } else {
                    for (int i = 0; i < g_ui.file_count && name == NULL; i++) {
                        if (!g_files[i].is_dir && !g_files[i].is_header && g_files[i].mark != UI_MARK_SHUFFLE) {
                            entry_dir(i, dir, (int)sizeof(dir));
                            name = g_files[i].filename;
                        }
                    }
                }
                if (name != NULL) {
                    aout_set_mode(AOUT_MODE_HEADPHONES);
                    aout_set_fallback_ok(0);   /* the bench measures the headset: never the speaker instead */
                    openfw_log_puts("BENCH hp play ");
                    openfw_log_puts(dir);
                    openfw_log_putc('/');
                    openfw_log_puts(name);
                    /* a plugged wired jack plays beside the headset in output Headphones (route BOTH): say so, it
                     * changes how the headset ring behaves during the run */
                    openfw_log_puts(keys_read_hp_detect() ? " jack 1\n" : " jack 0\n");
                    g_ui_screen = UI_SCR_PLAYER;
                    {
                        uint8_t *z = (uint8_t *)&g_ui.play_file;
                        for (uint32_t i = 0u; i < sizeof(g_ui.play_file); i++) {
                            z[i] = 0u;
                        }
                    }
                    copy_cstr(g_ui.play_file.filename, (int)sizeof(g_ui.play_file.filename), name);
                    g_ui.play_has_prev = 0u;
                    g_ui.play_has_next = 0u;
                    g_ui.play_autoplay = 0u;   /* no .autoplay advance / position memory on a bench run */
                    g_ui.play_tick_cb  = bench_hp_play_tick;   /* stats + the run's time limit inside the player */
                    s_bench_back_sent  = 0u;
                    if (!keys_read_rec_switch() && recorder_is_active()) {
                        (void)recorder_stop();
                    }
                    int rc = openfw_play_file_ui(&g_exfat_vol, dir, name, &g_ui);
                    g_ui.play_tick_cb  = 0;
                    keys_ignore_held();
                    openfw_log_puts("BENCH hp play end rc ");
                    openfw_log_u32((uint32_t)(rc + 10));
                    openfw_log_putc('\n');
                    bt_bench_hp_finish(g_ui.bt_out_mode);
                    g_ui_screen = UI_SCR_LIST;
                } else {
                    openfw_log_puts("BENCH hp play: no file\n");
                }
            }
            if (a & BT_BENCH_HP_ACT_EXIT) {
                break;
            }
        }
#endif
        if ((uint32_t)(now - last_ui) >= 200u || last_ui == 0u) {
            last_ui = now;
            pmu_poll_charge_manage();
            bt_hp_get_ui(&u);
            hp_out_mode_sync();          /* a pairing selects the headset as the output, Forget the speaker */
            hp_build(&u);
            if (u.msg_seq != g_hp_msg_seen) {
                g_hp_msg_seen = u.msg_seq;
                const char *t = hp_msg_text(u.msg);
                if (t[0] != '\0') {
                    ui_show_toast(t, (u.msg == BT_HP_MSG_CONNECTED || u.msg == BT_HP_MSG_PAIRED) ? UI_COL_GREEN
                                     : UI_COL_AMBER, now, 1500u);
                    if (!screen_manually_off()) {
                        backlight_wake(now);
                    }
                }
            } else {
                (void)ui_poll_toast_expire(now);
            }
            backlight_update();
            auto_poweroff_poll(UI_SCR_LIST, recorder_is_active(), bench);
            refresh_telemetry();
            if (show && !g_screen_off) {
                ui_render_screen(UI_SCR_LIST, &g_ui);
            }
        }
        if (!keys_event_pending() && !recorder_is_active()) {
            OPENFW_TASK_WAIT();
        }
    }
#if OPENFW_BT_BENCH
    if (bench) {
        bt_bench_hp_finish(g_ui.bt_out_mode);
        (void)bt_hp_stop();              /* the bench run ends with BT off, like phone mode */
    }
#endif
    if (bt_hp_active()) {
        uint32_t t_idle = millis();
        g_hp_idle_since_ms = t_idle ? t_idle : 1u;
    } else {
        g_hp_idle_since_ms = 0u;
    }
    if (!keys_read_rec_switch()) {
        bt_bg_rearm_if_needed();
    }
    bt_ui_sync_refresh(0);
    keys_ignore_held();
    g_ui.toast_msg[0] = '\0';
    backlight_wake(millis());
}

/* Bluetooth tile: Phone (XREC sync, unchanged) or Headphones. */
/* Copy fmt into out with its first "%u" replaced by v ("%u unsynced" -> "3 unsynced"). */
static void fmt_count(char *out, int cap, const char *fmt, uint32_t v)
{
    int p = 0;
    out[0] = '\0';
    for (int i = 0; fmt[i] != '\0' && p < cap - 1; i++) {
        if (fmt[i] == '%' && fmt[i + 1] == 'u') {
            hp_u32_text(out, &p, cap, v);
            i++;
        } else {
            out[p++] = fmt[i];
            out[p] = '\0';
        }
    }
}

static void run_bt_choice(void)
{
    g_ui_screen = UI_SCR_LIST;
    if (!bt_hp_active()) {
        bt_bg_rearm_on_user_wake(millis());
    }
    uint8_t sel = bt_hp_active() ? 1u : 0u;
    uint32_t last_ui = 0u;
    uint32_t iter_rx = 0u;
    uint32_t iter_tx = 0u;
    for (;;) {
        wdt_feed();
        bt_hp_poll();
        recorder_poll();
        if (!keys_read_rec_switch() && recorder_is_active() && recorder_has_error()) {
            int rec_dirty = 0;
            (void)stop_and_reload_bg_rec(&rec_dirty);
            if (rec_dirty) {
                last_ui = 0u;
            }
        }
        if (g_bt_bg.active) {
            int bg_dirty = 0;
            bt_bg_poll(millis(), recorder_is_active(), 0, 0, &bg_dirty);
            if (bg_dirty) {
                last_ui = 0u;
            }
        }
        recorder_poll();
        if (!keys_read_rec_switch() && recorder_is_active() && recorder_has_error()) {
            int rec_dirty = 0;
            (void)stop_and_reload_bg_rec(&rec_dirty);
            if (rec_dirty) {
                last_ui = 0u;
            }
        }
        if (keys_read_rec_switch()) {
            backlight_wake(millis());
            return;
        }
        uint32_t now = millis();
        if (bt_lowbatt_service(now) || ui_poll_toast_expire(now)) {
            last_ui = 0u;
        }
        int show = ui_poll_power_button(UI_SCR_LIST, &g_ui, now);
        int pick = -1;
        key_event_t kev;
        while (keys_pop_event(&kev)) {
            if (!show || !kev.pressed) {
                continue;
            }
            backlight_wake(kev.t_ms);
            if (kev.key == KEY_BACK) {
                keys_ignore_held();
                return;
            } else if (kev.key == KEY_LEFT || kev.key == KEY_RIGHT) {
                sel ^= 1u;
            } else if (kev.key == KEY_ENTER) {
                pick = sel;
            }
            last_ui = 0u;
        }
        if (pick == 0) {
            (void)bt_hp_stop();          /* one controller owner: headphones mode off before phone mode */
            run_bt_xrec_mode();
            return;
        } else if (pick == 1) {
            run_bt_hp_screen(0);
            return;
        }
        if ((uint32_t)(now - last_ui) >= 200u || last_ui == 0u) {
            last_ui = now;
            pmu_poll_charge_manage();
            copy_cstr(g_ui.list_title, (int)sizeof(g_ui.list_title), "Bluetooth");
            g_ui.list_sub[0] = '\0';
            g_ui.list_n = 2u;
            g_ui.list_sel = sel;
            g_ui.list_scroll = 0u;
            copy_cstr(g_ui.list_lbl[0], (int)sizeof(g_ui.list_lbl[0]), ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_PHONE_SYNC));
            g_ui.list_val[0][0] = '\0';
            g_ui.list_val_col[0] = 0u;
            char phone_foot[40];
            phone_foot[0] = '\0';
            if (g_ui.bt_bg_state == UI_BT_BG_XFER) {
                if (!g_ui.bt_xfer_up && g_ui.bt_xfer_total > 0u) {
                    char pct_s[8];
                    int p = 0;
                    hp_u32_text(pct_s, &p, (int)sizeof(pct_s), g_ui.bt_pct);
                    append_str(pct_s, &p, (int)sizeof(pct_s), "%");
                    pct_s[p] = '\0';
                    copy_cstr(g_ui.list_val[0], (int)sizeof(g_ui.list_val[0]), pct_s);
                } else {
                    copy_cstr(g_ui.list_val[0], (int)sizeof(g_ui.list_val[0]), ui_tr_lang(g_ui.cfg.lang, UI_STR_ON));
                }
                g_ui.list_val_col[0] = 1u;
            } else if (g_ui.bt_bg_state == UI_BT_BG_QUEUE && g_ui.bt_sync_pending > 0u) {
                /* the row shows the count; the footer says what it counts while the row is selected */
                char qs[8];
                int p = 0;
                hp_u32_text(qs, &p, (int)sizeof(qs), g_ui.bt_sync_pending);
                copy_cstr(g_ui.list_val[0], (int)sizeof(g_ui.list_val[0]), qs);
                g_ui.list_val_col[0] = 3u;
                fmt_count(phone_foot, (int)sizeof(phone_foot),
                          ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_IN_QUEUE_FMT), g_ui.bt_sync_pending);
            } else if (g_bt_bg.active) {
                copy_cstr(g_ui.list_val[0], (int)sizeof(g_ui.list_val[0]), ui_tr_lang(g_ui.cfg.lang, UI_STR_ON));
                g_ui.list_val_col[0] = 2u;
            } else if (g_phone_cfg.auto_sync && g_ui.bt_unsynced_count > 0u) {
                char qs[8];
                int p = 0;
                hp_u32_text(qs, &p, (int)sizeof(qs), g_ui.bt_unsynced_count);
                copy_cstr(g_ui.list_val[0], (int)sizeof(g_ui.list_val[0]), qs);
                g_ui.list_val_col[0] = 3u;
                fmt_count(phone_foot, (int)sizeof(phone_foot),
                          ui_tr_lang(g_ui.cfg.lang, UI_STR_UNSYNCED_FMT), g_ui.bt_unsynced_count);
            }
            copy_cstr(g_ui.list_lbl[1], (int)sizeof(g_ui.list_lbl[1]), ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_HEADPHONES));
            copy_cstr(g_ui.list_val[1], (int)sizeof(g_ui.list_val[1]), bt_hp_active() ? ui_tr_lang(g_ui.cfg.lang, UI_STR_ON) : "");
            g_ui.list_val_col[1] = 2u;
            copy_cstr(g_ui.list_foot, (int)sizeof(g_ui.list_foot),
                      sel ? ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_DESC_HP)
                          : (phone_foot[0] ? phone_foot : ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_DESC_PHONE)));
            backlight_update();
            auto_poweroff_poll(UI_SCR_LIST, recorder_is_active(), 0);
            refresh_telemetry();
            if (show && !g_screen_off) {
                ui_render_screen(UI_SCR_LIST, &g_ui);
            }
        }
        if (keys_event_pending()) {
            /* service input immediately */
        } else if (g_bt_bg.active) {
            bt_status_t cur_st;
            bt_xrec_get_status(&cur_st);
            if (cur_st.rx_acl_pkts == iter_rx && cur_st.tx_acl_pkts == iter_tx) {
                OPENFW_TASK_WAIT();
            } else {
                iter_rx = cur_st.rx_acl_pkts;
                iter_tx = cur_st.tx_acl_pkts;
            }
        } else {
            OPENFW_TASK_WAIT();
        }
    }
}

#include "../bt_port/bt_hp_autoconn.h"

static const bt_hp_autoconn_ops_t k_hp_autoconn_ops = {
    .stream_ready = bt_hp_stream_ready,
    .get_ui       = bt_hp_get_ui,
    .connect_addr = bt_hp_connect_addr,
    .stop         = bt_hp_stop,
    .disconnect   = bt_hp_disconnect,
};

/*
 * A play press with output "Headphones" (AOUT_MODE_HEADPHONES) or "Both" (AOUT_MODE_BOTH with a remembered headset
 * that was not explicitly disconnected) and no headset stream ready yet: start headphones mode (if off) and connect
 * to the remembered headset before entering the player. When that fails (no headset remembered, BT refused for low
 * battery or a fault, the page timed out, the headset refused our key, ...), the file plays on the fallback output:
 * the wired jack when plugged, else the speaker, with "No headset: speaker" (player.c). The wait is what the connect
 * attempt reports (docs/BT_A2DP_HP_SESSION.md "Output follows the headset": 0 s without a session or a remembered
 * headset, one page timeout, ~5 s, for a headset that is off), and the session keeps reconnecting in the background
 * so the file moves to the headset when it comes. This press is what allows the speaker (aout_set_fallback_ok).
 * Returns 1 if playback should proceed, 0 if cancelled (BACK) or interrupted by the REC switch.
 */
static int hp_auto_connect_for_play(void)
{
    openfw_player_fallback_reason(-1);
    hp_out_mode_sync();
    aout_mode_t mode = aout_get_mode();
    if (mode != AOUT_MODE_HEADPHONES && mode != AOUT_MODE_BOTH) {
        return 1;
    }
    aout_set_fallback_ok(1);   /* the user's play press (privacy rule: never the speaker without one) */
    if (bt_hp_stream_ready()) {
        return 1;
    }

    bt_hp_ui_t u;
    bt_hp_get_ui(&u);
    if (!u.has_last || (mode == AOUT_MODE_BOTH && bt_hp_user_disconnected())) {
        return 1;              /* nothing to connect to: the fallback output at once */
    }

    int started_here = !bt_hp_active();
    if (started_here) {
        if (hp_start_session() != 0) {
            g_ui.toast_msg[0] = '\0';
            return 1;          /* BT refused (low battery, fault this boot): the fallback output at once */
        }
        bt_hp_get_ui(&u);
    }

    bt_hp_autoconn_t ac;
    bt_hp_autoconn_init(&ac, started_here, millis(), u.msg_seq);
    ac.fallback = 1u;          /* a failure plays the fallback: keep the session reconnecting, no second page */
    uint32_t last_ui = 0u;
    uint8_t shown_phase = 0u; /* 1=Starting, 2=Connecting */

    keys_ignore_held();
    for (;;) {
        wdt_feed();
        bt_hp_poll();
        recorder_poll();
        if (!keys_read_rec_switch() && recorder_is_active() && recorder_has_error()) {
            (void)stop_and_reload_bg_rec(0);
        }

        int rec_sw = keys_read_rec_switch() != 0;
        uint32_t now = millis();
        int lowbatt = !rec_sw && bt_lowbatt_service(now);

        int show = 0;
        int back_pressed = 0;
        if (!rec_sw && !lowbatt) {
            show = ui_poll_power_button(g_ui_screen, &g_ui, now);
            key_event_t kev;
            while (keys_pop_event(&kev)) {
                if (!show || !kev.pressed) {
                    continue;
                }
                backlight_wake(kev.t_ms);
                if (kev.key == KEY_BACK) {
                    back_pressed = 1;
                    break;
                }
            }
        }

        int rc = bt_hp_autoconn_step(&ac, now, rec_sw, lowbatt, back_pressed, &k_hp_autoconn_ops);
        g_hp_msg_seen = ac.seen_seq;
        if (rc == BT_HP_AC_READY) {
            g_ui.toast_msg[0] = '\0';
            keys_ignore_held();
            return 1;
        }
        if (rc != BT_HP_AC_WAIT) {
            if (rec_sw) {
                if (started_here) {
                    (void)bt_hp_stop();
                }
                g_ui.toast_msg[0] = '\0';
                backlight_wake(millis());
            } else if (back_pressed) {
                g_ui.toast_msg[0] = '\0';
                keys_ignore_held();
            } else {
                /* the connect attempt failed (page timeout, refused key, low battery, fault, bound reached): the
                 * fallback output, with the player's "No headset: speaker", or the reason when the user must act on
                 * it ("Pair headset again": commit 1c42e72, the play toast says it; "Not in this build") */
                if (rc == BT_HP_AC_FAIL_MSG && ac.fail_msg == BT_HP_MSG_PAIR_AGAIN) {
                    openfw_player_fallback_reason((int)UI_BT_STR_HP_PAIR_AGAIN);
                } else if (rc == BT_HP_AC_FAIL_MSG && ac.fail_msg == BT_HP_MSG_UNSUPPORTED) {
                    openfw_player_fallback_reason((int)UI_BT_STR_NOT_IN_BUILD);
                }
                g_ui.toast_msg[0] = '\0';
                keys_ignore_held();
                return 1;
            }
            aout_set_fallback_ok(0);
            return 0;
        }

        if (ac.phase != shown_phase) {
            shown_phase = ac.phase;
            ui_show_toast(ui_tr_bt_lang(g_ui.cfg.lang, ac.phase == 2u ? UI_BT_STR_CONNECTING : UI_BT_STR_STARTING),
                          UI_COL_CYAN, now, BT_HP_AUTOCONN_READY_TO_MS);
            last_ui = 0u;
        }

        if ((uint32_t)(now - last_ui) >= 200u || last_ui == 0u) {
            last_ui = now;
            pmu_poll_charge_manage();
            backlight_update();
            refresh_telemetry();
            if (show && !g_screen_off) {
                ui_render_screen(g_ui_screen, &g_ui);
            }
        }
        if (!keys_event_pending() && !recorder_is_active()) {
            OPENFW_TASK_WAIT();
        }
    }
}
#else
#define hp_auto_connect_for_play() 1
#endif

#if OPENFW_BT_HP
/* ======================== Background phone sync & Smart auto-power-off (BT=1) ====================================
 * Runs non-modally in the main loop (Home / Saved / Files / Settings) when Auto sync is On and a MITM-bonded,
 * XREC-bound phone exists on SD. Pages the phone once READY (esp_spp_start_discovery doorbell poke), serves LS/GETS/
 * PUT REC, applies incoming .cwx transcript badges live to g_files[], and shuts Bluetooth down automatically as soon
 * as +XREC:SYNC,0 completes (or after a bounded idle window if the phone is out of range). */
#define BT_BG_NO_CONN_MS            75000u
#define BT_BG_REC_PROBE_NO_CONN_MS  35000u
#define BT_BG_REC_PROBE_INTERVAL_MS 180000u
#define BT_BG_FAULT_RETRY_MS        5000u
#define BT_BG_IDLE_RETRY_1_MS       120000u
#define BT_BG_IDLE_RETRY_2_MS       300000u
/* Slow fallback once the quick retries above are used up (or a session ended with no retry armed) while a saved
 * recording still waits for the phone (cfg.sync_pending): one 75 s session per period, not a latch that only the next
 * recording or a screen wake clears. On battery the period is longer than the longest auto power-off choice (15 min;
 * a session keeps the device on and restarts that idle clock), so a recorder that powers itself off does so before
 * the first slow retry and pays nothing for it; with auto power-off set to Never the radio runs 75 s in 20 min. On
 * external power the battery is not a concern. */
#define BT_BG_SLOW_RETRY_MS         1200000u
#define BT_BG_SLOW_RETRY_VBUS_MS    300000u
_Static_assert(BT_BG_SLOW_RETRY_MS > 900000u, "the slow phone-sync retry must come after the longest auto power-off");
#define BT_BG_USER_WAKE_COOLDOWN_MS 10000u
#define BT_BG_WAIT_MAX_MS           600000u
#define BT_BG_SYNC0_DISC_MS         1200u
#define BT_BG_LEGACY_IDLE_MS        20000u

static uint32_t bt_bg_deadline(uint32_t base_ms, uint32_t delta_ms)
{
    uint32_t t = base_ms + delta_ms;
    return (t != 0u) ? t : 1u;
}

static void refresh_record_unsynced_count(void)
{
    sync_sd_fault_if_uninit();
    if (!g_sd_mounted) {
        g_record_unsynced_count = 0u;
        return;
    }
    int cnt = openfw_count_record_unsynced(&g_exfat_vol, g_scan_cwx_hashes, MENU_MAX_CWX, wdt_feed);
    if (!g_sd_card.initialized || cnt < 0) {
        g_record_unsynced_count &= (uint8_t)UNSYNCED_COUNT_MASK;
        return;
    }
    g_record_unsynced_count = (uint8_t)(UNSYNCED_KNOWN_BIT | ((uint32_t)cnt & UNSYNCED_COUNT_MASK));
}

static uint8_t count_untranscribed_recordings(void)
{
    return g_sd_mounted ? (uint8_t)(g_record_unsynced_count & UNSYNCED_COUNT_MASK) : 0u;
}

static int has_untranscribed_recording(void)
{
    return count_untranscribed_recordings() > 0u;
}

static void bt_ui_sync_refresh(int *dirty)
{
    static uint32_t s_last_xfer_ui_ms;
    uint8_t unsynced = count_untranscribed_recordings();
    uint8_t bg_state = UI_BT_BG_OFF;
    uint8_t pending  = 0u;
    int xfer_changed = 0;

    if (g_bt_bg.active) {
        bt_status_t st;
        bt_xrec_sync_info_t si;
        bt_xrec_get_status(&st);
        bt_xrec_get_sync_info(&si);
        if (si.sync_seen && si.sync_pending > 0u) {
            pending = (uint8_t)(si.sync_pending > 99u ? 99u : si.sync_pending);
        }
        if (st.xrec_auth && st.xfer_active) {
            uint8_t pct = bt_xfer_pct(st.xfer_done, st.xfer_total);
            uint32_t now_ms = millis();
            int meta_diff = (g_ui.bt_xfer_up != st.xfer_upload) ||
                            !str_eq_ci(g_ui.bt_xfer_name, st.xfer_name) ||
                            (g_ui.bt_pct != pct);
            bg_state = UI_BT_BG_XFER;
            if (meta_diff || (g_ui.bt_xfer_done != st.xfer_done &&
                              (uint32_t)(now_ms - s_last_xfer_ui_ms) >= 250u)) {
                s_last_xfer_ui_ms = now_ms;
                xfer_changed      = 1;
            }
            g_ui.bt_xfer_up    = st.xfer_upload;
            copy_cstr(g_ui.bt_xfer_name, (int)sizeof(g_ui.bt_xfer_name), st.xfer_name);
            g_ui.bt_xfer_done  = st.xfer_done;
            g_ui.bt_xfer_total = st.xfer_total;
            g_ui.bt_pct        = pct;
        } else if (pending > 0u) {
            bg_state = UI_BT_BG_QUEUE;
        } else {
            bg_state = UI_BT_BG_CONN;
        }
    }

    if (g_ui.bt_bg_state != bg_state || g_ui.bt_sync_pending != pending ||
        g_ui.bt_unsynced_count != unsynced || xfer_changed) {
        if (dirty) {
            *dirty = 1;
        }
    }
    g_ui.bt_bg_state       = bg_state;
    g_ui.bt_bg_syncing     = (bg_state != UI_BT_BG_OFF) ? 1u : 0u;
    g_ui.bt_sync_pending   = pending;
    g_ui.bt_unsynced_count = unsynced;
}

static void bt_bg_rearm_if_needed(void)
{
    if (g_phone_cfg.auto_sync &&
        (g_phone_cfg.sync_pending || has_untranscribed_recording()) &&
        bt_phone_has_bond_files() && bt_xrec_plat_start_allowed()) {
        g_bt_bg.suppress_until_rec = 0u;
        g_bt_bg.slow_off           = 0u;
        g_bt_bg.rec_reprobe        = 0u;
        g_bt_bg.fault_retries      = 0u;
        g_bt_bg.idle_retries       = 0u;
        g_bt_bg.disc_rearms        = 0u;
        g_bt_bg.poke_busy_retries  = 0u;
        g_bt_bg.retry_at_ms        = 0u;
        g_bt_bg.requested          = 1u;
    }
}

static void bt_bg_rearm_on_user_wake(uint32_t now_ms)
{
    if (!g_phone_cfg.auto_sync || g_bt_bg.active || g_bt_bg.requested) {
        return;
    }
    if (!g_phone_cfg.sync_pending && !has_untranscribed_recording()) {
        return;
    }
    if (g_bt_bg.last_stop_ms != 0u &&
        (uint32_t)(now_ms - g_bt_bg.last_stop_ms) < BT_BG_USER_WAKE_COOLDOWN_MS) {
        return;
    }
    bt_bg_rearm_if_needed();
}

static void bt_bg_stop(const char *why)
{
    if (!g_bt_bg.active) {
        return;
    }
    /* A round that paged the phone twice (+0.2 s and +15 s) and ends without reaching it, for example because PLAY
     * or the headphone session cut it short, tells what the full timeout tells (bt_bg_handle_timeout): the phone is
     * away. Without it the idle headset was released again after every listening break (openfw_bt_hp_yield_allowed).
     * A round stopped before its second page (USB, low battery, auto sync switched off, no bond, a recording, the
     * headset turned on a moment after boot) says nothing about the phone and leaves the memory as it was. */
    if (!g_bt_bg.ever_connected && g_bt_bg.pokes >= 2u) {
        uint32_t t = millis();
        g_bt_bg.no_phone_ms = t ? t : 1u;
    }
    openfw_log_puts("BT bg sync stop: ");
    openfw_log_puts(why);
    openfw_log_putc('\n');
    if (!g_fg_rec_active && recorder_is_active()) {
        (void)stop_and_reload_bg_rec(0);
    }
    g_bt_bg.active          = 0u;
    g_bt_bg.poke_armed      = 0u;
    g_bt_bg.poke_on_disc    = 0u;
    g_bt_bg.xfer_incomplete = 0u;
    g_bt_bg.retry_at_ms     = 0u;
    bt_xrec_stop();
    uint32_t stop_ms        = millis();
    g_bt_bg.last_stop_ms    = stop_ms ? stop_ms : 1u;
    bt_ui_sync_refresh(0);
    if (g_phone_cfg_dirty && !recorder_is_active()) {
        save_persisted_state();
    }
}

static void bt_bg_apply_cwx(const char *cwx_name, uint8_t tr_state, int *dirty)
{
    if (!cwx_name || cwx_name[0] == '\0') {
        return;
    }
    char wav_name[64];
    copy_cstr(wav_name, (int)sizeof(wav_name), cwx_name);
    int len = 0;
    while (wav_name[len] != '\0') {
        len++;
    }
    if (len < 5 || wav_name[len - 4] != '.') {
        return;
    }
    wav_name[len - 3] = 'w';
    wav_name[len - 2] = 'a';
    wav_name[len - 1] = 'v';
    uint8_t badge = tr_state ? tr_state : 1u;
    int newly_transcribed = 0;
    for (int i = 0; i < g_ui.file_count; i++) {
        char ed[MENU_DIR_CAP];
        entry_dir(i, ed, (int)sizeof(ed));
        if (!g_files[i].is_dir && !g_files[i].is_header && str_eq_ci(ed, "/record") &&
            str_eq_ci(g_files[i].filename, wav_name)) {
            if (g_files[i].has_transcript == 0u) {
                newly_transcribed = 1;
            }
            g_files[i].has_transcript = badge;
            if (dirty) {
                *dirty = 1;
            }
        }
    }
    if (g_ui.has_last && str_eq_ci(loc_active_dir(), "/record") &&
        str_eq_ci(g_ui.last_file.filename, wav_name)) {
        g_ui.last_file.has_transcript = badge;
        if (dirty) {
            *dirty = 1;
        }
    }
    if ((g_record_unsynced_count & UNSYNCED_KNOWN_BIT) != 0u) {
        uint8_t cnt = (uint8_t)(g_record_unsynced_count & UNSYNCED_COUNT_MASK);
        if (newly_transcribed && cnt > 0u && cnt < 99u) {
            g_record_unsynced_count = (uint8_t)(UNSYNCED_KNOWN_BIT | (cnt - 1u));
        }
    } else {
        refresh_record_unsynced_count();
    }
}

static void bt_bg_arm_transition(uint32_t now_ms)
{
    bt_xrec_clear_sync_done();
    g_bt_bg.requested          = 0u;
    g_bt_bg.suppress_until_rec = 0u;
    g_bt_bg.rec_reprobe        = 0u;
    g_bt_bg.fault_retries      = 0u;
    g_bt_bg.idle_retries       = 0u;
    g_bt_bg.disc_rearms        = 0u;
    g_bt_bg.poke_busy_retries  = 0u;
    g_bt_bg.retry_at_ms        = 0u;
    g_bt_bg.xfer_incomplete    = 0u;
    g_bt_bg.start_ms           = now_ms;
    g_bt_bg.last_conn_ms       = now_ms;
    g_bt_bg.last_disc_ms       = now_ms;
    g_bt_bg.sync_idle.timing   = 0u;
    bt_status_t st;
    bt_xrec_debug_t dbg;
    bt_xrec_get_status(&st);
    bt_xrec_get_debug(&dbg);
    if (!st.spp_open) {
        g_bt_bg.ever_connected = 0u;
        g_bt_bg.poke_armed     = 1u;
        g_bt_bg.pokes          = 0u;
        g_bt_bg.poke_ms        = 0u;
        g_bt_bg.ready_ms       = (dbg.state == BT_XREC_ST_READY) ? (now_ms ? now_ms : 1u) : 0u;
        g_bt_bg.poke_ready_ms  = (dbg.state == BT_XREC_ST_READY) ? bt_bg_deadline(now_ms, 200u) : 0u;
        g_bt_bg.poke_on_disc   = 0u;
    } else {
        g_bt_bg.poke_armed     = 0u;
        g_bt_bg.poke_ready_ms  = 0u;
        g_bt_bg.poke_on_disc   = 1u;
    }
}

static void sync_mark_saved_recording_pending(uint32_t now_ms, int allow_bg_start)
{
    bt_xrec_clear_sync_done();
    g_phone_cfg.sync_pending   = 1u;
    g_phone_cfg_dirty          = 1u;
    g_bt_bg.no_phone_ms        = 0u;   /* new work: one more headset release for it (openfw_bt_hp_yield_allowed) */
    g_bt_bg.suppress_until_rec = 0u;
    g_bt_bg.slow_off           = 0u;
    g_bt_bg.rec_reprobe        = 0u;
    g_bt_bg.fault_retries      = 0u;
    g_bt_bg.idle_retries       = 0u;
    g_bt_bg.retry_at_ms        = 0u;
    if (allow_bg_start) {
        g_bt_bg.requested = 1u;
    }
    if (g_bt_bg.active) {
        bt_bg_arm_transition(now_ms);
    }
}

static void bt_bg_ensure_started(uint32_t now_ms, int *dirty)
{
    if (!g_phone_cfg.auto_sync || !g_sd_mounted || bt_hp_active() || bt_lowbatt_poll(now_ms)) {
        return;
    }
    if (!g_bt_bg.active && recorder_is_active() && !bt_xrec_plat_entropy_ready()) {
        /* While recording owns the ADC, an unseeded DRBG cannot collect mic entropy and
         * would fail every +XREC:CHAL in a reconnect loop. Defer until recording ends. */
        return;
    }
    g_bt_bg.sync_idle.timing = 0u;
    if (!g_bt_bg.active) {
        if (!bt_phone_has_bond_files()) {
            g_bt_bg.requested          = 0u;
            g_bt_bg.suppress_until_rec = 1u;
            g_bt_bg.slow_off           = 1u;   /* nothing to page until a phone is paired (Phone screen) */
            return;
        }
        wdt_feed();
        (void)bt_rf_init_calibrated(0x53u, 32000000u);
        if (bt_xrec_start(&g_exfat_vol, g_sd_mounted) != 0) {
            g_bt_bg.requested = 0u;
            if (bt_xrec_plat_start_allowed() && g_bt_bg.fault_retries < 2u && !keys_read_rec_switch()) {
                g_bt_bg.fault_retries++;
                g_bt_bg.retry_at_ms = bt_bg_deadline(now_ms, BT_BG_FAULT_RETRY_MS);
            } else {
                g_bt_bg.suppress_until_rec = 1u;
            }
            return;
        }
        bt_xrec_sync_info_t si0;
        bt_xrec_get_sync_info(&si0);
        g_bt_bg.active          = 1u;
        g_bt_bg.requested       = 0u;
        g_bt_bg.ever_connected  = 0u;
        g_bt_bg.was_spp_open    = 0u;
        g_bt_bg.poke_on_disc    = 0u;
        g_bt_bg.poke_armed       = 1u;
        g_bt_bg.xfer_incomplete  = 0u;
        g_bt_bg.disc_rearms      = 0u;
        g_bt_bg.pokes            = 0u;
        g_bt_bg.poke_busy_retries = 0u;
        g_bt_bg.start_ms        = now_ms;
        g_bt_bg.ready_ms        = 0u;
        g_bt_bg.poke_ready_ms   = 0u;
        g_bt_bg.poke_ms         = 0u;
        g_bt_bg.retry_at_ms     = 0u;
        g_bt_bg.last_conn_ms    = now_ms;
        g_bt_bg.last_disc_ms    = now_ms;
        g_bt_bg.seen_cwx_seq    = si0.cwx_seq;
        g_bt_bg.seen_fs_seq     = si0.fs_seq;
        g_ui.bt_bg_syncing      = 1u;
#if OPENFW_LOGS
        g_btlog_dirty           = 1u;
#endif
        if (dirty) {
            *dirty = 1;
        }
        openfw_log_puts("BT bg sync started\n");
    } else {
        bt_bg_arm_transition(now_ms);
    }
}

static void bt_bg_handle_timeout(uint32_t now_ms, int rec_active, const char *why, int *dirty)
{
    int can_rec_probe = rec_active && recorder_is_saving() && recorder_get_channels() == 1u;
    int can_idle_retry = !rec_active && !g_poweroff_after_sync &&
                         (g_phone_cfg.sync_pending || has_untranscribed_recording()) &&
                         g_bt_bg.idle_retries < 2u;
    if (!can_rec_probe && !can_idle_retry) {
        g_bt_bg.suppress_until_rec = 1u;
    }
    if (!g_bt_bg.ever_connected) {
        g_bt_bg.no_phone_ms = now_ms ? now_ms : 1u;   /* the phone was not reached: no headset release for a while */
    }
    bt_bg_stop(why);
    if (can_rec_probe) {
        g_bt_bg.rec_reprobe = 1u;
        g_bt_bg.retry_at_ms = bt_bg_deadline(now_ms, BT_BG_REC_PROBE_INTERVAL_MS);
    } else if (can_idle_retry) {
        uint32_t wait_ms = (g_bt_bg.idle_retries == 0u) ? BT_BG_IDLE_RETRY_1_MS : BT_BG_IDLE_RETRY_2_MS;
        g_bt_bg.idle_retries++;
        g_bt_bg.retry_at_ms = bt_bg_deadline(now_ms, wait_ms);
    }
    if (dirty) {
        *dirty = 1;
    }
}

/* A session parked by a fault during a recording (F8), phone or headset, recovers by a reboot: the deferred hard path
 * (bt_xrec_plat_park_poll). This is its one owner: bt_xrec_poll() skips it while the background sync is down and
 * bt_hp_poll() never takes it, so neither reboots on the first pass after REC stopped. It waits for a settled idle
 * recorder with the REC switch off (openfw_power_policy.h openfw_bt_park_reboot_due: 5 s without a key, at most
 * 30 s), and says why on screen. */
static uint32_t g_bt_park_idle_ms;

static void bt_park_reboot_poll(uint32_t now_ms, int rec_active)
{
    int idle = !rec_active && !recorder_is_active() && !keys_read_rec_switch();
    g_bt_park_idle_ms = openfw_bt_park_idle_since(g_bt_park_idle_ms, idle, now_ms);
    uint32_t key_ms  = 0u;
    int      has_key = keys_last_activity(&key_ms);
    if (!openfw_bt_park_reboot_due(g_bt_park_idle_ms, has_key, key_ms, now_ms)) {
        return;
    }
    openfw_log_puts("BT parked: recorder idle, restart to recover Bluetooth\n");
    backlight_wake(now_ms);
    ui_show_toast(ui_tr_bt_lang(g_ui.cfg.lang, UI_BT_STR_BT_RESTART), UI_COL_CYAN, now_ms, 3000u);
    ui_render_screen((ui_screen_id_t)g_ui_screen, &g_ui);
    cpu1_ui_sync(300u);
    /* bt.log before the reboot: the session that explains the fault (its fault and park lines). Safe here: no
     * recording is open and the switch is off (checked again inside), the parked session writes nothing. */
#if OPENFW_LOGS
    g_btlog_dirty = 1u;
#endif
    bt_log_flush();
    for (uint32_t i = 0u; i < 15u; i++) {    /* 1.5 s to read it */
        wdt_feed();
        mdelay(100u);
    }
    wdt_feed();
    /* fault record 0xB3 + reboot, for whichever session parked: bt_xrec_poll() would reach it only for the phone
     * session's own park (a headset park never sets it) */
    (void)bt_xrec_plat_park_poll();
}

static void bt_bg_poll(uint32_t now_ms, int rec_active, int usb_busy, int bench_block_bt, int *dirty)
{
    if (g_bt_bg.active && (!g_sd_mounted || !g_sd_card.initialized)) {
        bt_bg_stop("no sd");
        if (dirty) {
            *dirty = 1;
        }
        return;
    }
    if (!g_bt_bg.active && bt_xrec_plat_parked()) {
        bt_park_reboot_poll(now_ms, rec_active);   /* a fault parked Bluetooth during a recording */
    }
    if (usb_busy || bench_block_bt || !g_phone_cfg.auto_sync) {
        g_bt_bg.retry_at_ms = 0u;
        if (g_bt_bg.active) {
            bt_bg_stop(usb_busy ? "usb" : "disabled");
        }
        return;
    }
    if (!g_bt_bg.active) {
        if (!g_bt_bg.requested && g_sd_mounted && now_ms >= 2500u &&
            openfw_bt_bg_timer_due(g_bt_bg.retry_at_ms, now_ms)) {
            if (!rec_active || (recorder_is_saving() && recorder_get_channels() == 1u &&
                                audio_ring_pending() == 0u)) {
                g_bt_bg.retry_at_ms        = 0u;
                g_bt_bg.suppress_until_rec = 0u;
                g_bt_bg.requested          = 1u;
            } else if (rec_active && recorder_is_saving() && recorder_get_channels() != 1u) {
                g_bt_bg.retry_at_ms        = 0u;
                g_bt_bg.rec_reprobe        = 0u;
                g_bt_bg.suppress_until_rec = 1u;
            } else if (rec_active && !recorder_is_saving()) {
                g_bt_bg.retry_at_ms = 0u;
            } else {
                g_bt_bg.retry_at_ms = bt_bg_deadline(now_ms, 1000u);
            }
        }
        if (openfw_bt_bg_slow_retry_due(g_bt_bg.requested, g_bt_bg.retry_at_ms != 0u, rec_active,
                                        g_phone_cfg.sync_pending, g_bt_bg.slow_off, g_poweroff_after_sync) &&
            g_sd_mounted && now_ms >= 2500u && bt_xrec_plat_start_allowed()) {
            g_bt_bg.retry_at_ms = bt_bg_deadline(now_ms, vbus_present_cached(now_ms) ? BT_BG_SLOW_RETRY_VBUS_MS
                                                                                     : BT_BG_SLOW_RETRY_MS);
        }
        if (!g_bt_bg.requested || g_bt_bg.suppress_until_rec || !g_sd_mounted || now_ms < 2500u) {
            return;
        }
        bt_bg_ensure_started(now_ms, dirty);
        if (!g_bt_bg.active) {
            return;
        }
    }

    bt_xrec_sync_info_t si_pre;
    bt_xrec_get_sync_info(&si_pre);
    int      rec_was_active_bg = !g_fg_rec_active && recorder_is_active();
    uint32_t rec_seq_before_bg = recorder_get_session_seq();
    int      recstop_reloaded  = 0;
    if (!bt_xrec_plat_parked()) {
        bt_xrec_poll();      /* parked: the deferred reboot is bt_park_reboot_poll's, not this poll's */
    }
    if ((rec_was_active_bg || (!g_fg_rec_active && recorder_get_session_seq() != rec_seq_before_bg)) &&
        !recorder_is_active()) {
        bt_xrec_sync_info_t si_post;
        bt_xrec_get_sync_info(&si_post);
        if (si_post.sync_seq == si_pre.sync_seq) {
            bt_xrec_clear_sync_done();
            si_post.sync_seen = 0u;
        }
        if (!si_post.sync_seen) {
            g_phone_cfg.sync_pending = 1u;
            g_phone_cfg_dirty        = 1u;
        }
        if (g_ui_screen == UI_SCR_DELETE || g_delete_dialog_open) {
            g_bt_bg.seen_fs_seq = si_post.fs_seq;
            g_bg_fs_dirty       = 1u;
        } else {
            g_bt_bg.seen_fs_seq = si_post.fs_seq;
            reload_files_and_sd_stats();
            recstop_reloaded = 1;
            if ((g_record_unsynced_count & UNSYNCED_KNOWN_BIT) != 0u &&
                !has_untranscribed_recording() && g_phone_cfg.sync_pending) {
                g_phone_cfg.sync_pending = 0u;
                g_phone_cfg_dirty        = 1u;
            }
            if (dirty) {
                *dirty = 1;
            }
        }
    }
    if (!g_fg_rec_active && recorder_is_active() &&
        openfw_rec_should_stop_unadopted_bg(g_fg_rec_active, 1, openfw_rec_lowbatt_check())) {
        (void)stop_and_reload_bg_rec(dirty);
        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_LOW_BATTERY), UI_COL_AMBER, now_ms, 2500u);
        backlight_wake(now_ms);
        if (dirty) {
            *dirty = 1;
        }
    }
    if (bt_lowbatt_poll(now_ms)) {
        bt_xrec_sync_info_t si_early;
        bt_xrec_get_sync_info(&si_early);
        if (si_early.fs_seq != g_bt_bg.seen_fs_seq) {
            g_bt_bg.seen_fs_seq = si_early.fs_seq;
            g_bg_fs_dirty       = 1u;
        }
        bt_bg_stop("low battery");
        if (dirty) {
            *dirty = 1;
        }
        return;
    }

    bt_status_t st;
    bt_xrec_debug_t dbg;
    bt_xrec_sync_info_t si;
    bt_xrec_get_status(&st);
    bt_xrec_get_debug(&dbg);
    bt_xrec_get_sync_info(&si);

    if (!st.active || dbg.state == BT_XREC_ST_FAULTED || dbg.state == BT_XREC_ST_DEAD) {
        if (!g_fg_rec_active && recorder_is_active()) {
            (void)stop_and_reload_bg_rec(dirty);
        }
        /* a parked fault: its deferred reboot follows from bt_park_reboot_poll once the recorder has settled */
        bt_xrec_get_sync_info(&si);
        if (si.fs_seq != g_bt_bg.seen_fs_seq) {
            g_bt_bg.seen_fs_seq = si.fs_seq;
            g_bg_fs_dirty       = 1u;
        }
        g_bt_bg.active          = 0u;
        g_bt_bg.poke_armed      = 0u;
        g_bt_bg.poke_on_disc    = 0u;
        g_bt_bg.xfer_incomplete = 0u;
        g_bt_bg.last_stop_ms    = now_ms ? now_ms : 1u;
        int can_fault_retry = !g_poweroff_after_sync &&
                              (dbg.state == BT_XREC_ST_FAULTED) && bt_xrec_plat_start_allowed() &&
                              (rec_active || g_phone_cfg.sync_pending || has_untranscribed_recording()) &&
                              g_bt_bg.fault_retries < 2u;
        if (can_fault_retry) {
            g_bt_bg.fault_retries++;
            g_bt_bg.retry_at_ms = bt_bg_deadline(now_ms, BT_BG_FAULT_RETRY_MS);
        } else {
            g_bt_bg.suppress_until_rec = 1u;
        }
        bt_ui_sync_refresh(dirty);
        if (dirty) {
            *dirty = 1;
        }
        return;
    }

    rec_active = (g_fg_rec_active || recorder_is_active()) ? 1 : 0;

    if (si.last_peer_valid &&
        (!g_phone_cfg.phone_valid ||
         __builtin_memcmp(g_phone_cfg.phone_bda, si.last_peer_bda, 6u) != 0)) {
        g_phone_cfg.phone_valid = 1u;
        for (int i = 0; i < 6; i++) {
            g_phone_cfg.phone_bda[i] = si.last_peer_bda[i];
        }
        g_phone_cfg_dirty = 1u;
    }

    {
        uint32_t cwx_delta = si.cwx_seq - g_bt_bg.seen_cwx_seq;
        uint32_t fs_delta  = si.fs_seq - g_bt_bg.seen_fs_seq;
        int del_open       = (g_ui_screen == UI_SCR_DELETE || g_delete_dialog_open) ? 1 : 0;
        if (cwx_delta > 0u) {
            g_bt_bg.sync_idle.timing = 0u;
            g_bt_bg.seen_cwx_seq     = si.cwx_seq;
            g_bt_bg.last_conn_ms     = now_ms;
            g_bt_bg.xfer_incomplete  = 0u;
            g_bt_bg.disc_rearms      = 0u;
            if (openfw_bt_bg_can_fast_apply_cwx(recstop_reloaded, cwx_delta, fs_delta, del_open)) {
                bt_bg_apply_cwx(si.last_cwx_name, si.last_cwx_state, dirty);
                g_bt_bg.seen_fs_seq = si.fs_seq;
            }
        }
        int fs_act = openfw_bt_bg_fs_action(si.fs_seq, g_bt_bg.seen_fs_seq,
                                             rec_active || recorder_is_active(), del_open);
        if (fs_act == OPENFW_BT_FS_RELOAD) {
            g_bt_bg.seen_fs_seq = si.fs_seq;
            reload_files_and_sd_stats();
            if (dirty) {
                *dirty = 1;
            }
        } else if (fs_act == OPENFW_BT_FS_DEFER) {
            g_bt_bg.seen_fs_seq = si.fs_seq;
            g_bg_fs_dirty       = 1u;
        }
    }

    bt_ui_sync_refresh(dirty);

    if (si.sync_seen) {
        g_bt_bg.poke_on_disc = 0u;
    }

    if ((st.spp_open && st.xrec_auth) || si.sync_seen) {
        g_bt_bg.ever_connected = 1u;
        g_bt_bg.no_phone_ms    = 0u;
        g_bt_bg.poke_armed     = 0u;
        g_bt_bg.rec_reprobe    = 0u;
        g_bt_bg.fault_retries  = 0u;
        g_bt_bg.idle_retries   = 0u;
    }
    if (st.spp_open || st.xfer_active) {
        g_bt_bg.last_conn_ms = now_ms;
    }
    if (st.spp_open && st.xrec_auth) {
        g_bt_bg.xfer_incomplete = openfw_bt_bg_xfer_incomplete(st.xfer_active, st.xfer_upload,
                                                               st.xfer_done, st.xfer_total);
    }
    if (g_bt_bg.was_spp_open && !st.spp_open) {
        g_bt_bg.last_disc_ms = now_ms;
        int complete_now = !rec_active && si.sync_seen && si.sync_pending == 0u;
        if (!rec_active && openfw_bt_bg_should_poke_after_disc(complete_now, g_bt_bg.poke_on_disc,
                                                              g_bt_bg.xfer_incomplete, si.sync_seen,
                                                              si.sync_pending, g_bt_bg.disc_rearms)) {
            g_bt_bg.disc_rearms++;
            if (g_bt_bg.poke_on_disc && !si.sync_seen && si.sync_seq == 0u) {
                g_bt_bg.ever_connected = 0u;
            }
            g_bt_bg.poke_armed        = 1u;
            g_bt_bg.pokes             = 0u;
            g_bt_bg.poke_busy_retries = 0u;
            g_bt_bg.poke_ms           = 0u;
            g_bt_bg.ready_ms          = now_ms ? now_ms : 1u;
            g_bt_bg.poke_ready_ms     = bt_bg_deadline(now_ms, BT_BG_DISC_POKE_DELAY_MS);
            g_bt_bg.start_ms          = now_ms;
            g_bt_bg.last_conn_ms      = now_ms;
            g_bt_bg.poke_on_disc      = 0u;
        }
    }
    g_bt_bg.was_spp_open = st.spp_open;

    if (dbg.state == BT_XREC_ST_READY && g_bt_bg.ready_ms == 0u) {
        g_bt_bg.ready_ms = now_ms ? now_ms : 1u;
        if (g_bt_bg.poke_armed && g_bt_bg.poke_ready_ms == 0u) {
            g_bt_bg.poke_ready_ms = bt_bg_deadline(now_ms, 200u);
        }
        if (!bt_xrec_has_mitm_bond(0)) {
            g_bt_bg.suppress_until_rec = 1u;
            g_bt_bg.slow_off           = 1u;
            bt_bg_stop("no MITM bond");
            if (dirty) {
                *dirty = 1;
            }
            return;
        }
    }

    /* Outbound doorbell poke schedule (+0.2 s / +15 s / +38 s, or +3 s settle after an unexpected link drop). */
    if (dbg.state == BT_XREC_ST_READY && g_bt_bg.poke_armed && !st.spp_open &&
        dbg.acl_links == 0u && !si.poke_busy &&
        openfw_bt_bg_poke_due(g_bt_bg.poke_armed, g_bt_bg.pokes, now_ms,
                              g_bt_bg.poke_ready_ms, g_bt_bg.poke_ms)) {
        if (bt_xrec_poke_bonded(g_phone_cfg.phone_valid ? g_phone_cfg.phone_bda : 0) == 0) {
            g_bt_bg.pokes++;
            g_bt_bg.poke_busy_retries = 0u;
            g_bt_bg.poke_ms = now_ms ? now_ms : 1u;
            if (g_bt_bg.pokes >= 3u) {
                g_bt_bg.poke_armed = 0u;
            }
        } else if (g_bt_bg.poke_busy_retries < 3u) {
            g_bt_bg.poke_busy_retries++;
            if (g_bt_bg.pokes == 0u) {
                g_bt_bg.poke_ready_ms = bt_bg_deadline(now_ms, 1000u);
            } else {
                uint32_t wait_ms = (g_bt_bg.pokes == 1u) ? 15000u : 23000u;
                g_bt_bg.poke_ms = now_ms - (wait_ms - 1000u);
            }
        } else {
            g_bt_bg.poke_busy_retries = 0u;
            g_bt_bg.pokes++;
            g_bt_bg.poke_ms = now_ms ? now_ms : 1u;
            if (g_bt_bg.pokes >= 3u) {
                g_bt_bg.poke_armed = 0u;
            }
        }
    }

    /* The link may stay open after SYNC,0. Its presence still feeds the
     * disconnected-peer timeout, while only actual work resets the idle grace. */
    int complete = !rec_active && si.sync_seen && si.sync_pending == 0u;
    int open_idle_due = openfw_sync_idle_due(&g_bt_bg.sync_idle, now_ms,
                                             complete && st.spp_open && !st.xfer_active);
    if (complete) {
        g_bt_bg.xfer_incomplete = 0u;
        if (g_phone_cfg.sync_pending) {
            g_phone_cfg.sync_pending = 0u;
            g_phone_cfg_dirty        = 1u;
        }
        if ((!st.spp_open && (uint32_t)(now_ms - g_bt_bg.last_disc_ms) >= BT_BG_SYNC0_DISC_MS) ||
            open_idle_due) {
            bt_bg_stop("sync complete (SYNC,0)");
            if (dirty) {
                *dirty = 1;
            }
            return;
        }
    } else if (!g_bt_bg.ever_connected) {
        uint32_t no_conn_ms = (rec_active && g_bt_bg.rec_reprobe) ? BT_BG_REC_PROBE_NO_CONN_MS : BT_BG_NO_CONN_MS;
        if (!st.spp_open && !si.poke_busy && (uint32_t)(now_ms - g_bt_bg.start_ms) >= no_conn_ms) {
            bt_bg_handle_timeout(now_ms, rec_active,
                                 (rec_active && g_bt_bg.rec_reprobe)
                                     ? "range probe (no phone)"
                                     : "phone not in range (75 s)",
                                 dirty);
            return;
        }
    } else if (!st.spp_open && !g_bt_bg.poke_armed && !si.poke_busy) {
        if (openfw_bt_bg_legacy_idle_due_ex(rec_active, si.sync_seen, si.sync_seq,
                                            g_bt_bg.xfer_incomplete, now_ms,
                                            g_bt_bg.last_disc_ms, BT_BG_LEGACY_IDLE_MS)) {
            if (!has_untranscribed_recording() && g_phone_cfg.sync_pending) {
                g_phone_cfg.sync_pending = 0u;
                g_phone_cfg_dirty        = 1u;
            }
            /* A peer that authenticated and left without +XREC:SYNC: a legacy app that is done, or the phone walked
             * out of range (or the app was killed) before the end of its pass, which is when the app sends SYNC.
             * While a recording still waits the slow retry stays armed (one 75 s session per 5 / 20 min, so a true
             * legacy client costs no more than that); slow_off only once nothing waits. */
            g_bt_bg.slow_off = openfw_bt_bg_legacy_idle_slow_off(g_phone_cfg.sync_pending);
            bt_bg_stop("idle after legacy sync");
            if (dirty) {
                *dirty = 1;
            }
            return;
        }
        if ((uint32_t)(now_ms - g_bt_bg.last_conn_ms) >= BT_BG_WAIT_MAX_MS) {
            bt_bg_handle_timeout(now_ms, rec_active, "pending wait timeout (10 m)", dirty);
            return;
        }
    }
}

#else
static inline void sync_mark_saved_recording_pending(uint32_t now_ms, int allow_bg_start)
{
    (void)now_ms;
    (void)allow_bg_start;
}
#endif

static void auto_poweroff_poll(ui_screen_id_t scr, int rec_active, int bench_active)
{
#if OPENFW_BT_HP
    if (g_poweroff_after_sync && !g_bt_bg.active && !g_bt_bg.requested &&
        g_bt_bg.retry_at_ms == 0u && !rec_active && !recorder_is_active()) {
        openfw_log_puts("Deferred power-off: background sync finished\n");
        perform_clean_poweroff(scr);
    }
#endif
#if !OPENFW_UNATTENDED_DEV
    static const uint32_t k_auto_off_ms[4] = { 0u, 120000u, 300000u, 900000u };
#if OPENFW_BT_HP
    uint8_t idx = g_phone_cfg.auto_off_idx <= 3u ? g_phone_cfg.auto_off_idx : 2u;
#else
    uint8_t idx = 2u;
#endif
    uint32_t limit_ms = k_auto_off_ms[idx];
    uint32_t fresh_now = millis();
    int inhibited = bench_active || rec_active || recorder_is_active() ||
                    vbus_present_cached(fresh_now);
#if OPENFW_BT_HP
    inhibited = inhibited || g_bt_bg.active;
    if (!inhibited && bt_hp_active()) {
        bt_hp_ui_t hu;
        bt_hp_get_ui(&hu);
        if (hu.scanning || hu.pairing || hu.link == BT_HP_LINK_STARTED) {
            inhibited = 1;
        }
    }
#endif
    if (inhibited) {
        /* Keep idle window fresh while on USB, recording, or active BT so unplugging/finishing starts cleanly. */
        g_poweroff_activity_ms = fresh_now;
        return;
    }
    if (limit_ms == 0u) {
        return;
    }
    uint32_t key_ms = 0u;
    int has_key = keys_last_activity(&key_ms);
    uint32_t check_now = millis();
    if (openfw_auto_poweroff_due(limit_ms, check_now, g_poweroff_activity_ms, has_key, key_ms)) {
        openfw_log_puts("Auto power-off: idle timeout reached\n");
        perform_clean_poweroff(scr);
    }
#else
    (void)scr;
    (void)rec_active;
    (void)bench_active;
#endif
}

static void play_boot_animation(void)
{
    /*
     * Crisp ~0.6 s Cassini boot animation on 160x80 landscape TFT (logo and
     * backlight are already lit right after lcd_init() for instant power-on
     * feedback). Skips immediately if REC slide switch is ON or any button is pressed.
     */
    const uint16_t bar_x    = 30u;
    const uint16_t bar_y    = 62u;
    const uint16_t bar_w    = 100u;
    const uint16_t col_bg   = UI_COL_BLACK;
    const uint16_t col_trk  = rgb565(32u, 24u, 20u);
    const uint16_t col_orb  = rgb565(232u, 120u, 64u); /* Cassini planet orange */
    const uint16_t col_moon = rgb565(255u, 212u, 168u); /* Warm peach moon glow */

    uint32_t t_start = millis();
    for (uint32_t frame = 0u; frame < 15u; frame++) {
        wdt_feed();
        if (keys_read_rec_switch() || keys_state((uint32_t *)0) != KEY_NONE ||
            keys_event_pending()) {
            break;
        }
        uint16_t fill_w = (uint16_t)(((frame + 1u) * bar_w) / 15u);
        lcd_fill_rect(bar_x, (uint16_t)(bar_y + 1u), bar_w, 2u, col_trk);
        if (fill_w > 0u) {
            lcd_fill_rect(bar_x, (uint16_t)(bar_y + 1u), fill_w, 2u, col_orb);
        }
        lcd_fill_rect(bar_x, bar_y, bar_w, 1u, col_bg);
        lcd_fill_rect(bar_x, (uint16_t)(bar_y + 3u), bar_w, 1u, col_bg);
        uint16_t dot_x = (uint16_t)(bar_x + ((fill_w >= 4u) ? (fill_w - 4u) : 0u));
        lcd_fill_rect(dot_x, bar_y, 4u, 4u, col_moon);

        uint32_t target_ms = t_start + (frame + 1u) * 35u;
        while ((int32_t)(millis() - target_ms) < 0) {
            wdt_feed();
            if (keys_read_rec_switch() || keys_state((uint32_t *)0) != KEY_NONE ||
                keys_event_pending()) {
                break;
            }
            wfi_sleep_ms(4u);
        }
    }

    backlight_wake(millis());
}

static void adjust_setting(int idx, int delta, uint32_t now_ms)
{
    switch (idx) {
    case 0: /* Sound: Raw / Clarity / Bypass */
        g_ui.cfg.sound_mode = (uint8_t)((g_ui.cfg.sound_mode + (delta > 0 ? 1u : 2u)) % 3u);
        recorder_set_dsp_profile((audio_dsp_profile_t)g_ui.cfg.sound_mode);
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
        break;
    case 1: /* Mics: 1ch / 2ch */
        g_ui.cfg.channels = (g_ui.cfg.channels == 1u) ? 2u : 1u;
        recorder_set_channels(g_ui.cfg.channels);
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
        break;
    case 2: /* Voice trigger */
        g_ui.cfg.vor_enabled ^= 1u;
        recorder_set_vor((int)g_ui.cfg.vor_enabled);
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
        break;
    case 3: /* Brightness */
    {
        int b = (int)g_ui.cfg.brightness_idx + delta;
        if (b < 0) b = 0;
        if (b > 4) b = 4;
        g_ui.cfg.brightness_idx = (uint8_t)b;
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
        backlight_wake(now_ms);
        break;
    }
    case 4: /* Screen off */
        g_ui.cfg.screen_off_idx = (uint8_t)((g_ui.cfg.screen_off_idx + (delta > 0 ? 1u : 4u)) % 5u);
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
        break;
    case 6: /* Skip */
        g_ui.cfg.skip_mode = (g_ui.cfg.skip_mode == UI_SKIP_TRACK) ? UI_SKIP_JUMP : UI_SKIP_TRACK;
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
        break;
    case 7: /* Language */
        g_ui.cfg.lang = (uint8_t)((g_ui.cfg.lang + (delta > 0 ? 1u : ((uint32_t)UI_LANG_COUNT - 1u))) % (uint32_t)UI_LANG_COUNT);
        ui_i18n_set_lang(g_ui.cfg.lang);
        g_cfg_dirty |= CFG_DIRTY_SETTINGS;
        break;
#if OPENFW_BT_HP
    case UI_SET_ROW_AOUT: /* Audio output: Speaker / Headphones / Both (saved in SD:/bt_hp_cfg.bin, not settings.bin) */
        g_ui.bt_out_mode = (uint8_t)((g_ui.bt_out_mode + (delta > 0 ? 1u : 2u)) % 3u);
        bt_hp_set_out_mode(g_ui.bt_out_mode);
        aout_set_mode((aout_mode_t)g_ui.bt_out_mode);
        break;
    case UI_SET_ROW_AUTO_SYNC:
        g_phone_cfg.auto_sync ^= 1u;
        g_ui.bt_auto_sync = g_phone_cfg.auto_sync;
        g_phone_cfg_dirty = 1u;
        if (g_phone_cfg.auto_sync) {
            bt_bg_rearm_if_needed();
        }
        bt_ui_sync_refresh(0);
        break;
    case UI_SET_ROW_AUTO_OFF:
        g_phone_cfg.auto_off_idx = (uint8_t)((g_phone_cfg.auto_off_idx + (delta > 0 ? 1u : 3u)) % 4u);
        g_ui.bt_auto_off = g_phone_cfg.auto_off_idx;
        g_phone_cfg_dirty = 1u;
        break;
#endif
    default:
        break;
    }
}

static int dir_has_autoplay_cached(const char *dir)
{
    if (!g_sd_mounted || !dir || dir[0] == '\0') {
        return 0;
    }
    if (openfw_browse_starts_with_ci(dir, "/audiobooks")) {
        return 1;
    }
    if (openfw_browse_starts_with_ci(dir, "/music")) {
        return 0;
    }
    uint64_t h = openfw_hash_dir_stem_ci(dir, "");
    if (g_autoplay_state < 0 || g_autoplay_dir_hash != h) {
        g_autoplay_dir_hash = h;
        g_autoplay_state    = (int8_t)player_dir_has_autoplay(&g_exfat_vol, dir);
    }
    return g_autoplay_state;
}

/* done_state: -1 leave existing done state, 0 mark not-done, 1 mark done */
static int sync_book_summary_for_dir(const char *dir, uint16_t cur_ch_1based, int done_state,
                                     uint8_t *done_flags)
{
    if (!g_sd_mounted || !dir || recorder_is_active() ||
        !openfw_browse_starts_with_ci(dir, "/audiobooks") || str_eq_ci(dir, "/audiobooks")) {
        return 0;
    }
    apmem_book_summary_t sum = {0};
    if (g_browse_dir[0] != '\0' && str_eq_ci(g_browse_dir, dir) && g_ui.file_count > 0 &&
        !g_browse_dir_truncated && cur_ch_1based <= (uint16_t)MENU_MAX_FILES) {
        uint16_t tot = 0u, done = 0u;
        for (int i = 0; i < g_ui.file_count; i++) {
            if (!g_files[i].is_dir && !g_files[i].is_header) {
                tot++;
                if (cur_ch_1based > 0u && tot == cur_ch_1based && done_state >= 0) {
                    if (done_state > 0) {
                        done++;
                    }
                } else if (g_files[i].mark == UI_MARK_DONE) {
                    done++;
                }
            }
        }
        sum.total_chapters     = tot;
        sum.done_chapters      = done;
        sum.cur_chapter_1based = (cur_ch_1based > 0u) ? cur_ch_1based : 1u;
    } else {
        if (apmem_load_book_summary(&g_exfat_vol, dir, &sum) != 0 || sum.total_chapters == 0u) {
            exfat_entry_t dir_ent;
            if (exfat_find_path(&g_exfat_vol, dir, &dir_ent) != 0 || !dir_ent.is_dir) {
                return -1;
            }
            openfw_leaf_count_ctx_t lc = { 0u, 0u, wdt_feed, 0u };
            if (exfat_list_dir_entry(&g_exfat_vol, &dir_ent, openfw_leaf_count_cb, &lc) < 0) {
                return -1;
            }
            lc.wavs = openfw_dedup_mixed_audio_count(&g_exfat_vol, &dir_ent, lc.wavs, lc.mp3s, wdt_feed);
            if (lc.wavs == 0u) {
                return -1;
            }
            sum.total_chapters     = (lc.wavs > 0xFFFFu) ? 0xFFFFu : (uint16_t)lc.wavs;
            sum.done_chapters      = 0u;
            sum.cur_chapter_1based = 1u;
        }
        if (cur_ch_1based > 0u) {
            sum.cur_chapter_1based = cur_ch_1based;
        }
        if (done_state > 0 && done_flags && !(*done_flags & APM_FLAG_WAS_DONE)) {
            if (sum.done_chapters < sum.total_chapters) {
                sum.done_chapters++;
            }
        } else if (done_state == 0 && done_flags && (*done_flags & APM_FLAG_WAS_DONE)) {
            if (sum.done_chapters > 0u) {
                sum.done_chapters--;
            }
        }
    }
    if (apmem_save_book_summary(&g_exfat_vol, dir, &sum) != 0) {
        return -1;
    }
    if (done_flags) {
        if (done_state > 0) {
            *done_flags |= APM_FLAG_WAS_DONE;
        } else if (done_state == 0) {
            *done_flags &= (uint8_t)~APM_FLAG_WAS_DONE;
        }
    }
    return 0;
}

/* Write a deferred position (never while recording: the caller checks). */
static void apm_flush(void)
{
    if (!g_apm_pend.pending) {
        return;
    }
    if (recorder_is_active()) {
        return; /* retried from the main loop once the recording is closed */
    }
    if (!g_sd_mounted || !g_sd_card.initialized || g_apm_pend.failed >= APM_MAX_FAILS) {
        return;
    }
    if (apmem_save_pos(&g_exfat_vol, g_apm_pend.dir, g_apm_pend.name,
                       g_apm_pend.tag, g_apm_pend.pos) != 0) {
        if (g_apm_pend.failed < 255u) {
            g_apm_pend.failed++;
        }
        return;
    }
    g_apm_pend.pending = 0u;
    g_apm_pend.failed  = 0u;
    if (g_apm_pend.pos == APMEM_POS_DONE) {
        if (!(g_apm_pend.done_synced & APM_FLAG_DONE_SYNCED) &&
            sync_book_summary_for_dir(g_apm_pend.dir, g_apm_pend.item_idx, 1,
                                      &g_apm_pend.done_synced) == 0) {
            g_apm_pend.done_synced |= APM_FLAG_DONE_SYNCED;
        }
    } else if ((g_apm_pend.done_synced & APM_FLAG_WAS_DONE) != 0u) {
        if (sync_book_summary_for_dir(g_apm_pend.dir, g_apm_pend.item_idx, 0,
                                      &g_apm_pend.done_synced) == 0) {
            g_apm_pend.done_synced &= (uint8_t)~APM_FLAG_DONE_SYNCED;
        }
    }
}

static int8_t  g_apm_prev_scrub          = 0;
static uint8_t g_apm_eof_saved           = 0u;
static uint8_t g_apm_coarse_save_pending = 0u;
static uint8_t g_loc_save_fails          = 0u;

static void apm_commit_started(void)
{
    if (!(g_apm.done_synced & APM_FLAG_COMMIT_PENDING)) {
        return;
    }
    g_apm.done_synced &= (uint8_t)~APM_FLAG_COMMIT_PENDING;
    if (g_apm.active) {
        if (g_apm.failed < APM_MAX_FAILS && !recorder_is_active() &&
            apmem_save_focus(&g_exfat_vol, g_apm.dir, g_apm.name) != 0) {
            g_apm.failed++;
        }
        (void)sync_book_summary_for_dir(g_apm.dir, g_ui.play_item_idx, -1, &g_apm.done_synced);
    }
    g_ui.last_file = g_ui.play_file;
    g_ui.has_last  = 1;
    update_loc_v2_cursor(g_apm.dir, &g_ui.last_file,
                         g_ui.play_item_idx, g_ui.play_item_total, g_ui.play_is_shuffle);
    if (!recorder_is_active()) {
        (void)save_persisted_state();
    }
}

static void apm_abort_start(void)
{
    g_ui.play_tick_cb = 0;
    g_apm.active      = 0u;
    g_apm.done_synced = 0u;
}

static void apm_player_tick(uint32_t now_ms)
{
    backlight_update();
    crash_bc_update(UI_SCR_PLAYER);
    if (g_ui.play_state == 0u || g_ui.play_scrub_speed != 0) {
#if !OPENFW_UNATTENDED_DEV
        g_poweroff_activity_ms = now_ms;
#endif
    } else if (!recorder_is_active()) {
#if OPENFW_BT_HP
        bt_log_service(0);
#endif
        auto_poweroff_poll(UI_SCR_PLAYER, 0, 0);
    }
    if (!openfw_player_audio_started()) {
        return;
    }
    apm_commit_started();

    if (g_ui.play_state != 2u) {
        g_apm_eof_saved = 0u;
    }
    int8_t prev_scrub = g_apm_prev_scrub;
    g_apm_prev_scrub  = g_ui.play_scrub_speed;
    if (recorder_is_active() || g_ui.play_scrub_speed != 0) {
        return;
    }

    int scrub_rel = (prev_scrub != 0 && g_ui.play_scrub_speed == 0) ? 1 : 0;
    int eof_edge  = (g_ui.play_state == 2u && !g_apm_eof_saved) ? 1 : 0;
    int ended     = (g_ui.play_state == 2u) ? 1 : 0;

    if (!ended && !openfw_player_pos_calibrated()) {
        if (scrub_rel) {
            g_apm_coarse_save_pending = 1u;
        }
        return;
    }
    if (g_apm_coarse_save_pending) {
        scrub_rel                 = 1;
        g_apm_coarse_save_pending = 0u;
    }

    if (g_apm.active) {
        if (g_apm.failed >= APM_MAX_FAILS) {
            return;
        }
        if (scrub_rel || eof_edge ||
            apmem_sched_tick(&g_apm.sched, now_ms, g_ui.play_pos_sec, g_ui.play_state, g_ui.batt_mv)) {
            uint32_t pos = ended ? APMEM_POS_DONE : g_ui.play_pos_sec;
            if (apmem_save_pos(&g_exfat_vol, g_apm.dir, g_apm.name, g_apm.tag, pos) != 0) {
                if (g_apm.failed < 255u) {
                    g_apm.failed++;
                }
                copy_cstr(g_apm_pend.dir, (int)sizeof(g_apm_pend.dir), g_apm.dir);
                copy_cstr(g_apm_pend.name, (int)sizeof(g_apm_pend.name), g_apm.name);
                g_apm_pend.tag         = g_apm.tag;
                g_apm_pend.pos         = pos;
                g_apm_pend.item_idx    = g_ui.play_item_idx;
                g_apm_pend.pending     = 1u;
                g_apm_pend.failed      = g_apm.failed;
                g_apm_pend.done_synced = g_apm.done_synced & (APM_FLAG_DONE_SYNCED | APM_FLAG_WAS_DONE);
                return;
            }
            g_apm.failed = 0u;
            if (g_apm_pend.pending && str_eq_ci(g_apm_pend.dir, g_apm.dir) &&
                str_eq_ci(g_apm_pend.name, g_apm.name)) {
                g_apm_pend.pending = 0u;
                g_apm_pend.failed  = 0u;
            }
            if (eof_edge) {
                g_apm_eof_saved = 1u;
            }
            g_ui.last_file.resume_sec = (pos == APMEM_POS_DONE) ? 0u : pos;
            uint8_t act_lib = (g_loc_v2.active_lib < OPENFW_LIB_COUNT) ? g_loc_v2.active_lib : OPENFW_LIB_FILES;
            g_loc_v2.lib[act_lib].resume_sec = (act_lib == OPENFW_LIB_MUSIC || pos == APMEM_POS_DONE)
                                             ? 0u : pos;
            g_cfg_dirty |= CFG_DIRTY_LOC;
            (void)save_loc_v2_only();
            if (pos == APMEM_POS_DONE) {
                if (!(g_apm.done_synced & APM_FLAG_DONE_SYNCED) &&
                    sync_book_summary_for_dir(g_apm.dir, g_ui.play_item_idx, 1,
                                              &g_apm.done_synced) == 0) {
                    g_apm.done_synced |= APM_FLAG_DONE_SYNCED;
                }
            } else {
                if ((g_apm.done_synced & APM_FLAG_WAS_DONE) != 0u) {
                    (void)sync_book_summary_for_dir(g_apm.dir, g_ui.play_item_idx, 0,
                                                    &g_apm.done_synced);
                }
                g_apm.done_synced &= (uint8_t)~APM_FLAG_DONE_SYNCED;
            }
            apmem_sched_saved(&g_apm.sched, now_ms, g_ui.play_pos_sec);
        }
    } else if (g_sd_mounted && g_loc_v2.active_lib != OPENFW_LIB_MUSIC &&
               g_loc_save_fails < APM_MAX_FAILS &&
               (scrub_rel || eof_edge ||
                apmem_sched_tick(&g_apm.sched, now_ms, g_ui.play_pos_sec, g_ui.play_state, g_ui.batt_mv))) {
        uint32_t pos = ended ? APMEM_POS_DONE : g_ui.play_pos_sec;
        uint32_t rsec = (pos == APMEM_POS_DONE) ? 0u : pos;
        g_ui.last_file.resume_sec = rsec;
        if (g_loc_v2.active_lib == OPENFW_LIB_FILES || g_loc_v2.active_lib == OPENFW_LIB_BOOKS) {
            g_loc_v2.lib[g_loc_v2.active_lib].resume_sec = rsec;
            g_cfg_dirty |= CFG_DIRTY_LOC;
        }
        if (save_loc_v2_only() == 0) {
            g_loc_save_fails = 0u;
            if (eof_edge) {
                g_apm_eof_saved = 1u;
            }
            apmem_sched_saved(&g_apm.sched, now_ms, g_ui.play_pos_sec);
        } else {
            g_loc_save_fails++;
            apmem_sched_saved(&g_apm.sched, now_ms, g_ui.play_pos_sec);
        }
    }
}

/* Prepare the resume position before playback starts; defer persistence until openfw_play_file_ui() starts. */
static void apm_begin_track(const char *dir, ui_file_entry_t *file,
                            uint16_t item_idx, uint16_t item_total, uint8_t is_shuffle)
{
    (void)item_idx;
    (void)item_total;
    (void)is_shuffle;
    apm_flush();
    g_apm.active      = 0u;
    g_apm.failed      = 0u;
    g_apm.done_synced = APM_FLAG_COMMIT_PENDING;
    g_apm_prev_scrub          = 0;
    g_apm_eof_saved           = 0u;
    g_apm_coarse_save_pending = 0u;
    g_loc_save_fails          = 0u;
    copy_cstr(g_apm.dir, (int)sizeof(g_apm.dir), dir ? dir : "");
    g_apm.name[0] = '\0';
    if (dir_has_autoplay_cached(dir) &&
        apmem_file_tag(&g_exfat_vol, dir, file->filename, &g_apm.tag) == 0) {
        copy_cstr(g_apm.name, (int)sizeof(g_apm.name), file->filename);
        uint32_t saved = 0u;
        int lrc = apmem_load_pos(&g_exfat_vol, dir, file->filename, g_apm.tag, &saved);
        if (lrc == 0) {
            if (saved == APMEM_POS_DONE) {
                file->resume_sec = 0u;
                g_apm.done_synced |= (uint8_t)(APM_FLAG_WAS_DONE | APM_FLAG_DONE_SYNCED);
            } else if (file->duration_known) {
                file->resume_sec = apmem_resume_pos(saved, file->duration_sec);
            } else {
                file->resume_sec = saved;
            }
        } else if (file->duration_known && file->duration_sec > 0u && file->resume_sec >= file->duration_sec) {
            file->resume_sec = 0u;
        }
        g_apm.active = 1u;
    }
    if (openfw_browse_starts_with_ci(dir, "/music")) {
        file->resume_sec = 0u;
    }
    g_ui.play_file = *file;
    g_ui.play_file.filename[0] = '\0';
    g_ui.play_state = 0u;
    crash_bc_update_ex(UI_SCR_PLAYER, file->filename);
    apmem_sched_start(&g_apm.sched, millis(), file->resume_sec);
    g_ui.play_tick_cb = apm_player_tick;
}

static uint32_t apm_file_store_pos(const ui_file_entry_t *f, int ended)
{
    if (ended) {
        return APMEM_POS_DONE;
    }
    if (!f) {
        return 0u;
    }
    return f->duration_known ? apmem_store_pos(f->resume_sec, f->duration_sec, 0) : f->resume_sec;
}

/* After the player returned: remember where the track was left. */
static void apm_end_track(int rc)
{
    g_ui.play_tick_cb = 0;
#if OPENFW_BT_HP
    if (rc != 2) {
        bt_log_track_boundary();
    }
#endif
    if (!g_apm.active) {
        return;
    }
    if (rc != 2 && g_apm_pend.pending) {
        apm_flush();
    }
    int ended         = (rc == PLAYER_RC_AUTO_NEXT || g_ui.play_state == 2u) ? 1 : 0;
    if (!ended && !openfw_player_pos_calibrated()) {
        /* Coarse-seek calibration failed on media error: retain the previous verified .autoplay.state slot */
        g_apm.active = 0u;
        return;
    }
    g_apm.active      = 0u;
    copy_cstr(g_apm_pend.dir, (int)sizeof(g_apm_pend.dir), g_apm.dir);
    copy_cstr(g_apm_pend.name, (int)sizeof(g_apm_pend.name), g_apm.name);
    g_apm_pend.tag         = g_apm.tag;
    g_apm_pend.pos         = apm_file_store_pos(&g_ui.play_file, ended);
    g_apm_pend.item_idx    = g_ui.play_item_idx;
    g_apm_pend.pending     = 1u; /* an unchanged slot costs reads only, no write */
    g_apm_pend.failed      = g_apm.failed;
    g_apm_pend.done_synced = g_apm.done_synced & (APM_FLAG_DONE_SYNCED | APM_FLAG_WAS_DONE);
    if (rc != 2) {
        apm_flush(); /* REC slide (rc 2): deferred until the recording is over */
        g_apm.done_synced = g_apm_pend.done_synced;
    }
}

/* Files list inside an autoplay folder: remember the focused track. */
static void apm_save_focus_sel(void)
{
    char ed[MENU_DIR_CAP];
    if (!g_sd_mounted || g_apm.failed >= APM_MAX_FAILS || recorder_is_active() || g_browse_dir[0] == '\0' ||
        g_ui.file_sel < 0 || g_ui.file_sel >= g_ui.file_count ||
        g_files[g_ui.file_sel].is_dir || g_files[g_ui.file_sel].is_header ||
        g_files[g_ui.file_sel].mark == UI_MARK_SHUFFLE) {
        return;
    }
    entry_dir(g_ui.file_sel, ed, (int)sizeof(ed));
    if (!str_eq_ci(ed, g_browse_dir) || !dir_has_autoplay_cached(g_browse_dir)) {
        return;
    }
    if (apmem_save_focus(&g_exfat_vol, g_browse_dir, g_files[g_ui.file_sel].filename) != 0) {
        if (g_apm.failed < 255u) {
            g_apm.failed++;
        }
    } else {
        g_apm.failed = 0u;
    }
}

/* Just entered g_browse_dir: focus the folder's last focused track. */
static void apm_focus_on_enter(void)
{
    if (!g_sd_mounted || g_browse_dir[0] == '\0' || g_ui.file_count <= 0) {
        return;
    }
    int has_apm  = dir_has_autoplay_cached(g_browse_dir);
    int in_books = openfw_browse_starts_with_ci(g_browse_dir, "/audiobooks");
    if (!has_apm && !in_books) {
        return;
    }

    char name[APMEM_FOCUS_CAP];
    name[0] = '\0';
    apmem_book_summary_t sum = {0};
    if (has_apm) {
        if (apmem_load_focus(&g_exfat_vol, g_browse_dir, name, (uint32_t)sizeof(name)) != 0) {
            name[0] = '\0';
        }
        if (in_books && apmem_load_book_summary(&g_exfat_vol, g_browse_dir, &sum) != 0) {
            sum.cur_chapter_1based = 0u;
        }
    }

    const char *loc_fn = NULL;
    if (in_books && g_loc_v2.lib[OPENFW_LIB_BOOKS].valid &&
        str_eq_ci(g_loc_v2.lib[OPENFW_LIB_BOOKS].dir, g_browse_dir)) {
        loc_fn = g_loc_v2.lib[OPENFW_LIB_BOOKS].filename;
    }

    int target = openfw_resolve_book_entry_focus(g_files, g_ui.file_count,
                                                 name, sum.cur_chapter_1based, loc_fn);
    if (target >= 0 && target < g_ui.file_count) {
        g_ui.file_sel    = target;
        g_ui.file_scroll = openfw_list_frame_sel(g_files, g_ui.file_count, target,
                                                 g_ui.file_scroll, MENU_VISIBLE_ROWS, 0);
        sync_files_sel_counts();
        probe_selected_wav_now();
    }
}

static void apm_power_off(int screen)
{
    if (screen == (int)UI_SCR_PLAYER) {
        if (openfw_player_audio_started()) {
            if (g_apm.active) {
                int ended = (g_ui.play_state == 2u) ? 1 : 0;
                if (ended || openfw_player_pos_calibrated()) {
                    g_ui.play_file.resume_sec = ended ? g_ui.play_file.duration_sec : g_ui.play_pos_sec;
                    apm_end_track(ended ? PLAYER_RC_AUTO_NEXT : 0);
                } else {
                    g_apm.active = 0u;
                }
            }
        } else {
            apm_abort_start();
        }
    } else if (screen == (int)UI_SCR_FILES) {
        apm_save_focus_sel();
    }
    apm_flush(); /* the recorder was stopped just before */
}

static void play_file_at_index(int start_idx)
{
    char target_dir[MENU_DIR_CAP];
    char target_name[64];
    target_dir[0]  = '\0';
    target_name[0] = '\0';
    if (start_idx >= 0 && start_idx < g_ui.file_count && !g_files[start_idx].is_dir &&
        !g_files[start_idx].is_header && g_files[start_idx].mark != UI_MARK_SHUFFLE) {
        entry_dir(start_idx, target_dir, (int)sizeof(target_dir));
        copy_cstr(target_name, (int)sizeof(target_name), g_files[start_idx].filename);
    }
#if OPENFW_BT_HP
    if (g_bt_bg.active) {
        bt_bg_stop("entering player");
    }
#endif
    if (!g_fg_rec_active && recorder_is_active()) {
        (void)stop_and_reload_bg_rec(0);
    }
    if (!hp_auto_connect_for_play()) {
#if OPENFW_BT_HP
        if (bt_hp_active()) {
            uint32_t t_idle = millis();
            g_hp_idle_since_ms = t_idle ? t_idle : 1u;
        } else {
            g_hp_idle_since_ms = 0u;
        }
        if (!keys_read_rec_switch()) {
            bt_bg_rearm_if_needed();
        }
        bt_ui_sync_refresh(0);
#endif
        return;
    }
    g_ui.player_hide_cwx = 0u;
    int any_started = 0;
    int idx = start_idx;
    if (target_name[0] != '\0') {
        char cur_d[MENU_DIR_CAP];
        int match = 0;
        if (idx >= 0 && idx < g_ui.file_count && !g_files[idx].is_dir &&
            !g_files[idx].is_header && g_files[idx].mark != UI_MARK_SHUFFLE) {
            entry_dir(idx, cur_d, (int)sizeof(cur_d));
            if (str_eq_ci(cur_d, target_dir) && str_eq_ci(g_files[idx].filename, target_name)) {
                match = 1;
            }
        }
        if (!match) {
            idx = -1;
            for (int k = 0; k < g_ui.file_count; k++) {
                if (!g_files[k].is_dir && !g_files[k].is_header && g_files[k].mark != UI_MARK_SHUFFLE) {
                    entry_dir(k, cur_d, (int)sizeof(cur_d));
                    if (str_eq_ci(cur_d, target_dir) && str_eq_ci(g_files[k].filename, target_name)) {
                        idx = k;
                        g_ui.file_sel    = k;
                        g_ui.file_scroll = openfw_list_frame_sel(g_files, g_ui.file_count, g_ui.file_sel,
                                                                 g_ui.file_scroll, MENU_VISIBLE_ROWS,
                                                                 g_ui.files_is_grouped ? 1 : 0);
                        break;
                    }
                }
            }
        }
    }
    while (idx >= 0 && idx < g_ui.file_count && !g_files[idx].is_dir &&
           !g_files[idx].is_header && g_files[idx].mark != UI_MARK_SHUFFLE) {
        char cur_dir[MENU_DIR_CAP];
        entry_dir(idx, cur_dir, (int)sizeof(cur_dir));
        if (!g_files[idx].wav_probed) {
            exfat_entry_t wav_ent = {0};
            openfw_wav_loc_to_exfat(&g_scan_locs[idx], &wav_ent);
            if (wav_ent.size == 0u && exfat_find_path(&g_exfat_vol, cur_dir, &wav_ent) == 0) {
                char full[MENU_DIR_CAP + 64];
                if (openfw_browse_join_path(full, (int)sizeof(full), cur_dir, g_files[idx].filename) &&
                    exfat_find_path(&g_exfat_vol, full, &wav_ent) == 0) {
                    fill_wav_metadata(&wav_ent, &g_files[idx]);
                }
            } else {
                fill_wav_metadata(&wav_ent, &g_files[idx]);
            }
            g_files[idx].wav_probed = 1u;
        }

        int prev_idx = idx - 1;
        while (prev_idx >= 0 && (g_files[prev_idx].is_dir || g_files[prev_idx].is_header ||
                                 g_files[prev_idx].mark == UI_MARK_SHUFFLE)) {
            prev_idx--;
        }
        int next_idx = idx + 1;
        while (next_idx < g_ui.file_count && (g_files[next_idx].is_dir || g_files[next_idx].is_header ||
                                              g_files[next_idx].mark == UI_MARK_SHUFFLE)) {
            next_idx++;
        }
        int auto_idx = -1;
        if (next_idx < g_ui.file_count) {
            char next_dir[MENU_DIR_CAP];
            entry_dir(next_idx, next_dir, (int)sizeof(next_dir));
            if (str_eq_ci(cur_dir, next_dir)) {
                auto_idx = next_idx;
            }
        }

        int in_books = openfw_browse_starts_with_ci(cur_dir, "/audiobooks");
        int in_music = openfw_browse_starts_with_ci(cur_dir, "/music");
        uint16_t item_idx = 0u, item_total = 0u;
        if (g_browse_dir[0] != '\0' && !g_ui.files_is_grouped && str_eq_ci(cur_dir, g_browse_dir)) {
            item_idx   = (uint16_t)(idx + 1);
            item_total = (uint16_t)g_ui.file_count;
        } else if (g_files[idx].loose_root) {
            item_idx   = 1u;
            item_total = 1u;
        }
        g_ui_screen            = UI_SCR_PLAYER;
        g_ui.play_has_prev     = (prev_idx >= 0) ? 1u : 0u;
        g_ui.play_has_next     = (next_idx < g_ui.file_count) ? 1u : 0u;
        g_ui.play_autoplay     = (auto_idx >= 0 &&
                                  (in_music || (dir_has_autoplay_cached(cur_dir) && !str_eq_ci(cur_dir, "/audiobooks"))))
                                 ? 1u : 0u;
        g_ui.play_is_shuffle   = 0u;
        g_ui.player_track_first = (in_music || g_ui.cfg.skip_mode == UI_SKIP_TRACK) ? 1u : 0u;
        g_ui.play_item_idx     = item_idx;
        g_ui.play_item_total   = item_total;
        g_ui.play_ctx_tag[0]   = '\0';
        if (in_music && (g_files[idx].loose_root || g_browse_loose_only || str_eq_ci(cur_dir, "/music"))) {
            g_files[idx].loose_root = 1u;
            copy_cstr(g_ui.play_ctx_title, (int)sizeof(g_ui.play_ctx_title), "Loose tracks");
        } else {
            openfw_format_browse_title(g_ui.play_ctx_title, (int)sizeof(g_ui.play_ctx_title), cur_dir);
        }

        apm_begin_track(cur_dir, &g_files[idx], item_idx, item_total, 0u);
        int rc = openfw_play_file_ui(&g_exfat_vol, cur_dir, g_files[idx].filename, &g_ui);
        check_vol_dirty();
        keys_ignore_held();
        hp_player_toast_keep();
        backlight_note_activity(millis());
        if (!openfw_player_audio_started() || g_ui.play_file.filename[0] == '\0') {
            apm_abort_start();
            if (rc == 1 && next_idx < g_ui.file_count) {
                idx = next_idx;
                continue;
            }
            if (rc == -1 && prev_idx >= 0) {
                idx = prev_idx;
                continue;
            }
            break;
        }
        any_started = 1;
        apm_commit_started();
        apm_end_track(rc);
        int ended      = (rc == PLAYER_RC_AUTO_NEXT || g_ui.play_state == 2u) ? 1 : 0;
        int calibrated = openfw_player_pos_calibrated();
        uint32_t stored_pos = (ended || calibrated)
                            ? apm_file_store_pos(&g_ui.play_file, ended)
                            : g_ui.play_file.resume_sec;
        if (in_books) {
            if (!ended && !calibrated) {
                if ((g_apm.done_synced & APM_FLAG_WAS_DONE) != 0u && stored_pos == 0u) {
                    g_files[idx].mark       = UI_MARK_DONE;
                    g_files[idx].resume_sec = 0u;
                } else if (stored_pos > 0u) {
                    g_files[idx].mark       = UI_MARK_PLAY;
                    g_files[idx].resume_sec = stored_pos;
                } else {
                    g_files[idx].mark       = UI_MARK_NONE;
                    g_files[idx].resume_sec = 0u;
                }
            } else if (stored_pos == APMEM_POS_DONE) {
                g_files[idx].mark       = UI_MARK_DONE;
                g_files[idx].resume_sec = 0u;
                if (!(g_apm.done_synced & APM_FLAG_DONE_SYNCED)) {
                    (void)sync_book_summary_for_dir(cur_dir, item_idx, 1, &g_apm.done_synced);
                    g_apm.done_synced |= APM_FLAG_DONE_SYNCED;
                }
            } else if (stored_pos > 0u) {
                g_files[idx].mark       = UI_MARK_PLAY;
                g_files[idx].resume_sec = stored_pos;
                (void)sync_book_summary_for_dir(cur_dir, item_idx, 0, &g_apm.done_synced);
                g_apm.done_synced &= (uint8_t)~APM_FLAG_DONE_SYNCED;
            } else {
                g_files[idx].mark       = UI_MARK_NONE;
                g_files[idx].resume_sec = 0u;
                (void)sync_book_summary_for_dir(cur_dir, item_idx, 0, &g_apm.done_synced);
                g_apm.done_synced &= (uint8_t)~APM_FLAG_DONE_SYNCED;
            }
        } else if (in_music) {
            for (int k = 0; k < g_ui.file_count; k++) {
                if (g_files[k].mark == UI_MARK_PLAY) {
                    g_files[k].mark = UI_MARK_NONE;
                }
            }
            g_files[idx].mark       = UI_MARK_PLAY;
            g_files[idx].resume_sec = 0u;
        } else {
            g_files[idx].resume_sec = (stored_pos == APMEM_POS_DONE) ? 0u : stored_pos;
        }
        g_ui.play_file.resume_sec = g_files[idx].resume_sec;
        g_files[idx].unplayed     = 0u;
        g_ui.last_file            = g_files[idx];
        g_ui.has_last             = 1;
        update_loc_v2_cursor(cur_dir, &g_ui.last_file, item_idx, item_total, 0u);
        g_ui.file_sel    = idx;
        g_ui.file_scroll = openfw_list_frame_sel(g_files, g_ui.file_count, g_ui.file_sel,
                                                 g_ui.file_scroll, MENU_VISIBLE_ROWS,
                                                 g_ui.files_is_grouped ? 1 : 0);

        if (rc == PLAYER_RC_AUTO_NEXT && auto_idx >= 0) {
            idx = auto_idx;
        } else if (rc == 1 && next_idx < g_ui.file_count) {
            idx = next_idx;
        } else if (rc == -1 && prev_idx >= 0) {
            idx = prev_idx;
        } else {
            break;
        }
    }
    if (any_started || (g_cfg_dirty & CFG_DIRTY_SETTINGS) != 0u) {
        (void)save_persisted_state();
    }
#if OPENFW_BT_HP
    if (bt_hp_active()) {
        uint32_t t_idle = millis();
        g_hp_idle_since_ms = t_idle ? t_idle : 1u;
    } else {
        g_hp_idle_since_ms = 0u;
    }
    if (!keys_read_rec_switch()) {
        bt_bg_rearm_if_needed();
    }
    bt_ui_sync_refresh(0);
#endif
}

static int find_music_album_dir_by_cluster(uint32_t target_cluster, int loose_root,
                                           char *out_dir, int dir_cap,
                                           char *out_ctx_title, int title_cap,
                                           exfat_entry_t *out_ent)
{
    if (!g_sd_mounted || exfat_find_path(&g_exfat_vol, "/music", out_ent) != 0 || !out_ent->is_dir) {
        return 0;
    }
    if (loose_root) {
        copy_cstr(out_dir, dir_cap, "/music");
        copy_cstr(out_ctx_title, title_cap, "Loose tracks");
        return 1;
    }
    exfat_entry_t root_ent = *out_ent;
    exfat_dir_pos_t pos1;
    for (size_t z = 0u; z < sizeof(pos1); z++) ((uint8_t *)&pos1)[z] = 0u;
    for (;;) {
        openfw_dir_batch_item_t b1[4];
        openfw_dir_batch_ctx_t ctx1 = {
            .batch        = b1,
            .cnt          = 0,
            .cap          = 4,
            .next_pos     = pos1,
            .prefix_len   = 6,
            .max_path_cap = MENU_DIR_CAP,
            .wdt_fn       = wdt_feed,
        };
        int rc1 = exfat_list_dir_resume(&g_exfat_vol, &root_ent, &pos1, openfw_dir_batch_cb, 0, &ctx1);
        for (int i = 0; i < ctx1.cnt; i++) {
            char p1[MENU_DIR_CAP];
            if (!openfw_browse_join_path(p1, (int)sizeof(p1), "/music", b1[i].name)) continue;
            if (b1[i].first_cluster == target_cluster) {
                copy_cstr(out_dir, dir_cap, p1);
                openfw_utf8_copy_clean(out_ctx_title, title_cap, b1[i].name, -1);
                out_ent->size          = b1[i].size;
                out_ent->first_cluster = b1[i].first_cluster;
                out_ent->no_fat_chain  = b1[i].no_fat_chain;
                out_ent->is_dir        = 1u;
                return 1;
            }
            exfat_entry_t d1_ent = {
                .size          = b1[i].size,
                .first_cluster = b1[i].first_cluster,
                .no_fat_chain  = b1[i].no_fat_chain,
                .is_dir        = 1u,
            };
            int p1_len = (int)openfw_browse_strlen(p1);
            exfat_dir_pos_t pos2;
            for (size_t z = 0u; z < sizeof(pos2); z++) ((uint8_t *)&pos2)[z] = 0u;
            for (;;) {
                openfw_dir_batch_item_t b2[4];
                openfw_dir_batch_ctx_t ctx2 = {
                    .batch        = b2,
                    .cnt          = 0,
                    .cap          = 4,
                    .next_pos     = pos2,
                    .prefix_len   = p1_len,
                    .max_path_cap = MENU_DIR_CAP,
                    .wdt_fn       = wdt_feed,
                };
                int rc2 = exfat_list_dir_resume(&g_exfat_vol, &d1_ent, &pos2, openfw_dir_batch_cb, 0, &ctx2);
                for (int j = 0; j < ctx2.cnt; j++) {
                    if (b2[j].first_cluster == target_cluster) {
                        if (openfw_browse_join_path(out_dir, dir_cap, p1, b2[j].name)) {
                            openfw_utf8_copy_clean(out_ctx_title, title_cap, b1[i].name, -1);
                            out_ent->size          = b2[j].size;
                            out_ent->first_cluster = b2[j].first_cluster;
                            out_ent->no_fat_chain  = b2[j].no_fat_chain;
                            out_ent->is_dir        = 1u;
                            return 1;
                        }
                    }
                }
                if (rc2 != 1) break;
                pos2 = ctx2.next_pos;
            }
        }
        if (rc1 != 1) break;
        pos1 = ctx1.next_pos;
    }
    return 0;
}

static int wav_path_is_playable(const char *dir, const char *filename);

static int shuffle_back_requested(void)
{
    key_event_t ev;
    if (keys_state(NULL) == KEY_BACK) {
        return 1;
    }
    while (keys_peek_event(&ev)) {
        if (ev.pressed && ev.key == KEY_BACK) {
            return 1;
        }
        (void)keys_pop_event(&ev);
    }
    return 0;
}

typedef struct {
    const exfat_entry_t *dir_ent;
    ui_file_entry_t *items;
    wav_loc_t       *locs;
    int              count;
    int              max_items;
    const char      *dir_path;
    const char      *after_name;
    uint32_t         total_seen;
} shuffle_win_ctx_t;

static int shuffle_win_collect_cb(const exfat_entry_t *entry, void *user)
{
    shuffle_win_ctx_t *ctx = (shuffle_win_ctx_t *)user;
    wdt_feed();
    if (entry->is_dir || entry->name[0] == '.' ||
        !openfw_is_listable_wav_entry(entry) || !openfw_wav_loc_can_pack(entry)) {
        return 0;
    }
    if (name_ends_with_ci(entry->name, ".mp3") && ctx->dir_ent &&
        openfw_dir_has_wav_sibling(&g_exfat_vol, ctx->dir_ent, entry->name)) {
        return 0;
    }
    if (ctx->after_name && ctx->after_name[0] != '\0' &&
        openfw_str_natcmp_ci(entry->name, ctx->after_name) <= 0) {
        return 0;
    }
    ctx->total_seen++;
    int n = ctx->count;
    if (n >= ctx->max_items &&
        openfw_str_natcmp_ci(entry->name, ctx->items[n - 1].filename) >= 0) {
        return 0;
    }
    int ins = (n < ctx->max_items) ? n : (n - 1);
    while (ins > 0 && openfw_str_natcmp_ci(ctx->items[ins - 1].filename, entry->name) > 0) {
        if (ins < ctx->max_items) {
            ctx->items[ins] = ctx->items[ins - 1];
            ctx->locs[ins]  = ctx->locs[ins - 1];
        }
        ins--;
    }
    if (n < ctx->max_items) {
        ctx->count++;
    }
    ui_file_entry_t *dst = &ctx->items[ins];
    for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
    copy_cstr(dst->filename, (int)sizeof(dst->filename), entry->name);
    dst->dt             = file_datetime(entry);
    dst->duration_sec   = openfw_unprobed_duration_sec(entry);
    dst->unplayed       = 1u;
    dst->channels       = 1u;
    dst->parent_hdr_idx = 0xFFu;
    openfw_wav_loc_pack(&ctx->locs[ins], entry);
    return 0;
}

static int resolve_shuffle_album_track(const exfat_entry_t *dir_ent, const char *alb_dir,
                                       const char *ctx_artist, uint16_t trk_idx,
                                       int *out_slot_idx)
{
    char prev_max[64];
    prev_max[0] = '\0';
    uint32_t rem = trk_idx;
    for (;;) {
        shuffle_win_ctx_t wctx = {
            .dir_ent    = dir_ent,
            .items      = g_files,
            .locs       = g_scan_locs,
            .count      = 0,
            .max_items  = MENU_MAX_FILES,
            .dir_path   = alb_dir,
            .after_name = prev_max,
            .total_seen = 0u,
        };
        if (exfat_list_dir_entry(&g_exfat_vol, dir_ent, shuffle_win_collect_cb, &wctx) < 0 ||
            wctx.count == 0) {
            return 0;
        }
        if (rem < (uint32_t)wctx.count) {
            openfw_compute_title_strips(g_files, wctx.count, ctx_artist);
            *out_slot_idx = (int)rem;
            return 1;
        }
        if (wctx.count < MENU_MAX_FILES || wctx.total_seen <= (uint32_t)MENU_MAX_FILES) {
            return 0;
        }
        copy_cstr(prev_max, (int)sizeof(prev_max), g_files[MENU_MAX_FILES - 1].filename);
        rem -= (uint32_t)MENU_MAX_FILES;
    }
}

static uint32_t shuffle_seed24(uint32_t s)
{
    uint32_t r = s & 0x00FFFFFFu;
    return r ? r : 1u;
}

static void run_music_shuffle(void)
{
    uint16_t indexed_total = openfw_shuffle_indexed_total(g_music_album_n, g_music_album_cnt);
    uint16_t shuffle_total = (g_ui.music_tracks > indexed_total) ? g_ui.music_tracks : indexed_total;
    if (!g_sd_mounted || g_music_album_cnt == 0u || shuffle_total == 0u) {
        return;
    }
#if OPENFW_BT_HP
    if (g_bt_bg.active) {
        bt_bg_stop("entering player");
    }
#endif
    if (!g_fg_rec_active && recorder_is_active()) {
        (void)stop_and_reload_bg_rec(0);
    }
    if (!hp_auto_connect_for_play()) {
#if OPENFW_BT_HP
        if (bt_hp_active()) {
            uint32_t t_idle = millis();
            g_hp_idle_since_ms = t_idle ? t_idle : 1u;
        } else {
            g_hp_idle_since_ms = 0u;
        }
        if (!keys_read_rec_switch()) {
            bt_bg_rearm_if_needed();
        }
        bt_ui_sync_refresh(0);
#endif
        return;
    }
    uint8_t check_restored = (g_music_shuffle.seed != 0u &&
                              g_loc_v2.lib[OPENFW_LIB_MUSIC].valid &&
                              g_loc_v2.lib[OPENFW_LIB_MUSIC].shuffle) ? 1u : 0u;
    if (g_music_shuffle.total_n != shuffle_total || g_music_shuffle.seed == 0u) {
        uint32_t seed = millis() ^ ((uint32_t)g_ui.now.second << 16) ^
                        ((uint32_t)g_ui.now.minute << 8) ^ 0xA55A1234u;
        openfw_shuffle_init(&g_music_shuffle, shuffle_total, shuffle_seed24(seed));
        check_restored = 0u;
    } else {
        g_music_shuffle.seed = shuffle_seed24(g_music_shuffle.seed);
    }

    g_ui.player_hide_cwx = 0u;
    int any_started = 0;
    uint16_t skip_attempts = 0u;
    uint16_t rev_resume_cursor = 0u;
    uint8_t lap_played = 0u;
    int step_dir = 1;
    for (;;) {
        if (keys_read_rec_switch() || shuffle_back_requested()) {
            keys_ignore_held();
            break;
        }
        uint16_t global_idx = openfw_shuffle_current(&g_music_shuffle);
        uint16_t alb_idx = 0u, trk_idx = 0u, alb_tracks = 0u;
        int      loose_rt = 0;
        char     alb_dir[MENU_DIR_CAP];
        char     ctx_artist[24];
        exfat_entry_t dir_ent = {0};
        int dir_ok = 0;
        if (global_idx < indexed_total) {
            if (!openfw_shuffle_resolve_album(g_music_album_n, g_music_album_cnt, global_idx, &alb_idx, &trk_idx)) {
                break;
            }
            alb_tracks       = g_music_album_n[alb_idx];
            uint32_t loc_val = g_music_album_loc[alb_idx];
            uint32_t alb_cls = loc_val & 0x3FFFFFFFu;
            loose_rt         = ((loc_val >> 30) & 1u) ? 1 : 0;
            dir_ok = find_music_album_dir_by_cluster(alb_cls, loose_rt, alb_dir, (int)sizeof(alb_dir),
                                                     ctx_artist, (int)sizeof(ctx_artist), &dir_ent);
        } else {
            dir_ok = openfw_shuffle_resolve_overflow(&g_exfat_vol, g_music_album_cnt,
                                                     (uint32_t)(global_idx - indexed_total),
                                                     &alb_idx, &trk_idx, &alb_tracks,
                                                     &loose_rt, alb_dir, (int)sizeof(alb_dir),
                                                     ctx_artist, (int)sizeof(ctx_artist),
                                                     &dir_ent, wdt_feed);
        }
        g_music_shuffle.cur_album = alb_idx;
        g_music_shuffle.cur_track = trk_idx;

        int slot_idx = 0;
        int trk_ok = dir_ok && resolve_shuffle_album_track(&dir_ent, alb_dir, ctx_artist, trk_idx, &slot_idx);
        if (check_restored) {
            check_restored = 0u;
            if (!trk_ok ||
                !str_eq_ci(alb_dir, g_loc_v2.lib[OPENFW_LIB_MUSIC].dir) ||
                !str_eq_ci(g_files[slot_idx].filename, g_loc_v2.lib[OPENFW_LIB_MUSIC].filename)) {
                uint32_t seed = millis() ^ ((uint32_t)g_ui.now.second << 16) ^
                                ((uint32_t)g_ui.now.minute << 8) ^ 0xA55A1234u;
                openfw_shuffle_init(&g_music_shuffle, shuffle_total, shuffle_seed24(seed));
                continue;
            }
        }
        if (!trk_ok || !wav_path_is_playable(alb_dir, g_files[slot_idx].filename)) {
            if (keys_read_rec_switch() || shuffle_back_requested()) {
                keys_ignore_held();
                break;
            }
            if (++skip_attempts >= shuffle_total) {
                break;
            }
            if (step_dir < 0 && g_music_shuffle.cursor > 0u) {
                g_music_shuffle.cursor--;
            } else {
                if (step_dir < 0 && rev_resume_cursor < g_music_shuffle.total_n) {
                    step_dir = 1;
                    g_music_shuffle.cursor = rev_resume_cursor;
                    continue;
                }
                step_dir = 1;
                if ((uint32_t)g_music_shuffle.cursor + 1u < (uint32_t)g_music_shuffle.total_n) {
                    g_music_shuffle.cursor++;
                } else {
                    g_music_shuffle.cursor = 0u;
                    if (lap_played != 0u) {
                        g_music_shuffle.seed = shuffle_seed24(openfw_shuffle_next_seed(g_music_shuffle.seed));
                        lap_played    = 0u;
                        skip_attempts = 0u;
                    }
                }
            }
            continue;
        }

        exfat_entry_t wav_ent = {0};
        openfw_wav_loc_to_exfat(&g_scan_locs[slot_idx], &wav_ent);
        fill_wav_metadata(&wav_ent, &g_files[slot_idx]);
        g_files[slot_idx].wav_probed = 1u;
        g_files[slot_idx].loose_root = loose_rt ? 1u : 0u;
        {
            char cpath[MENU_DIR_CAP + 64];
            if (openfw_browse_join_path(cpath, (int)sizeof(cpath), alb_dir, g_files[slot_idx].filename)) {
                int p = (int)openfw_browse_strlen(cpath);
                if (p >= 5 && cpath[p - 4] == '.') {
                    cpath[p - 3] = 'c';
                    cpath[p - 2] = 'w';
                    cpath[p - 1] = 'x';
                    exfat_entry_t cent;
                    g_files[slot_idx].has_transcript =
                        (exfat_find_path(&g_exfat_vol, cpath, &cent) == 0 && !cent.is_dir) ? 1u : 0u;
                }
            }
        }

        g_ui_screen            = UI_SCR_PLAYER;
        g_ui.play_has_prev     = (g_music_shuffle.cursor > 0u) ? 1u : 0u;
        g_ui.play_has_next     = 1u;
        g_ui.play_autoplay     = 1u;
        g_ui.play_is_shuffle   = 1u;
        g_ui.player_track_first = 1u;
        g_ui.play_item_idx     = (uint16_t)(trk_idx + 1u);
        g_ui.play_item_total   = alb_tracks;
        copy_cstr(g_ui.play_ctx_tag, (int)sizeof(g_ui.play_ctx_tag), "\xEE\x80\x85");
        copy_cstr(g_ui.play_ctx_title, (int)sizeof(g_ui.play_ctx_title), ctx_artist);

        apm_begin_track(alb_dir, &g_files[slot_idx], (uint16_t)(trk_idx + 1u), alb_tracks, 1u);
        if (shuffle_back_requested()) {
            apm_abort_start();
            keys_ignore_held();
            break;
        }
        int rc = openfw_play_file_ui(&g_exfat_vol, alb_dir, g_files[slot_idx].filename, &g_ui);
        check_vol_dirty();
        int back_req = openfw_player_last_user_exit() || shuffle_back_requested();
        keys_ignore_held();
        hp_player_toast_keep();
        backlight_note_activity(millis());
        if (!openfw_player_audio_started() || g_ui.play_file.filename[0] == '\0') {
            apm_abort_start();
            if (back_req || keys_read_rec_switch()
#if OPENFW_BT_HP
                || (aout_get_mode() == AOUT_MODE_HEADPHONES && !bt_hp_stream_ready())
#endif
                ) {
                break;
            }
            if (rc == -1) {
                if (step_dir > 0) {
                    rev_resume_cursor = g_music_shuffle.cursor;
                    skip_attempts     = 0u;
                }
                step_dir = -1;
            } else if (rc == 1) {
                step_dir      = 1;
                skip_attempts = 0u;
            } else if (++skip_attempts >= shuffle_total) {
                break;
            }
            if (step_dir < 0 && g_music_shuffle.cursor > 0u) {
                g_music_shuffle.cursor--;
            } else {
                if (step_dir < 0 && rev_resume_cursor < g_music_shuffle.total_n) {
                    step_dir = 1;
                    g_music_shuffle.cursor = rev_resume_cursor;
                    continue;
                }
                step_dir = 1;
                if ((uint32_t)g_music_shuffle.cursor + 1u < (uint32_t)g_music_shuffle.total_n) {
                    g_music_shuffle.cursor++;
                } else {
                    g_music_shuffle.cursor = 0u;
                    if (lap_played != 0u) {
                        g_music_shuffle.seed = shuffle_seed24(openfw_shuffle_next_seed(g_music_shuffle.seed));
                        lap_played    = 0u;
                        skip_attempts = 0u;
                    }
                }
            }
            continue;
        }
        skip_attempts = 0u;
        any_started = 1;
        lap_played = 1u;
        apm_commit_started();
        apm_end_track(rc);

        if (back_req) {
            break;
        } else if (rc == PLAYER_RC_AUTO_NEXT || rc == 1) {
            step_dir = 1;
            if ((uint32_t)g_music_shuffle.cursor + 1u < (uint32_t)g_music_shuffle.total_n) {
                g_music_shuffle.cursor++;
            } else {
                g_music_shuffle.cursor = 0u;
                g_music_shuffle.seed = shuffle_seed24(openfw_shuffle_next_seed(g_music_shuffle.seed));
                lap_played = 0u;
            }
        } else if (rc == -1) {
            rev_resume_cursor = g_music_shuffle.cursor;
            step_dir = -1;
            if (!openfw_shuffle_prev(&g_music_shuffle)) {
                break;
            }
        } else {
            break;
        }
    }

    g_ui.play_is_shuffle = 0u;
    if (any_started || (g_cfg_dirty & CFG_DIRTY_SETTINGS) != 0u) {
        (void)save_persisted_state();
    }
    reload_files_and_sd_stats();
#if OPENFW_BT_HP
    if (bt_hp_active()) {
        uint32_t t_idle = millis();
        g_hp_idle_since_ms = t_idle ? t_idle : 1u;
    } else {
        g_hp_idle_since_ms = 0u;
    }
    if (!keys_read_rec_switch()) {
        bt_bg_rearm_if_needed();
    }
    bt_ui_sync_refresh(0);
#endif
}

static int wav_path_is_playable(const char *dir, const char *filename)
{
    if (!g_sd_mounted || !dir || !filename || filename[0] == '\0') {
        return 0;
    }
    char path[MENU_DIR_CAP + 64];
    if (!openfw_browse_join_path(path, (int)sizeof(path), dir, filename)) {
        return 0;
    }
    exfat_entry_t ent;
    if (exfat_find_path(&g_exfat_vol, path, &ent) != 0 || ent.is_dir || ent.size < 24u) {
        return 0;
    }
    uint8_t hdr[512];
    if (openfw_is_m4a_name(filename)) {
        m4a_stream_info_t m4i;
        if (m4a_probe_stream(main_mp3_read_cb, &ent, ent.size,
                             hdr, (uint32_t)sizeof(hdr), &m4i) != 0 ||
            m4i.total_samples == 0u) {
            return 0;
        }
        return 1;
    }
    if (name_ends_with_ci(filename, ".mp3")) {
        mp3_stream_info_t mi;
        if (mp3_probe_stream(main_mp3_read_cb, &ent, ent.size,
                             hdr, (uint32_t)sizeof(hdr), &mi) != 0 ||
            mi.total_samples == 0u || mi.audio_bytes == 0u) {
            return 0;
        }
        return 1;
    }
    if (ent.size < 44u) {
        return 0;
    }
    uint32_t want = (ent.size > 512u) ? 512u : (uint32_t)ent.size;
    uint32_t got  = 0u;
    if (exfat_read_file(&g_exfat_vol, &ent, 0u, hdr, want, &got) != 0 || got < 44u) {
        return 0;
    }
    if (hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
        hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') {
        return 0;
    }
    wav_stream_info_t wi;
    if (wav_parse_stream(hdr, got, &wi) == 0) {
        uint32_t min_bytes = (wi.format_tag == WAV_FMT_IMA_ADPCM)
                           ? ((uint32_t)wi.channels * 4u)
                           : (uint32_t)wi.block_align;
        if (wi.total_samples == 0u || wi.data_bytes == 0u || wi.block_align == 0u ||
            wi.block_align > 4096u || wi.data_bytes < min_bytes ||
            ent.size <= (uint64_t)wi.data_offset ||
            (ent.size - (uint64_t)wi.data_offset) < (uint64_t)min_bytes) {
            return 0;
        }
        if (wi.format_tag == WAV_FMT_IMA_ADPCM) {
            uint32_t hdr_b = (uint32_t)wi.channels * 4u;
            uint32_t blk_frames = 1u + ((uint32_t)(wi.block_align - hdr_b) * 2u) / (uint32_t)wi.channels;
            if (blk_frames > (4096u / (uint32_t)wi.channels)) {
                return 0;
            }
        }
        return 1;
    }
    if (ent.size <= 512u) {
        return 0;
    }

    /* Header extends past 512 B (e.g. LIST/JUNK/bext): walk RIFF chunks up to 4096 B using hdr[512] */
    uint32_t scan_limit = (ent.size > 4096u) ? 4096u : (uint32_t)ent.size;
    uint32_t win_off    = 0u;
    uint32_t win_len    = got;
    int      have_fmt   = 0;
    int      have_fact  = 0;
    uint32_t fact_samp  = 0u;
    uint16_t fmt_tag    = 0u;
    uint16_t channels   = 0u;
    uint16_t ba         = 0u;
    uint16_t spb        = 0u;
    uint32_t pos        = 12u;

    while (pos <= scan_limit - 8u) {
        if (pos < win_off || (pos + 8u) > (win_off + win_len)) {
            uint32_t rlen = scan_limit - pos;
            if (rlen > (uint32_t)sizeof(hdr)) rlen = (uint32_t)sizeof(hdr);
            if (exfat_read_file(&g_exfat_vol, &ent, pos, hdr, rlen, &got) != 0 || got < 8u) {
                return 0;
            }
            win_off = pos;
            win_len = got;
        }
        const uint8_t *ch = &hdr[pos - win_off];
        uint32_t csize = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) |
                         ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
        uint32_t payload = pos + 8u;

        if (ch[0] == 'f' && ch[1] == 'm' && ch[2] == 't' && ch[3] == ' ') {
            if (csize < 16u || csize > (scan_limit - payload)) {
                return 0;
            }
            uint32_t fmt_need = (csize > 20u) ? 20u : csize;
            if (payload < win_off || (payload + fmt_need) > (win_off + win_len)) {
                uint32_t rlen = scan_limit - payload;
                if (rlen > (uint32_t)sizeof(hdr)) rlen = (uint32_t)sizeof(hdr);
                if (exfat_read_file(&g_exfat_vol, &ent, payload, hdr, rlen, &got) != 0 || got < fmt_need) {
                    return 0;
                }
                win_off = payload;
                win_len = got;
            }
            const uint8_t *fp = &hdr[payload - win_off];
            fmt_tag     = (uint16_t)fp[0] | ((uint16_t)fp[1] << 8);
            channels    = (uint16_t)fp[2] | ((uint16_t)fp[3] << 8);
            uint32_t sr = (uint32_t)fp[4] | ((uint32_t)fp[5] << 8) |
                          ((uint32_t)fp[6] << 16) | ((uint32_t)fp[7] << 24);
            ba          = (uint16_t)fp[12] | ((uint16_t)fp[13] << 8);
            uint16_t bits = (uint16_t)fp[14] | ((uint16_t)fp[15] << 8);
            if ((channels != 1u && channels != 2u) || sr < 8000u || sr > 192000u ||
                ba == 0u || ba > 4096u) {
                return 0;
            }
            if (fmt_tag == WAV_FMT_PCM) {
                if (bits != 16u || ba != (uint16_t)(channels * 2u)) return 0;
                spb = 1u;
            } else if (fmt_tag == WAV_FMT_IMA_ADPCM) {
                uint32_t hdr_b = (uint32_t)channels * 4u;
                if (bits != 4u || ba < hdr_b) return 0;
                if (channels == 2u && ((ba - hdr_b) & 7u) != 0u) return 0;
                uint32_t calc_spb = ((uint32_t)(ba - hdr_b) * 2u) / (uint32_t)channels + 1u;
                if (calc_spb == 0u || calc_spb > (4096u / (uint32_t)channels)) return 0;
                spb = (uint16_t)calc_spb;
                if (csize >= 20u) {
                    uint16_t cb_size = (uint16_t)fp[16] | ((uint16_t)fp[17] << 8);
                    if (cb_size >= 2u) {
                        uint16_t hdr_spb = (uint16_t)fp[18] | ((uint16_t)fp[19] << 8);
                        if (hdr_spb > 0u && hdr_spb != spb) return 0;
                    }
                }
            } else {
                return 0;
            }
            have_fmt = 1;
        } else if (ch[0] == 'f' && ch[1] == 'a' && ch[2] == 'c' && ch[3] == 't') {
            if (csize >= 4u && (scan_limit - payload) >= 4u) {
                if (payload < win_off || (payload + 4u) > (win_off + win_len)) {
                    uint32_t rlen = scan_limit - payload;
                    if (rlen > (uint32_t)sizeof(hdr)) rlen = (uint32_t)sizeof(hdr);
                    if (exfat_read_file(&g_exfat_vol, &ent, payload, hdr, rlen, &got) != 0 || got < 4u) {
                        return 0;
                    }
                    win_off = payload;
                    win_len = got;
                }
                const uint8_t *fp = &hdr[payload - win_off];
                fact_samp = (uint32_t)fp[0] | ((uint32_t)fp[1] << 8) |
                            ((uint32_t)fp[2] << 16) | ((uint32_t)fp[3] << 24);
                have_fact = 1;
            }
        } else if (ch[0] == 'd' && ch[1] == 'a' && ch[2] == 't' && ch[3] == 'a') {
            uint32_t min_bytes = (fmt_tag == WAV_FMT_IMA_ADPCM)
                               ? ((uint32_t)channels * 4u)
                               : (uint32_t)ba;
            if (!have_fmt || csize < min_bytes || ent.size <= (uint64_t)payload) {
                return 0;
            }
            uint64_t avail = ent.size - (uint64_t)payload;
            if (avail < (uint64_t)min_bytes) {
                return 0;
            }
            uint32_t eff = (csize > avail) ? (uint32_t)((avail > 0xFFFFFFFFull) ? 0xFFFFFFFFu : avail) : csize;
            uint64_t samp;
            if (fmt_tag == WAV_FMT_PCM) {
                samp = (uint64_t)(eff / ba);
            } else {
                uint32_t rem   = eff % ba;
                uint32_t hdr_b = (uint32_t)channels * 4u;
                uint32_t tail  = (rem >= hdr_b) ? (((rem - hdr_b) * 2u) / (uint32_t)channels + 1u) : 0u;
                samp = (uint64_t)(eff / ba) * (uint64_t)spb + (uint64_t)tail;
            }
            if (have_fact && fact_samp > 0u && fact_samp < samp) {
                samp = fact_samp;
            }
            return (samp > 0u) ? 1 : 0;
        }

        uint32_t step = csize + (csize & 1u);
        if (step < csize || step > (scan_limit - payload)) {
            break;
        }
        pos = payload + step;
    }
    return 0;
}

/*
 * Play dir/name, going through the file list when the file is in it so that
 * holding LEFT/RIGHT can move to the neighbouring recordings.
 */
static void play_named_file(const char *dir, ui_file_entry_t *entry)
{
    if (!wav_path_is_playable(dir, entry ? entry->filename : 0)) {
        return;
    }
#if OPENFW_BT_HP
    if (g_bt_bg.active) {
        bt_bg_stop("entering player");
    }
#endif
    if (!g_fg_rec_active && recorder_is_active()) {
        (void)stop_and_reload_bg_rec(0);
    }
    for (int i = 0; i < g_ui.file_count; i++) {
        char ed[MENU_DIR_CAP];
        entry_dir(i, ed, (int)sizeof(ed));
        if (!g_files[i].is_dir && !g_files[i].is_header && str_eq_ci(ed, dir) &&
            str_eq_ci(g_files[i].filename, entry->filename)) {
            g_files[i].resume_sec = openfw_browse_starts_with_ci(dir, "/music") ? 0u : entry->resume_sec;
            play_file_at_index(i);
            entry->resume_sec = g_ui.last_file.resume_sec;
            return;
        }
    }
    ui_file_entry_t target = *entry;
    /* Resuming a track of a book/album/autoplay folder or merged Files list that g_files[] is not showing */
    int is_rec_dir = (str_eq_ci(dir, "/record") || str_eq_ci(dir, "/record-ns")) ? 1 : 0;
    int is_lib_dir = (!(dir[0] == '/' && dir[1] == '\0') &&
                      (dir_has_autoplay_cached(dir) ||
                       openfw_browse_starts_with_ci(dir, "/audiobooks") ||
                       openfw_browse_starts_with_ci(dir, "/music"))) ? 1 : 0;
    if ((is_rec_dir && (g_browse_dir[0] != '\0' || g_browse_root[0] != '\0' || g_ui.files_is_grouped)) ||
        (is_lib_dir && (!str_eq_ci(g_browse_dir, dir) || g_ui.files_is_grouped ||
                        (str_eq_ci(dir, "/music") && !g_browse_loose_only)))) {
        if (g_browse_dir[0] == '\0' && g_browse_root[0] == '\0') {
            g_rec_file_sel    = g_ui.file_sel;
            g_rec_file_scroll = g_ui.file_scroll;
        } else if (str_eq_ci(g_browse_dir, "/audiobooks")) {
            g_books_file_sel    = g_ui.file_sel;
            g_books_file_scroll = g_ui.file_scroll;
        } else if (str_eq_ci(g_browse_dir, "/music") && !g_browse_loose_only) {
            g_music_file_sel    = g_ui.file_sel;
            g_music_file_scroll = g_ui.file_scroll;
        }
        uint32_t resume = openfw_browse_starts_with_ci(dir, "/music") ? 0u : target.resume_sec;
        if (is_rec_dir) {
            g_browse_root[0]    = '\0';
            g_browse_dir[0]     = '\0';
            g_browse_loose_only = 0u;
            g_ui.file_sel       = g_rec_file_sel;
            g_ui.file_scroll    = g_rec_file_scroll;
        } else {
            copy_cstr(g_browse_root, (int)sizeof(g_browse_root),
                      openfw_browse_starts_with_ci(dir, "/audiobooks") ? "/audiobooks" :
                      (openfw_browse_starts_with_ci(dir, "/music") ? "/music" : ""));
            g_browse_loose_only = str_eq_ci(dir, "/music") ? 1u : 0u;
            copy_cstr(g_browse_dir, (int)sizeof(g_browse_dir), dir);
            g_ui.file_sel       = 0;
            g_ui.file_scroll    = 0;
        }
        reload_files_and_sd_stats();
        for (int i = 0; i < g_ui.file_count; i++) {
            char ed[MENU_DIR_CAP];
            entry_dir(i, ed, (int)sizeof(ed));
            if (!g_files[i].is_dir && !g_files[i].is_header && str_eq_ci(ed, dir) &&
                str_eq_ci(g_files[i].filename, target.filename)) {
                g_files[i].resume_sec = resume;
                play_file_at_index(i);
                entry->resume_sec = g_ui.last_file.resume_sec;
                return;
            }
        }
    }
    if (!hp_auto_connect_for_play()) {
#if OPENFW_BT_HP
        if (bt_hp_active()) {
            uint32_t t_idle = millis();
            g_hp_idle_since_ms = t_idle ? t_idle : 1u;
        } else {
            g_hp_idle_since_ms = 0u;
        }
        if (!keys_read_rec_switch()) {
            bt_bg_rearm_if_needed();
        }
        bt_ui_sync_refresh(0);
#endif
        return;
    }
#if OPENFW_BT_HP
    if (g_bt_bg.active) {
        bt_bg_stop("entering player");
    }
#endif
    if (!g_fg_rec_active && recorder_is_active()) {
        (void)stop_and_reload_bg_rec(0);
    }
    uint16_t keep_idx = 0u, keep_tot = 0u;
    for (uint32_t l = 0u; l < OPENFW_LIB_COUNT; l++) {
        if (g_loc_v2.lib[l].valid &&
            str_eq_ci(g_loc_v2.lib[l].dir, dir) &&
            str_eq_ci(g_loc_v2.lib[l].filename, target.filename)) {
            keep_idx = g_loc_v2.lib[l].item_idx;
            keep_tot = g_loc_v2.lib[l].item_total;
            break;
        }
    }
    g_ui_screen            = UI_SCR_PLAYER;
    g_ui.play_has_prev     = 0u;
    g_ui.play_has_next     = 0u;
    g_ui.play_autoplay     = 0u;
    g_ui.play_is_shuffle   = 0u;
    g_ui.player_hide_cwx   = 0u;
    g_ui.player_track_first = (openfw_browse_starts_with_ci(dir, "/music") || g_ui.cfg.skip_mode == UI_SKIP_TRACK) ? 1u : 0u;
    g_ui.play_item_idx     = keep_idx;
    g_ui.play_item_total   = keep_tot;
    g_ui.play_ctx_tag[0]   = '\0';
    if (str_eq_ci(dir, "/music")) {
        target.loose_root = 1u;
        copy_cstr(g_ui.play_ctx_title, (int)sizeof(g_ui.play_ctx_title), "Loose tracks");
    } else {
        target.loose_root = 0u;
        openfw_format_browse_title(g_ui.play_ctx_title, (int)sizeof(g_ui.play_ctx_title), dir);
    }
    apm_begin_track(dir, &target, keep_idx, keep_tot, 0u);
    int rc = openfw_play_file_ui(&g_exfat_vol, dir, target.filename, &g_ui);
    check_vol_dirty();
    keys_ignore_held();
    hp_player_toast_keep();
    backlight_note_activity(millis());
    if (!openfw_player_audio_started() || g_ui.play_file.filename[0] == '\0') {
        apm_abort_start();
        if ((g_cfg_dirty & CFG_DIRTY_SETTINGS) != 0u) {
            (void)save_persisted_state();
        }
    } else {
        apm_commit_started();
        apm_end_track(rc);
        int ended      = (rc == PLAYER_RC_AUTO_NEXT || g_ui.play_state == 2u) ? 1 : 0;
        int calibrated = openfw_player_pos_calibrated();
        uint32_t stored_pos = (ended || calibrated)
                            ? apm_file_store_pos(&g_ui.play_file, ended)
                            : g_ui.play_file.resume_sec;
        g_ui.play_file.resume_sec = (stored_pos == APMEM_POS_DONE || openfw_browse_starts_with_ci(dir, "/music")) ? 0u : stored_pos;
        entry->resume_sec = g_ui.play_file.resume_sec;
        g_ui.last_file = g_ui.play_file;
        g_ui.has_last  = 1;
        update_loc_v2_cursor(dir, &g_ui.last_file, keep_idx, keep_tot, 0u);
        (void)save_persisted_state();
    }
#if OPENFW_BT_HP
    if (bt_hp_active()) {
        uint32_t t_idle = millis();
        g_hp_idle_since_ms = t_idle ? t_idle : 1u;
    } else {
        g_hp_idle_since_ms = 0u;
    }
    if (!keys_read_rec_switch()) {
        bt_bg_rearm_if_needed();
    }
    bt_ui_sync_refresh(0);
#endif
}

static void delete_selected_file(uint32_t now_ms)
{
    if (!g_sd_mounted || g_ui.file_sel < 0 || g_ui.file_sel >= g_ui.file_count ||
        g_browse_dir[0] != '\0' || g_browse_root[0] != '\0') {
        return;
    }
    int sel = g_ui.file_sel;
    char dir[MENU_DIR_CAP];
    entry_dir(sel, dir, (int)sizeof(dir));
    const char *name = g_files[sel].filename;
    int id_ok = openfw_delete_allowed(g_bg_fs_dirty, dir, name,
                                      recorder_is_active(), recorder_get_filename());
    int deleted_was_last = (g_ui.has_last &&
                            str_eq_ci(loc_active_dir(), dir) &&
                            str_eq_ci(g_ui.last_file.filename, name)) ? 1 : 0;
    if (id_ok) {
#if OPENFW_BT_HP
        if (g_bt_bg.active) {
            bt_bg_stop("file delete");
        }
#endif
        id_ok = openfw_delete_allowed(g_bg_fs_dirty, dir, name,
                                      recorder_is_active(), recorder_get_filename());
    }
    exfat_entry_t disk_ent = {0};
    if (id_ok) {
        char full_path[MENU_DIR_CAP + 64];
        id_ok = (openfw_browse_join_path(full_path, (int)sizeof(full_path), dir, name) &&
                 exfat_find_path(&g_exfat_vol, full_path, &disk_ent) == 0 &&
                 openfw_entry_matches_identity(&disk_ent, &g_files[sel], &g_scan_locs[sel]))
              ? 1 : 0;
    }
    int mig_prepared = 0;
    if (id_ok) {
        if (!recorder_is_active()) {
            apm_flush();
        }
        if (openfw_browse_ends_with_ci(name, ".wav")) {
            char pre_sib[64];
            exfat_entry_t pre_sib_ent;
            if (swap_audio_companion_name(pre_sib, (int)sizeof(pre_sib), name)) {
                int pre_sib_st = dir_audio_entry_state(dir, pre_sib, &pre_sib_ent);
                if (pre_sib_st < 0) {
                    id_ok = 0;
                } else if (pre_sib_st == 1) {
                    if (apmem_migrate_prepare(&g_exfat_vol, dir,
                                              disk_ent.name, (uint32_t)disk_ent.size,
                                              pre_sib_ent.name, (uint32_t)pre_sib_ent.size) != 0) {
                        id_ok = 0;
                    } else {
                        mig_prepared = 1;
                    }
                }
            }
        }
    }
    if (!id_ok) {
        reload_files_and_sd_stats();
        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_DEL_FAILED), UI_COL_AMBER, now_ms, 1500u);
    } else {
        int rc = exfat_delete_file(&g_exfat_vol, dir, name);
        if (mig_prepared) {
            (void)apmem_migrate_finalize(&g_exfat_vol, dir);
        }
        int gone = (rc == 0) ? 1 : (dir_audio_entry_state(dir, name, 0) == 0);
        if (gone) {
            /* Also remove matching .cwx sidecar iff BOTH .wav and .mp3 are definitively absent (never on lookup error) */
            int surviving_sibling = 0;
            char sib_name[64];
            exfat_entry_t sib_ent;
            if (swap_audio_companion_name(sib_name, (int)sizeof(sib_name), name)) {
                int sib_st = dir_audio_entry_state(dir, sib_name, &sib_ent);
                if (sib_st == 1) {
                    surviving_sibling = 1;
                } else if (sib_st == 0) {
                    int len = (int)openfw_browse_strlen(sib_name);
                    if (len >= 5 && sib_name[len - 4] == '.') {
                        sib_name[len - 3] = 'c';
                        sib_name[len - 2] = 'w';
                        sib_name[len - 1] = 'x';
                        (void)exfat_delete_file(&g_exfat_vol, dir, sib_name);
                    }
                }
            } else if (openfw_is_m4a_name(name)) {
                copy_cstr(sib_name, (int)sizeof(sib_name), name);
                int len = (int)openfw_browse_strlen(sib_name);
                if (len >= 5 && sib_name[len - 4] == '.') {
                    sib_name[len - 3] = 'c';
                    sib_name[len - 2] = 'w';
                    sib_name[len - 1] = 'x';
                    (void)exfat_delete_file(&g_exfat_vol, dir, sib_name);
                }
            }
            if (surviving_sibling && g_apm_pend.pending &&
                str_eq_ci(g_apm_pend.dir, dir) && str_eq_ci(g_apm_pend.name, name)) {
                copy_cstr(g_apm_pend.name, (int)sizeof(g_apm_pend.name), sib_ent.name);
                g_apm_pend.tag = (uint32_t)sib_ent.size;
            }
            if (deleted_was_last) {
                if (surviving_sibling &&
                    swap_audio_companion_name(sib_name, (int)sizeof(sib_name), name)) {
                    uint32_t keep_resume = g_ui.last_file.resume_sec;
                    copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), sib_name);
                    fill_wav_metadata(&sib_ent, &g_ui.last_file);
                    g_ui.last_file.resume_sec = clamp_resume_if_known(keep_resume, &g_ui.last_file);
                    g_ui.last_file.wav_probed = 1u;
                    update_loc_v2_cursor(dir, &g_ui.last_file,
                                         g_loc_v2.lib[g_loc_v2.active_lib].item_idx,
                                         g_loc_v2.lib[g_loc_v2.active_lib].item_total,
                                         g_loc_v2.lib[g_loc_v2.active_lib].shuffle);
                } else {
                    g_ui.has_last                 = 0;
                    g_ui.last_file.filename[0]    = '\0';
                    g_ui.last_file.resume_sec     = 0u;
                    g_ui.last_file.duration_sec   = 0u;
                    g_ui.last_file.has_transcript = 0u;
                    g_ui.last_file.in_record_dir  = 0u;
                    g_ui.last_file.in_record_ns   = 0u;
                    update_loc_v2_cursor("", 0, 0u, 0u, 0u);
                }
            }
            reload_files_and_sd_stats();
            if (deleted_was_last) {
                (void)save_persisted_state();
            }
        }
        if (rc == 0) {
            ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_DELETED), UI_COL_GREEN, now_ms, 1500u);
        } else {
            ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_DEL_FAILED), UI_COL_AMBER, now_ms, 1500u);
        }
    }
#if OPENFW_BT_HP
    if (g_phone_cfg.auto_sync && has_untranscribed_recording()) {
        bt_bg_rearm_if_needed();
    } else if ((g_record_unsynced_count & UNSYNCED_KNOWN_BIT) != 0u &&
               !has_untranscribed_recording() && g_phone_cfg.sync_pending) {
        g_phone_cfg.sync_pending = 0u;
        g_phone_cfg_dirty        = 1u;
        (void)save_persisted_state();
    }
    bt_ui_sync_refresh(0);
#endif
}

static void salvage_stopped_recording(uint32_t now_ms, int allow_bg_start)
{
    const char *saved_name = recorder_get_filename();
    if (g_browse_dir[0] != '\0') {
        apm_save_focus_sel();
        g_browse_dir[0]     = '\0';
        g_browse_root[0]    = '\0';
        g_browse_loose_only = 0u;
        g_ui.file_sel       = g_rec_file_sel;
        g_ui.file_scroll    = g_rec_file_scroll;
    }
    if (g_boot_scan_deferred) {
        complete_deferred_boot_scan();
    } else {
        reload_files_and_sd_stats();
    }
    if (saved_name && saved_name[0] != '\0') {
        for (int i = 0; i < g_ui.file_count; i++) {
            char ed[MENU_DIR_CAP];
            entry_dir(i, ed, (int)sizeof(ed));
            if (!g_files[i].is_dir && str_eq_ci(ed, "/record") &&
                str_eq_ci(g_files[i].filename, saved_name)) {
                g_ui.last_file = g_files[i];
                update_loc_v2_cursor("/record", &g_ui.last_file, 0u, 0u, 0u);
                g_ui.has_last  = 1;
                break;
            }
        }
    }
    sync_mark_saved_recording_pending(now_ms, allow_bg_start);
    save_persisted_state();
}

static uint32_t finalized_rec_display_sec(uint8_t rec_ch, uint32_t seg_bytes, const char *rec_name)
{
    if (recorder_get_split_count() > 0u) {
        if (g_ui.has_last && rec_name && rec_name[0] != '\0' &&
            str_eq_ci(g_ui.last_file.filename, rec_name)) {
            return g_ui.last_file.duration_sec;
        }
        if (seg_bytes > 44u) {
            return (seg_bytes - 44u) / (32000u * (uint32_t)(rec_ch ? rec_ch : 1u));
        }
    }
    return recorder_get_seconds();
}

static void stop_fg_rec_lowbatt(uint32_t now_ms, int *rec_active, int *rec_salvaged_stop,
                                uint32_t *prev_split_count, int *dirty)
{
    int     was_active_lb = recorder_is_active();
    uint8_t rec_ch        = recorder_get_channels();
    (void)recorder_stop();
    apm_flush();
    if (was_active_lb &&
        (recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u)) {
        uint32_t seg_bytes = recorder_get_committed_bytes();
        {
            const char *lb_name = recorder_get_filename();
            if (lb_name && lb_name[0] != '\0') {
                copy_cstr(g_ui.rec_filename, (int)sizeof(g_ui.rec_filename), lb_name);
            } else {
                g_ui.rec_filename[0] = '\0';
            }
        }
        salvage_stopped_recording(now_ms, 0);
        g_ui.rec_sec = finalized_rec_display_sec(rec_ch, seg_bytes, g_ui.rec_filename);
    } else {
        g_ui.rec_filename[0] = '\0';
        g_ui.rec_sec         = 0u;
    }
    *rec_active        = 0;
    g_ui.rec_stopped   = 1u;
    *rec_salvaged_stop = 1;
    *prev_split_count  = 0u;
    copy_cstr(g_ui.rec_stop_reason, (int)sizeof(g_ui.rec_stop_reason),
              ui_tr_lang(g_ui.cfg.lang, UI_STR_LOW_BATTERY));
    backlight_wake(now_ms);
    if (dirty) {
        *dirty = 1;
    }
}

static void stop_fg_rec_on_error(uint32_t now_ms, int was_active_before,
                                 int *rec_active, int *rec_salvaged_stop,
                                 uint32_t *prev_split_count, int *dirty,
                                 uint32_t *last_sd_probe, int *prev_sd_init)
{
    uint8_t rec_ch = recorder_get_channels();
    (void)recorder_stop();
    apm_flush();
    *rec_active       = 0;
    g_ui.rec_stopped  = 1u;
    if (was_active_before &&
        (recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u)) {
        uint32_t seg_bytes = recorder_get_committed_bytes();
        {
            const char *err_name = recorder_get_filename();
            if (err_name && err_name[0] != '\0') {
                copy_cstr(g_ui.rec_filename, (int)sizeof(g_ui.rec_filename), err_name);
            } else {
                g_ui.rec_filename[0] = '\0';
            }
        }
        salvage_stopped_recording(now_ms, 1);
        g_ui.rec_sec = finalized_rec_display_sec(rec_ch, seg_bytes, g_ui.rec_filename);
    } else {
        g_ui.rec_filename[0] = '\0';
        g_ui.rec_sec         = 0u;
    }
    *rec_salvaged_stop = 1;
    *prev_split_count  = 0u;
    uint32_t fmb = 1u, tmb = 0u;
    const char *reason = ui_tr_lang(g_ui.cfg.lang, UI_STR_WRITE_ERROR);
    if (g_sd_card.initialized && g_sd_mounted &&
        exfat_stat_fs(&g_exfat_vol, &fmb, &tmb) == 0 && fmb == 0u) {
        reason = ui_tr_lang(g_ui.cfg.lang, UI_STR_STORAGE_FULL);
    }
    if (!g_sd_card.initialized) {
        if (*prev_sd_init) {
            *last_sd_probe = now_ms;
        }
        *prev_sd_init = 0;
        if (g_sd_mounted || g_ui.sd_ok) {
            reload_files_and_sd_stats();
        }
    }
    copy_cstr(g_ui.rec_stop_reason, (int)sizeof(g_ui.rec_stop_reason), reason);
    backlight_wake(now_ms);
    if (dirty) {
        *dirty = 1;
    }
}

#if OPENFW_ENABLE_USB_EXP
static const openfw_exp_api_t k_exp_api = {
    .magic                 = OPENFW_EXP_ABI_MAGIC,
    .arena_base            = 0,
    .arena_size            = OPENFW_EXP_ARENA_SIZE,
    .out_buf               = 0,
    .out_size              = OPENFW_EXP_OUT_SIZE,
    .out_len_ptr           = 0,
    .wdt_feed              = wdt_feed,
    .millis                = millis,
    .us_timer_now          = us_timer_now,
    .udelay                = udelay,
    .mdelay                = mdelay,
    .log_reset             = openfw_log_reset,
    .log_putc              = openfw_log_putc,
    .log_puts              = openfw_log_puts,
    .log_u32               = openfw_log_u32,
    .log_hex               = openfw_log_hex,
    .pmu_read_reg          = pmu_read_reg,
    .pmu_write_reg         = pmu_write_reg,
    .pmu_read_vbat_mv      = pmu_read_vbat_mv,
    .pmu_is_vbus_present   = pmu_is_vbus_present,
    .key_onoff_init        = key_onoff_init,
    .key_onoff_pressed     = key_onoff_pressed,
    .keys_read_adc         = keys_read_adc,
    .keys_decode           = keys_decode,
    .keys_read_rec_switch  = keys_read_rec_switch,
    .keys_read_hp_detect   = keys_read_hp_detect,
    .lcd_set_rotation      = lcd_set_rotation,
    .lcd_get_width         = lcd_get_width,
    .lcd_get_height        = lcd_get_height,
    .lcd_fill_rect         = lcd_fill_rect,
    .lcd_draw_str          = lcd_draw_str,
    .lcd_backlight_set     = lcd_backlight_set,
    .sd_write_file         = openfw_exp_sd_write_file,
    .sd_dump_log           = openfw_exp_sd_dump_log,
    .audio_capture_start   = audio_capture_start,
    .audio_capture_stop    = audio_capture_stop,
    .audio_pop_frame       = audio_pop_frame,
    .audio_get_peak_pct    = audio_get_peak_pct,
    .audio_get_frames      = audio_get_frames,
    .audio_get_overruns    = audio_get_overruns,
    .set_dmac_ch0_irq      = openfw_exp_set_dmac_ch0_irq,
    .bt_rf_init_calibrated = bt_rf_init_calibrated,
#if OPENFW_BT_PHONE              /* NULL without phone mode (BT=0, HCI probe): exp/exp_bt.c checks */
    .bt_xrec_start         = bt_xrec_start,
    .bt_xrec_poll          = bt_xrec_poll,
    .bt_xrec_stop          = bt_xrec_stop,
    .bt_xrec_open_pairing  = bt_xrec_open_pairing,
    .bt_xrec_get_status    = bt_xrec_get_status,
#endif
};
#endif

#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
/* bt_port/hci_probe.c: plan M5 Exp 1 stage A (make BT=1 HCI_PROBE=1). Hooks kept below M:1289 (docs cite lines). */
void hci_probe_start(exfat_vol_t *vol, int sd_mounted);
int  hci_probe_running(void);  /* recording refused, USB MSC deferred until the probe's END */
void hci_probe_poll(exfat_vol_t *vol, int sd_mounted); /* after END: writes SD:/HCIPROBE.LOG (app task owns the FS) */
#endif

int openfw_main(void)
{
    wdt_feed();
    /* 3-strike boot-loop guard using AON_BACKUP(7) */
    uint32_t b7 = openfw_mmio_rd32(AON_BACKUP_ADDR(7u));
    uint32_t boot_strikes = ((b7 & 0xFFFF0000u) == OPENFW_BOOT_STRIKE_MAGIC) ? (b7 & 0xFFFFu) : 0u;
    if (boot_strikes >= OPENFW_BOOT_MAX_STRIKES) {
        openfw_mmio_wr32(AON_BACKUP_ADDR(7u), 0u);
        pmu_reboot_to_usb_bootloader();
    }
    openfw_mmio_wr32(AON_BACKUP_ADDR(7u), OPENFW_BOOT_STRIKE_MAGIC | ((boot_strikes + 1u) & 0xFFFFu));
    g_openfw_boot_strike_counted = 1u;

    /* Snapshot any warm-reset .noinit breadcrumbs before re-arming for this boot */
    g_crash_write_tries   = 0u;
    g_cpu1_crash_captured = 0u;
    g_cpu1_crash_logged   = 0u;
    g_cpu1_crash_tries    = 0u;
    openfw_log_set_frozen(0);
    openfw_crash_bc_t prev_bc = { 0 };
    int has_prev_bc = openfw_crash_bc_is_valid(&g_crash_bc);
    if (has_prev_bc) {
        prev_bc = g_crash_bc;
    }

    uint32_t prev_f0     = openfw_mmio_rd32(AON_BACKUP_ADDR(0u));
    uint32_t prev_pc     = openfw_mmio_rd32(AON_BACKUP_ADDR(1u));
    uint32_t prev_lr     = openfw_mmio_rd32(AON_BACKUP_ADDR(2u));
    uint32_t prev_cfsr   = openfw_mmio_rd32(AON_BACKUP_ADDR(3u));
    uint32_t prev_bfar   = openfw_mmio_rd32(AON_BACKUP_ADDR(4u));
    uint32_t prev_in_exp = openfw_mmio_rd32(AON_BACKUP_ADDR(5u));
    int has_prev_fault = ((prev_f0 & OPENFW_FAULT_MAGIC_MASK) == OPENFW_FAULT_MAGIC_BASE) ? 1 : 0;
    uint8_t pre_crash_wrapped = (uint8_t)openfw_log_has_wrapped();
#if OPENFW_BT_HP && OPENFW_LOGS
    /* bt.log: after a soft reboot the lines of the session that ended in it (XREC REBOOT, OTA, a BT hard path: no
     * card write there) are appended first; else this boot's lines only */
    if (openfw_bt_log_pos_resume(&g_btlog_keep, &g_openfw_log, openfw_log_is_valid(), &g_btlog_pos)) {
        g_btlog_dirty = 1u;
    }
    openfw_bt_log_keep_set(&g_btlog_keep, &g_btlog_pos);
#endif
    if (has_prev_fault) {
        g_prev_fault_code = prev_f0;
    } else {
        g_prev_fault_code = 0u;
    }
    /* BT hard paths in a row (0xB1): a second one keeps Bluetooth off for the boot, the first only holds it off */
    g_prev_bt_fault_streak = openfw_bt_fault_streak_next(openfw_mmio_rd32(AON_BACKUP_ADDR(OPENFW_BT_FAULT_STREAK_AON)),
                                                         g_prev_fault_code == OPENFW_FAULT_BT,
                                                         OPENFW_BT_FAULT_STREAK_MAGIC);
    openfw_mmio_wr32(AON_BACKUP_ADDR(OPENFW_BT_FAULT_STREAK_AON),
                     OPENFW_BT_FAULT_STREAK_MAGIC | (g_prev_bt_fault_streak & 0xFFFFu));

    systick_init(96000000u); /* Boosted in .ram_boot: PLL0 192 MHz / 2 */
    rtc_ensure_running();
    uint8_t  boot_pmu_pon0 = pmu_read_reg(0x27u);
    uint8_t  boot_pmu_pon1 = pmu_read_reg(0x28u);
    uint8_t  boot_pmu_poff = pmu_read_reg(0x29u);
    uint8_t  boot_pmu24    = pmu_read_reg(0x24u);
    uint8_t  boot_pmu26    = pmu_read_reg(0x26u);
    uint32_t boot_vbat_mv  = pmu_read_vbat_mv();

    /* Publish .noinit pending crash BEFORE clearing AON_BACKUP(0) or breadcrumbs so
     * a warm reset during recovery boot (SD/LCD init) never loses the fault report. */
    if (has_prev_fault) {
        g_pending_crash.magic = 0u;
        g_pending_crash.guard = 0u;
        CRASH_BC_BARRIER();
        openfw_crash_report_t rep = { 0 };
        rtc_get(&rep.dt);
        sanitize_rtc(&rep.dt);
        rep.fw_ver       = BOARD_FW_VERSION_STR;
        rep.fault_code   = prev_f0;
        rep.pc           = prev_pc;
        rep.lr           = prev_lr;
        rep.cfsr         = prev_cfsr;
        rep.bfar         = prev_bfar;
        rep.in_exp       = prev_in_exp;
        rep.strike       = boot_strikes + 1u;
        rep.vbat_mv      = boot_vbat_mv;
        rep.pmu_pon0     = boot_pmu_pon0;
        rep.pmu_pon1     = boot_pmu_pon1;
        rep.pmu_poff     = boot_pmu_poff;
        rep.pmu_24       = boot_pmu24;
        rep.pmu_26       = boot_pmu26;
        rep.ring_wrapped = pre_crash_wrapped;
        rep.has_bc       = (uint8_t)has_prev_bc;
        if (has_prev_bc) {
            rep.bc = prev_bc;
        }
        g_pending_crash.rep = rep;
        CRASH_BC_BARRIER();
        g_pending_crash.guard = PENDING_CRASH_GUARD;
        g_pending_crash.magic = PENDING_CRASH_MAGIC;
        CRASH_BC_BARRIER();
        openfw_mmio_wr32(AON_BACKUP_ADDR(0u), 0u);
    }
    *(volatile uint32_t *)&g_crash_bc.magic = 0u;
    *(volatile uint16_t *)&g_crash_bc.guard = 0u;
    if (pending_crash_is_valid() && openfw_log_is_valid()) {
        /* Keep pre-crash SRAM ring frozen until g_pending_crash commits to SD */
        openfw_log_set_frozen(1);
    }

    pmu_unattended_init();
    wdt_start_reset(32u, 0x2Fu);
    wdt_feed();

    /* Emit early UART0 banner before keys_init() switches PD0 to SARADC */
    uart0_init_115200();
    uart0_puts("\n=== Cassini OpenFW (SL6801 Dual-Core CPU1 + Quad XIP + SRAM FastPath) ===\n");
    uart0_puts("CPU=96MHz XIP=");
    if (g_openfw_xip_mode == OPENFW_XIP_MODE_QUAD_48M) {
        uart0_puts("4W@48M");
    } else if (g_openfw_xip_mode == OPENFW_XIP_MODE_DUAL_48M) {
        uart0_puts("2W@48M");
    } else {
        uart0_puts("1W@24M");
    }
    uart0_puts(" CPU_ID=");
    uart0_put_u32(openfw_mmio_rd32(SYSCTL_CPU_ID_ADDR));
    uart0_puts(" VBAT_MV=");
    uart0_put_u32(boot_vbat_mv);
    uart0_puts(" PMU_PON=");
    uart0_put_hex(boot_pmu_pon0);
    uart0_puts("/");
    uart0_put_hex(boot_pmu_pon1);
    uart0_puts(" PMU_POFF=");
    uart0_put_hex(boot_pmu_poff);
    uart0_puts(" PMU_24=");
    uart0_put_hex(boot_pmu24);
    uart0_puts(" PMU_26=");
    uart0_put_hex(boot_pmu26);
    uart0_puts(" STRIKE=");
    uart0_put_u32(boot_strikes + 1u);
    uart0_puts("\n");
    if (has_prev_fault) {
        uart0_puts("PREV_FAULT=");
        uart0_put_hex(prev_f0);
        uart0_puts(" PC=");
        uart0_put_hex(prev_pc);
        uart0_puts(" LR=");
        uart0_put_hex(prev_lr);
        uart0_puts(" CFSR=");
        uart0_put_hex(prev_cfsr);
        uart0_puts(" BFAR=");
        uart0_put_hex(prev_bfar);
        uart0_puts(" IN_EXP=");
        uart0_put_u32(prev_in_exp);
        uart0_puts("\n");
    }

    ui_settings_defaults(&g_ui.cfg);
    sync_saved_vols();
    ui_i18n_set_lang(g_ui.cfg.lang);
    g_ui.home_focus = 1u; /* Default focus: Files */
    g_ui.spec       = &g_spec;
    copy_cstr(g_ui.bt_name, (int)sizeof(g_ui.bt_name), "HW_76");
    apply_cfg_to_recorder();
    /* Configure PB6 Record slide switch early so power-on with REC ON skips splash/Home */
    gpio_set_mux(GPIO_PORT_B, 6u, 0u);

    /* Overlap SD init + exFAT mount + file/bitmap scan inside ST7735S mandatory 120 ms SLPOUT wait */
    uint64_t t_boot0    = us_timer_now();
    uint64_t t_slpout   = lcd_init_begin();
    uint32_t lcd_b_us   = (uint32_t)(t_slpout - t_boot0);
    uint32_t sd_us      = 0u;
    uint32_t mnt_us     = 0u;
    probe_microsd_mount_only(1, &sd_us, &mnt_us);

    int boot_rec = keys_read_rec_switch();
#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
    boot_rec = 0;
#endif
#if OPENFW_BT_BENCH
    if (boot_rec && g_sd_mounted) {
        exfat_entry_t bench_ent;
        if (exfat_find_path(&g_exfat_vol, "/BTBENCH.RUN", &bench_ent) == 0) {
            boot_rec = 0;
        }
    }
#endif

    uint64_t t_scan0    = us_timer_now();
    int      cpu1_ok    = 0;
    if (boot_rec) {
        /* Direct-to-record boot: overlap settings load, keypad/SARADC init and CPU1 LVGL boot inside SLPOUT
         * while deferring the multi-directory library scan until recording ends. */
        g_boot_scan_deferred = 1u;
        load_persisted_state_fast_rec();
        flush_pending_boot_crash();
#if OPENFW_BT_HP
        bt_hp_set_boot_volume(&g_exfat_vol, &g_sd_mounted);
        g_ui.bt_out_mode = bt_hp_out_mode();
        aout_set_mode((aout_mode_t)g_ui.bt_out_mode);
        bt_phone_cfg_defaults(&g_phone_cfg);
        (void)bt_phone_cfg_load(&g_phone_cfg);
        g_ui.bt_auto_sync = g_phone_cfg.auto_sync;
        g_ui.bt_auto_off  = g_phone_cfg.auto_off_idx;
        bt_bg_rearm_if_needed();
        bt_ui_sync_refresh(0);
#endif
        if (g_sd_mounted) {
            uart0_puts("SD: OK (fast-rec)\n");
        }
        uart0_puts("Switching PD0 to SARADC key ladder & entering main loop...\n");
        keys_init();
        key_onoff_init();
        audio_pa_set(0);
        (void)key_onoff_poll();
        cpu1_ok       = cpu1_ui_start();
        g_cpu1_booted = cpu1_ok;
    } else {
        g_boot_scan_deferred = 0u;
        rescan_media_libraries();
        reload_files_and_sd_stats();
    }
    uint32_t scan_us    = (uint32_t)(us_timer_now() - t_scan0);
    uint64_t t_lcdf0    = us_timer_now();
    lcd_init_finish(t_slpout);
    uint32_t lcd_f_us   = (uint32_t)(us_timer_now() - t_lcdf0);
    lcd_set_rotation(1); /* Landscape 160x80 */
    g_cur_bl_pct = 255u;

    if (!boot_rec) {
        /* Light the Cassini splash immediately before loading persisted state */
        uint64_t t_fill0 = us_timer_now();
        lcd_fill_rect(0u, 0u, 160u, 80u, UI_COL_BLACK);
        uint32_t fill_us = (uint32_t)(us_timer_now() - t_fill0);
        openfw_log_puts("LCD_FILL_US=");
        openfw_log_u32(fill_us);
        openfw_log_putc('\n');
        lcd_blit_rgb565((uint16_t)((160u - CASSINI_SPLASH_80X40_WIDTH) / 2u), 14u,
                        CASSINI_SPLASH_80X40_WIDTH, CASSINI_SPLASH_80X40_HEIGHT,
                        CASSINI_SPLASH_80X40);
        backlight_apply(user_bl_pct());

        if (g_sd_mounted) {
            uart0_puts("SD: OK ");
            uart0_put_u32((uint32_t)g_ui.file_count);
            uart0_puts("f\n");
        }
        load_persisted_state();
        flush_pending_boot_crash();
#if OPENFW_BT_HP
        bt_hp_set_boot_volume(&g_exfat_vol, &g_sd_mounted);
        g_ui.bt_out_mode = bt_hp_out_mode();                   /* SD:/bt_hp_cfg.bin (not settings.bin, design §6.6) */
        aout_set_mode((aout_mode_t)g_ui.bt_out_mode);
        bt_phone_cfg_defaults(&g_phone_cfg);
        (void)bt_phone_cfg_load(&g_phone_cfg);
        g_ui.bt_auto_sync = g_phone_cfg.auto_sync;
        g_ui.bt_auto_off  = g_phone_cfg.auto_off_idx;
        bt_bg_rearm_if_needed();
        bt_ui_sync_refresh(0);
#endif
    }

    openfw_log_puts("BOOT_US LCDB=");
    openfw_log_u32(lcd_b_us);
    openfw_log_puts(" SD=");
    openfw_log_u32(sd_us);
    openfw_log_puts(" MNT=");
    openfw_log_u32(mnt_us);
    openfw_log_puts(" LCDF=");
    openfw_log_u32(lcd_f_us);
    openfw_log_puts(" SCAN=");
    openfw_log_u32(scan_us);
    openfw_log_putc('\n');

    if (!boot_rec) {
        uart0_puts("Switching PD0 to SARADC key ladder & entering main loop...\n");
        keys_init();
        key_onoff_init();
        audio_pa_set(0);
        /* Skip the boot animation when the Record slider is already ON */
        if (!keys_read_rec_switch()) {
            play_boot_animation();
        }
        /* Discard any residual power-on button edges latched during boot */
        (void)key_onoff_poll();
        /* Boot Cortex-M4F CPU1 as dedicated LVGL/LCD rendering core (auto-fallback on QEMU) */
        cpu1_ok       = cpu1_ui_start();
        g_cpu1_booted = cpu1_ok;
    }
    openfw_log_puts("CPU1=");
    openfw_log_puts(cpu1_ok ? "ON" : "OFF");
    openfw_log_puts(" WFE=");
    openfw_log_u32(g_cpu1_wfe_ok);
    if (g_cpu1_faulted) {
        openfw_log_puts(" FAULT_PC=");
        openfw_log_hex(g_cpu1_fault_pc);
        openfw_log_puts(" CFSR=");
        openfw_log_hex(g_cpu1_fault_cfsr);
    }
    openfw_log_putc('\n');
    usb_msc_set_audio_cfg_cb(main_usb_audio_cfg_cb);
#if OPENFW_ENABLE_USB_EXP
    openfw_exp_bind_fs(&g_exfat_vol, &g_sd_mounted);
    openfw_exp_init_api(&k_exp_api);
#endif

    ui_screen_id_t scr          = UI_SCR_HOME;
    ui_screen_id_t prev_scr     = UI_SCR_HOME;
    if (boot_rec && !keys_read_rec_switch()) {
        /* Slider returned OFF during SLPOUT wakeup: complete library scan before first Home frame */
        complete_deferred_boot_scan();
        boot_rec = 0;
    }
    if (keys_read_rec_switch()
#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
        && 0
#endif
       ) {
        scr                     = UI_SCR_REC;
        g_ui_screen             = (uint32_t)scr;
        ui_spec_reset_async(&g_spec);
        g_ui.rec_sec            = 0u;
        g_ui.rec_blink          = 1u;
        g_ui.rec_vor_wait       = (g_sd_mounted && g_ui.cfg.vor_enabled) ? 1u : 0u;
        g_ui.rec_stopped        = 0u;
        g_ui.rec_stop_reason[0] = '\0';
        g_ui.rec_filename[0]    = '\0';
        g_ui.rec_markers        = 0u;
        g_ui.rec_vu_l           = 0u;
        g_ui.rec_vu_r           = 0u;
        g_ui.rec_peak_l         = 0u;
        g_ui.rec_peak_r         = 0u;
        g_ui.rec_clip_l         = 0u;
        g_ui.rec_clip_r         = 0u;
        g_ui.rec_gain_bar       = 0u;
        g_ui.rec_warn[0]        = '\0';
    } else {
        g_ui_screen = (uint32_t)scr;
    }

    int      rec_active              = 0;
    int      rec_salvaged_stop       = 0;
    uint32_t prev_split_count        = 0u;
    int      prev_rec_sw             = 0;
    int      prev_vbus               = 0;
    int      prev_vbus_bl            = vbus_present_cached(millis());
    int      usb_probing             = 0;
    int      usb_suppress_until_unpl = 0;
    uint32_t usb_probe_deadline      = 0u;
    uint32_t last_sd_probe           = millis();
    int      prev_sd_init            = g_sd_card.initialized;
    uint32_t last_slow_ms            = 0u;
    uint32_t last_spec_ms            = 0u;
    uint32_t rec_clip_l_until_ms     = 0u;
    uint32_t rec_clip_r_until_ms     = 0u;
    uint32_t prev_clip_events        = 0u;
    uint32_t saved_start_ms          = 0u;
    uint32_t enter_press_ms          = 0u;
    int      enter_long_fired        = 0;
    int      del_armed               = 0;
    int      about_armed             = 0;
    key_id_t prev_key                = KEY_NONE;
    key_id_t scroll_repeat_key         = KEY_NONE;
    uint32_t scroll_repeat_at          = 0u;
    int      swallow_until_release   = 0;
    int      dirty                   = 1;

    refresh_telemetry();
    int boot_rec_lb = openfw_rec_lowbatt_step(&g_rec_lowbatt, g_ui.batt_mv);
    if (scr == UI_SCR_REC) {
        if (!g_sd_mounted) {
            g_ui.sd_ok        = 0;
            g_ui.rec_vor_wait = 0u;
        } else if (boot_rec_lb) {
            g_ui.rec_vor_wait = 0u;
            g_ui.rec_stopped  = 1u;
            copy_cstr(g_ui.rec_stop_reason, (int)sizeof(g_ui.rec_stop_reason),
                      ui_tr_lang(g_ui.cfg.lang, UI_STR_LOW_BATTERY));
        }
    }
    ui_render_screen(scr, &g_ui);
    cpu1_ui_sync(500u);
    if (boot_rec) {
        /* Turn backlight on only now that UI_SCR_REC is already in ST7735S GRAM (no splash or Home flash) */
        backlight_apply(user_bl_pct());
    }
    backlight_wake(millis());
    openfw_log_puts("UI_FIRST_US=");
    openfw_log_u32(g_ui_last_render_us);
    openfw_log_puts(" LOAD=");
    openfw_log_u32(g_ui_last_load_us);
    openfw_log_puts(" DRAW=");
    openfw_log_u32(g_ui_last_draw_us);
    openfw_log_puts(" BLIT=");
    openfw_log_u32(g_ui_last_blit_us);
    openfw_log_puts(" HEAP=");
    openfw_log_u32(g_ui_heap_used);
    openfw_log_puts(" WFE_W=");
    openfw_log_u32(g_cpu1_wfe_wakes);
    openfw_log_putc('\n');
    dirty = 0;
#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
    hci_probe_start(&g_exfat_vol, g_sd_mounted); /* runs only if SD:/HCIPROBE.RUN exists (deleted first) */
#endif
#if OPENFW_BT_BENCH
    /* Unattended phone-mode run: only if SD:/BTBENCH.RUN exists (deleted first). BT mode, then the normal boot.
     * mode=rec (3): no BT; the home loop below records once through the REC-switch path (bt_bench_home_tick). */
    int bench_home = 0;
    int bench_kind = bt_bench_boot(&g_exfat_vol, g_sd_mounted);
    if (bench_kind == 3) {
        bench_home = 1;
    } else if (bench_kind) {
        if (bench_kind == 2) {
            run_bt_hp_screen(1);       /* mode=hp: headphones bench run (scan / connect / tone / player) */
        } else {
            run_bt_xrec_mode();
        }
        clear_boot_strikes_once(); /* this boot reached BT mode and left it: reboot=1 is no boot-loop strike */
        if (bt_bench_end(&g_exfat_vol, g_sd_mounted)) {
            (void)sd_flush(&g_sd_card);
            system_reboot();
        }
        g_ui_screen = (uint32_t)scr;
        dirty       = 1;
    }
#endif

    while (1) {
        wdt_feed();
        BT_HP_POLL();
#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
        hci_probe_poll(&g_exfat_vol, g_sd_mounted);
#endif

        uint32_t now_ms = millis();
#if OPENFW_BT_HP
        if (bt_hp_active() && bt_lowbatt_service(now_ms)) {
            dirty = 1;                   /* headphones mode in the background stopped at low battery: show the toast */
        }
        if (bt_hp_stream_ready()) {
            g_hp_idle_since_ms = now_ms ? now_ms : 1u;
        } else if (bt_hp_active() && g_hp_idle_since_ms != 0u &&
            (uint32_t)(now_ms - g_hp_idle_since_ms) >= 180000u) {
            bt_hp_ui_t hu;
            bt_hp_get_ui(&hu);
            if (!hu.scanning && !hu.pairing && hu.link == BT_HP_LINK_NONE) {
                openfw_log_puts("BT hp idle: stopping after 3 m unconnected\n");
                (void)bt_hp_stop();
                g_hp_idle_since_ms = 0u;
                dirty = 1;
            }
        }
        /* A headset that stays connected must not hold a queued phone sync for ever (openfw_power_policy.h): this
         * loop only runs with the player closed. Not in a bench run (the run owns Bluetooth). */
        {
            uint32_t key_ms  = 0u;
            int      has_key = keys_last_activity(&key_ms);
            g_hp_quiet_since_ms = openfw_bt_hp_quiet_since(g_hp_quiet_since_ms, bt_hp_stream_ready(), bt_hp_streaming(),
                                                           rec_active || recorder_is_active() || keys_read_rec_switch(),
                                                           has_key, key_ms, now_ms);
            int bench_run = 0;
#if OPENFW_BT_BENCH
            bench_run = bench_home;
#endif
            /* ...and not again after a round that did not reach the phone, until a failed-sync interval passed
             * (the slow retry's) or a recording was saved: with the phone away, one release per interval at most,
             * not one after every listening break */
            int queued = g_phone_cfg.auto_sync && g_sd_mounted && !bench_run && !g_bt_bg.active &&
                         g_bt_bg.requested && !g_bt_bg.suppress_until_rec &&
                         openfw_bt_hp_yield_allowed(g_bt_bg.no_phone_ms,
                                                    vbus_present_cached(now_ms) ? BT_BG_SLOW_RETRY_VBUS_MS
                                                                                : BT_BG_SLOW_RETRY_MS,
                                                    now_ms);
            if (openfw_bt_hp_yield_due(queued, g_hp_quiet_since_ms, now_ms)) {
                bt_hp_ui_t hu;
                bt_hp_get_ui(&hu);
                /* only when the sync can start once the controller is free (else the headset would go for nothing) */
                if (!hu.scanning && !hu.pairing && bt_phone_has_bond_files() && bt_xrec_plat_start_allowed()) {
                    openfw_log_puts("BT hp idle: connected headset released for the queued phone sync\n");
                    (void)bt_hp_stop();
                    g_hp_idle_since_ms = 0u;
                    dirty = 1;
                }
                g_hp_quiet_since_ms = 0u;    /* stopped, or asked again after another quiet minute */
            }
        }
#endif
        if (now_ms >= 3000u) {
            clear_boot_strikes_once();
        }

        g_delete_dialog_open = (scr == UI_SCR_DELETE) ? 1u : 0u;
        g_fg_rec_active      = (uint8_t)(rec_active != 0);
        ui_poll_power_button(scr, &g_ui, now_ms);
        if (g_ui_screen == UI_SCR_POWER) {
            int was_active_pw = recorder_is_active();
            recorder_poll();
            if (rec_active && recorder_has_error()) {
                stop_fg_rec_on_error(now_ms, was_active_pw, &rec_active, &rec_salvaged_stop,
                                     &prev_split_count, &dirty, &last_sd_probe, &prev_sd_init);
                g_fg_rec_active = 0u;
            } else if (!rec_active && recorder_is_active() && recorder_has_error()) {
                (void)stop_and_reload_bg_rec(&dirty);
            }
            if (recorder_is_active() &&
                ((uint32_t)(now_ms - last_slow_ms) >= 500u || last_slow_ms == 0u)) {
                last_slow_ms = now_ms;
                refresh_telemetry();
                if (openfw_rec_lowbatt_step(&g_rec_lowbatt, g_ui.batt_mv)) {
                    if (rec_active) {
                        stop_fg_rec_lowbatt(now_ms, &rec_active, &rec_salvaged_stop,
                                            &prev_split_count, &dirty);
                        g_fg_rec_active = 0u;
                    } else if (recorder_is_active()) {
                        (void)stop_and_reload_bg_rec(&dirty);
                        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_LOW_BATTERY),
                                      UI_COL_AMBER, now_ms, 2500u);
                        dirty = 1;
                    }
                }
            }
            wfi_sleep_ms(16u);
            continue;
        }
        if (g_boot_scan_deferred && !rec_active && !recorder_is_active() && !keys_read_rec_switch()) {
            complete_deferred_boot_scan();
            if (scr == UI_SCR_REC) {
                scr         = UI_SCR_HOME;
                g_ui_screen = (uint32_t)scr;
            }
            dirty = 1;
        }
        if (g_bg_fs_dirty && !g_delete_dialog_open && g_ui_screen != UI_SCR_DELETE &&
            !rec_active && !recorder_is_active()) {
            g_bg_fs_dirty = 0u;
            reload_files_and_sd_stats();
#if OPENFW_BT_HP
            if ((g_record_unsynced_count & UNSYNCED_KNOWN_BIT) != 0u &&
                !has_untranscribed_recording() && g_phone_cfg.sync_pending) {
                g_phone_cfg.sync_pending = 0u;
                g_phone_cfg_dirty        = 1u;
            }
            bt_ui_sync_refresh(&dirty);
#endif
            dirty = 1;
        }

        /* 2. Record slide switch (overrides any screen immediately) */
        int rec_sw = keys_read_rec_switch();
#if OPENFW_BT_BENCH
        if (bench_home) {
            /* BTBENCH.RUN mode=rec: the switch is held on for the run's recording (the same path as the slide) */
            int bg_on = 0;
#if OPENFW_BT_HP
            bg_on = g_bt_bg.active;
#endif
            int ba = bt_bench_home_tick(now_ms, recorder_is_saving(), bg_on);
            if (ba & BT_BENCH_HOME_HOLD) {
                rec_sw = 1;
            }
            if (ba & BT_BENCH_HOME_DONE) {
                bench_home = 0;
#if OPENFW_BT_HP
                if (g_bt_bg.active) {
                    bt_bg_stop("bench done");
                }
#endif
                if (bt_bench_end(&g_exfat_vol, g_sd_mounted)) {
                    (void)sd_flush(&g_sd_card);
                    system_reboot();
                }
                prev_vbus               = 0; /* USB disk mode again with the cable in (as after boot) */
                usb_probing             = 0;
                usb_suppress_until_unpl = 0;
            }
        }
#endif
        if (rec_sw != prev_rec_sw) {
            backlight_wake(now_ms);
            prev_rec_sw      = rec_sw;
            enter_press_ms   = 0u;
            enter_long_fired = 0;
            if (rec_sw) {
                ui_screen_id_t entered_from = scr;
                rec_salvaged_stop = 0;
                prev_split_count  = 0u;
#if OPENFW_BT_HP
                g_poweroff_after_sync = 0u;
                bt_hp_suspend();       /* design §6.9: keep the link, stop sending while recording */
#endif
                if (scr != UI_SCR_REC && scr != UI_SCR_SAVED) {
                    prev_scr = (scr == UI_SCR_DELETE) ? UI_SCR_FILES : scr;
                }
                scr         = UI_SCR_REC;
                g_ui_screen = (uint32_t)scr;
                ui_spec_reset_async(&g_spec);
                g_ui.rec_sec            = 0u;
                g_ui.rec_blink          = 1u;
                g_ui.rec_vor_wait       = (g_sd_mounted && g_ui.cfg.vor_enabled) ? 1u : 0u;
                g_ui.rec_stopped        = 0u;
                g_ui.rec_stop_reason[0] = '\0';
                g_ui.rec_filename[0]    = '\0';
                g_ui.rec_markers        = 0u;
                g_ui.rec_vu_l           = 0u;
                g_ui.rec_vu_r           = 0u;
                g_ui.rec_peak_l         = 0u;
                g_ui.rec_peak_r         = 0u;
                g_ui.rec_clip_l         = 0u;
                g_ui.rec_clip_r         = 0u;
                g_ui.rec_gain_bar       = 0u;
                g_ui.rec_warn[0]        = '\0';
                rec_clip_l_until_ms     = 0u;
                rec_clip_r_until_ms     = 0u;
                prev_clip_events        = 0u;

                apply_cfg_to_recorder();
#if OPENFW_BT_BENCH
                bt_bench_rec_apply(); /* BTBENCH.RUN mode=rec: rec_* for this recording only (no-op otherwise) */
#endif
                refresh_telemetry();
                int rec_lowbatt = openfw_rec_lowbatt_step(&g_rec_lowbatt, g_ui.batt_mv);
                int probe_blocked = 0;
#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
                probe_blocked = hci_probe_running() ? 1 : 0;
#endif
                if (openfw_rec_sw_on_refusal_must_stop_bg(g_sd_mounted, rec_lowbatt, probe_blocked,
                                                         recorder_is_active())) {
                    int     was_active_bg = recorder_is_active();
                    int     was_saving_bg = recorder_is_saving();
                    int     had_file_bg   = (recorder_get_filename()[0] != '\0');
                    uint8_t bg_rec_ch     = recorder_get_channels();
                    (void)recorder_stop();
                    if (g_sd_mounted && was_active_bg &&
                        (recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u)) {
                        uint32_t seg_bytes = recorder_get_committed_bytes();
                        {
                            const char *bg_name = recorder_get_filename();
                            if (bg_name && bg_name[0] != '\0') {
                                copy_cstr(g_ui.rec_filename, (int)sizeof(g_ui.rec_filename), bg_name);
                            }
                        }
                        salvage_stopped_recording(now_ms, 0);
                        g_ui.rec_sec      = finalized_rec_display_sec(bg_rec_ch, seg_bytes, g_ui.rec_filename);
                        rec_salvaged_stop = 1;
                    } else {
                        g_ui.rec_filename[0] = '\0';
                        g_ui.rec_sec         = 0u;
#if OPENFW_BT_HP
                        bt_xrec_clear_sync_done();
#endif
                        if (was_saving_bg || had_file_bg ||
                            recorder_get_committed_bytes() > 44u || recorder_get_split_count() > 0u) {
                            reload_files_and_sd_stats();
                        }
                    }
                }
                if (!g_sd_mounted) {
                    g_ui.sd_ok        = 0;
                    g_ui.rec_vor_wait = 0u;
                    rec_active        = 0;
                } else if (rec_lowbatt) {
                    g_ui.rec_vor_wait = 0u;
                    g_ui.rec_stopped  = 1u;
                    copy_cstr(g_ui.rec_stop_reason, (int)sizeof(g_ui.rec_stop_reason), ui_tr_lang(g_ui.cfg.lang, UI_STR_LOW_BATTERY));
                    rec_active = 0;
                } else if (probe_blocked) {
                    g_ui.rec_vor_wait = 0u;
                    g_ui.rec_stopped  = 1u; /* the probe's resets stall the app ~0.5 s: audio would overrun */
                    copy_cstr(g_ui.rec_stop_reason, (int)sizeof(g_ui.rec_stop_reason), ui_tr_lang(g_ui.cfg.lang, UI_STR_START_FAILED));
                    rec_active = 0;
                } else {
                    /* Publish UI_SCR_REC to CPU1 immediately before BT RF/entropy bring-up and SD WAV creation so
                     * the Recording screen appears at once rather than waiting on menu until recorder_start() returns. */
                    if (entered_from != UI_SCR_REC && !g_screen_off && !cpu1_ui_is_busy()) {
                        crash_bc_update(scr);
                        ui_render_screen(scr, &g_ui);
                    }
#if OPENFW_BT_HP
                    int bench_block_bt = 0;
#if OPENFW_BT_BENCH
                    bench_block_bt = bench_home && !bt_bench_home_bg_allowed();
#endif
                    if (!bench_block_bt && g_phone_cfg.auto_sync) {
                        /* Start BT/RF calibration BEFORE DMA audio capture starts so zero ring slots accumulate */
                        g_bt_bg.suppress_until_rec = 0u;
                        g_bt_bg.requested          = 1u;
                        bt_bg_ensure_started(now_ms, &dirty);
                    }
#endif
                    if (recorder_start(&g_exfat_vol, g_sd_mounted) == 0) {
                        rec_active      = 1;
                        g_fg_rec_active = 1u;
                        copy_cstr(g_ui.rec_filename, (int)sizeof(g_ui.rec_filename), recorder_get_filename());
                    } else {
                        g_ui.rec_vor_wait = 0u;
                        g_ui.rec_stopped  = 1u;
                        copy_cstr(g_ui.rec_stop_reason, (int)sizeof(g_ui.rec_stop_reason), ui_tr_lang(g_ui.cfg.lang, UI_STR_START_FAILED));
                        rec_active = 0;
                        if (!g_sd_card.initialized) {
                            if (prev_sd_init) {
                                last_sd_probe = now_ms;
                            }
                            prev_sd_init = 0;
                            reload_files_and_sd_stats();
                        }
                    }
                }
                dirty = 1;
            } else {
                /* REC slide switch turned OFF */
                uint32_t rec_s  = recorder_get_seconds();
                uint8_t  rec_ch = recorder_get_channels();
                char     saved_name[32];
                copy_cstr(saved_name, (int)sizeof(saved_name), recorder_get_filename());
                int was_active = recorder_is_active();
                int was_saving = recorder_is_saving();
                int stop_rc    = -1;
                if (rec_active) {
                    stop_rc         = recorder_stop();
                    rec_active      = 0;
                    g_fg_rec_active = 0u;
                    const char *fin_name = recorder_get_filename();
                    if (fin_name && fin_name[0] != '\0') {
                        copy_cstr(saved_name, (int)sizeof(saved_name), fin_name);
                    }
                    rec_s  = recorder_get_seconds();
                }
                apm_flush();
                complete_deferred_boot_scan();
                uint32_t committed_bytes = recorder_get_committed_bytes();

                if (was_saving && stop_rc == 0 && saved_name[0] != '\0') {
                    if (g_ui.cfg.vor_enabled && committed_bytes == 0u && recorder_get_split_count() == 0u) {
                        (void)exfat_delete_file(&g_exfat_vol, "/record", saved_name);
                        reload_files_and_sd_stats();
                        scr = (prev_scr == UI_SCR_REC || prev_scr == UI_SCR_SAVED) ? UI_SCR_HOME : prev_scr;
                    } else {
                        int found_split = 0;
                        if (recorder_get_split_count() > 0u) {
                            if (g_browse_dir[0] != '\0') {
                                apm_save_focus_sel();
                                g_browse_dir[0]     = '\0';
                                g_browse_root[0]    = '\0';
                                g_browse_loose_only = 0u;
                                g_ui.file_sel       = g_rec_file_sel;
                                g_ui.file_scroll    = g_rec_file_scroll;
                            }
                            reload_files_and_sd_stats();
                            for (int i = 0; i < g_ui.file_count; i++) {
                                char ed[MENU_DIR_CAP];
                                entry_dir(i, ed, (int)sizeof(ed));
                                if (!g_files[i].is_dir && str_eq_ci(ed, "/record") &&
                                    str_eq_ci(g_files[i].filename, saved_name)) {
                                    g_ui.last_file = g_files[i];
                                    update_loc_v2_cursor("/record", &g_ui.last_file, 0u, 0u, 0u);
                                    g_ui.has_last  = 1;
                                    found_split    = 1;
                                    break;
                                }
                            }
                            if (!found_split) {
                                uint32_t seg_s = (committed_bytes > 44u)
                                               ? ((committed_bytes - 44u) / (32000u * (uint32_t)(rec_ch ? rec_ch : 1u)))
                                               : 0u;
                                copy_cstr(g_ui.last_file.filename, (int)sizeof(g_ui.last_file.filename), saved_name);
                                g_ui.last_file.dt             = rtc_from_dos_timestamp(recorder_get_created_timestamp());
                                g_ui.last_file.duration_sec   = seg_s;
                                g_ui.last_file.resume_sec     = 0u;
                                g_ui.last_file.unplayed       = 1u;
                                g_ui.last_file.has_transcript = 0u;
                                g_ui.last_file.channels       = rec_ch ? rec_ch : 1u;
                                g_ui.last_file.is_dir         = 0u;
                                g_ui.last_file.in_record_dir  = 1u;
                                g_ui.last_file.in_record_ns   = 0u;
                                g_ui.has_last                 = 1;
                                update_loc_v2_cursor("/record", &g_ui.last_file, 0u, 0u, 0u);
                            }
                        } else {
                            /* Incremental file list & free-space update avoids full SD rescan lag */
                            prepend_saved_recording_fast(saved_name, rec_s, rec_ch, committed_bytes);
                        }
                        g_ui.saved_sec      = (recorder_get_split_count() > 0u && g_ui.has_last)
                                            ? g_ui.last_file.duration_sec
                                            : rec_s;
                        g_ui.saved_channels = rec_ch;
                        g_ui.saved_frac_pct = 100u;
                        g_ui.saved_dt       = g_ui.last_file.dt;
                        copy_cstr(g_ui.saved_filename, (int)sizeof(g_ui.saved_filename), saved_name);
#if OPENFW_BT_HP
                        sync_mark_saved_recording_pending(millis(), 1);
#endif
                        save_persisted_state();
                        saved_start_ms = now_ms;
                        scr            = UI_SCR_SAVED;
                    }
                } else {
                    reload_files_and_sd_stats();
                    if (!rec_salvaged_stop && (was_active || recorder_has_error())) {
                        if (!rec_salvaged_stop && was_active &&
                            (committed_bytes > 44u || recorder_get_split_count() > 0u) &&
                            saved_name[0] != '\0') {
                            salvage_stopped_recording(now_ms, 0);
                        }
                        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_SAVE_FAILED), UI_COL_RED, now_ms, 2500u);
                    }
                    scr = (prev_scr == UI_SCR_REC || prev_scr == UI_SCR_SAVED) ? UI_SCR_HOME : prev_scr;
                }
                rec_salvaged_stop = 0;
                prev_split_count  = 0u;
                g_ui_screen = (uint32_t)scr;
                dirty = 1;
            }
        }

        /* 3. Active recording poll + 20 Hz spectrogram & peak meters */
        if (rec_active) {
            int was_active_before = recorder_is_active();
            int was_saving_before = recorder_is_saving();
            recorder_poll();
            if (recorder_has_error()) {
                stop_fg_rec_on_error(now_ms, was_active_before, &rec_active, &rec_salvaged_stop,
                                     &prev_split_count, &dirty, &last_sd_probe, &prev_sd_init);
            } else if (recorder_is_saving()) {
                const char *cur_name = recorder_get_filename();
                if (cur_name && cur_name[0] != '\0' && !str_eq_ci(g_ui.rec_filename, cur_name)) {
                    copy_cstr(g_ui.rec_filename, (int)sizeof(g_ui.rec_filename), cur_name);
                    dirty = 1;
                }
                uint32_t split_now = recorder_get_split_count();
                int split_changed = (split_now != prev_split_count) ? 1 : 0;
                prev_split_count = split_now;
#if OPENFW_BT_HP
                if (split_changed) {
                    uint8_t c = (uint8_t)(g_record_unsynced_count & UNSYNCED_COUNT_MASK);
                    if (c < 99u) {
                        c++;
                    }
                    g_record_unsynced_count  = (uint8_t)((g_record_unsynced_count & UNSYNCED_KNOWN_BIT) | c);
                    g_phone_cfg.sync_pending = 1u;
                    g_phone_cfg_dirty        = 1u;
                    bt_xrec_clear_sync_done();
                    bt_ui_sync_refresh(0);
                }
                if ((!was_saving_before || split_changed) && g_phone_cfg.auto_sync) {
                    int bench_block_bt = 0;
#if OPENFW_BT_BENCH
                    bench_block_bt = bench_home && !bt_bench_home_bg_allowed();
#endif
                    if (!bench_block_bt && (recorder_get_channels() == 1u || !was_saving_before)) {
                        g_bt_bg.suppress_until_rec = 0u;
                        if (g_bt_bg.active) {
                            bt_bg_arm_transition(now_ms);
                        } else if (audio_ring_pending() == 0u) {
                            g_bt_bg.requested = 1u;
                        }
                    }
                }
#else
                (void)split_changed;
                (void)was_saving_before;
#endif
            }
            if (rec_active && !g_ui.rec_stopped) {
                prev_vbus   = vbus_present_cached(now_ms);
                usb_probing = 0;

                /* 12.5 Hz live spectrogram (~11.5 s scrolling waterfall) + VU/clip updates */
                if (rec_active && !g_ui.rec_stopped && !g_screen_off &&
                    (uint32_t)(now_ms - last_spec_ms) >= 80u) {
                    last_spec_ms = now_ms;
                    int16_t pcm_peek[UI_SPEC_FFT_N * 2u];
                    uint8_t ch = g_ui.cfg.channels;
                    uint32_t nf = audio_dma_peek_pcm(pcm_peek, UI_SPEC_FFT_N, &ch);
                    int vor_wait = recorder_is_vor_waiting();

                    uint8_t vl = 0u, vr = 0u;
                    audio_get_peak_lr_pct(&vl, &vr);
                    g_ui.rec_vu_l = vl;
                    g_ui.rec_vu_r = (ch == 1u) ? vl : vr;

                    if (vl >= g_ui.rec_peak_l) g_ui.rec_peak_l = vl;
                    else if (g_ui.rec_peak_l >= 2u) g_ui.rec_peak_l = (uint8_t)(g_ui.rec_peak_l - 2u);
                    else g_ui.rec_peak_l = 0u;

                    if (g_ui.rec_vu_r >= g_ui.rec_peak_r) g_ui.rec_peak_r = g_ui.rec_vu_r;
                    else if (g_ui.rec_peak_r >= 2u) g_ui.rec_peak_r = (uint8_t)(g_ui.rec_peak_r - 2u);
                    else g_ui.rec_peak_r = 0u;

                    uint32_t clips = recorder_get_clip_events();
                    if (vl >= 98u || clips != prev_clip_events) {
                        uint32_t dl = now_ms + 1500u;
                        rec_clip_l_until_ms = dl ? dl : 1u;
                    }
                    if (g_ui.rec_vu_r >= 98u || clips != prev_clip_events) {
                        uint32_t dl = now_ms + 1500u;
                        rec_clip_r_until_ms = dl ? dl : 1u;
                    }
                    prev_clip_events = clips;
                    if (rec_clip_l_until_ms != 0u && (int32_t)(now_ms - rec_clip_l_until_ms) >= 0) {
                        rec_clip_l_until_ms = 0u;
                    }
                    if (rec_clip_r_until_ms != 0u && (int32_t)(now_ms - rec_clip_r_until_ms) >= 0) {
                        rec_clip_r_until_ms = 0u;
                    }
                    g_ui.rec_clip_l  = (rec_clip_l_until_ms != 0u) ? 1u : 0u;
                    g_ui.rec_clip_r  = (rec_clip_r_until_ms != 0u) ? 1u : 0u;

                    uint32_t rsec = recorder_get_seconds();
                    uint8_t  blk  = (uint8_t)((now_ms / 500u) & 1u);
                    if (rsec != g_ui.rec_sec || blk != g_ui.rec_blink ||
                        (uint8_t)vor_wait != g_ui.rec_vor_wait) {
                        g_ui.rec_sec      = rsec;
                        g_ui.rec_blink    = blk;
                        g_ui.rec_vor_wait = (uint8_t)vor_wait;
                        dirty = 1;
                    }
                    if (scr == UI_SCR_REC && g_ui.sd_ok && !g_ui.rec_stopped) {
                        /* Offload 128-pt FFT + spectrogram scroll + live meter/full blit to CPU1 */
                        ui_rec_push_live(&g_ui, (nf > 0u) ? pcm_peek : (const int16_t *)0,
                                         nf, ch, vor_wait, dirty);
                        dirty = 0;
                    }
                }
            }
        } else {
            /* Idle: VBUS auto-USB detection & SD hot-plug re-probe */
            int vbus_now       = vbus_present_cached(now_ms);
            int enter_usb_auto = 0;

            if (vbus_now != prev_vbus_bl) {
                prev_vbus_bl = vbus_now;
#if OPENFW_BT_HP
                if (vbus_now) {
                    g_poweroff_after_sync = 0u;
                }
#endif
                backlight_wake(now_ms);
                dirty = 1;
            }

            if ((prev_sd_init && !g_sd_card.initialized) || (g_sd_mounted && !g_sd_card.initialized)) {
                if (prev_sd_init && !g_sd_card.initialized) {
                    last_sd_probe = now_ms;
                }
                prev_sd_init = 0;
                if (g_sd_mounted || g_ui.sd_ok) {
                    reload_files_and_sd_stats();
                }
                if (scr == UI_SCR_DELETE) {
                    scr         = UI_SCR_FILES;
                    g_ui_screen = (uint32_t)scr;
                }
                dirty = 1;
            }
#if defined(OPENFW_WASM) && OPENFW_WASM
            if (g_wasm_sd_ext_dirty && !recorder_is_active()) {
                g_wasm_sd_ext_dirty = 0u;
                g_boot_scan_deferred = 0u;
                probe_microsd_internal(1);
                prev_sd_init = g_sd_card.initialized;
                backlight_wake(now_ms);
                dirty = 1;
            }
#endif

            if (!g_sd_card.initialized &&
                !keys_event_pending() &&
                keys_state((uint32_t *)0) == KEY_NONE &&
                !ui_dispatch_is_animating() &&
                (uint32_t)(now_ms - last_sd_probe) >= 10000u) {
                last_sd_probe = now_ms;
                probe_microsd_internal(0);
                if (g_sd_card.initialized) {
                    prev_sd_init = 1;
                    if (g_sd_mounted) {
                        load_persisted_state();
                    }
                    dirty = 1;
                }
            }

            if (!vbus_now) {
                prev_vbus               = 0;
                usb_probing             = 0;
                usb_suppress_until_unpl = 0;
            } else if (!usb_suppress_until_unpl
#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
                       && !hci_probe_running() /* USB MSC starts after the probe's END */
#endif
#if OPENFW_BT_BENCH
                       && !bench_home /* BTBENCH.RUN mode=rec: USB disk mode once the recording and its log are done */
#endif
                       ) {
#if OPENFW_UNATTENDED_DEV
                enter_usb_auto = 1;
                prev_vbus      = 1;
                usb_probing    = 0;
                (void)prev_vbus;
                (void)usb_probing;
                (void)usb_probe_deadline;
#else
                if (g_sd_card.initialized) {
                    if (!prev_vbus) {
                        prev_vbus          = 1;
                        usb_probing        = 1;
                        usb_probe_deadline = now_ms + 1500u;
                        usb_phy_det_arm();
                    } else if (usb_probing) {
                        if (usb_phy_det_poll_host()) {
                            usb_probing    = 0;
                            enter_usb_auto = 1;
                        } else if ((int32_t)(now_ms - usb_probe_deadline) >= 0) {
                            usb_probing = 0;
                        }
                    }
                }
#endif
            }

            if (enter_usb_auto) {
                int manual = run_usb_msc_mode(1);
                now_ms = millis();
                prev_sd_init = g_sd_card.initialized;
                if (!g_sd_card.initialized) {
                    last_sd_probe = now_ms;
                }
                refresh_telemetry();
                (void)openfw_rec_lowbatt_step(&g_rec_lowbatt, g_ui.batt_mv);
                usb_suppress_until_unpl = (manual && pmu_is_vbus_present()) ? 1 : 0;
#if OPENFW_BT_HP
                bt_bg_rearm_if_needed();
#endif
                if (scr == UI_SCR_DELETE) {
                    scr = UI_SCR_FILES;
                }
                g_ui_screen = (uint32_t)scr;
                prev_key    = KEY_NONE;
                dirty       = 1;
                continue;
            }
        }

#if OPENFW_BT_HP
        {
            int bench_block_bt = 0;
#if OPENFW_BT_BENCH
            bench_block_bt = bench_home && !bt_bench_home_bg_allowed();
#endif
            if (rec_active || recorder_is_active()) {
                recorder_poll();
                if (!rec_active && recorder_is_active() && recorder_has_error()) {
                    (void)stop_and_reload_bg_rec(&dirty);
                }
            }
            g_fg_rec_active = (uint8_t)(rec_active != 0);
            bt_bg_poll(now_ms, rec_active || recorder_is_active(), 0, bench_block_bt, &dirty);
            if (rec_active || recorder_is_active()) {
                recorder_poll();
                if (!rec_active && recorder_is_active() && recorder_has_error()) {
                    (void)stop_and_reload_bg_rec(&dirty);
                }
            }
        }
#endif
        {
            int bench_active = 0;
#if OPENFW_BT_BENCH
            bench_active = bench_home;
#endif
#if OPENFW_BT_HP
            bt_log_service(rec_active || recorder_is_active());
#endif
            auto_poweroff_poll(scr, rec_active || recorder_is_active() || (rec_sw != prev_rec_sw), bench_active);
        }

        /* 4. Key input handling (drain queued debounced edges, then final state pass for holds) */
        for (;;) {
            key_event_t kev;
            int         have       = keys_pop_event(&kev);
            key_id_t    key        = have ? (kev.pressed ? kev.key : KEY_NONE) : keys_state((uint32_t *)0);
            uint32_t    t          = have ? kev.t_ms : millis();
            int         modal_done = 0;

            int browsing = scr == UI_SCR_FILES || (scr == UI_SCR_SETTINGS && !g_ui.set_edit_clock);
            if (!browsing || key != scroll_repeat_key || g_screen_off) {
                scroll_repeat_key = KEY_NONE;
            }
            if (g_screen_off) {
                /* Screen is off: only the power button wakes the display; all other
                 * buttons are no-ops and any key held across wake stays ignored. */
                enter_press_ms        = 0u;
                enter_long_fired      = 0;
                g_ui.del_holding      = 0u;
                g_ui.del_hold_pct     = 0u;
                swallow_until_release = (key != KEY_NONE) ? 1 : 0;
                prev_key              = key;
            } else if (swallow_until_release) {
                if (key == KEY_NONE) {
                    swallow_until_release = 0;
                }
                prev_key = key;
            } else {
                if (key != KEY_NONE) {
#if OPENFW_BT_HP
                    g_poweroff_after_sync = 0u;
#endif
                    backlight_wake(t);
                }

                int rising = (key != KEY_NONE && key != prev_key) ? 1 : 0;
                int repeat = 0;
                if (browsing && rising &&
                    (key == KEY_LEFT || key == KEY_RIGHT ||
                     (scr == UI_SCR_FILES && (key == KEY_VOL_UP || key == KEY_VOL_DOWN)))) {
                    scroll_repeat_key = key;
                    scroll_repeat_at = t + LIST_SCROLL_DELAY_MS;
                } else if (!have && key != KEY_NONE && key == scroll_repeat_key &&
                           (int32_t)(t - scroll_repeat_at) >= 0) {
                    repeat = 1;
                    scroll_repeat_at = t + LIST_SCROLL_REPEAT_MS;
                }
                ui_screen_id_t scr_before = scr;

                switch (scr) {
                case UI_SCR_HOME:
                    if (rising) {
                        uint8_t home_tiles[UI_HOME_MAX_TILES];
                        uint8_t n_tiles = ui_home_build_tiles(&g_ui, home_tiles);
                        if (g_ui.home_focus >= n_tiles) {
                            g_ui.home_focus = (uint8_t)(n_tiles - 1u);
                        }
                        if (key == KEY_LEFT) {
                            if (g_ui.home_focus > 0u) {
                                g_ui.home_focus--;
                                dirty = 1;
                            }
                        } else if (key == KEY_RIGHT) {
                            if ((uint8_t)(g_ui.home_focus + 1u) < n_tiles) {
                                g_ui.home_focus++;
                                dirty = 1;
                            }
                        } else if (key == KEY_ENTER) {
                            ui_home_tile_id_t picked = (ui_home_tile_id_t)home_tiles[g_ui.home_focus];
                            if (picked == UI_HOME_TILE_LAST) {
                                if (g_sd_mounted && g_loc_v2.active_lib == OPENFW_LIB_MUSIC &&
                                    g_loc_v2.lib[OPENFW_LIB_MUSIC].shuffle && g_ui.music_tracks > 0u) {
                                    run_music_shuffle();
                                    g_vbus_cache_valid = 0;
                                    if (!pmu_is_vbus_present() || vbus_present_cached(millis()) != prev_vbus) {
                                        prev_vbus   = 0;
                                        usb_probing = 0;
                                    }
                                    g_ui_screen = (uint32_t)scr;
                                    dirty       = 1;
                                    modal_done  = 1;
                                } else if (g_ui.has_last && g_sd_mounted) {
                                    char dir[MENU_DIR_CAP];
                                    copy_cstr(dir, (int)sizeof(dir), loc_active_dir());
                                    if (openfw_browse_starts_with_ci(dir, "/music")) {
                                        g_ui.last_file.resume_sec = 0u;
                                    }
                                    play_named_file(dir, &g_ui.last_file);
                                    g_vbus_cache_valid = 0;
                                    if (!pmu_is_vbus_present() || vbus_present_cached(millis()) != prev_vbus) {
                                        prev_vbus   = 0;
                                        usb_probing = 0;
                                    }
                                    g_ui_screen = (uint32_t)scr;
                                    dirty       = 1;
                                    modal_done  = 1;
                                } else {
                                    ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_NOTHING_PLAYED), UI_COL_AMBER, t, 1500u);
                                    dirty = 1;
                                }
                            } else if (picked == UI_HOME_TILE_FILES) {
                                /* Fast zero-SD switch when cached Recordings root is already loaded. */
                                if (g_browse_dir[0] != '\0' || g_browse_root[0] != '\0') {
                                    if (str_eq_ci(g_browse_dir, "/audiobooks")) {
                                        g_books_file_sel    = g_ui.file_sel;
                                        g_books_file_scroll = g_ui.file_scroll;
                                    } else if (str_eq_ci(g_browse_dir, "/music") && !g_browse_loose_only) {
                                        g_music_file_sel    = g_ui.file_sel;
                                        g_music_file_scroll = g_ui.file_scroll;
                                    }
                                    g_browse_root[0]    = '\0';
                                    g_browse_dir[0]     = '\0';
                                    g_browse_loose_only = 0u;
                                    g_ui.file_sel       = g_rec_file_sel;
                                    g_ui.file_scroll    = g_rec_file_scroll;
                                    reload_files_and_sd_stats();
                                }
                                scr         = UI_SCR_FILES;
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                            } else if (picked == UI_HOME_TILE_BOOKS) {
                                if (g_browse_root[0] == '\0' && g_browse_dir[0] == '\0') {
                                    g_rec_file_sel    = g_ui.file_sel;
                                    g_rec_file_scroll = g_ui.file_scroll;
                                } else if (str_eq_ci(g_browse_dir, "/music") && !g_browse_loose_only) {
                                    g_music_file_sel    = g_ui.file_sel;
                                    g_music_file_scroll = g_ui.file_scroll;
                                }
                                if (!str_eq_ci(g_browse_root, "/audiobooks") ||
                                    !str_eq_ci(g_browse_dir, "/audiobooks")) {
                                    copy_cstr(g_browse_root, (int)sizeof(g_browse_root), "/audiobooks");
                                    copy_cstr(g_browse_dir, (int)sizeof(g_browse_dir), "/audiobooks");
                                    g_browse_loose_only = 0u;
                                    g_ui.file_sel       = g_books_file_sel;
                                    g_ui.file_scroll    = g_books_file_scroll;
                                    reload_files_and_sd_stats();
                                }
                                scr         = UI_SCR_FILES;
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                            } else if (picked == UI_HOME_TILE_MUSIC) {
                                if (g_browse_root[0] == '\0' && g_browse_dir[0] == '\0') {
                                    g_rec_file_sel    = g_ui.file_sel;
                                    g_rec_file_scroll = g_ui.file_scroll;
                                } else if (str_eq_ci(g_browse_dir, "/audiobooks")) {
                                    g_books_file_sel    = g_ui.file_sel;
                                    g_books_file_scroll = g_ui.file_scroll;
                                }
                                if (!str_eq_ci(g_browse_root, "/music") ||
                                    !str_eq_ci(g_browse_dir, "/music") ||
                                    g_browse_loose_only) {
                                    copy_cstr(g_browse_root, (int)sizeof(g_browse_root), "/music");
                                    copy_cstr(g_browse_dir, (int)sizeof(g_browse_dir), "/music");
                                    g_browse_loose_only = 0u;
                                    g_ui.file_sel       = g_music_file_sel;
                                    g_ui.file_scroll    = g_music_file_scroll;
                                    reload_files_and_sd_stats();
                                }
                                scr         = UI_SCR_FILES;
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                            } else if (picked == UI_HOME_TILE_SETUP) {
                                g_ui.set_edit_clock = 0u;
                                scr                 = UI_SCR_SETTINGS;
                                g_ui_screen         = (uint32_t)scr;
                                dirty               = 1;
                            } else if (picked == UI_HOME_TILE_SYNC) {
#if OPENFW_BT_HP
                                run_bt_choice();
#elif OPENFW_BT_PHONE
                                run_bt_xrec_mode();   /* web emulator */
#else
                                run_bt_unavailable(); /* BT=0, HCI probe */
#endif
                                backlight_note_activity(millis());
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                                modal_done  = 1;
                            }
                        }
                    }
                    break;

                case UI_SCR_REC:
                    if (rising) {
                        if (key == KEY_BACK) {
                            backlight_sleep_now(SCREEN_MANUALLY_OFF);
                        } else if (key == KEY_ENTER && rec_active) {
                            ui_spec_drop_marker_async(&g_spec);
                            g_ui.rec_markers++;
                            dirty = 1;
                        }
                    }
                    break;

                case UI_SCR_SAVED:
                    if (rising) {
                        if (key == KEY_ENTER && g_sd_mounted && g_ui.saved_filename[0] != '\0') {
                            ui_file_entry_t saved = {0};
                            saved.dt             = g_ui.saved_dt;
                            saved.duration_sec   = g_ui.saved_sec;
                            saved.resume_sec     = 0u;
                            saved.unplayed       = 0u;
                            saved.has_transcript = 0u;
                            saved.channels       = g_ui.saved_channels ? g_ui.saved_channels : 1u;
                            saved.is_dir         = 0u;
                            saved.in_record_dir  = 1u;
                            copy_cstr(saved.filename, (int)sizeof(saved.filename), g_ui.saved_filename);
                            {
                                char cpath[96];
                                int p = 0;
                                append_str(cpath, &p, (int)sizeof(cpath), "/record/");
                                append_str(cpath, &p, (int)sizeof(cpath), saved.filename);
                                cpath[p] = '\0';
                                if (p >= 5 && cpath[p - 4] == '.') {
                                    cpath[p - 3] = 'c';
                                    cpath[p - 2] = 'w';
                                    cpath[p - 1] = 'x';
                                    exfat_entry_t cent;
                                    if (exfat_find_path(&g_exfat_vol, cpath, &cent) == 0 && !cent.is_dir) {
                                        saved.has_transcript = 1u;
                                    }
                                }
                            }
                            play_named_file("/record", &saved);
                            g_vbus_cache_valid = 0;
                            if (!pmu_is_vbus_present() || vbus_present_cached(millis()) != prev_vbus) {
                                prev_vbus   = 0;
                                usb_probing = 0;
                            }
                            if (g_ui.has_last && str_eq_ci(g_ui.last_file.filename, saved.filename)) {
                                g_ui.last_file.resume_sec = saved.resume_sec;
                            }
                            scr         = (prev_scr == UI_SCR_REC || prev_scr == UI_SCR_SAVED) ? UI_SCR_HOME : prev_scr;
                            g_ui_screen = (uint32_t)scr;
                            dirty       = 1;
                            modal_done  = 1;
                        } else if (key == KEY_BACK) {
                            scr         = (prev_scr == UI_SCR_REC || prev_scr == UI_SCR_SAVED) ? UI_SCR_HOME : prev_scr;
                            g_ui_screen = (uint32_t)scr;
                            dirty       = 1;
                        }
                    }
                    break;

                case UI_SCR_FILES:
                    if (rising || repeat) {
                        if (key == KEY_BACK) {
                            g_wav_probe_pending = 0u;
                            if (str_eq_ci(g_browse_dir, "/audiobooks")) {
                                g_books_file_sel    = g_ui.file_sel;
                                g_books_file_scroll = g_ui.file_scroll;
                            } else if (str_eq_ci(g_browse_dir, "/music") && !g_browse_loose_only) {
                                g_music_file_sel    = g_ui.file_sel;
                                g_music_file_scroll = g_ui.file_scroll;
                            } else if (g_browse_dir[0] == '\0') {
                                g_rec_file_sel    = g_ui.file_sel;
                                g_rec_file_scroll = g_ui.file_scroll;
                            }
                            apm_save_focus_sel();
                            if (step_up_browse_dir(g_browse_dir, g_browse_root)) {
                                if (g_browse_dir[0] == '\0') {
                                    g_ui.file_sel    = g_rec_file_sel;
                                    g_ui.file_scroll = g_rec_file_scroll;
                                } else if (str_eq_ci(g_browse_dir, "/audiobooks")) {
                                    g_ui.file_sel    = g_books_file_sel;
                                    g_ui.file_scroll = g_books_file_scroll;
                                } else if (str_eq_ci(g_browse_dir, "/music")) {
                                    g_ui.file_sel    = g_music_file_sel;
                                    g_ui.file_scroll = g_music_file_scroll;
                                } else {
                                    g_ui.file_sel    = 0;
                                    g_ui.file_scroll = 0;
                                }
                                reload_files_and_sd_stats();
                                ui_model_nav(&g_ui, UI_NAV_BACK);
                            } else {
                                reload_files_and_sd_stats();
                                scr         = UI_SCR_HOME;
                                g_ui_screen = (uint32_t)scr;
                            }
                            dirty = 1;
                        } else if ((key == KEY_LEFT || key == KEY_RIGHT) && g_ui.file_count > 0) {
                            int dir = (key == KEY_LEFT) ? -1 : 1;
                            int new_sel = openfw_list_step_item(g_files, g_ui.file_count, g_ui.file_sel, dir);
                            if (new_sel != g_ui.file_sel) {
                                g_ui.file_sel    = new_sel;
                                g_ui.file_scroll = openfw_list_frame_sel(g_files, g_ui.file_count,
                                                                         g_ui.file_sel, g_ui.file_scroll,
                                                                         MENU_VISIBLE_ROWS, 0);
                                sync_files_sel_counts();
                                if (g_browse_dir[0] != '\0' && !g_ui.files_is_grouped) {
                                    if (repeat) {
                                        g_wav_probe_pending  = 1u;
                                        g_wav_probe_deadline = t + OPENFW_WAV_DEBOUNCE_MS;
                                    } else {
                                        g_wav_probe_pending = 0u;
                                        probe_selected_wav_now();
                                    }
                                }
                                dirty = 1;
                            }
                        } else if ((key == KEY_VOL_UP || key == KEY_VOL_DOWN) && g_ui.file_count > 0) {
                            int dir = (key == KEY_VOL_UP) ? -1 : 1;
                            int new_sel = openfw_list_jump_fast(g_files, g_ui.file_count, g_ui.file_sel,
                                                                dir, g_ui.files_is_grouped ? 1 : 0);
                            if (new_sel != g_ui.file_sel) {
                                g_ui.file_sel    = new_sel;
                                g_ui.file_scroll = openfw_list_frame_sel(g_files, g_ui.file_count,
                                                                         g_ui.file_sel, g_ui.file_scroll,
                                                                         MENU_VISIBLE_ROWS,
                                                                         g_ui.files_is_grouped ? 1 : 0);
                                sync_files_sel_counts();
                                if (g_browse_dir[0] != '\0' && !g_ui.files_is_grouped) {
                                    g_wav_probe_pending  = 1u;
                                    g_wav_probe_deadline = t + OPENFW_WAV_DEBOUNCE_MS;
                                }
                                dirty = 1;
                            }
                        } else if (key == KEY_ENTER && g_ui.file_count > 0) {
                            enter_press_ms   = t ? t : 1u;
                            enter_long_fired = 0;
                        }
                    } else if (enter_press_ms != 0u && !enter_long_fired &&
                               (key == KEY_ENTER || prev_key == KEY_ENTER) &&
                               (int32_t)(t - enter_press_ms) >= 600 &&
                               /* Hold OK = Delete, for a recording in the Recordings list only. Anywhere else
                                * (a folder, Books, Music) a long press falls through to the release below and
                                * opens or plays like a short one, instead of doing nothing. */
                               g_browse_dir[0] == '\0' && g_browse_root[0] == '\0' &&
                               g_ui.file_count > 0 && !g_files[g_ui.file_sel].is_dir &&
                               !g_files[g_ui.file_sel].is_header &&
                               g_files[g_ui.file_sel].mark != UI_MARK_SHUFFLE) {
                        enter_long_fired = 1;
                        enter_press_ms   = 0u;
                        del_armed        = key == KEY_NONE;
                        g_ui.del_hold_pct = 0u;
                        g_ui.del_holding  = 0u;
                        scr               = UI_SCR_DELETE;
                        g_ui_screen       = (uint32_t)scr;
                        dirty             = 1;
                    } else if (key != KEY_ENTER && prev_key == KEY_ENTER && enter_press_ms != 0u && !enter_long_fired) {
                        enter_press_ms = 0u;
                        if (g_ui.file_count > 0) {
                            if (g_files[g_ui.file_sel].mark == UI_MARK_SHUFFLE) {
                                g_wav_probe_pending = 0u;
                                g_music_file_sel    = g_ui.file_sel;
                                g_music_file_scroll = g_ui.file_scroll;
                                run_music_shuffle();
                                g_vbus_cache_valid = 0;
                                if (!pmu_is_vbus_present() || vbus_present_cached(millis()) != prev_vbus) {
                                    prev_vbus   = 0;
                                    usb_probing = 0;
                                }
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                                modal_done  = 1;
                            } else if (g_files[g_ui.file_sel].is_dir) {
                                g_wav_probe_pending = 0u;
                                if (g_browse_dir[0] == '\0') {
                                    g_rec_file_sel    = g_ui.file_sel;
                                    g_rec_file_scroll = g_ui.file_scroll;
                                } else if (str_eq_ci(g_browse_dir, "/audiobooks")) {
                                    g_books_file_sel    = g_ui.file_sel;
                                    g_books_file_scroll = g_ui.file_scroll;
                                } else if (str_eq_ci(g_browse_dir, "/music") && !g_browse_loose_only) {
                                    g_music_file_sel    = g_ui.file_sel;
                                    g_music_file_scroll = g_ui.file_scroll;
                                }
                                if (g_files[g_ui.file_sel].loose_root) {
                                    g_browse_loose_only = 1u;
                                    copy_cstr(g_browse_dir, (int)sizeof(g_browse_dir), "/music");
                                } else {
                                    g_browse_loose_only = 0u;
                                    char next_dir[MENU_DIR_CAP];
                                    entry_dir(g_ui.file_sel, next_dir, (int)sizeof(next_dir));
                                    copy_cstr(g_browse_dir, (int)sizeof(g_browse_dir), next_dir);
                                }
                                g_ui.file_sel    = 0;
                                g_ui.file_scroll = 0;
                                reload_files_and_sd_stats();
                                apm_focus_on_enter();
                                probe_selected_wav_now();
                                ui_model_nav(&g_ui, UI_NAV_FORWARD);
                                dirty = 1;
                            } else if (!g_files[g_ui.file_sel].is_header) {
                                g_wav_probe_pending = 0u;
                                probe_selected_wav_now();
                                play_file_at_index(g_ui.file_sel);
                                g_vbus_cache_valid = 0;
                                if (!pmu_is_vbus_present() || vbus_present_cached(millis()) != prev_vbus) {
                                    prev_vbus   = 0;
                                    usb_probing = 0;
                                }
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                                modal_done  = 1;
                            }
                        }
                    }
                    break;

                case UI_SCR_DELETE:
                    if (key == KEY_NONE) {
                        del_armed = 1;
                        if (g_ui.del_holding || g_ui.del_hold_pct != 0u) {
                            g_ui.del_holding  = 0u;
                            g_ui.del_hold_pct = 0u;
                            enter_press_ms    = 0u;
                            dirty             = 1;
                        }
                    } else if (rising && key == KEY_BACK) {
                        scr         = UI_SCR_FILES;
                        g_ui_screen = (uint32_t)scr;
                        dirty       = 1;
                    } else if (del_armed && key == KEY_ENTER) {
                        if (enter_press_ms == 0u) {
                            enter_press_ms   = t ? t : 1u;
                            g_ui.del_holding = 1u;
                            dirty            = 1;
                        } else {
                            int32_t  held_s = (int32_t)(t - enter_press_ms);
                            uint32_t held   = (held_s > 0) ? (uint32_t)held_s : 0u;
                            uint8_t  pct    = (held >= 1200u) ? 100u : (uint8_t)((held * 100u) / 1200u);
                            if (pct != g_ui.del_hold_pct) {
                                g_ui.del_hold_pct = pct;
                                dirty = 1;
                            }
                            if (held >= 1200u) {
                                enter_press_ms    = 0u;
                                g_ui.del_holding  = 0u;
                                g_ui.del_hold_pct = 0u;
                                keys_ignore_held();
                                delete_selected_file(t);
                                scr         = UI_SCR_FILES;
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                                modal_done  = 1;
                            }
                        }
                    }
                    break;

                case UI_SCR_SETTINGS:
                    if (rising || repeat) {
                        if (g_ui.set_edit_clock != 0u) {
                            if (key == KEY_BACK) {
                                g_ui.set_edit_clock = 0u;
                                dirty = 1;
                            } else if (key == KEY_LEFT || key == KEY_RIGHT) {
                                g_ui.set_edit_clock = (g_ui.set_edit_clock == 1u) ? 2u : 1u;
                                dirty = 1;
                            } else if (key == KEY_VOL_UP || key == KEY_VOL_DOWN) {
                                int d = (key == KEY_VOL_UP) ? 1 : -1;
                                if (g_ui.set_edit_clock == 1u) {
                                    g_ui.set_edit_h = (uint8_t)((g_ui.set_edit_h + (d > 0 ? 1u : 23u)) % 24u);
                                } else {
                                    g_ui.set_edit_m = (uint8_t)((g_ui.set_edit_m + (d > 0 ? 1u : 59u)) % 60u);
                                }
                                dirty = 1;
                            } else if (key == KEY_ENTER) {
                                rtc_datetime_t dt;
                                rtc_get(&dt);
                                sanitize_rtc(&dt);
                                dt.hour   = g_ui.set_edit_h;
                                dt.minute = g_ui.set_edit_m;
                                dt.second = 0u;
                                rtc_set(&dt);
                                g_ui.set_edit_clock = 0u;
                                ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_CLOCK_SAVED), UI_COL_GREEN, t, 1200u);
                                dirty = 1;
                            }
                        } else {
                            if (key == KEY_BACK) {
                                save_persisted_state();
                                scr         = UI_SCR_HOME;
                                g_ui_screen = (uint32_t)scr;
                                dirty       = 1;
                            } else if (key == KEY_LEFT) {
                                if (g_ui.set_sel > 0) {
                                    g_ui.set_sel--;
                                    if (g_ui.set_sel < g_ui.set_scroll) {
                                        g_ui.set_scroll = g_ui.set_sel;
                                    }
                                    dirty = 1;
                                }
                            } else if (key == KEY_RIGHT) {
                                if (g_ui.set_sel < UI_SET_COUNT - 1) {
                                    g_ui.set_sel++;
                                    if (g_ui.set_sel >= g_ui.set_scroll + 3) {
                                        g_ui.set_scroll = g_ui.set_sel - 2;
                                    }
                                    dirty = 1;
                                }
                            } else if (key == KEY_VOL_UP) {
                                adjust_setting(g_ui.set_sel, 1, t);
                                dirty = 1;
                            } else if (key == KEY_VOL_DOWN) {
                                adjust_setting(g_ui.set_sel, -1, t);
                                dirty = 1;
                            } else if (key == KEY_ENTER) {
                                if (g_ui.set_sel == 5) {
                                    refresh_telemetry();
                                    g_ui.set_edit_h     = g_ui.now.hour;
                                    g_ui.set_edit_m     = g_ui.now.minute;
                                    g_ui.set_edit_clock = 1u;
                                    dirty = 1;
                                } else if (g_ui.set_sel == 8) {
                                    if (!pmu_is_vbus_present()) {
                                        ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_PLUG_USB), UI_COL_AMBER, t, 1500u);
                                        dirty = 1;
#if defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE
                                    } else if (hci_probe_running()) {
                                        dirty = 1; /* USB MSC waits for the probe's END */
#endif
                                    } else {
                                        save_persisted_state();
                                        int manual = run_usb_msc_mode(1);
                                        prev_sd_init = g_sd_card.initialized;
                                        if (!g_sd_card.initialized) {
                                            last_sd_probe = millis();
                                        }
                                        usb_suppress_until_unpl = (manual && pmu_is_vbus_present()) ? 1 : 0;
#if OPENFW_BT_HP
                                        bt_bg_rearm_if_needed();
#endif
                                        g_ui_screen = (uint32_t)scr;
                                        dirty       = 1;
                                        modal_done  = 1;
                                    }
#ifdef UI_SET_HSPROBE
                                } else if (g_ui.set_sel == UI_SET_HSPROBE) {
                                    run_headset_probe(t);
                                    g_ui_screen = (uint32_t)scr;
                                    dirty       = 1;
                                    modal_done  = 1;
#endif
                                } else if (g_ui.set_sel == UI_SET_ROW_ABOUT) {
                                    enter_press_ms = 0u;
                                    about_armed    = 0;
                                    scr            = UI_SCR_ABOUT;
                                    g_ui_screen    = (uint32_t)scr;
                                    dirty          = 1;
                                } else {
                                    adjust_setting(g_ui.set_sel, 1, t);
                                    dirty = 1;
                                }
                            }
                        }
                    }
                    break;

                case UI_SCR_ABOUT:
                    if (key == KEY_NONE) {
                        about_armed    = 1;
                        enter_press_ms = 0u;
                    } else if (rising && key == KEY_BACK) {
                        enter_press_ms = 0u;
                        scr            = UI_SCR_SETTINGS;
                        g_ui_screen    = (uint32_t)scr;
                        dirty          = 1;
                    } else if (about_armed && key == KEY_ENTER) {
                        if (enter_press_ms == 0u) {
                            enter_press_ms = t ? t : 1u;
                        } else if ((int32_t)(t - enter_press_ms) >= 600) {
                            (void)recorder_stop();
#if OPENFW_BT_HP
                            bt_shutdown_for_exit(); /* headphones mode may run in the background (STEP10 A7) */
#endif
                            save_persisted_state();
                            (void)sd_flush(&g_sd_card);
                            ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_TOAST_UPDATE_MODE), UI_COL_CYAN, t, 1000u);
                            ui_render_screen(UI_SCR_ABOUT, &g_ui);
                            cpu1_ui_sync(100u);
                            mdelay(150u);
                            pmu_reboot_to_usb_bootloader();
                        }
                    } else {
                        enter_press_ms = 0u;
                    }
                    break;

                default:
                    break;
                }

                if (scr != scr_before) {
                    enter_press_ms   = 0u;
                    enter_long_fired = 0;
                }
                if (scr != UI_SCR_FILES) {
                    g_wav_probe_pending = 0u;
                } else if (g_wav_probe_pending &&
                           (key != KEY_NONE || (have && prev_key != KEY_NONE))) {
                    g_wav_probe_deadline = t + OPENFW_WAV_DEBOUNCE_MS;
                }

                if (modal_done) {
                    prev_key = KEY_NONE;
                    break;
                }
                prev_key = key;
            }

            if (!have) {
                break;
            }
        }

        if ((prev_sd_init && !g_sd_card.initialized) || (g_sd_mounted && !g_sd_card.initialized)) {
            uint32_t fault_ms = millis();
            if (prev_sd_init && !g_sd_card.initialized) {
                last_sd_probe = fault_ms;
            }
            prev_sd_init = 0;
            if (g_sd_mounted || g_ui.sd_ok) {
                reload_files_and_sd_stats();
            }
            if (scr == UI_SCR_DELETE) {
                scr         = UI_SCR_FILES;
                g_ui_screen = (uint32_t)scr;
            }
            dirty = 1;
        }

        /* 5. Saved-card 8-second countdown (5% / ~400 ms steps) */
        if (scr == UI_SCR_SAVED) {
            uint32_t elapsed = (uint32_t)(now_ms - saved_start_ms);
            if (elapsed >= 8000u) {
                scr              = (prev_scr == UI_SCR_REC || prev_scr == UI_SCR_SAVED) ? UI_SCR_HOME : prev_scr;
                g_ui_screen      = (uint32_t)scr;
                enter_press_ms   = 0u;
                enter_long_fired = 0;
                dirty            = 1;
            } else {
                uint32_t rem  = 8000u - elapsed;
                uint8_t  frac = (uint8_t)(((rem + 399u) / 400u) * 5u);
                if (frac > 100u) {
                    frac = 100u;
                }
                if (frac != g_ui.saved_frac_pct) {
                    g_ui.saved_frac_pct = frac;
                    dirty = 1;
                }
            }
        }

        /* 6. Toast expiration & 80 ms idle WAV header probe */
        if (ui_poll_toast_expire(now_ms)) {
            dirty = 1;
        }
        if (scr == UI_SCR_FILES && !g_screen_off && !swallow_until_release &&
            keys_state((uint32_t *)0) == KEY_NONE && !keys_event_pending() &&
            openfw_wav_probe_due(g_wav_probe_pending, now_ms, g_wav_probe_deadline)) {
            g_wav_probe_pending = 0u;
            probe_selected_wav_now();
            if ((prev_sd_init && !g_sd_card.initialized) || (g_sd_mounted && !g_sd_card.initialized)) {
                if (prev_sd_init && !g_sd_card.initialized) {
                    last_sd_probe = now_ms;
                }
                prev_sd_init = 0;
                if (g_sd_mounted || g_ui.sd_ok) {
                    reload_files_and_sd_stats();
                }
            }
            dirty = 1;
        }

        /* 7. Periodic 2 Hz telemetry & battery cutoff supervision */
        if ((uint32_t)(now_ms - last_slow_ms) >= 500u || last_slow_ms == 0u) {
            last_slow_ms = now_ms;
            if (g_apm_pend.pending && !rec_active) {
                apm_flush(); /* position deferred by the REC slide */
            }
            pmu_poll_charge_manage();
            uint8_t prev_min = g_ui.now.minute;
            uint8_t prev_bat = g_ui.batt_pct;
            int     prev_chg = g_ui.charging;
            int     prev_hp  = g_ui.hp_plugged;
            refresh_telemetry();
            flush_pending_boot_crash();
            flush_cpu1_crash_if_needed();

            int rec_lb = openfw_rec_lowbatt_step(&g_rec_lowbatt, g_ui.batt_mv);
            if (rec_lb) {
                if (rec_active) {
                    stop_fg_rec_lowbatt(now_ms, &rec_active, &rec_salvaged_stop,
                                        &prev_split_count, &dirty);
                } else if (openfw_rec_should_stop_unadopted_bg(rec_active, recorder_is_active(), rec_lb)) {
                    (void)stop_and_reload_bg_rec(&dirty);
                    ui_show_toast(ui_tr_lang(g_ui.cfg.lang, UI_STR_LOW_BATTERY), UI_COL_AMBER, now_ms, 2500u);
                    backlight_wake(now_ms);
                    dirty = 1;
                }
            }

            if (g_ui.now.minute != prev_min || g_ui.batt_pct != prev_bat ||
                g_ui.charging != prev_chg || g_ui.hp_plugged != prev_hp) {
                dirty = 1;
            }
        }

        backlight_update();

        if (dirty && !g_screen_off) {
            if (!cpu1_ui_is_busy()) {
                crash_bc_update(scr);
                ui_render_screen(scr, &g_ui);
                dirty = 0;
            }
        } else if (!g_screen_off) {
            /* Keep LVGL timers & animations ticking (no-op when CPU1 drives UI) */
            ui_dispatch_tick();
        }

#if OPENFW_BT_HP
        if (g_bt_bg.active) {
            bt_status_t bst;
            bt_xrec_get_status(&bst);
            if (bst.spp_open || bst.xfer_active) {
                wdt_feed();
                if (!keys_event_pending()) {
                    OPENFW_TASK_WAIT();
                }
                continue;
            }
        }
#endif
        {
            uint32_t wait_ms = (scr == UI_SCR_FILES && g_wav_probe_pending)
                                   ? 4u
                                   : (cpu1_ui_is_active() ? 16u : (ui_dispatch_is_animating() ? 2u : 8u));
#if defined(OPENFW_WASM) && OPENFW_WASM
            g_wasm_sd_safe_idle = (uint8_t)(!rec_active && !recorder_is_active());
#endif
            wfi_sleep_ms(wait_ms);
#if defined(OPENFW_WASM) && OPENFW_WASM
            g_wasm_sd_safe_idle = 0u;
#endif
        }
    }

    return 0;
}
