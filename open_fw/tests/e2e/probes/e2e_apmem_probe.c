/*
 * E2E Host Probe: apmem (.autoplay.state)
 * Exercises APMEM_POS_DONE, tail rule, resume policy, sector-0 book summary, A/B torn-write recovery.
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
#include "openfw_apmem.h"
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
    apmem_invalidate_cache();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    const char *cmd = argv[1];

    if (strcmp(cmd, "policy") == 0) {
        /* Test APMEM_POS_DONE, tail rule, resume policy */
        uint32_t s_end   = apmem_store_pos(50u, 100u, 1);
        uint32_t s_591   = apmem_store_pos(591u, 600u, 0);
        uint32_t s_590   = apmem_store_pos(590u, 600u, 0);
        uint32_t s_589   = apmem_store_pos(589u, 600u, 0);
        uint32_t r_done  = apmem_resume_pos(APMEM_POS_DONE, 600u);
        uint32_t r_240   = apmem_resume_pos(240u, 600u);
        /* 12s clip: min(10, 12/10) = 1 -> tail starts at 11 */
        uint32_t s12_3   = apmem_store_pos(3u, 12u, 0);
        uint32_t s12_10  = apmem_store_pos(10u, 12u, 0);
        uint32_t s12_11  = apmem_store_pos(11u, 12u, 0);
        uint32_t s12_12  = apmem_store_pos(12u, 12u, 0);
        /* dur == 0 guard */
        uint32_t s0_0    = apmem_store_pos(5u, 0u, 0);
        uint32_t s0_1    = apmem_store_pos(5u, 0u, 1);
        uint32_t r0_5    = apmem_resume_pos(5u, 0u);
        /* dur == 5 short clip: min(10, 5/10)=0 -> tail at 5 */
        uint32_t s5_4    = apmem_store_pos(4u, 5u, 0);
        uint32_t s5_5    = apmem_store_pos(5u, 5u, 0);
        /* 0xFFFFFFFE vs APMEM_POS_DONE */
        uint32_t r_maxm1 = apmem_resume_pos(0xFFFFFFFEu, 0xFFFFFFFFu);

        printf("{\"APMEM_POS_DONE\":%u,"
               "\"s_end\":%u,\"s_591\":%u,\"s_590\":%u,\"s_589\":%u,"
               "\"r_done\":%u,\"r_240\":%u,"
               "\"s12_3\":%u,\"s12_10\":%u,\"s12_11\":%u,\"s12_12\":%u,"
               "\"s0_0\":%u,\"s0_1\":%u,\"r0_5\":%u,"
               "\"s5_4\":%u,\"s5_5\":%u,\"r_maxm1\":%u}\n",
               (unsigned)APMEM_POS_DONE,
               (unsigned)s_end, (unsigned)s_591, (unsigned)s_590, (unsigned)s_589,
               (unsigned)r_done, (unsigned)r_240,
               (unsigned)s12_3, (unsigned)s12_10, (unsigned)s12_11, (unsigned)s12_12,
               (unsigned)s0_0, (unsigned)s0_1, (unsigned)r0_5,
               (unsigned)s5_4, (unsigned)s5_5, (unsigned)r_maxm1);
        return 0;
    }

    if (strcmp(cmd, "sec0") == 0) {
        uint8_t sec[512];
        apmem_sec_empty(sec, 0u);
        apmem_book_summary_t sum = { 10u, 2u, 3u };
        int chg1 = apmem_hdr_set_book_summary(sec, &sum);
        apmem_sec_seal(sec, 0u, 1u);
        uint32_t seq = 0u;
        int valid1 = apmem_sec_valid(sec, 0u, &seq);
        apmem_book_summary_t got1 = {0};
        apmem_hdr_get_book_summary(sec, &got1);
        uint16_t raw_tot = (uint16_t)(sec[80] | ((uint16_t)sec[81] << 8));
        uint16_t raw_don = (uint16_t)(sec[82] | ((uint16_t)sec[83] << 8));
        uint16_t raw_cur = (uint16_t)(sec[84] | ((uint16_t)sec[85] << 8));

        /* Coexist with 63-byte focus_name */
        char f63[64];
        memset(f63, 'X', 63);
        f63[63] = '\0';
        apmem_hdr_set_focus(sec, f63);
        apmem_book_summary_t sum2 = { 135u, 134u, 135u };
        apmem_hdr_set_book_summary(sec, &sum2);
        apmem_sec_seal(sec, 0u, 2u);
        char f_out[64];
        apmem_hdr_get_focus(sec, f_out, sizeof(f_out));
        apmem_book_summary_t got2 = {0};
        apmem_hdr_get_book_summary(sec, &got2);

        printf("{\"chg1\":%d,\"valid1\":%d,\"seq\":%u,"
               "\"raw\":[%u,%u,%u],\"got1\":[%u,%u,%u],"
               "\"focus_match\":%d,\"focus_nul\":%u,\"got2\":[%u,%u,%u]}\n",
               chg1, valid1, (unsigned)seq,
               (unsigned)raw_tot, (unsigned)raw_don, (unsigned)raw_cur,
               (unsigned)got1.total_chapters, (unsigned)got1.done_chapters, (unsigned)got1.cur_chapter_1based,
               strcmp(f_out, f63) == 0 ? 1 : 0, (unsigned)sec[79],
               (unsigned)got2.total_chapters, (unsigned)got2.done_chapters, (unsigned)got2.cur_chapter_1based);
        return 0;
    }

    if (strcmp(cmd, "save_load_pos") == 0 && argc >= 7) {
        img_ctx_t ic; blkdev_t bd; exfat_vol_t vol;
        if (open_vol(argv[2], &ic, &bd, &vol) != 0) return 1;
        const char *dir = argv[3];
        const char *name = argv[4];
        uint32_t tag = (uint32_t)strtoul(argv[5], NULL, 0);
        uint32_t pos = (uint32_t)strtoul(argv[6], NULL, 0);
        int rc_s = apmem_save_pos(&vol, dir, name, tag, pos);
        apmem_invalidate_cache();
        uint32_t out_pos = 0u;
        int rc_l = apmem_load_pos(&vol, dir, name, tag, &out_pos);
        printf("{\"rc_save\":%d,\"rc_load\":%d,\"pos\":%u}\n", rc_s, rc_l, (unsigned)out_pos);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "load_pos") == 0 && argc >= 6) {
        img_ctx_t ic; blkdev_t bd; exfat_vol_t vol;
        if (open_vol(argv[2], &ic, &bd, &vol) != 0) return 1;
        uint32_t tag = (uint32_t)strtoul(argv[5], NULL, 0);
        uint32_t out_pos = 0u;
        int rc_l = apmem_load_pos(&vol, argv[3], argv[4], tag, &out_pos);
        printf("{\"rc_load\":%d,\"pos\":%u}\n", rc_l, (unsigned)out_pos);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "save_summary") == 0 && argc >= 7) {
        img_ctx_t ic; blkdev_t bd; exfat_vol_t vol;
        if (open_vol(argv[2], &ic, &bd, &vol) != 0) return 1;
        apmem_book_summary_t s = {
            (uint16_t)atoi(argv[4]), (uint16_t)atoi(argv[5]), (uint16_t)atoi(argv[6])
        };
        int rc_s = apmem_save_book_summary(&vol, argv[3], &s);
        apmem_invalidate_cache();
        apmem_book_summary_t g = {0};
        int rc_l = apmem_load_book_summary(&vol, argv[3], &g);
        printf("{\"rc_save\":%d,\"rc_load\":%d,\"got\":[%u,%u,%u]}\n",
               rc_s, rc_l, (unsigned)g.total_chapters, (unsigned)g.done_chapters, (unsigned)g.cur_chapter_1based);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "load_summary") == 0 && argc >= 4) {
        img_ctx_t ic; blkdev_t bd; exfat_vol_t vol;
        if (open_vol(argv[2], &ic, &bd, &vol) != 0) return 1;
        apmem_book_summary_t g = {0};
        int rc_l = apmem_load_book_summary(&vol, argv[3], &g);
        printf("{\"rc_load\":%d,\"got\":[%u,%u,%u]}\n",
               rc_l, (unsigned)g.total_chapters, (unsigned)g.done_chapters, (unsigned)g.cur_chapter_1based);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "torn_write") == 0 && argc >= 6) {
        /* Save twice (seq=1 then seq=2), then corrupt the newer physical sector in .autoplay.state */
        img_ctx_t ic; blkdev_t bd; exfat_vol_t vol;
        if (open_vol(argv[2], &ic, &bd, &vol) != 0) return 1;
        const char *dir = argv[3];
        const char *name = argv[4];
        uint32_t tag = (uint32_t)strtoul(argv[5], NULL, 0);
        int rc1 = apmem_save_pos(&vol, dir, name, tag, APMEM_POS_DONE);
        int rc2 = apmem_save_pos(&vol, dir, name, tag, 42u);
        char st_path[192];
        snprintf(st_path, sizeof(st_path), "%s/%s", dir, APMEM_STATE_NAME);
        exfat_entry_t st_ent;
        int rc_find = exfat_find_path(&vol, st_path, &st_ent);
        uint32_t lsec = apmem_slot_lsec(apmem_name_hash(name));
        uint8_t pair[1024];
        uint32_t got = 0u;
        int rc_rd = (rc_find == 0) ? exfat_read_file(&vol, &st_ent, (uint64_t)lsec * 1024ull, pair, 1024u, &got) : -1;
        uint32_t seq = 0u;
        int newer = (rc_rd == 0) ? apmem_pick_copy(pair, lsec, &seq) : -1;
        int rc_cor = -1;
        if (newer >= 0) {
            uint8_t bad[512];
            memcpy(bad, pair + (newer * 512), 512u);
            bad[20] ^= 0xFFu; /* break CRC */
            rc_cor = exfat_overwrite_sector(&vol, &st_ent, (uint64_t)lsec * 1024ull + (uint64_t)newer * 512ull, bad);
        }
        apmem_invalidate_cache();
        uint32_t fallback_pos = 0u;
        int rc_after = apmem_load_pos(&vol, dir, name, tag, &fallback_pos);
        printf("{\"rc1\":%d,\"rc2\":%d,\"newer\":%d,\"rc_cor\":%d,\"rc_after\":%d,\"fallback_pos\":%u}\n",
               rc1, rc2, newer, rc_cor, rc_after, (unsigned)fallback_pos);
        fclose(ic.fp);
        return 0;
    }

    if (strcmp(cmd, "wrap") == 0 && argc >= 3) {
        static uint8_t st[APMEM_FILE_BYTES];
        memset(st, 0, sizeof(st));

        uint8_t *c0 = st + 0;
        uint8_t *c1 = st + 512;
        apmem_sec_empty(c0, 0u);
        apmem_hdr_set_focus(c0, "03.wav");
        apmem_book_summary_t s_old = { 10u, 2u, 3u };
        apmem_hdr_set_book_summary(c0, &s_old);
        apmem_sec_seal(c0, 0u, 0xFFFFFFFFu);

        apmem_sec_empty(c1, 0u);
        apmem_hdr_set_focus(c1, "04.wav");
        apmem_book_summary_t s_new = { 10u, 3u, 4u };
        apmem_hdr_set_book_summary(c1, &s_new);
        apmem_sec_seal(c1, 0u, 0u);

        uint32_t seq_a = 99u, seq_b = 99u;
        int pick_a = apmem_pick_copy(st, 0u, &seq_a);

        uint8_t rev_pair[1024];
        memcpy(rev_pair, c1, 512u);
        memcpy(rev_pair + 512u, c0, 512u);
        int pick_b = apmem_pick_copy(rev_pair, 0u, &seq_b);

        uint32_t h = apmem_name_hash("04.wav");
        uint32_t lsec = apmem_slot_lsec(h);
        uint8_t *sc0 = st + (2u * lsec) * 512u;
        uint8_t *sc1 = st + (2u * lsec + 1u) * 512u;
        apmem_sec_empty(sc0, lsec);
        apmem_slot_set(sc0, h, 500u, 111u, 1u);
        apmem_sec_seal(sc0, lsec, 0xFFFFFFFFu);

        apmem_sec_empty(sc1, lsec);
        apmem_slot_set(sc1, h, 500u, 222u, 2u);
        apmem_sec_seal(sc1, lsec, 0u);

        uint32_t slot_seq = 99u, slot_pos = 0u;
        int slot_pick = apmem_pick_copy(sc0, lsec, &slot_seq);
        if (slot_pick >= 0) {
            (void)apmem_slot_get(sc0 + (slot_pick * 512u), h, 500u, &slot_pos);
        }

        FILE *fp = fopen(argv[2], "wb");
        if (!fp) return 1;
        size_t wr = fwrite(st, 1u, sizeof(st), fp);
        int cls = fclose(fp);
        if (wr != sizeof(st) || cls != 0) return 1;
        printf("{\"pick_a\":%d,\"seq_a\":%u,\"pick_b\":%d,\"seq_b\":%u,"
               "\"slot_pick\":%d,\"slot_seq\":%u,\"slot_pos\":%u,\"lsec\":%u}\n",
               pick_a, (unsigned)seq_a, pick_b, (unsigned)seq_b,
               slot_pick, (unsigned)slot_seq, (unsigned)slot_pos, (unsigned)lsec);
        return 0;
    }

    return 2;
}
