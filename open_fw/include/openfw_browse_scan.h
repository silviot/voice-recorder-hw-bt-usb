/* Synchronous exFAT scans. CPU0 owns storage; never call from an LVGL callback.
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_BROWSE_SCAN_H
#define OPENFW_BROWSE_SCAN_H

#include "openfw_browse_list.h"

typedef void (*openfw_browse_wdt_fn_t)(void);

typedef int (*openfw_book_summary_fn_t)(const exfat_vol_t *vol, const char *dir,
                                        uint16_t *total_ch, uint16_t *done_ch, uint16_t *cur_ch);

/* CPU0 Books and Music browser. The root is valid only for this scan. Never retain a
 * pointer into the file table or an LVGL snapshot between reads. */
typedef struct {
    openfw_wav_loc_t root, entry;  /* same packed cluster, chain and lengths as audio rows */
    exfat_dir_pos_t pos;
    uint32_t        deadline;
    uint16_t        offset;
    int16_t         selected;
    uint8_t         phase, library, missing_author;
} openfw_cover_t;
_Static_assert(sizeof(openfw_cover_t) <= 52u, "keep cover state small in .bss_hi");

void openfw_cover_reset(openfw_cover_t *c, const exfat_vol_t *vol, uint8_t library);
void openfw_cover_author(openfw_cover_t *c, const exfat_vol_t *vol, const char *author);
int openfw_cover_focus(openfw_cover_t *c, ui_model_t *m, int browsing, uint32_t now);
int openfw_cover_step(openfw_cover_t *c, const exfat_vol_t *vol, ui_model_t *m, uint32_t now);
static inline int openfw_cover_due(const openfw_cover_t *c, uint32_t now)
{
    return c->phase && (int32_t)(now - c->deadline) >= 0;
}

/* Directory discovery and mixed WAV/MP3 counts. */
int openfw_dir_has_wav_sibling(const exfat_vol_t *vol,
                               const exfat_entry_t *dir_ent,
                               const char *mp3_name);
uint32_t openfw_dedup_mixed_audio_count(const exfat_vol_t *vol,
                                        const exfat_entry_t *dir_ent,
                                        uint32_t total_audio,
                                        uint32_t mp3_seen,
                                        openfw_browse_wdt_fn_t wdt_fn);
int openfw_dir_inspect_wavs(const exfat_vol_t *vol,
                            const exfat_entry_t *dir_entry,
                            const char *dir_path,
                            int max_path_cap,
                            openfw_browse_wdt_fn_t wdt_fn,
                            uint32_t *out_direct_wavs);
uint16_t openfw_count_media_root_wavs(const exfat_vol_t *vol,
                                      const char *root_dir,
                                      int max_path_cap,
                                      uint16_t max_items,
                                      openfw_browse_wdt_fn_t wdt_fn);

/* Resumable batches keep the exFAT dir_walk stack off nested walks. */
typedef struct {
    uint64_t       size;
    uint32_t       first_cluster;
    uint8_t        no_fat_chain;
    uint8_t        name_len;
    rtc_datetime_t dt;
    char           name[64];
} openfw_dir_batch_item_t;

typedef struct {
    openfw_dir_batch_item_t *batch;
    int                      cnt;
    int                      cap;
    exfat_dir_pos_t          next_pos;
    uint32_t                 direct_wavs;
    uint32_t                 direct_mp3s;
    uint8_t                  has_apmem;
    int                      prefix_len;
    int                      max_path_cap;
    openfw_browse_wdt_fn_t   wdt_fn;
} openfw_dir_batch_ctx_t;

int openfw_dir_batch_cb(const exfat_entry_t *entry, const exfat_dir_pos_t *next, void *user);

typedef struct {
    uint32_t               wavs;
    uint8_t                has_apmem;
    openfw_browse_wdt_fn_t wdt_fn;
    uint32_t               mp3s;
} openfw_leaf_count_ctx_t;

int openfw_leaf_count_cb(const exfat_entry_t *entry, void *user);

/* Books and Music. */
int openfw_scan_library_stats(const exfat_vol_t *vol,
                              const char *root_dir,
                              int is_music,
                              uint16_t *out_works,
                              uint16_t *out_authors,
                              uint16_t *out_tracks,
                              uint32_t *album_locs,
                              uint16_t *album_n,
                              uint16_t album_cap,
                              uint16_t *out_album_cnt,
                              openfw_browse_wdt_fn_t wdt_fn);
int openfw_scan_books(const exfat_vol_t *vol, const char *dir, uint8_t level,
                      ui_file_entry_t *items, openfw_wav_loc_t *locs, int max_items,
                      openfw_book_summary_fn_t book_sum_fn, openfw_browse_wdt_fn_t wdt_fn);
int openfw_scan_library_root(const exfat_vol_t *vol,
                             const char *root_dir,
                             int is_music,
                             ui_file_entry_t *items,
                             openfw_wav_loc_t *locs,
                             int max_items,
                             uint16_t music_total_tracks,
                             openfw_book_summary_fn_t book_sum_fn,
                             openfw_browse_wdt_fn_t wdt_fn);
int openfw_shuffle_resolve_overflow(const exfat_vol_t *vol,
                                    uint16_t skip_albums,
                                    uint32_t rem,
                                    uint16_t *out_alb_idx,
                                    uint16_t *out_trk_idx,
                                    uint16_t *out_alb_tracks,
                                    int *out_loose_rt,
                                    char *out_dir,
                                    int dir_cap,
                                    char *out_ctx_artist,
                                    int artist_cap,
                                    exfat_entry_t *out_dir_ent,
                                    openfw_browse_wdt_fn_t wdt_fn);

/* Inside a folder: retain the naturally first rows and their packed locations.
 * Supply at least one cwx_hashes slot per row for sidecar matching.
 * Even on a listing error, result describes the partial list; only a successful,
 * untruncated scan is eligible for updating a persisted book summary. */
typedef struct {
    int count;
    uint8_t truncated;
    uint8_t has_apmem;
} openfw_folder_scan_t;

rtc_datetime_t openfw_track_datetime(const exfat_entry_t *entry);
int openfw_scan_folder(const exfat_vol_t *vol, const exfat_entry_t *dir_ent, const char *path,
                       ui_file_entry_t *items, openfw_wav_loc_t *locs, int capacity,
                       uint64_t *cwx_hashes, int cwx_capacity, openfw_folder_scan_t *result,
                       openfw_browse_wdt_fn_t wdt_fn);
/* Resolve a zero-based track index, even beyond one window. Returns 1 with
 * out_slot indexing items/locs in the selected window; 0 if not found. */
int openfw_scan_shuffle_track(const exfat_vol_t *vol, const exfat_entry_t *dir_ent,
                              const char *artist, uint16_t track_index, ui_file_entry_t *items,
                              openfw_wav_loc_t *locs, int capacity, int *out_slot,
                              openfw_browse_wdt_fn_t wdt_fn);

/* Recover a containing directory from a legacy bookmark or an indexed album.
 * Search loose root, then parent and leaf in disk order. Returns 1 with a full
 * path on success; outputs are not meaningful on a miss. */
int openfw_find_book_track(const exfat_vol_t *vol, const char *filename, exfat_entry_t *entry,
                           char *path, int cap, openfw_browse_wdt_fn_t wdt);
int openfw_find_music_album(const exfat_vol_t *vol, uint32_t cluster, int loose, exfat_entry_t *entry,
                            char *path, int cap, char *artist, int artist_cap, openfw_browse_wdt_fn_t wdt);

/* Recordings and .cwx sidecars. */
void openfw_match_dir_cwx(const exfat_vol_t *vol,
                          const exfat_entry_t *dir_ent,
                          const char *dir_path,
                          ui_file_entry_t *items,
                          int count,
                          uint64_t *target_hashes,
                          int target_in_record,
                          openfw_browse_wdt_fn_t wdt_fn);
int openfw_scan_merged_files(const exfat_vol_t *vol,
                             ui_file_entry_t *items,
                             openfw_wav_loc_t *locs,
                             int max_items,
                             uint64_t *cwx_hashes,
                             int cwx_cap,
                             int *out_cwx_count,
                             int *out_cwx_overflow,
                             openfw_browse_wdt_fn_t wdt_fn);
int openfw_count_record_unsynced(const exfat_vol_t *vol,
                                 uint64_t *scratch_hashes,
                                 int scratch_cap,
                                 openfw_browse_wdt_fn_t wdt_fn);

#endif /* OPENFW_BROWSE_SCAN_H */
