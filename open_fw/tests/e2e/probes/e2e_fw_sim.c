/*
 * E2E Black-Box Firmware Simulator (`e2e_fw_sim`)
 * Drives real open_fw/src/main.c (`openfw_main()`) against an exFAT image.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw.h"
#include "openfw_ui.h"
#include "e2e_fw_sim_state.h"

extern int openfw_main(void);

static void print_json_str(const char *s)
{
    putchar('"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            if (*p == '"' || *p == '\\') printf("\\%c", *p);
            else if (*p < 0x20u) printf("\\u%04x", (unsigned)*p);
            else putchar((int)*p);
        }
    }
    putchar('"');
}

static void print_ms_list(const char *name, const uint32_t *list, uint32_t n)
{
    printf(",\"%s\":[", name);
    for (uint32_t i = 0u; i < n && i < SIM_BT_LOG_MAX; i++) {
        printf("%s%u", i ? "," : "", (unsigned)list[i]);
    }
    putchar(']');
}

static uint32_t parse_key(const char *k)
{
    if (strcmp(k, "LEFT") == 0)     return KEY_LEFT;
    if (strcmp(k, "RIGHT") == 0)    return KEY_RIGHT;
    if (strcmp(k, "VOL_UP") == 0)   return KEY_VOL_UP;
    if (strcmp(k, "VOL_DOWN") == 0) return KEY_VOL_DOWN;
    if (strcmp(k, "BACK") == 0)     return KEY_BACK;
    if (strcmp(k, "ENTER") == 0)    return KEY_ENTER;
    return KEY_NONE;
}

static int parse_event(const char *spec)
{
    if (g_fw_sim.num_events >= SIM_MAX_EVENTS) return -1;
    const char *at = strrchr(spec, '@');
    if (!at || at[1] == '\0') return -1;
    uint32_t t_ms = (uint32_t)strtoul(at + 1, NULL, 10);
    size_t head_len = (size_t)(at - spec);
    char head[768];
    if (head_len == 0u || head_len >= sizeof(head)) return -1;
    memcpy(head, spec, head_len);
    head[head_len] = '\0';

    char *colon = strchr(head, ':');
    if (!colon) return -1;
    *colon = '\0';
    const char *cmd = head;
    const char *arg = colon + 1;

    sim_ev_t *ev = &g_fw_sim.events[g_fw_sim.num_events++];
    memset(ev, 0, sizeof(*ev));
    ev->at_ms = t_ms;

    if (strcmp(cmd, "key") == 0) {
        ev->type = SIM_EV_KEY; ev->arg = parse_key(arg);
    } else if (strcmp(cmd, "hp") == 0) {
        ev->type = SIM_EV_HP; ev->arg = (uint32_t)atoi(arg);
    } else if (strcmp(cmd, "vbus") == 0) {
        ev->type = SIM_EV_VBUS; ev->arg = (uint32_t)atoi(arg);
    } else if (strcmp(cmd, "pwr") == 0 && strcmp(arg, "long") == 0) {
        ev->type = SIM_EV_PWR_LONG;      /* power key held: the firmware powers off 400 ms later */
    } else if (strcmp(cmd, "vbat") == 0) {
        ev->type = SIM_EV_VBAT; ev->arg = (uint32_t)atoi(arg);   /* battery voltage from now on, mV */
    } else if (strcmp(cmd, "rec") == 0) {
        ev->type = SIM_EV_REC; ev->arg = (uint32_t)atoi(arg);
    } else if (strcmp(cmd, "sd") == 0) {
        ev->type = SIM_EV_SD_PRESENT; ev->arg = (uint32_t)atoi(arg);
    } else if (strcmp(cmd, "swap_img") == 0) {
        ev->type = SIM_EV_SWAP_IMG; snprintf(ev->str, sizeof(ev->str), "%s", arg);
    } else if (strcmp(cmd, "mark_reads") == 0) {
        ev->type = SIM_EV_MARK_READS; snprintf(ev->str, sizeof(ev->str), "%s", arg);
    } else if (strcmp(cmd, "snap") == 0) {
        ev->type = SIM_EV_SNAP; snprintf(ev->str, sizeof(ev->str), "%s", arg);
    } else if (strcmp(cmd, "msc_read") == 0) {
        const char *sep = strchr(arg, '|');
        if (!sep || sep == arg || sep[1] == '\0') { g_fw_sim.num_events--; return -1; }
        size_t l1 = (size_t)(sep - arg);
        if (l1 >= sizeof(ev->str)) { g_fw_sim.num_events--; return -1; }
        ev->type = SIM_EV_MSC_READ_WAV;
        memcpy(ev->str, arg, l1); ev->str[l1] = '\0';
        snprintf(ev->str2, sizeof(ev->str2), "%s", sep + 1);
    } else if (strcmp(cmd, "msc_write") == 0) {
        const char *sep1 = strchr(arg, '|');
        const char *sep2 = sep1 ? strchr(sep1 + 1, '|') : NULL;
        if (!sep1 || !sep2 || sep1 == arg || sep2 == sep1 + 1 || sep2[1] == '\0') {
            g_fw_sim.num_events--; return -1;
        }
        size_t l1 = (size_t)(sep1 - arg);
        size_t l2 = (size_t)(sep2 - (sep1 + 1));
        if (l1 >= sizeof(ev->str) || l2 >= sizeof(ev->str2)) {
            g_fw_sim.num_events--; return -1;
        }
        ev->type = SIM_EV_MSC_WRITE_WAV;
        memcpy(ev->str, arg, l1); ev->str[l1] = '\0';
        memcpy(ev->str2, sep1 + 1, l2); ev->str2[l2] = '\0';
        snprintf(ev->str3, sizeof(ev->str3), "%s", sep2 + 1);
    } else if (strcmp(cmd, "bt") == 0) {
        const char *c2 = strchr(arg, ':');
        ev->type = SIM_EV_BT_STATE;
        if (c2) {
            size_t l1 = (size_t)(c2 - arg);
            if (l1 >= sizeof(ev->str)) { g_fw_sim.num_events--; return -1; }
            memcpy(ev->str, arg, l1); ev->str[l1] = '\0';
            ev->arg = (uint32_t)strtoul(c2 + 1, NULL, 10);
        } else {
            snprintf(ev->str, sizeof(ev->str), "%s", arg);
        }
    } else {
        g_fw_sim.num_events--;
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *sd_img_path = NULL;
    const char * volatile out_img_path = NULL;
    int sd_present = 1;
    uint32_t vbat_mv = 4020u;
    uint32_t hp = 0u;
    uint32_t start_ms = 0u;
    uint32_t end_ms = 3000u;

    memset(&g_fw_sim, 0, sizeof(g_fw_sim));

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sd-img") == 0 && i + 1 < argc) sd_img_path = argv[++i];
        else if (strcmp(argv[i], "--out-img") == 0 && i + 1 < argc) out_img_path = argv[++i];
        else if (strcmp(argv[i], "--no-sd") == 0) sd_present = 0;
        else if (strcmp(argv[i], "--vbat") == 0 && i + 1 < argc) vbat_mv = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--hp") == 0 && i + 1 < argc) hp = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--start-ms") == 0 && i + 1 < argc) start_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--end-ms") == 0 && i + 1 < argc) end_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--event") == 0 && i + 1 < argc) {
            if (parse_event(argv[++i]) != 0) {
                fprintf(stderr, "invalid event: %s\n", argv[i]);
                return 2;
            }
        }
    }

    uint8_t * volatile img = NULL;
    uint32_t sectors = 32768u; /* 16 MiB fallback */
    if (sd_img_path) {
        FILE *fp = fopen(sd_img_path, "rb");
        if (!fp) {
            fprintf(stderr, "e2e_fw_sim cannot open '%s': %s\n", sd_img_path, strerror(errno));
            return 1;
        }
        if (fseeko(fp, 0, SEEK_END) != 0) {
            fprintf(stderr, "e2e_fw_sim fseeko '%s': %s\n", sd_img_path, strerror(errno));
            fclose(fp); return 1;
        }
        off_t sz = ftello(fp);
        if (sz < 512 || (sz % 512) != 0 || fseeko(fp, 0, SEEK_SET) != 0) {
            fprintf(stderr, "e2e_fw_sim invalid sd-img '%s' size=%lld\n", sd_img_path, (long long)sz);
            fclose(fp); return 1;
        }
        sectors = (uint32_t)(sz / 512);
        img = (uint8_t *)malloc((size_t)sectors * 512u);
        if (!img || fread(img, 512u, sectors, fp) != sectors) {
            fprintf(stderr, "e2e_fw_sim fread '%s' failed: %s\n", sd_img_path, strerror(errno));
            fclose(fp); free(img); return 1;
        }
        fclose(fp);
    } else {
        img = (uint8_t *)calloc(sectors, 512u);
        if (!img) { fprintf(stderr, "e2e_fw_sim calloc failed\n"); return 1; }
    }

    g_fw_sim.start_ms = start_ms;
    g_fw_sim.end_ms = end_ms;
    fw_sim_reset_soc(img, sectors, sd_present, vbat_mv, hp);

    int jrc = setjmp(g_fw_sim.exit_jmp);
    if (jrc == 0) {
        (void)openfw_main();
    }
    if (jrc == 2 || g_fw_sim.fatal_err) {
        fprintf(stderr, "e2e_fw_sim fatal: %s\n", g_fw_sim.fatal_msg);
        free(img);
        return 3;
    }

    usb_msc_get_bytes(&g_fw_sim.usb_rx_bytes, &g_fw_sim.usb_tx_bytes);
    g_fw_sim.fb_crc32 = fw_sim_fb_crc32();

    if (out_img_path && img) {
        FILE *fp = fopen(out_img_path, "wb");
        if (!fp) {
            fprintf(stderr, "e2e_fw_sim out_img fopen('%s') failed: %s\n", out_img_path, strerror(errno));
            free(img);
            return 4;
        }
        size_t wrote = fwrite(img, 512u, sectors, fp);
        if (wrote != sectors) {
            int e = errno;
            fclose(fp);
            fprintf(stderr, "e2e_fw_sim out_img fwrite('%s') wrote %zu/%u: %s\n",
                    out_img_path, wrote, (unsigned)sectors, strerror(e));
            free(img);
            return 4;
        }
        if (fclose(fp) != 0) {
            fprintf(stderr, "e2e_fw_sim out_img fclose('%s') failed: %s\n", out_img_path, strerror(errno));
            free(img);
            return 4;
        }
    }

    const ui_model_t *m = &g_fw_sim.last_model;
    printf("{\"sizeof_ui_file_entry\":%u,\"scr\":%u,"
           "\"start_ms\":%u,\"elapsed_ms\":%u,"
           "\"events_total\":%d,\"events_executed\":%u,"
           "\"fb_crc32\":%u,"
           "\"nvic_dac_tx_prio\":%u,\"nvic_adc_rx_prio\":%u,"
           "\"usb_rx_bytes\":%llu,\"usb_tx_bytes\":%llu,"
           "\"sd_ok\":%d,\"rec_count\":%u,\"books_count\":%u,\"music_count\":%u,"
           "\"home_focus\":%u,\"has_last\":%d,\"file_count\":%d,\"file_sel\":%d,\"file_scroll\":%d,"
           "\"sd_reads\":%u,\"sd_writes\":%u,"
           "\"sd_reads_cls\":{\"fat\":%u,\"dir\":%u,\"apmem0\":%u,\"apmem_tail\":%u,\"wav_hdr\":%u,\"wav_data\":%u,\"other\":%u},"
           "\"last_fn\":",
           (unsigned)sizeof(ui_file_entry_t), (unsigned)g_fw_sim.last_scr,
           (unsigned)g_fw_sim.start_ms, (unsigned)g_fw_sim.elapsed_ms,
           g_fw_sim.num_events, (unsigned)g_fw_sim.events_executed,
           (unsigned)g_fw_sim.fb_crc32,
           (unsigned)g_fw_sim.nvic_dac_tx_prio, (unsigned)g_fw_sim.nvic_adc_rx_prio,
           (unsigned long long)g_fw_sim.usb_rx_bytes, (unsigned long long)g_fw_sim.usb_tx_bytes,
           m->sd_ok, (unsigned)m->rec_count, (unsigned)m->books_count, (unsigned)m->music_count,
           (unsigned)m->home_focus, m->has_last, m->file_count, m->file_sel, m->file_scroll,
           (unsigned)g_fw_sim.sd_sector_reads, (unsigned)g_fw_sim.sd_sector_writes,
           (unsigned)g_fw_sim.sd_reads_cls[SIM_RCLS_FAT],
           (unsigned)g_fw_sim.sd_reads_cls[SIM_RCLS_DIR],
           (unsigned)g_fw_sim.sd_reads_cls[SIM_RCLS_APMEM0],
           (unsigned)g_fw_sim.sd_reads_cls[SIM_RCLS_APMEM_TAIL],
           (unsigned)g_fw_sim.sd_reads_cls[SIM_RCLS_WAV_HDR],
           (unsigned)g_fw_sim.sd_reads_cls[SIM_RCLS_WAV_DATA],
           (unsigned)g_fw_sim.sd_reads_cls[SIM_RCLS_OTHER]);
    print_json_str(m->last_file.filename);
    printf(",\"files_title\":"); print_json_str(m->files_title);
    printf(",\"files\":[");
    for (int i = 0; i < g_fw_sim.last_files_n; i++) {
        const ui_file_entry_t *f = &g_fw_sim.last_files[i];
        if (i > 0) putchar(',');
        printf("{\"fn\":"); print_json_str(f->filename);
        printf(",\"dir\":%u,\"rec\":%u,\"tr\":%u,\"unp\":%u,\"mark\":%u,\"dur\":%u,\"res\":%u,"
               "\"dt\":[%u,%u,%u,%u,%u,%u]}",
               (unsigned)f->is_dir, (unsigned)f->in_record_dir, (unsigned)f->has_transcript,
               (unsigned)f->unplayed, (unsigned)f->mark, (unsigned)f->duration_sec, (unsigned)f->resume_sec,
               (unsigned)f->dt.year, (unsigned)f->dt.month, (unsigned)f->dt.day,
               (unsigned)f->dt.hour, (unsigned)f->dt.minute, (unsigned)f->dt.second);
    }
    putchar(']');
    print_ms_list("bt_starts", g_fw_sim.bt_sim_start_ms, g_fw_sim.bt_sim_starts);
    print_ms_list("bt_stops", g_fw_sim.bt_sim_stop_ms, g_fw_sim.bt_sim_stops);
    print_ms_list("bt_hard_paths", g_fw_sim.bt_sim_hard_path_ms, g_fw_sim.bt_sim_hard_paths);
    print_ms_list("bt_pokes", g_fw_sim.bt_sim_poke_ms, g_fw_sim.bt_sim_pokes);
    printf(",\"powered_off\":%d", (g_fw_sim.elapsed_ms < g_fw_sim.end_ms && !g_fw_sim.rebooted) ? 1 : 0);
    printf(",\"rebooted\":%d,\"reboot_toast\":", g_fw_sim.rebooted ? 1 : 0);
    print_json_str(g_fw_sim.reboot_toast);
    printf(",\"marks\":[");
    for (int i = 0; i < g_fw_sim.num_read_marks; i++) {
        if (i > 0) putchar(',');
        printf("{\"tag\":"); print_json_str(g_fw_sim.read_marks_names[i]);
        printf(",\"reads\":%u,\"ms\":%u,"
               "\"cls\":{\"fat\":%u,\"dir\":%u,\"apmem0\":%u,\"apmem_tail\":%u,\"wav_hdr\":%u,\"wav_data\":%u,\"other\":%u}}",
               (unsigned)g_fw_sim.read_marks_vals[i], (unsigned)g_fw_sim.read_marks_ms[i],
               (unsigned)g_fw_sim.read_marks_cls[i][SIM_RCLS_FAT],
               (unsigned)g_fw_sim.read_marks_cls[i][SIM_RCLS_DIR],
               (unsigned)g_fw_sim.read_marks_cls[i][SIM_RCLS_APMEM0],
               (unsigned)g_fw_sim.read_marks_cls[i][SIM_RCLS_APMEM_TAIL],
               (unsigned)g_fw_sim.read_marks_cls[i][SIM_RCLS_WAV_HDR],
               (unsigned)g_fw_sim.read_marks_cls[i][SIM_RCLS_WAV_DATA],
               (unsigned)g_fw_sim.read_marks_cls[i][SIM_RCLS_OTHER]);
    }
    printf("],\"snaps\":[");
    for (int i = 0; i < g_fw_sim.num_snaps; i++) {
        const sim_snap_t *s = &g_fw_sim.snaps[i];
        if (i > 0) putchar(',');
        printf("{\"tag\":"); print_json_str(s->tag);
        printf(",\"t\":%u,\"scr\":%u,\"reads\":%u,\"sd_ok\":%d,\"rec\":%u,\"books\":%u,\"music\":%u,"
               "\"focus\":%u,\"has_last\":%d,\"last_res\":%u,\"vis_n\":%u,\"fc\":%d,\"sel\":%d,\"scroll\":%d,"
               "\"pos\":%u,\"pstate\":%u,\"pscrub\":%d,"
               "\"play_vol_hi\":%u,\"player_hide_cwx\":%u,\"play_is_shuffle\":%u,\"is_tr_screen\":%u,"
               "\"vol_pill_bg\":%u,\"vol_pill_fg\":%u,\"scroll_y\":%d,\"scroll_h\":%d,\"track_y\":%d,\"track_h\":%d,\"row0_tw\":%d,"
               "\"bar_l_x\":%d,\"bar_l_w\":%d,\"bar_l_obj_w\":%d,\"sub_x\":%d,\"sub_w\":%d,"
               "\"hp_x\":%d,\"hp_w\":%d,\"clk_x\":%d,\"clk_tw\":%d,\"foot_w\":%d,"
               "\"bt_bg_state\":%u,\"bt_xfer_up\":%u,\"bt_pct\":%u,\"bt_sync_pending\":%u,\"bt_unsynced_count\":%u,"
               "\"sync_tile\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d},"
               "\"sync_bar\":{\"vis\":%u,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"ind_col\":%u,\"val\":%d,\"fb_px\":%d},"
               "\"sync_pip\":{\"vis\":%u,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"col\":%u,\"fb_px\":%d},"
               "\"last_fn\":",
               (unsigned)s->t_ms, (unsigned)s->scr, (unsigned)s->sd_reads, s->sd_ok,
               (unsigned)s->rec_count, (unsigned)s->books_count, (unsigned)s->music_count,
               (unsigned)s->home_focus, s->has_last, (unsigned)s->last_res, (unsigned)s->home_vis_n,
               s->file_count, s->file_sel, s->file_scroll,
               (unsigned)s->play_pos_sec, (unsigned)s->play_state, (int)s->play_scrub_speed,
               (unsigned)s->play_vol_hi, (unsigned)s->player_hide_cwx, (unsigned)s->play_is_shuffle, (unsigned)s->is_tr_screen,
               (unsigned)s->vol_pill_bg, (unsigned)s->vol_pill_fg, s->scroll_y, s->scroll_h, s->track_y, s->track_h, s->row0_tw,
               s->bar_l_x, s->bar_l_w, s->bar_l_obj_w, s->sub_x, s->sub_w,
               s->hp_x, s->hp_w, s->clk_x, s->clk_tw, s->foot_w,
               (unsigned)s->bt_bg_state, (unsigned)s->bt_xfer_up, (unsigned)s->bt_pct,
               (unsigned)s->bt_sync_pending, (unsigned)s->bt_unsynced_count,
               s->sync_tile_x, s->sync_tile_y, s->sync_tile_w, s->sync_tile_h,
               (unsigned)s->sync_bar_vis, s->sync_bar_x, s->sync_bar_y, s->sync_bar_w, s->sync_bar_h,
               (unsigned)s->sync_bar_ind_col, s->sync_bar_val, s->sync_bar_fb_px,
               (unsigned)s->sync_pip_vis, s->sync_pip_x, s->sync_pip_y, s->sync_pip_w, s->sync_pip_h,
               (unsigned)s->sync_pip_col, s->sync_pip_fb_px);
        print_json_str(s->last_fn);
        printf(",\"debug_adc\":%u", (unsigned)s->debug_adc);
        printf(",\"hp_link\":%u", (unsigned)s->hp_link);
        printf(",\"hp_on\":%u,\"phone_on\":%u", (unsigned)s->hp_on, (unsigned)s->phone_on);
        printf(",\"title\":"); print_json_str(s->files_title);
        printf(",\"cover_crc32\":%u", (unsigned)s->cover_crc32);
        printf(",\"vol_lbl\":"); print_json_str(s->vol_lbl);
        printf(",\"ptr_msg\":"); print_json_str(s->ptr_msg);
        printf(",\"bar_l\":"); print_json_str(s->bar_l);
        printf(",\"bar_sub\":"); print_json_str(s->bar_sub);
        printf(",\"footer\":"); print_json_str(s->footer);
        printf(",\"play_bar_l\":"); print_json_str(s->play_bar_l);
        printf(",\"player_date\":"); print_json_str(s->player_date);
        printf(",\"player_footer\":"); print_json_str(s->player_footer);
        printf(",\"ptr_bar_l\":"); print_json_str(s->ptr_bar_l);
        printf(",\"ptr_bar_sub\":"); print_json_str(s->ptr_bar_sub);
        printf(",\"rows\":[");
        for (int r = 0; r < 3; r++) {
            if (r > 0) putchar(',');
            printf("{\"n\":"); print_json_str(s->row_names[r]);
            printf(",\"d\":"); print_json_str(s->row_durs[r]);
            printf(",\"b\":"); print_json_str(s->row_badges[r]);
            printf(",\"dir\":%u}", (unsigned)s->row_is_dir[r]);
        }
        printf("],\"home_d0\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); print_json_str(s->home_d0[r]); }
        printf("],\"home_d1\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); print_json_str(s->home_d1[r]); }
        printf("],\"home_d0_col\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); printf("%u", (unsigned)s->home_d0_col[r]); }
        printf("],\"home_d1_col\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); printf("%u", (unsigned)s->home_d1_col[r]); }
        printf("],\"home_d1_w\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); printf("%d", s->home_d1_w[r]); }
        printf("],\"home_d1_h\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); printf("%d", s->home_d1_h[r]); }
        printf("],\"home_d1_tw\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); printf("%d", s->home_d1_tw[r]); }
        printf("],\"home_d1_dot\":[");
        for (int r = 0; r < 6; r++) { if (r > 0) putchar(','); printf("%u", (unsigned)s->home_d1_dot[r]); }
        printf("]}");
    }
    puts("]}");

    free(img);
    return 0;
}
