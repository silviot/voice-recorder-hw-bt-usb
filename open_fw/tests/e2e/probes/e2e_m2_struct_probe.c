/*
 * E2E Host Probe: M2 Struct & Compact Layout Contract
 * Will fail to compile with compile_missing_symbol until M2 lands new ui_file_entry_t / ui_model_t fields.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "openfw_browse_filter.h"
#include "openfw_ui.h"

_Static_assert(sizeof(ui_file_entry_t) <= 88u, "ui_file_entry_t must be <= 88 bytes");
_Static_assert(sizeof(openfw_wav_loc_t) == 12u, "openfw_wav_loc_t must be 12 bytes");
_Static_assert(OPENFW_MENU_MAX_FILES == 160, "OPENFW_MENU_MAX_FILES must be 160");
_Static_assert(OPENFW_MENU_DIR_CAP == 160, "OPENFW_MENU_DIR_CAP must be 160");
_Static_assert(sizeof(music_shuffle_t) == 12u, "music_shuffle_t must be 12 bytes");

int main(void)
{
    ui_file_entry_t e;
    memset(&e, 0, sizeof(e));
    e.is_header = 1u;
    e.mark = 2u;
    e.parent_hdr_idx = 0xFFu;
    ui_model_t m;
    memset(&m, 0, sizeof(m));
    m.books_authors = 4u;
    m.music_albums  = 21u;
    m.music_tracks  = 248u;
    m.files_is_grouped = 1u;

    /* Test openfw_wav_loc_can_pack / pack / to_exfat at bit-31 boundaries */
    exfat_entry_t e_max;
    memset(&e_max, 0, sizeof(e_max));
    e_max.size           = 0xFFFFFFFFULL;
    e_max.valid_data_len = 0x80000000ULL;
    e_max.first_cluster  = 0x7FFFFFFFu;
    e_max.no_fat_chain   = 1u;

    openfw_wav_loc_t w_max;
    openfw_wav_loc_pack(&w_max, &e_max);
    exfat_entry_t e_rt;
    memset(&e_rt, 0, sizeof(e_rt));
    openfw_wav_loc_to_exfat(&w_max, &e_rt);
    int ok1 = (openfw_wav_loc_can_pack(&e_max) == 1)
           && (w_max.cluster_and_flags == 0xFFFFFFFFu)
           && (e_rt.size == 0xFFFFFFFFULL)
           && (e_rt.valid_data_len == 0x80000000ULL)
           && (e_rt.first_cluster == 0x7FFFFFFFu)
           && (e_rt.no_fat_chain == 1u);

    exfat_entry_t e_fat;
    memset(&e_fat, 0, sizeof(e_fat));
    e_fat.size           = 1234ULL;
    e_fat.valid_data_len = 1234ULL;
    e_fat.first_cluster  = 0x12345u;
    e_fat.no_fat_chain   = 0u;
    openfw_wav_loc_t w_fat;
    openfw_wav_loc_pack(&w_fat, &e_fat);
    exfat_entry_t e_rt2;
    memset(&e_rt2, 0, sizeof(e_rt2));
    openfw_wav_loc_to_exfat(&w_fat, &e_rt2);
    int ok2 = (openfw_wav_loc_can_pack(&e_fat) == 1)
           && (w_fat.cluster_and_flags == 0x12345u)
           && (e_rt2.first_cluster == 0x12345u)
           && (e_rt2.no_fat_chain == 0u);

    exfat_entry_t e_bad_cls;
    memset(&e_bad_cls, 0, sizeof(e_bad_cls));
    e_bad_cls.size          = 100ULL;
    e_bad_cls.first_cluster = 0x80000000u;

    exfat_entry_t e_bad_sz;
    memset(&e_bad_sz, 0, sizeof(e_bad_sz));
    e_bad_sz.size          = 0x100000000ULL;
    e_bad_sz.first_cluster = 10u;

    int ok3 = (openfw_wav_loc_can_pack(&e_bad_cls) == 0)
           && (openfw_wav_loc_can_pack(&e_bad_sz) == 0);

    int bit31_ok = (ok1 && ok2 && ok3) ? 1 : 0;

    printf("{\"sizeof_entry\":%u,\"sizeof_wav_loc\":%u,"
           "\"menu_max_files\":%u,\"menu_dir_cap\":%u,\"sizeof_shuffle\":%u,"
           "\"bit31_ok\":%d,\"pack_ok\":%d,"
           "\"is_header\":%u,\"mark\":%u,\"parent\":%u,"
           "\"authors\":%u,\"albums\":%u,\"tracks\":%u,\"grouped\":%u}\n",
           (unsigned)sizeof(ui_file_entry_t), (unsigned)sizeof(openfw_wav_loc_t),
           (unsigned)OPENFW_MENU_MAX_FILES, (unsigned)OPENFW_MENU_DIR_CAP,
           (unsigned)sizeof(music_shuffle_t),
           bit31_ok, bit31_ok,
           (unsigned)e.is_header, (unsigned)e.mark, (unsigned)e.parent_hdr_idx,
           (unsigned)m.books_authors, (unsigned)m.music_albums,
           (unsigned)m.music_tracks, (unsigned)m.files_is_grouped);
    return 0;
}
