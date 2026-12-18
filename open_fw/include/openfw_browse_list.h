/* Pure operations on browser rows; these functions do not access the SD card.
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_BROWSE_LIST_H
#define OPENFW_BROWSE_LIST_H

#include "openfw_browse_filter.h"

int openfw_str_natcmp_ci(const char *a, const char *b);
void openfw_utf8_copy_clean(char *dst, int cap, const char *src, int max_bytes);
void openfw_format_browse_title(char *dst, int cap, const char *path);
/* Keep the year for the album footer. Track lists and playback get the title
 * before it is shortened to fit their status bar. "1984" stays "1984". */
static inline const char *openfw_album_title(const char *name)
{
    for (unsigned i = 0; i < 4; i++) {
        if (name[i] < '0' || name[i] > '9') return name;
    }
    return name[4] == ' ' && name[5] == '-' && name[6] == ' ' && name[7] ? name + 7 : name;
}
int openfw_stem_len(const char *name);
void openfw_format_entry_title(char *dst, int cap, const ui_file_entry_t *e);
void openfw_compute_title_strips(ui_file_entry_t *entries, int count, const char *parent_name);
void openfw_music_titles(ui_file_entry_t *entries, int count, const char *album);
void openfw_entry_dir(const ui_file_entry_t *items, int file_count,
                      const char *browse_dir, const char *browse_root,
                      int idx, char *out, int cap);
int openfw_files_entry_cmp_desc(const ui_file_entry_t *a, const ui_file_entry_t *b);
uint64_t openfw_hash_dir_stem_ci(const char *dir, const char *name);
int openfw_stem_eq_ci(const char *a, const char *b);
static inline int openfw_is_wav_mp3_pair(const char *a, const char *b)
{
    if (!openfw_stem_eq_ci(a, b)) {
        return 0;
    }
    return ((openfw_browse_ends_with_ci(a, ".wav") && openfw_browse_ends_with_ci(b, ".mp3")) ||
            (openfw_browse_ends_with_ci(a, ".mp3") && openfw_browse_ends_with_ci(b, ".wav"))) ? 1 : 0;
}
rtc_datetime_t openfw_entry_datetime(const exfat_entry_t *entry);

/* Selection, scrolling and book focus. */
int openfw_list_step_item(const ui_file_entry_t *items, int count, int sel, int dir);
int openfw_list_jump_fast(const ui_file_entry_t *items, int count, int sel, int dir, int is_grouped);
int openfw_list_frame_sel(const ui_file_entry_t *items, int count, int sel,
                          int cur_scroll, int visible_rows, int header_first);
void openfw_list_sel_counts(const ui_file_entry_t *items, int count, int sel,
                            int *out_ord, int *out_total);
int openfw_wav_probe_due(int pending, uint32_t now_ms, uint32_t deadline_ms);
int openfw_resolve_book_entry_focus(const ui_file_entry_t *items,
                                    int count,
                                    const char *focus_name,
                                    uint16_t cur_chapter_1based,
                                    const char *loc_filename);

/* Delete-dialog guards. */
int openfw_entry_matches_identity(const exfat_entry_t *disk_ent,
                                  const ui_file_entry_t *ui_ent,
                                  const openfw_wav_loc_t *loc);
int openfw_delete_allowed(uint8_t bg_fs_dirty,
                          const char *dir,
                          const char *name,
                          int rec_active,
                          const char *rec_filename);

/* Shuffle position is bounded regardless of library size. */
typedef struct {
    uint32_t seed;
    uint16_t total_n;
    uint16_t cursor;
    uint16_t cur_album;
    uint16_t cur_track;
} music_shuffle_t;
_Static_assert(sizeof(music_shuffle_t) == 12u, "music_shuffle_t must be 12 bytes");

uint32_t openfw_shuffle_next_seed(uint32_t seed);
void openfw_shuffle_init(music_shuffle_t *sh, uint16_t total_n, uint32_t seed);
uint16_t openfw_shuffle_current(const music_shuffle_t *sh);
void openfw_shuffle_next(music_shuffle_t *sh);
int openfw_shuffle_prev(music_shuffle_t *sh);
int openfw_shuffle_resolve_album(const uint16_t *album_n, uint16_t album_cnt,
                                 uint16_t global_idx,
                                 uint16_t *out_album, uint16_t *out_track);
uint16_t openfw_shuffle_indexed_total(const uint16_t *album_n, uint16_t album_cnt);

#endif /* OPENFW_BROWSE_LIST_H */
