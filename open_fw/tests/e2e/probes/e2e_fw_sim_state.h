/*
 * Shared Simulator State & ABI Header for fw_sim_stubs.c and e2e_fw_sim.c
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef E2E_FW_SIM_STATE_H
#define E2E_FW_SIM_STATE_H

#include <setjmp.h>
#include <stdint.h>
#include "openfw_ui.h"

#define SIM_MAX_EVENTS     4096
#define SIM_MAX_SNAPS      1024
#define SIM_MAX_FILES      160
#define SIM_MAX_READ_MARKS 32
#define SIM_BT_LOG_MAX      64

typedef enum {
    SIM_RCLS_FAT = 0,
    SIM_RCLS_DIR,
    SIM_RCLS_APMEM0,
    SIM_RCLS_APMEM_TAIL,
    SIM_RCLS_WAV_HDR,
    SIM_RCLS_WAV_DATA,
    SIM_RCLS_OTHER,
    SIM_RCLS_COUNT,
} sim_rcls_t;

typedef enum {
    SIM_EV_KEY = 0,
    SIM_EV_HP,
    SIM_EV_VBUS,
    SIM_EV_REC,
    SIM_EV_SD_PRESENT,
    SIM_EV_SWAP_IMG,
    SIM_EV_MARK_READS,
    SIM_EV_SNAP,
    SIM_EV_MSC_READ_WAV,
    SIM_EV_MSC_WRITE_WAV,
    SIM_EV_BT_STATE,
    SIM_EV_PWR_LONG,
    SIM_EV_VBAT,
} sim_ev_type_t;

typedef struct {
    uint32_t      at_ms;
    sim_ev_type_t type;
    uint32_t      arg;
    char          str[256];
    char          str2[256];
    char          str3[256];
    uint8_t       fired;
} sim_ev_t;

typedef struct {
    char     tag[48];
    uint32_t t_ms;
    uint32_t scr;
    uint32_t sd_reads;
    int      sd_ok;
    uint16_t rec_count;
    uint16_t books_count;
    uint16_t music_count;
    uint8_t  home_focus;
    int      has_last;
    char     last_fn[64];
    uint32_t last_res;
    int      file_count;
    int      file_sel;
    int      file_scroll;
    char     files_title[24];
    uint32_t cover_crc32; /* visible RGB565 pixels, zero outside a loaded cover */
    uint16_t debug_adc;
    uint32_t play_pos_sec;
    uint8_t  play_state;
    int8_t   play_scrub_speed;
    int      play_has_tr;
    uint8_t  play_vol_hi;
    uint8_t  player_hide_cwx;
    uint8_t  play_is_shuffle;
    uint8_t  is_tr_screen;
    char     vol_lbl[24];
    uint16_t vol_pill_bg;
    uint16_t vol_pill_fg;
    char     ptr_msg[48];
    int      scroll_y;
    int      scroll_h;
    int      track_y;
    int      track_h;
    int      row0_tw;
    char     bar_l[48];
    char     bar_sub[24];
    char     footer[64];
    int      bar_l_x;
    int      bar_l_w;
    int      bar_l_obj_w;
    int      sub_x;
    int      sub_w;
    int      hp_x;
    int      hp_w;
    int      clk_x;
    int      clk_tw;
    int      foot_w;
    char     play_bar_l[48];
    char     player_date[48];
    char     player_footer[64];
    char     ptr_bar_l[48];
    char     ptr_bar_sub[48];
    char     row_names[3][48];
    char     row_durs[3][24];
    char     row_badges[3][16];
    uint8_t  row_is_dir[3];
    uint8_t  row_unplayed[3];
    char     home_d0[6][48];
    char     home_d1[6][48];
    uint16_t home_d0_col[6];
    uint16_t home_d1_col[6];
    int      home_d1_w[6];
    int      home_d1_h[6];
    int      home_d1_tw[6];
    uint8_t  home_d1_dot[6];
    uint8_t  home_vis_n;
    uint16_t cyan_bars[6];
    uint8_t  sync_bar_vis;
    int      sync_bar_x;
    int      sync_bar_y;
    int      sync_bar_w;
    int      sync_bar_h;
    uint16_t sync_bar_ind_col;
    int      sync_bar_val;
    int      sync_bar_fb_px;
    uint8_t  sync_pip_vis;
    int      sync_pip_x;
    int      sync_pip_y;
    int      sync_pip_w;
    int      sync_pip_h;
    uint16_t sync_pip_col;
    int      sync_pip_fb_px;
    int      sync_tile_x;
    int      sync_tile_y;
    int      sync_tile_w;
    int      sync_tile_h;
    uint8_t  hp_on, phone_on, hp_link;
    uint8_t  bt_bg_state;
    uint8_t  bt_xfer_up;
    uint8_t  bt_pct;
    uint8_t  bt_sync_pending;
    uint8_t  bt_unsynced_count;
} sim_snap_t;

typedef struct {
    jmp_buf   exit_jmp;
    uint32_t  start_ms;
    uint32_t  elapsed_ms;
    uint32_t  end_ms;
    uint8_t  *sd_img;
    uint32_t  sd_sectors;
    int       sd_present;
    uint32_t  sd_sector_reads;
    uint32_t  sd_sector_writes;
    uint32_t  sd_reads_cls[SIM_RCLS_COUNT];
    char      read_marks_names[SIM_MAX_READ_MARKS][32];
    uint32_t  read_marks_vals[SIM_MAX_READ_MARKS];
    uint32_t  read_marks_ms[SIM_MAX_READ_MARKS];
    uint32_t  read_marks_cls[SIM_MAX_READ_MARKS][SIM_RCLS_COUNT];
    int       num_read_marks;

    sim_ev_t  events[SIM_MAX_EVENTS];
    int       num_events;
    uint32_t  events_executed;
    sim_snap_t snaps[SIM_MAX_SNAPS];
    int       num_snaps;

    ui_screen_id_t  last_scr;
    ui_model_t      last_model;
    ui_file_entry_t last_files[SIM_MAX_FILES];
    int             last_files_n;
    int             have_render;

    int       fatal_err;
    char      fatal_msg[512];
    uint32_t  fb_crc32;
    uint8_t   nvic_dac_tx_prio;
    uint8_t   nvic_adc_rx_prio;
    uint64_t  usb_rx_bytes;
    uint64_t  usb_tx_bytes;

    /* Simulated Bluedroid phone-sync state (used when OPENFW_BT_BLUEDROID=1) */
    uint8_t   bt_sim_active;
    uint8_t   bt_sim_stop_countdown;
    uint8_t   bt_sim_spp_open;
    uint8_t   bt_sim_xrec_auth;
    uint8_t   bt_sim_xfer_active;
    uint8_t   bt_sim_xfer_up;
    uint32_t  bt_sim_xfer_done;
    uint32_t  bt_sim_xfer_total;
    char      bt_sim_xfer_name[24];
    uint8_t   bt_sim_sync_seen;
    uint16_t  bt_sim_sync_pending;
    uint32_t  bt_sim_sync_seq;
    uint32_t  bt_sim_cwx_seq;
    uint32_t  bt_sim_fs_seq;
    char      bt_sim_last_cwx_name[32];
    uint8_t   bt_sim_last_cwx_state;
    /* Radio duty log: elapsed ms of every phone-session start, stop and page, and of every deferred hard path. */
    uint8_t   bt_sim_parked;
    uint32_t  bt_sim_starts, bt_sim_stops, bt_sim_hard_paths, bt_sim_pokes;
    uint32_t  bt_sim_poke_ms[SIM_BT_LOG_MAX];
    uint32_t  bt_sim_start_ms[SIM_BT_LOG_MAX];
    uint32_t  bt_sim_stop_ms[SIM_BT_LOG_MAX];
    uint32_t  bt_sim_hard_path_ms[SIM_BT_LOG_MAX];
    /* The deferred hard path reboots the firmware: the run ends there (rebooted = 1), with the toast on screen. */
    uint8_t   rebooted;
    char      reboot_toast[40];
} fw_sim_t;

extern fw_sim_t g_fw_sim;
void fw_sim_reset_soc(uint8_t *img, uint32_t sectors, int sd_present, uint32_t vbat_mv, uint32_t hp_plugged);
uint32_t fw_sim_fb_crc32(void);

#endif /* E2E_FW_SIM_STATE_H */
