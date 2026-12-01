/*
 * E2E Host Probe: exFAT + Browse Filter
 * Exercises open_fw/src/exfat.c & openfw_browse_filter.h over a file-backed disk image.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw_fs.h"
#include "openfw_browse_filter.h"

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
    if (fflush(c->fp) != 0) return -1;
    return 0;
}

static int open_vol(const char *img_path, const char *mode, img_ctx_t *ic, blkdev_t *bd, exfat_vol_t *vol)
{
    ic->fp = fopen(img_path, mode);
    if (!ic->fp) return -1;
    if (fseeko(ic->fp, 0, SEEK_END) != 0) { fclose(ic->fp); return -1; }
    off_t sz = ftello(ic->fp);
    if (sz < 512) { fclose(ic->fp); return -1; }
    ic->total_sectors = (uint32_t)(sz / 512);
    bd->read_sectors  = img_read;
    bd->write_sectors = (strchr(mode, '+') != NULL) ? img_write : NULL;
    bd->total_sectors = ic->total_sectors;
    bd->ctx           = ic;
    if (exfat_mount(vol, bd) != 0) { fclose(ic->fp); return -1; }
    return 0;
}

static void print_json_str(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            printf("\\%c", c);
        } else if (c < 0x20u) {
            printf("\\u%04x", (unsigned)c);
        } else {
            putchar((int)c);
        }
    }
    putchar('"');
}

static int g_list_first = 1;
static int list_cb(const exfat_entry_t *e, void *user)
{
    (void)user;
    if (!g_list_first) putchar(',');
    g_list_first = 0;
    printf("{\"name\":");
    print_json_str(e->name);
    printf(",\"size\":%llu,\"valid_data_len\":%llu,\"first_cluster\":%u,"
           "\"no_fat_chain\":%u,\"is_dir\":%u,\"ctime\":%u,\"mtime\":%u}",
           (unsigned long long)e->size,
           (unsigned long long)e->valid_data_len,
           (unsigned)e->first_cluster,
           (unsigned)e->no_fat_chain,
           (unsigned)e->is_dir,
           (unsigned)e->created_timestamp,
           (unsigned)e->modified_timestamp);
    return 0;
}

typedef struct {
    int calls;
    int yield_every;
    int yields;
} yield_ctx_t;

static int test_yield_fn(void *user)
{
    yield_ctx_t *yc = (yield_ctx_t *)user;
    yc->calls++;
    if (yc->yield_every > 0 && (yc->calls % yc->yield_every) == 0) {
        yc->yields++;
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <cmd> ...\n", argv[0]);
        return 2;
    }
    const char *cmd = argv[1];

    if (strcmp(cmd, "check_browse_filter") == 0) {
        char buf[160];
        char p146[147];
        memset(p146, 'a', 146);
        p146[146] = '\0';
        /* "/audiobooks/" (12) + 146 = 158 + NUL = 159 (<160) -> ok */
        int ok158 = openfw_browse_join_path(buf, (int)sizeof(buf), "/audiobooks", p146);
        char p147[148];
        memset(p147, 'b', 147);
        p147[147] = '\0';
        /* "/audiobooks/" (12) + 147 = 159 + NUL = 160 -> fits in 160 bytes (len=159)! */
        int ok159 = openfw_browse_join_path(buf, (int)sizeof(buf), "/audiobooks", p147);
        char p148[149];
        memset(p148, 'c', 148);
        p148[148] = '\0';
        /* "/audiobooks/" (12) + 148 = 160 -> needs 161 bytes -> rejected! */
        int ok160 = openfw_browse_join_path(buf, (int)sizeof(buf), "/audiobooks", p148);

        exfat_entry_t e_wav = { .is_dir = 0 };
        snprintf(e_wav.name, sizeof(e_wav.name), "01.WAV");
        exfat_entry_t e_dot = { .is_dir = 0 };
        snprintf(e_dot.name, sizeof(e_dot.name), ".hidden.wav");
        exfat_entry_t e_html = { .is_dir = 0 };
        snprintf(e_html.name, sizeof(e_html.name), "readme.HTML");

        printf("{\"ok158\":%d,\"ok159\":%d,\"ok160\":%d,"
               "\"ig_dbroot\":%d,\"ig_lost\":%d,\"ig_svi\":%d,\"ig_recbin\":%d,\"ig_dot\":%d,\"ig_book\":%d,"
               "\"wav_ok\":%d,\"dot_ok\":%d,\"html_ok\":%d}\n",
               ok158, ok159, ok160,
               openfw_is_ignored_dir_name("DBROOT"),
               openfw_is_ignored_dir_name("LOST.DIR"),
               openfw_is_ignored_dir_name("System Volume Information"),
               openfw_is_ignored_dir_name("$RECYCLE.BIN"),
               openfw_is_ignored_dir_name(".hidden"),
               openfw_is_ignored_dir_name("Books"),
               openfw_is_listable_wav_entry(&e_wav),
               openfw_is_listable_wav_entry(&e_dot),
               openfw_is_listable_wav_entry(&e_html));
        return 0;
    }

    if (argc < 3) return 2;
    const char *img_path = argv[2];
    img_ctx_t ic;
    blkdev_t bd;
    exfat_vol_t vol;
    int need_wr = (strcmp(cmd, "mkdir") == 0 || strcmp(cmd, "write") == 0 ||
                   strcmp(cmd, "create") == 0 || strcmp(cmd, "replace") == 0 ||
                   strcmp(cmd, "delete") == 0);
    if (open_vol(img_path, need_wr ? "r+b" : "rb", &ic, &bd, &vol) != 0) {
        fprintf(stderr, "mount failed: %s\n", img_path);
        return 1;
    }

    if (strcmp(cmd, "mkdir") == 0 && argc >= 4) {
        int rc = exfat_mkdir(&vol, argv[3]);
        printf("{\"rc\":%d}\n", rc);
        fclose(ic.fp);
        return rc == 0 ? 0 : 1;
    }

    if ((strcmp(cmd, "write") == 0 || strcmp(cmd, "create") == 0) && argc >= 6) {
        const char *dir_path = argv[3];
        const char *name = argv[4];
        const char *src = argv[5];
        if (argc >= 7) {
            uint32_t ts = (uint32_t)strtoul(argv[6], NULL, 0);
            exfat_set_timestamp(&vol, ts);
        }
        FILE *sf = fopen(src, "rb");
        if (!sf) { fclose(ic.fp); return 2; }
        exfat_writer_t w;
        int rc = exfat_create_file(&vol, dir_path, name, &w);
        if (rc == 0) {
            uint8_t buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), sf)) > 0) {
                if (exfat_write(&w, buf, (uint32_t)n) != 0) { rc = -2; break; }
            }
            if (ferror(sf) && rc == 0) rc = -4;
            if (exfat_close_file(&w) != 0 && rc == 0) rc = -3;
        }
        fclose(sf);
        fclose(ic.fp);
        printf("{\"rc\":%d}\n", rc);
        return (strcmp(cmd, "create") == 0) ? 0 : (rc == 0 ? 0 : 1);
    }

    if (strcmp(cmd, "replace") == 0 && argc >= 6) {
        int rc = exfat_replace_file(&vol, argv[3], argv[4], argv[5]);
        printf("{\"rc\":%d}\n", rc);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "delete") == 0 && argc >= 5) {
        int rc = exfat_delete_file(&vol, argv[3], argv[4]);
        printf("{\"rc\":%d}\n", rc);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "list") == 0 && argc >= 4) {
        const char *dir = argv[3];
        g_list_first = 1;
        putchar('[');
        if (strcmp(dir, "/") == 0) {
            (void)exfat_list_dir(&vol, vol.root_dir_cluster, 0u, list_cb, NULL);
        } else {
            exfat_entry_t dent;
            if (exfat_find_path(&vol, dir, &dent) == 0 && dent.is_dir) {
                (void)exfat_list_dir_entry(&vol, &dent, list_cb, NULL);
            }
        }
        puts("]");
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "find") == 0 && argc >= 4) {
        exfat_entry_t ent;
        memset(&ent, 0, sizeof(ent));
        int rc = exfat_find_path(&vol, argv[3], &ent);
        printf("{\"rc\":%d,\"name\":", rc);
        print_json_str(ent.name);
        printf(",\"size\":%llu,\"first_cluster\":%u,\"is_dir\":%u}\n",
               (unsigned long long)ent.size, (unsigned)ent.first_cluster, (unsigned)ent.is_dir);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "find_resume") == 0 && argc >= 6) {
        exfat_entry_t dent, out;
        memset(&out, 0, sizeof(out));
        if (exfat_find_path(&vol, argv[3], &dent) != 0 || !dent.is_dir) {
            printf("{\"rc\":-1}\n");
            fclose(ic.fp);
            return 0;
        }
        exfat_dir_pos_t pos = { 0u, 0u, 0u, 0u };
        yield_ctx_t yc = { 0, atoi(argv[5]), 0 };
        int rc = 2;
        int iters = 0;
        while (rc == 2 && iters < 256) {
            rc = exfat_find_in_dir_resume(&vol, &dent, argv[4], &pos, test_yield_fn, &yc, &out);
            iters++;
        }
        printf("{\"rc\":%d,\"iters\":%d,\"yields\":%d,\"name\":", rc, iters, yc.yields);
        print_json_str(out.name);
        printf(",\"size\":%llu,\"first_cluster\":%u}\n",
               (unsigned long long)out.size, (unsigned)out.first_cluster);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "read") == 0 && argc >= 5) {
        exfat_entry_t ent;
        if (exfat_find_path(&vol, argv[3], &ent) != 0 || ent.is_dir) {
            fclose(ic.fp);
            return 1;
        }
        FILE *df = fopen(argv[4], "wb");
        if (!df) { fclose(ic.fp); return 2; }
        uint64_t off = 0;
        uint8_t buf[4096];
        while (off < ent.size) {
            uint32_t want = (uint32_t)((ent.size - off > sizeof(buf)) ? sizeof(buf) : (ent.size - off));
            uint32_t got = 0;
            if (exfat_read_file(&vol, &ent, off, buf, want, &got) != 0 || got == 0u) {
                fclose(df);
                fclose(ic.fp);
                return 1;
            }
            if (fwrite(buf, 1, got, df) != got) {
                fclose(df);
                fclose(ic.fp);
                return 3;
            }
            off += got;
        }
        if (fclose(df) != 0) {
            fclose(ic.fp);
            return 3;
        }
        fclose(ic.fp);
        printf("{\"rc\":0,\"bytes\":%llu}\n", (unsigned long long)off);
        return 0;
    }

    fclose(ic.fp);
    return 2;
}
