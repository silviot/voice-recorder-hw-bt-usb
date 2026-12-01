/*
 * E2E Host Probe: persist (settings.bin & last_loc.bin v2 / v1 fallback)
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw_ui.h"
#include "openfw_crypto.h"
#include "openfw_fs.h"

typedef struct {
    FILE    *fp;
    uint32_t total_sectors;
} img_ctx_t;

static int img_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    img_ctx_t *c = (img_ctx_t *)ctx;
    if ((uint64_t)lba + count > c->total_sectors) return -1;
    if (fseeko(c->fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    if (fread(buf, 512u, count, c->fp) != count) return -1;
    return 0;
}

static int img_write(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    img_ctx_t *c = (img_ctx_t *)ctx;
    if ((uint64_t)lba + count > c->total_sectors) return -1;
    if (fseeko(c->fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    if (fwrite(buf, 512u, count, c->fp) != count) return -1;
    fflush(c->fp);
    return 0;
}

static int open_vol(const char *img_path, img_ctx_t *ic, blkdev_t *bd, exfat_vol_t *vol)
{
    ic->fp = fopen(img_path, "r+b");
    if (!ic->fp) return -1;
    fseeko(ic->fp, 0, SEEK_END);
    off_t sz = ftello(ic->fp);
    ic->total_sectors = (uint32_t)(sz / 512);
    bd->read_sectors  = img_read;
    bd->write_sectors = img_write;
    bd->total_sectors = ic->total_sectors;
    bd->ctx           = ic;
    if (exfat_mount(vol, bd) != 0) { fclose(ic->fp); return -1; }
    return 0;
}

static void print_json_str(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') printf("\\%c", *p);
        else if (*p < 0x20u) printf("\\u%04x", (unsigned)*p);
        else putchar((int)*p);
    }
    putchar('"');
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    const char *cmd = argv[1];
    const char *img_path = argv[2];
    img_ctx_t ic; blkdev_t bd; exfat_vol_t vol;
    if (open_vol(img_path, &ic, &bd, &vol) != 0) return 1;

    if (strcmp(cmd, "roundtrip_v2") == 0) {
        openfw_persist_loc_v2_t v2;
        memset(&v2, 0, sizeof(v2));
        v2.active_lib = OPENFW_LIB_BOOKS;
        snprintf(v2.lib[0].dir, sizeof(v2.lib[0].dir), "/record");
        snprintf(v2.lib[0].filename, sizeof(v2.lib[0].filename), "REC_1.wav");
        v2.lib[0].resume_sec = 42u;
        v2.lib[0].item_idx   = 1u;
        v2.lib[0].item_total = 3u;
        v2.lib[0].valid      = 1u;

        snprintf(v2.lib[1].dir, sizeof(v2.lib[1].dir), "/audiobooks/A/B");
        snprintf(v2.lib[1].filename, sizeof(v2.lib[1].filename), "03.wav");
        v2.lib[1].resume_sec = 928u;
        v2.lib[1].item_idx   = 3u;
        v2.lib[1].item_total = 10u;
        v2.lib[1].valid      = 1u;

        snprintf(v2.lib[2].dir, sizeof(v2.lib[2].dir), "/music/X/Y");
        snprintf(v2.lib[2].filename, sizeof(v2.lib[2].filename), "02.wav");
        v2.lib[2].resume_sec = 120u; /* Must clamp to 0 for Music! */
        v2.lib[2].item_idx   = 2u;
        v2.lib[2].item_total = 5u;
        v2.lib[2].valid      = 1u;
        v2.lib[2].shuffle    = 1u;

        int rc_s = ui_persist_save_loc_v2(&vol, &v2);
        openfw_persist_loc_v2_t got;
        memset(&got, 0, sizeof(got));
        int rc_l = ui_persist_load_loc_v2(&vol, &got);

        exfat_entry_t ent;
        int rc_f = exfat_find_path(&vol, "/cassini/last_loc.bin", &ent);

        printf("{\"sizeof_v2\":%u,\"sizeof_cur\":%u,\"rc_save\":%d,\"rc_load\":%d,\"file_size\":%llu,"
               "\"active_lib\":%u,"
               "\"lib0\":{\"dir\":",
               (unsigned)sizeof(openfw_persist_loc_v2_t),
               (unsigned)sizeof(openfw_lib_cursor_t),
               rc_s, rc_l, (unsigned long long)(rc_f == 0 ? ent.size : 0u),
               (unsigned)got.active_lib);
        print_json_str(got.lib[0].dir);
        printf(",\"fn\":"); print_json_str(got.lib[0].filename);
        printf(",\"res\":%u,\"idx\":%u,\"tot\":%u,\"val\":%u},"
               "\"lib1\":{\"dir\":",
               (unsigned)got.lib[0].resume_sec, (unsigned)got.lib[0].item_idx, (unsigned)got.lib[0].item_total, (unsigned)got.lib[0].valid);
        print_json_str(got.lib[1].dir);
        printf(",\"fn\":"); print_json_str(got.lib[1].filename);
        printf(",\"res\":%u,\"idx\":%u,\"tot\":%u,\"val\":%u},"
               "\"lib2\":{\"dir\":",
               (unsigned)got.lib[1].resume_sec, (unsigned)got.lib[1].item_idx, (unsigned)got.lib[1].item_total, (unsigned)got.lib[1].valid);
        print_json_str(got.lib[2].dir);
        printf(",\"fn\":"); print_json_str(got.lib[2].filename);
        printf(",\"res\":%u,\"idx\":%u,\"tot\":%u,\"val\":%u,\"shuf\":%u}}\n",
               (unsigned)got.lib[2].resume_sec, (unsigned)got.lib[2].item_idx, (unsigned)got.lib[2].item_total,
               (unsigned)got.lib[2].valid, (unsigned)got.lib[2].shuffle);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "load_v2") == 0) {
        openfw_persist_loc_v2_t got;
        memset(&got, 0, sizeof(got));
        int rc_l = ui_persist_load_loc_v2(&vol, &got);
        char lf[64] = "", ld[160] = "";
        uint32_t lr = 0u;
        int hl = -1;
        int rc_leg = ui_persist_load_loc(&vol, lf, sizeof(lf), ld, sizeof(ld), &lr, &hl);
        printf("{\"rc_load\":%d,\"rc_leg\":%d,\"has_last\":%d,\"active_lib\":%u,"
               "\"lib0_val\":%u,\"lib0_res\":%u,\"lib1_val\":%u,\"lib1_res\":%u,\"lib2_val\":%u,\"lib2_res\":%u,"
               "\"lib1_dir\":",
               rc_l, rc_leg, hl, (unsigned)got.active_lib,
               (unsigned)got.lib[0].valid, (unsigned)got.lib[0].resume_sec,
               (unsigned)got.lib[1].valid, (unsigned)got.lib[1].resume_sec,
               (unsigned)got.lib[2].valid, (unsigned)got.lib[2].resume_sec);
        print_json_str(got.lib[1].dir);
        printf(",\"lib1_fn\":"); print_json_str(got.lib[1].filename);
        printf(",\"leg_dir\":"); print_json_str(ld);
        printf(",\"leg_fn\":"); print_json_str(lf);
        printf(",\"leg_res\":%u}\n", (unsigned)lr);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "dir_cap_test") == 0) {
        openfw_persist_loc_v2_t v2;
        memset(&v2, 0, sizeof(v2));
        v2.active_lib = OPENFW_LIB_BOOKS;
        memset(v2.lib[1].dir, 'd', 159);
        memcpy(v2.lib[1].dir, "/audiobooks/", 12);
        v2.lib[1].dir[159] = '\0';
        snprintf(v2.lib[1].filename, sizeof(v2.lib[1].filename), "01.wav");
        v2.lib[1].valid = 1u;
        int rc_s = ui_persist_save_loc_v2(&vol, &v2);
        openfw_persist_loc_v2_t got;
        int rc_l = ui_persist_load_loc_v2(&vol, &got);
        printf("{\"rc_save\":%d,\"rc_load\":%d,\"len\":%zu,\"nul\":%u}\n",
               rc_s, rc_l, strlen(got.lib[1].dir), (unsigned)(uint8_t)got.lib[1].dir[159]);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "save_settings_and_loc") == 0) {
        uint8_t lang = (argc > 3) ? (uint8_t)atoi(argv[3]) : UI_LANG_EN;
        uint8_t skip_mode = (argc > 4) ? (uint8_t)atoi(argv[4]) : UI_SKIP_SPEED;
        ui_settings_t cfg = {
            .lang = lang, .mic_gain = 20u, .sound_mode = 1u, .channels = 2u,
            .vor_enabled = 0u, .brightness_idx = 3u, .screen_off_idx = 1u,
            .skip_mode = skip_mode, .hp_vol = 18u, .spk_vol = 18u
        };
        int r1 = ui_persist_save(&vol, &cfg, "REC_0001.wav", 15u, 1);
        int r2 = ui_persist_save_loc(&vol, "REC_0001.wav", "/record", 15u, 1);
        ui_settings_t cfg_out;
        char lf[64] = "", ld[160] = "";
        uint32_t lr = 0u; int hl = 0;
        int r3 = ui_persist_load(&vol, &cfg_out, lf, &lr, &hl);
        int r4 = ui_persist_load_loc(&vol, lf, sizeof(lf), ld, sizeof(ld), &lr, &hl);
        exfat_entry_t e_set, e_loc;
        int f1 = exfat_find_path(&vol, "/cassini/settings.bin", &e_set);
        int f2 = exfat_find_path(&vol, "/cassini/last_loc.bin", &e_loc);
        printf("{\"r1\":%d,\"r2\":%d,\"r3\":%d,\"r4\":%d,"
               "\"set_sz\":%llu,\"loc_sz\":%llu,\"lr\":%u,\"hl\":%d}\n",
               r1, r2, r3, r4,
               (unsigned long long)(f1 == 0 ? e_set.size : 0u),
               (unsigned long long)(f2 == 0 ? e_loc.size : 0u),
               (unsigned)lr, hl);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "load_settings") == 0) {
        ui_settings_t cfg = {0};
        char lf[64] = ""; uint32_t lr = 0u; int hl = 0;
        int rc = ui_persist_load(&vol, &cfg, lf, &lr, &hl);
        printf("{\"rc\":%d,\"hp_vol\":%u,\"spk_vol\":%u}\n",
               rc, (unsigned)cfg.hp_vol, (unsigned)cfg.spk_vol);
        fclose(ic.fp);
        return 0;
    }

    fclose(ic.fp);
    return 2;
}
