/* CPU0 bounded directory discovery, library index and grouped Books/Music roots.
 * SPDX-License-Identifier: MIT
 */
#include "openfw_browse_scan.h"

#define OPENFW_BROWSE_WORKLIST_CAP 24u
#define OPENFW_BROWSE_MAX_VISITED  48u
#define OPENFW_BROWSE_MAX_DEPTH    4u

int openfw_dir_has_wav_sibling(const exfat_vol_t *vol,
                               const exfat_entry_t *dir_ent,
                               const char *mp3_name)
{
    if (!vol || !dir_ent || !mp3_name || !openfw_browse_ends_with_ci(mp3_name, ".mp3")) {
        return 0;
    }
    size_t n = openfw_browse_strlen(mp3_name);
    if (n < 5u || n >= EXFAT_MAX_NAME) {
        return 0;
    }
    char wav_name[EXFAT_MAX_NAME];
    for (size_t i = 0u; i < n - 4u; i++) {
        wav_name[i] = mp3_name[i];
    }
    wav_name[n - 4u] = '.';
    wav_name[n - 3u] = 'w';
    wav_name[n - 2u] = 'a';
    wav_name[n - 1u] = 'v';
    wav_name[n]      = '\0';
    exfat_dir_pos_t pos = {0};
    exfat_entry_t sib;
    return (exfat_find_in_dir_resume(vol, dir_ent, wav_name, &pos, 0, 0, &sib) == 0 &&
            !sib.is_dir && !sib.name_lossy) ? 1 : 0;
}

typedef struct {
    const exfat_vol_t     *vol;
    const exfat_entry_t   *dir_ent;
    uint32_t               dups;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_mixed_dup_ctx_t;

static int openfw_mixed_dup_cb(const exfat_entry_t *entry, void *user)
{
    openfw_mixed_dup_ctx_t *ctx = (openfw_mixed_dup_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (openfw_is_listable_wav_entry(entry) &&
        openfw_browse_ends_with_ci(entry->name, ".mp3") &&
        openfw_dir_has_wav_sibling(ctx->vol, ctx->dir_ent, entry->name)) {
        ctx->dups++;
    }
    return 0;
}

uint32_t openfw_dedup_mixed_audio_count(const exfat_vol_t *vol,
                                        const exfat_entry_t *dir_ent,
                                        uint32_t total_audio,
                                        uint32_t mp3_seen,
                                        openfw_browse_wdt_fn_t wdt_fn)
{
    if (mp3_seen == 0u || mp3_seen >= total_audio || !vol || !dir_ent) {
        return total_audio;
    }
    openfw_mixed_dup_ctx_t dctx = { vol, dir_ent, 0u, wdt_fn };
    if (exfat_list_dir_entry(vol, dir_ent, openfw_mixed_dup_cb, &dctx) < 0) {
        return total_audio;
    }
    return (dctx.dups < total_audio) ? (total_audio - dctx.dups) : 0u;
}

typedef struct {
    uint64_t size;
    uint32_t first_cluster;
    uint8_t  no_fat_chain;
    uint8_t  path_len;
    uint8_t  depth;
} openfw_browse_work_t;

typedef struct {
    openfw_browse_work_t *work;
    uint32_t              tail;
    uint32_t              direct_wavs;
    size_t                parent_path_len;
    int                   max_path_cap;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_browse_pass1_ctx_t;

static int openfw_browse_pass1_cb(const exfat_entry_t *entry, void *user)
{
    openfw_browse_pass1_ctx_t *ctx = (openfw_browse_pass1_ctx_t *)user;
    if (ctx->wdt_fn) {
        ctx->wdt_fn();
    }
    if (openfw_is_listable_wav_entry(entry)) {
        ctx->direct_wavs++;
        return 0;
    }
    if (entry->is_dir && !openfw_is_ignored_dir_name(entry->name) &&
        ctx->tail < OPENFW_BROWSE_WORKLIST_CAP) {
        size_t joined_len = ctx->parent_path_len + 1u + openfw_browse_strlen(entry->name);
        if (joined_len < (size_t)ctx->max_path_cap && joined_len <= 255u) {
            ctx->work[ctx->tail++] = (openfw_browse_work_t){
                .size          = entry->size,
                .first_cluster = entry->first_cluster,
                .no_fat_chain  = entry->no_fat_chain,
                .path_len      = (uint8_t)joined_len,
                .depth         = 1u,
            };
        }
    }
    return 0;
}

typedef struct {
    openfw_browse_work_t *work;
    uint32_t             *tail;
    uint8_t               cur_path_len;
    uint8_t               cur_depth;
    int                   max_path_cap;
    int                   found_wav;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_browse_pass2_ctx_t;

static int openfw_browse_pass2_cb(const exfat_entry_t *entry, void *user)
{
    openfw_browse_pass2_ctx_t *ctx = (openfw_browse_pass2_ctx_t *)user;
    if (ctx->wdt_fn) {
        ctx->wdt_fn();
    }
    if (openfw_is_listable_wav_entry(entry)) {
        ctx->found_wav = 1;
        return 1; /* Stop dir_walk immediately on first listable .wav */
    }
    if (entry->is_dir && !openfw_is_ignored_dir_name(entry->name) &&
        ctx->cur_depth < OPENFW_BROWSE_MAX_DEPTH &&
        *ctx->tail < OPENFW_BROWSE_WORKLIST_CAP) {
        size_t joined_len = (size_t)ctx->cur_path_len + 1u + openfw_browse_strlen(entry->name);
        if (joined_len < (size_t)ctx->max_path_cap && joined_len <= 255u) {
            ctx->work[(*ctx->tail)++] = (openfw_browse_work_t){
                .size          = entry->size,
                .first_cluster = entry->first_cluster,
                .no_fat_chain  = entry->no_fat_chain,
                .path_len      = (uint8_t)joined_len,
                .depth         = (uint8_t)(ctx->cur_depth + 1u),
            };
        }
    }
    return 0;
}

/*
 * Returns 1 if dir_entry has >= 1 listable .wav directly OR transitively within
 * a browsable subfolder (whose full path fits within max_path_cap), else 0.
 * Writes the exact direct .wav count in *out_direct_wavs (may be NULL).
 */
int openfw_dir_inspect_wavs(const exfat_vol_t *vol,
                            const exfat_entry_t *dir_entry,
                            const char *dir_path,
                            int max_path_cap,
                            openfw_browse_wdt_fn_t wdt_fn,
                            uint32_t *out_direct_wavs)
{
    if (out_direct_wavs) {
        *out_direct_wavs = 0u;
    }
    if (!vol || !dir_entry || !dir_entry->is_dir || !dir_path || max_path_cap <= 1) {
        return 0;
    }
    size_t base_len = openfw_browse_strlen(dir_path);
    if (base_len == 0u || base_len >= (size_t)max_path_cap) {
        return 0;
    }
    size_t parent_prefix_len = (dir_path[0] == '/' && dir_path[1] == '\0') ? 0u : base_len;

    openfw_browse_work_t work[OPENFW_BROWSE_WORKLIST_CAP];
    openfw_browse_pass1_ctx_t p1 = {
        .work            = work,
        .tail            = 0u,
        .direct_wavs     = 0u,
        .parent_path_len = parent_prefix_len,
        .max_path_cap    = max_path_cap,
        .wdt_fn          = wdt_fn,
    };
    (void)exfat_list_dir_entry(vol, dir_entry, openfw_browse_pass1_cb, &p1);
    if (out_direct_wavs) {
        *out_direct_wavs = p1.direct_wavs;
    }
    if (p1.direct_wavs > 0u) {
        return 1;
    }

    uint32_t head = 0u;
    uint32_t tail = p1.tail;
    uint32_t visited = 0u;
    while (head < tail && visited < OPENFW_BROWSE_MAX_VISITED) {
        openfw_browse_work_t cur = work[head++];
        visited++;
        exfat_entry_t sub = {
            .size          = cur.size,
            .first_cluster = cur.first_cluster,
            .no_fat_chain  = cur.no_fat_chain,
            .is_dir        = 1u,
        };
        openfw_browse_pass2_ctx_t p2 = {
            .work         = work,
            .tail         = &tail,
            .cur_path_len = cur.path_len,
            .cur_depth    = cur.depth,
            .max_path_cap = max_path_cap,
            .found_wav    = 0,
            .wdt_fn       = wdt_fn,
        };
        (void)exfat_list_dir_entry(vol, &sub, openfw_browse_pass2_cb, &p2);
        if (p2.found_wav) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    const exfat_vol_t      *vol;
    const char             *root_dir;
    int                     max_path_cap;
    uint16_t                count;
    uint16_t                max_items;
    openfw_browse_wdt_fn_t  wdt_fn;
} openfw_media_root_count_ctx_t;

static int openfw_count_media_root_cb(const exfat_entry_t *entry, void *user)
{
    openfw_media_root_count_ctx_t *ctx = (openfw_media_root_count_ctx_t *)user;
    if (ctx->wdt_fn) {
        ctx->wdt_fn();
    }
    if (ctx->count >= ctx->max_items) {
        return 1;
    }
    if (openfw_is_listable_wav_entry(entry)) {
        ctx->count++;
        return 0;
    }
    if (entry->is_dir && !openfw_is_ignored_dir_name(entry->name)) {
        char sub_path[128];
        int cap = (ctx->max_path_cap < (int)sizeof(sub_path)) ? ctx->max_path_cap : (int)sizeof(sub_path);
        if (openfw_browse_join_path(sub_path, cap, ctx->root_dir, entry->name) &&
            openfw_dir_inspect_wavs(ctx->vol, entry, sub_path, ctx->max_path_cap, ctx->wdt_fn, (uint32_t *)0)) {
            ctx->count++;
        }
    }
    return 0;
}

/*
 * Counts top-level listable entries (direct .wavs + non-ignored non-empty
 * subdirectories) in a dedicated media root such as "/audiobooks", capped at
 * max_items. Returns 0 when the folder is missing or has no listable WAVs.
 */
uint16_t openfw_count_media_root_wavs(const exfat_vol_t *vol,
                                      const char *root_dir,
                                      int max_path_cap,
                                      uint16_t max_items,
                                      openfw_browse_wdt_fn_t wdt_fn)
{
    if (!vol || !root_dir || root_dir[0] == '\0' || max_items == 0u) {
        return 0u;
    }
    exfat_entry_t dir_ent;
    if (exfat_find_path(vol, root_dir, &dir_ent) != 0 || !dir_ent.is_dir) {
        return 0u;
    }
    openfw_media_root_count_ctx_t ctx = {
        .vol          = vol,
        .root_dir     = root_dir,
        .max_path_cap = max_path_cap,
        .count        = 0u,
        .max_items    = max_items,
        .wdt_fn       = wdt_fn,
    };
    (void)exfat_list_dir_entry(vol, &dir_ent, openfw_count_media_root_cb, &ctx);
    return ctx.count;
}

int openfw_dir_batch_cb(const exfat_entry_t *entry, const exfat_dir_pos_t *next, void *user)
{
    openfw_dir_batch_ctx_t *ctx = (openfw_dir_batch_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (!entry->is_dir) {
        if (openfw_browse_eq_ci(entry->name, ".autoplay.state")) {
            ctx->has_apmem = 1u;
        } else if (openfw_is_listable_wav_entry(entry) && openfw_wav_loc_can_pack(entry)) {
            ctx->direct_wavs++;
            if (openfw_browse_ends_with_ci(entry->name, ".mp3")) {
                ctx->direct_mp3s++;
            }
        }
        return 0;
    }
    if (entry->name_lossy || openfw_is_ignored_dir_name(entry->name)) {
        return 0;
    }
    int nlen = (int)openfw_browse_strlen(entry->name);
    if (ctx->prefix_len + 1 + nlen >= ctx->max_path_cap) {
        return 0;
    }
    if (ctx->cnt < ctx->cap) {
        openfw_dir_batch_item_t *dst = &ctx->batch[ctx->cnt++];
        dst->size          = entry->size;
        dst->first_cluster = entry->first_cluster;
        dst->no_fat_chain  = entry->no_fat_chain;
        dst->name_len      = (uint8_t)nlen;
        dst->dt            = openfw_entry_datetime(entry);
        int i = 0;
        while (entry->name[i] != '\0' && i + 1 < (int)sizeof(dst->name)) {
            dst->name[i] = entry->name[i];
            i++;
        }
        dst->name[i] = '\0';
        if (ctx->cnt == ctx->cap) {
            ctx->next_pos = *next;
            return 1;
        }
    }
    return 0;
}

int openfw_leaf_count_cb(const exfat_entry_t *entry, void *user)
{
    openfw_leaf_count_ctx_t *ctx = (openfw_leaf_count_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (!entry->is_dir) {
        if (openfw_browse_eq_ci(entry->name, ".autoplay.state")) {
            ctx->has_apmem = 1u;
        } else if (openfw_is_listable_wav_entry(entry) && openfw_wav_loc_can_pack(entry)) {
            ctx->wavs++;
            if (openfw_browse_ends_with_ci(entry->name, ".mp3")) {
                ctx->mp3s++;
            }
        }
    }
    return 0;
}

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
                              openfw_browse_wdt_fn_t wdt_fn)
{
    if (out_works)     *out_works     = 0u;
    if (out_authors)   *out_authors   = 0u;
    if (out_tracks)    *out_tracks    = 0u;
    if (out_album_cnt) *out_album_cnt = 0u;
    if (!vol || !root_dir || root_dir[0] == '\0') return -1;

    exfat_entry_t root_ent;
    int has_sub_slash = 0;
    if (root_dir[0] == '/') {
        for (int k = 1; root_dir[k] != '\0'; k++) {
            if (root_dir[k] == '/') { has_sub_slash = 1; break; }
        }
    }
    if (root_dir[0] == '/' && !has_sub_slash && root_dir[1] != '\0') {
        exfat_entry_t vol_root = {
            .first_cluster = vol->root_dir_cluster,
            .no_fat_chain  = 0u,
            .is_dir        = 1u,
        };
        exfat_dir_pos_t rpos = {0};
        int frc = exfat_find_in_dir_resume(vol, &vol_root, root_dir + 1, &rpos, 0, 0, &root_ent);
        if (frc < 0) {
            return -1;
        }
        if (frc != 0 || !root_ent.is_dir) {
            return 0;
        }
    } else if (exfat_find_path(vol, root_dir, &root_ent) != 0 || !root_ent.is_dir) {
        return 0;
    }

    int root_len = (int)openfw_browse_strlen(root_dir);
    uint16_t works   = 0u;
    uint16_t authors = 0u;
    uint16_t tracks  = 0u;
    uint16_t alb_cnt = 0u;
    uint32_t loose_wavs = 0u;
    uint32_t loose_mp3s = 0u;

    exfat_dir_pos_t pos1;
    for (size_t z = 0u; z < sizeof(pos1); z++) ((uint8_t *)&pos1)[z] = 0u;
    for (;;) {
        openfw_dir_batch_item_t b1[8];
        openfw_dir_batch_ctx_t ctx1 = {
            .batch        = b1,
            .cnt          = 0,
            .cap          = 8,
            .next_pos     = pos1,
            .direct_wavs  = 0u,
            .has_apmem    = 0u,
            .prefix_len   = root_len,
            .max_path_cap = OPENFW_MENU_DIR_CAP,
            .wdt_fn       = wdt_fn,
        };
        int rc1 = exfat_list_dir_resume(vol, &root_ent, &pos1, openfw_dir_batch_cb, 0, &ctx1);
        if (rc1 < 0) return -1;
        loose_wavs += ctx1.direct_wavs;
        loose_mp3s += ctx1.direct_mp3s;
        for (int i = 0; i < ctx1.cnt; i++) {
            exfat_entry_t d1_ent = {
                .size          = b1[i].size,
                .first_cluster = b1[i].first_cluster,
                .no_fat_chain  = b1[i].no_fat_chain,
                .is_dir        = 1u,
            };
            int d1_prefix = root_len + 1 + (int)b1[i].name_len;
            uint32_t d1_direct = 0u;
            uint32_t d1_mp3s   = 0u;
            uint16_t d1_children = 0u;

            exfat_dir_pos_t pos2;
            for (size_t z = 0u; z < sizeof(pos2); z++) ((uint8_t *)&pos2)[z] = 0u;
            for (;;) {
                openfw_dir_batch_item_t b2[8];
                openfw_dir_batch_ctx_t ctx2 = {
                    .batch        = b2,
                    .cnt          = 0,
                    .cap          = 8,
                    .next_pos     = pos2,
                    .direct_wavs  = 0u,
                    .has_apmem    = 0u,
                    .prefix_len   = d1_prefix,
                    .max_path_cap = OPENFW_MENU_DIR_CAP,
                    .wdt_fn       = wdt_fn,
                };
                int rc2 = exfat_list_dir_resume(vol, &d1_ent, &pos2, openfw_dir_batch_cb, 0, &ctx2);
                if (rc2 < 0) return -1;
                d1_direct += ctx2.direct_wavs;
                d1_mp3s   += ctx2.direct_mp3s;
                for (int j = 0; j < ctx2.cnt; j++) {
                    exfat_entry_t d2_ent = {
                        .size          = b2[j].size,
                        .first_cluster = b2[j].first_cluster,
                        .no_fat_chain  = b2[j].no_fat_chain,
                        .is_dir        = 1u,
                    };
                    openfw_leaf_count_ctx_t lc = { 0u, 0u, wdt_fn, 0u };
                    if (exfat_list_dir_entry(vol, &d2_ent, openfw_leaf_count_cb, &lc) < 0) {
                        return -1;
                    }
                    lc.wavs = openfw_dedup_mixed_audio_count(vol, &d2_ent, lc.wavs, lc.mp3s, wdt_fn);
                    if (lc.wavs > 0u) {
                        if (d1_children < 0xFFFFu) d1_children++;
                        if (works < 0xFFFFu) works++;
                        uint32_t sum_t = (uint32_t)tracks + lc.wavs;
                        tracks = (sum_t > 0xFFFFu) ? 0xFFFFu : (uint16_t)sum_t;
                        if (is_music && album_locs && album_n && alb_cnt < album_cap &&
                            (b2[j].first_cluster & 0xC0000000u) == 0u) {
                            album_locs[alb_cnt] = (b2[j].first_cluster & 0x3FFFFFFFu) |
                                                  (b2[j].no_fat_chain ? 0x80000000u : 0u);
                            album_n[alb_cnt]    = (lc.wavs > 0xFFFFu)
                                                ? 0xFFFFu
                                                : (uint16_t)lc.wavs;
                            alb_cnt++;
                        }
                    }
                }
                if (rc2 != 1) break;
                pos2 = ctx2.next_pos;
            }
            if (d1_children > 0u) {
                if (authors < 0xFFFFu) authors++;
            }
            d1_direct = openfw_dedup_mixed_audio_count(vol, &d1_ent, d1_direct, d1_mp3s, wdt_fn);
            if (d1_direct > 0u) {
                if (works < 0xFFFFu) works++;
                uint32_t sum_t = (uint32_t)tracks + d1_direct;
                tracks = (sum_t > 0xFFFFu) ? 0xFFFFu : (uint16_t)sum_t;
                if (is_music && album_locs && album_n && alb_cnt < album_cap &&
                    (b1[i].first_cluster & 0xC0000000u) == 0u) {
                    album_locs[alb_cnt] = (b1[i].first_cluster & 0x3FFFFFFFu) |
                                          (b1[i].no_fat_chain ? 0x80000000u : 0u);
                    album_n[alb_cnt]    = (d1_direct > 0xFFFFu)
                                        ? 0xFFFFu
                                        : (uint16_t)d1_direct;
                    alb_cnt++;
                }
            }
        }
        if (rc1 != 1) break;
        pos1 = ctx1.next_pos;
    }

    loose_wavs = openfw_dedup_mixed_audio_count(vol, &root_ent, loose_wavs, loose_mp3s, wdt_fn);
    if (loose_wavs > 0u) {
        if (is_music) {
            if (works < 0xFFFFu) works++;
            uint32_t sum_t = (uint32_t)tracks + loose_wavs;
            tracks = (sum_t > 0xFFFFu) ? 0xFFFFu : (uint16_t)sum_t;
            if (album_locs && album_n && alb_cnt < album_cap &&
                (root_ent.first_cluster & 0xC0000000u) == 0u) {
                album_locs[alb_cnt] = (root_ent.first_cluster & 0x3FFFFFFFu) |
                                      0x40000000u |
                                      (root_ent.no_fat_chain ? 0x80000000u : 0u);
                album_n[alb_cnt]    = (loose_wavs > 0xFFFFu)
                                    ? 0xFFFFu
                                    : (uint16_t)loose_wavs;
                alb_cnt++;
            }
        } else {
            uint32_t sum_w = (uint32_t)works + loose_wavs;
            uint32_t sum_t = (uint32_t)tracks + loose_wavs;
            works  = (sum_w > 0xFFFFu) ? 0xFFFFu : (uint16_t)sum_w;
            tracks = (sum_t > 0xFFFFu) ? 0xFFFFu : (uint16_t)sum_t;
        }
    }

    if (out_works)     *out_works     = works;
    if (out_authors)   *out_authors   = authors;
    if (out_tracks)    *out_tracks    = tracks;
    if (out_album_cnt) *out_album_cnt = alb_cnt;
    return 0;
}

static void openfw_reverse_items_locs(ui_file_entry_t *items, openfw_wav_loc_t *locs, int lo, int hi)
{
    while (lo < hi) {
        ui_file_entry_t tf = items[lo];
        items[lo] = items[hi];
        items[hi] = tf;
        if (locs) {
            openfw_wav_loc_t tl = locs[lo];
            locs[lo] = locs[hi];
            locs[hi] = tl;
        }
        lo++;
        hi--;
    }
}

/* Rotate [lo..mid-1] and [mid..hi] in place */
static void openfw_rotate_items_locs(ui_file_entry_t *items, openfw_wav_loc_t *locs, int lo, int mid, int hi)
{
    if (lo >= mid || mid > hi) return;
    openfw_reverse_items_locs(items, locs, lo, mid - 1);
    openfw_reverse_items_locs(items, locs, mid, hi);
    openfw_reverse_items_locs(items, locs, lo, hi);
}

typedef struct {
    const exfat_vol_t     *vol;
    const exfat_entry_t   *dir_ent;
    ui_file_entry_t       *items;
    openfw_wav_loc_t      *locs;
    int                    count;
    int                    max_items;
    uint32_t               loose_wavs;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_root_loose_ctx_t;

static int openfw_collect_root_loose_cb(const exfat_entry_t *entry, void *user)
{
    openfw_root_loose_ctx_t *ctx = (openfw_root_loose_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (!entry->is_dir && openfw_is_listable_wav_entry(entry)) {
        int is_mp3 = openfw_browse_ends_with_ci(entry->name, ".mp3");
        if (is_mp3 && ctx->vol && ctx->dir_ent &&
            openfw_dir_has_wav_sibling(ctx->vol, ctx->dir_ent, entry->name)) {
            return 0;
        }
        if (ctx->items) {
            for (int k = 0; k < ctx->count; k++) {
                if (!ctx->items[k].is_dir && !ctx->items[k].is_header && ctx->items[k].loose_root &&
                    openfw_is_playable_audio_name(ctx->items[k].filename) &&
                    (openfw_browse_eq_ci(ctx->items[k].filename, entry->name) ||
                     openfw_is_wav_mp3_pair(ctx->items[k].filename, entry->name))) {
                    if (!is_mp3 && openfw_browse_ends_with_ci(ctx->items[k].filename, ".mp3") &&
                        openfw_wav_loc_can_pack(entry)) {
                        ui_file_entry_t *dst = &ctx->items[k];
                        for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
                        int i = 0;
                        while (entry->name[i] != '\0' && i + 1 < (int)sizeof(dst->filename)) {
                            dst->filename[i] = entry->name[i];
                            i++;
                        }
                        dst->filename[i]    = '\0';
                        dst->dt             = openfw_entry_datetime(entry);
                        dst->duration_sec   = openfw_unprobed_duration_sec(entry);
                        dst->unplayed       = 1u;
                        dst->channels       = 1u;
                        dst->loose_root     = 1u;
                        dst->parent_hdr_idx = 0xFEu;
                        if (ctx->locs) openfw_wav_loc_pack(&ctx->locs[k], entry);
                    }
                    return 0;
                }
            }
        }
        ctx->loose_wavs++;
        if (ctx->items && ctx->count < ctx->max_items && openfw_wav_loc_can_pack(entry)) {
            int idx = ctx->count++;
            ui_file_entry_t *dst = &ctx->items[idx];
            for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
            int i = 0;
            while (entry->name[i] != '\0' && i + 1 < (int)sizeof(dst->filename)) {
                dst->filename[i] = entry->name[i];
                i++;
            }
            dst->filename[i]    = '\0';
            dst->dt             = openfw_entry_datetime(entry);
            dst->duration_sec   = openfw_unprobed_duration_sec(entry);
            dst->unplayed       = 1u;
            dst->channels       = 1u;
            dst->loose_root     = 1u;
            dst->parent_hdr_idx = 0xFEu; /* temporary "Other" tag */
            if (ctx->locs) openfw_wav_loc_pack(&ctx->locs[idx], entry);
        }
    }
    return 0;
}

/* Books projects a single level into the bounded table. The legacy grouped
 * scan remains available to the Music browser and host library probes. */
static int scan_library(uint8_t level, const exfat_vol_t *vol, const char *root_dir, int is_music,
                        ui_file_entry_t *items, openfw_wav_loc_t *locs, int max_items,
                        uint16_t music_total_tracks, openfw_book_summary_fn_t book_sum_fn,
                        openfw_browse_wdt_fn_t wdt_fn)
{
    if (!vol || !root_dir || !items || max_items <= 0) return 0;
    exfat_entry_t root_ent;
    if (exfat_find_path(vol, root_dir, &root_ent) != 0 || !root_ent.is_dir) {
        return 0;
    }

    /* A zero-capacity batch still counts direct files and detects .autoplay.state.
     * Within an author (or Other), skip descendants of each book folder. */
    int direct_only = level == BOOKS_WORKS || level == BOOKS_OTHER;
    uint32_t other_books = 0;
    int start_idx = (is_music && max_items > 1) ? 1 : 0;
    int count     = start_idx;
    int root_len  = (int)openfw_browse_strlen(root_dir);
    uint32_t loose_wavs = 0u;
    uint32_t loose_mp3s = 0u;

    exfat_dir_pos_t pos1;
    for (size_t z = 0u; z < sizeof(pos1); z++) ((uint8_t *)&pos1)[z] = 0u;
    for (;;) {
        openfw_dir_batch_item_t b1[8];
        openfw_dir_batch_ctx_t ctx1 = {
            .batch        = b1,
            .cnt          = 0,
            .cap          = 8,
            .next_pos     = pos1,
            .direct_wavs  = 0u,
            .has_apmem    = 0u,
            .prefix_len   = root_len,
            .max_path_cap = OPENFW_MENU_DIR_CAP,
            .wdt_fn       = wdt_fn,
        };
        int rc1 = exfat_list_dir_resume(vol, &root_ent, &pos1, openfw_dir_batch_cb, 0, &ctx1);
        loose_wavs += ctx1.direct_wavs;
        loose_mp3s += ctx1.direct_mp3s;
        for (int i = 0; i < ctx1.cnt; i++) {
            exfat_entry_t d1_ent = {
                .size          = b1[i].size,
                .first_cluster = b1[i].first_cluster,
                .no_fat_chain  = b1[i].no_fat_chain,
                .is_dir        = 1u,
            };
            int d1_prefix = root_len + 1 + (int)b1[i].name_len;
            uint32_t d1_direct = 0u;
            uint32_t d1_mp3s   = 0u;
            uint8_t  d1_apmem  = 0u;
            uint32_t children = 0;
            int      hdr_idx   = -1;

            exfat_dir_pos_t pos2;
            for (size_t z = 0u; z < sizeof(pos2); z++) ((uint8_t *)&pos2)[z] = 0u;
            for (;;) {
                openfw_dir_batch_item_t b2[8];
                openfw_dir_batch_ctx_t ctx2 = {
                    .batch        = b2,
                    .cnt          = 0,
                    .cap          = direct_only ? 0 : 8,
                    .next_pos     = pos2,
                    .direct_wavs  = 0u,
                    .has_apmem    = 0u,
                    .prefix_len   = d1_prefix,
                    .max_path_cap = OPENFW_MENU_DIR_CAP,
                    .wdt_fn       = wdt_fn,
                };
                int rc2 = exfat_list_dir_resume(vol, &d1_ent, &pos2, openfw_dir_batch_cb, 0, &ctx2);
                d1_direct += ctx2.direct_wavs;
                d1_mp3s   += ctx2.direct_mp3s;
                d1_apmem  |= ctx2.has_apmem;
                for (int j = 0; j < ctx2.cnt; j++) {
                    exfat_entry_t d2_ent = {
                        .size          = b2[j].size,
                        .first_cluster = b2[j].first_cluster,
                        .no_fat_chain  = b2[j].no_fat_chain,
                        .is_dir        = 1u,
                    };
                    openfw_leaf_count_ctx_t lc = { 0u, 0u, wdt_fn, 0u };
                    (void)exfat_list_dir_entry(vol, &d2_ent, openfw_leaf_count_cb, &lc);
                    lc.wavs = openfw_dedup_mixed_audio_count(vol, &d2_ent, lc.wavs, lc.mp3s, wdt_fn);
                    if (lc.wavs == 0u) continue;

                    if (level == BOOKS_AUTHORS) {
                        children++;
                        continue;
                    }
                    if (hdr_idx < 0) {
                        if (count + 1 >= max_items) continue;
                        hdr_idx = count++;
                        ui_file_entry_t *h = &items[hdr_idx];
                        for (size_t z = 0u; z < sizeof(*h); z++) ((uint8_t *)h)[z] = 0u;
                        {
                            int k = 0;
                            while (b1[i].name[k] != '\0' && k + 1 < (int)sizeof(h->filename)) {
                                h->filename[k] = b1[i].name[k];
                                k++;
                            }
                            h->filename[k] = '\0';
                        }
                        h->dt             = b1[i].dt;
                        h->is_header      = 1u;
                        h->parent_hdr_idx = 0xFFu;
                        if (locs) {
                            locs[hdr_idx].size = 0u;
                            locs[hdr_idx].valid_data_len = 0u;
                            locs[hdr_idx].cluster_and_flags = (b1[i].first_cluster & 0x7FFFFFFFu) |
                                                              (b1[i].no_fat_chain ? 0x80000000u : 0u);
                        }
                    }
                    if (count >= max_items) continue;
                    int idx = count++;
                    ui_file_entry_t *dst = &items[idx];
                    for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
                    {
                        int k = 0;
                        while (b2[j].name[k] != '\0' && k + 1 < (int)sizeof(dst->filename)) {
                            dst->filename[k] = b2[j].name[k];
                            k++;
                        }
                        dst->filename[k] = '\0';
                    }
                    dst->dt             = b2[j].dt;
                    dst->duration_sec   = lc.wavs;
                    dst->is_dir         = 1u;
                    dst->unplayed       = 1u;
                    dst->parent_hdr_idx = (uint8_t)hdr_idx;
                    if (locs) {
                        locs[idx].size = 0u;
                        locs[idx].valid_data_len = 0u;
                        locs[idx].cluster_and_flags = (b2[j].first_cluster & 0x7FFFFFFFu) |
                                                      (b2[j].no_fat_chain ? 0x80000000u : 0u);
                    }
                    if (!is_music && lc.has_apmem && book_sum_fn) {
                        char tmp_p[OPENFW_MENU_DIR_CAP], full_p[OPENFW_MENU_DIR_CAP];
                        if (openfw_browse_join_path(tmp_p, (int)sizeof(tmp_p), root_dir, b1[i].name) &&
                            openfw_browse_join_path(full_p, (int)sizeof(full_p), tmp_p, b2[j].name)) {
                            uint16_t tot_c = 0u, done_c = 0u, cur_c = 0u;
                            if (book_sum_fn(vol, full_p, &tot_c, &done_c, &cur_c) == 0) {
                                dst->resume_sec = cur_c;
                                if (tot_c > 0u && done_c >= tot_c) {
                                    dst->mark = UI_MARK_DONE;
                                    dst->unplayed = 0u;
                                } else if (cur_c > 0u || done_c > 0u) {
                                    dst->mark = UI_MARK_PLAY;
                                    dst->unplayed = 0u;
                                }
                            }
                        }
                    }
                }
                if (rc2 != 1) break;
                pos2 = ctx2.next_pos;
            }

            if (hdr_idx >= 0) {
                int c_start = hdr_idx + 1;
                int c_end   = count - 1;
                items[hdr_idx].duration_sec = (uint32_t)(c_end - c_start + 1);
                for (int a = c_start + 1; a <= c_end; a++) {
                    ui_file_entry_t kf = items[a];
                    openfw_wav_loc_t kl = locs ? locs[a] : (openfw_wav_loc_t){0};
                    int b = a - 1;
                    while (b >= c_start && openfw_str_natcmp_ci(items[b].filename, kf.filename) > 0) {
                        items[b + 1] = items[b];
                        if (locs) locs[b + 1] = locs[b];
                        b--;
                    }
                    items[b + 1] = kf;
                    if (locs) locs[b + 1] = kl;
                }
            }

            d1_direct = openfw_dedup_mixed_audio_count(vol, &d1_ent, d1_direct, d1_mp3s, wdt_fn);
            if (level == BOOKS_AUTHORS) {
                if (d1_direct) other_books++;
                if (children && count < max_items) {
                    ui_file_entry_t *row = &items[count];
                    *row = (ui_file_entry_t){ .is_dir = 1, .duration_sec = children, .parent_hdr_idx = 0xFE };
                    __builtin_memcpy(row->filename, b1[i].name, openfw_browse_strlen(b1[i].name) + 1);
                    if (locs) locs[count] = (openfw_wav_loc_t){0};
                    count++;
                }
                continue;
            }
            if (d1_direct > 0u && count < max_items) {
                int idx = count++;
                ui_file_entry_t *dst = &items[idx];
                for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
                {
                    int k = 0;
                    while (b1[i].name[k] != '\0' && k + 1 < (int)sizeof(dst->filename)) {
                        dst->filename[k] = b1[i].name[k];
                        k++;
                    }
                    dst->filename[k] = '\0';
                }
                dst->dt             = b1[i].dt;
                dst->duration_sec   = d1_direct;
                dst->is_dir         = 1u;
                dst->unplayed       = 1u;
                dst->parent_hdr_idx = 0xFEu; /* temporary "Other" tag */
                if (locs) {
                    locs[idx].size = 0u;
                    locs[idx].valid_data_len = 0u;
                    locs[idx].cluster_and_flags = (b1[i].first_cluster & 0x7FFFFFFFu) |
                                                  (b1[i].no_fat_chain ? 0x80000000u : 0u);
                }
                if (!is_music && d1_apmem && book_sum_fn) {
                    char full_p[OPENFW_MENU_DIR_CAP];
                    if (openfw_browse_join_path(full_p, (int)sizeof(full_p), root_dir, b1[i].name)) {
                        uint16_t tot_c = 0u, done_c = 0u, cur_c = 0u;
                        if (book_sum_fn(vol, full_p, &tot_c, &done_c, &cur_c) == 0) {
                            dst->resume_sec = cur_c;
                            if (tot_c > 0u && done_c >= tot_c) {
                                dst->mark = UI_MARK_DONE;
                                dst->unplayed = 0u;
                            } else if (cur_c > 0u || done_c > 0u) {
                                dst->mark = UI_MARK_PLAY;
                                dst->unplayed = 0u;
                            }
                        }
                    }
                }
            }
        }
        if (rc1 != 1) break;
        pos1 = ctx1.next_pos;
    }

    loose_wavs = openfw_dedup_mixed_audio_count(vol, &root_ent, loose_wavs, loose_mp3s, wdt_fn);
    if (level == BOOKS_AUTHORS) other_books += loose_wavs;
    if (loose_wavs > 0u && count < max_items && level != BOOKS_AUTHORS && level != BOOKS_WORKS) {
        if (is_music) {
            int idx = count++;
            ui_file_entry_t *dst = &items[idx];
            for (size_t z = 0u; z < sizeof(*dst); z++) ((uint8_t *)dst)[z] = 0u;
            const char *lbl = "Loose tracks";
            for (int k = 0; lbl[k] != '\0'; k++) dst->filename[k] = lbl[k];
            dst->duration_sec   = loose_wavs;
            dst->is_dir         = 1u;
            dst->unplayed       = 1u;
            dst->loose_root     = 1u;
            dst->parent_hdr_idx = 0xFEu;
            if (locs) {
                locs[idx].size = 0u;
                locs[idx].valid_data_len = 0u;
                locs[idx].cluster_and_flags = (root_ent.first_cluster & 0x7FFFFFFFu) |
                                              (root_ent.no_fat_chain ? 0x80000000u : 0u);
            }
        } else {
            openfw_root_loose_ctx_t lctx = {
                .vol        = (loose_mp3s > 0u && loose_mp3s < loose_wavs + loose_mp3s) ? vol : 0,
                .dir_ent    = &root_ent,
                .items      = items,
                .locs       = locs,
                .count      = count,
                .max_items  = max_items,
                .loose_wavs = 0u,
                .wdt_fn     = wdt_fn,
            };
            (void)exfat_list_dir_entry(vol, &root_ent, openfw_collect_root_loose_cb, &lctx);
            count = lctx.count;
        }
    }

    if (other_books && count < max_items) {
        items[count] = (ui_file_entry_t){ .filename = "Other", .is_dir = 1, .loose_root = 1,
                                           .duration_sec = other_books, .parent_hdr_idx = 0xFE };
        if (locs) locs[count] = (openfw_wav_loc_t){0};
        count++;
    }
    if (count <= start_idx) {
        return 0;
    }

    /* Partition 0xFE ("Other") items to the tail while preserving group contiguity */
    int non_other_end = count - 1;
    for (int i = count - 1; i >= start_idx; i--) {
        if (items[i].parent_hdr_idx == 0xFEu) {
            if (i < non_other_end) {
                openfw_rotate_items_locs(items, locs, i, i + 1, non_other_end);
            }
            non_other_end--;
        }
    }

    /* Insertion-sort contiguous Author/Artist groups [H, c1..ck] by header name */
    if (non_other_end > start_idx) {
        int cur = start_idx;
        while (cur <= non_other_end) {
            int g_end = cur;
            while (g_end + 1 <= non_other_end && !items[g_end + 1].is_header) {
                g_end++;
            }
            /* Find insertion position among sorted groups in [start_idx .. cur - 1] */
            int ins = start_idx;
            while (ins < cur) {
                if (items[ins].is_header &&
                    openfw_str_natcmp_ci(items[ins].filename, items[cur].filename) > 0) {
                    break;
                }
                ins++;
            }
            if (ins < cur) {
                openfw_rotate_items_locs(items, locs, ins, cur, g_end);
            }
            cur = g_end + 1;
        }
        /* Recompute parent_hdr_idx after group reordering */
        uint8_t cur_hdr = 0xFFu;
        for (int i = start_idx; i <= non_other_end; i++) {
            if (items[i].is_header) {
                cur_hdr = (uint8_t)i;
                items[i].parent_hdr_idx = 0xFFu;
            } else {
                items[i].parent_hdr_idx = cur_hdr;
            }
        }
    }

    /* Sort "Other" items at tail and insert "Other" header */
    int other_start = non_other_end + 1;
    int other_count = count - other_start;
    if (other_count > 0) {
        for (int a = other_start + 1; a < count; a++) {
            ui_file_entry_t kf = items[a];
            openfw_wav_loc_t kl = locs ? locs[a] : (openfw_wav_loc_t){0};
            int b = a - 1;
            while (b >= other_start &&
                   ((items[b].loose_root && !kf.loose_root) ||
                    (items[b].loose_root == kf.loose_root &&
                     openfw_str_natcmp_ci(items[b].filename, kf.filename) > 0))) {
                items[b + 1] = items[b];
                if (locs) locs[b + 1] = locs[b];
                b--;
            }
            items[b + 1] = kf;
            if (locs) locs[b + 1] = kl;
        }
        for (int i = other_start; i < count; i++) {
            items[i].parent_hdr_idx = 0xFFu;
        }
        if (level != BOOKS_NONE) return count;
        if (count < max_items) {
            for (int i = count; i > other_start; i--) {
                items[i] = items[i - 1];
                if (locs) locs[i] = locs[i - 1];
            }
            count++;
            ui_file_entry_t *oh = &items[other_start];
            for (size_t z = 0u; z < sizeof(*oh); z++) ((uint8_t *)oh)[z] = 0u;
            const char *olbl = "Other";
            for (int k = 0; olbl[k] != '\0'; k++) oh->filename[k] = olbl[k];
            oh->is_header      = 1u;
            oh->loose_root     = 1u;
            oh->parent_hdr_idx = 0xFFu;
            oh->duration_sec   = (uint32_t)other_count;
            if (locs) {
                locs[other_start] = (openfw_wav_loc_t){0};
            }
        } else if (max_items - other_start >= 2) {
            for (int i = max_items - 1; i > other_start; i--) {
                items[i] = items[i - 1];
                if (locs) locs[i] = locs[i - 1];
            }
            ui_file_entry_t *oh = &items[other_start];
            for (size_t z = 0u; z < sizeof(*oh); z++) ((uint8_t *)oh)[z] = 0u;
            const char *olbl = "Other";
            for (int k = 0; olbl[k] != '\0'; k++) oh->filename[k] = olbl[k];
            oh->is_header      = 1u;
            oh->loose_root     = 1u;
            oh->parent_hdr_idx = 0xFFu;
            oh->duration_sec   = (uint32_t)(max_items - 1 - other_start);
            if (locs) {
                locs[other_start] = (openfw_wav_loc_t){0};
            }
        } else {
            count = other_start;
        }
    }

    if (is_music && start_idx == 1) {
        ui_file_entry_t *sh = &items[0];
        for (size_t z = 0u; z < sizeof(*sh); z++) ((uint8_t *)sh)[z] = 0u;
        const char *slbl = "Shuffle all";
        for (int k = 0; slbl[k] != '\0'; k++) sh->filename[k] = slbl[k];
        sh->mark           = UI_MARK_SHUFFLE;
        sh->parent_hdr_idx = 0xFFu;
        sh->duration_sec   = music_total_tracks;
        if (locs) {
            locs[0] = (openfw_wav_loc_t){0};
        }
    }

    return count;
}

int openfw_scan_books(const exfat_vol_t *vol, const char *dir, uint8_t level,
                      ui_file_entry_t *items, openfw_wav_loc_t *locs, int max_items,
                      openfw_book_summary_fn_t book_sum_fn, openfw_browse_wdt_fn_t wdt_fn)
{
    return scan_library(level, vol, dir, 0, items, locs, max_items, 0, book_sum_fn, wdt_fn);
}

int openfw_scan_library_root(const exfat_vol_t *vol, const char *root_dir, int is_music,
                             ui_file_entry_t *items, openfw_wav_loc_t *locs, int max_items,
                             uint16_t music_total_tracks, openfw_book_summary_fn_t book_sum_fn,
                             openfw_browse_wdt_fn_t wdt_fn)
{
    return scan_library(BOOKS_NONE, vol, root_dir, is_music, items, locs, max_items,
                        music_total_tracks, book_sum_fn, wdt_fn);
}

static void openfw_shuffle_copy_str(char *dst, int cap, const char *src)
{
    if (!dst || cap <= 0) return;
    int i = 0;
    if (src) {
        while (src[i] != '\0' && (i + 1) < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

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
                                    openfw_browse_wdt_fn_t wdt_fn)
{
    if (!vol || !out_dir || dir_cap <= 0 || !out_ctx_artist || artist_cap <= 0 || !out_dir_ent) {
        return 0;
    }
    exfat_entry_t root_ent;
    exfat_entry_t vol_root = {
        .first_cluster = vol->root_dir_cluster,
        .no_fat_chain  = 0u,
        .is_dir        = 1u,
    };
    exfat_dir_pos_t rpos = {0};
    if (exfat_find_in_dir_resume(vol, &vol_root, "music", &rpos, 0, 0, &root_ent) != 0 ||
        !root_ent.is_dir) {
        return 0;
    }

    uint16_t alb_seq = 0u;
    uint32_t loose_wavs = 0u;
    uint32_t loose_mp3s = 0u;
    exfat_dir_pos_t pos1;
    for (size_t z = 0u; z < sizeof(pos1); z++) ((uint8_t *)&pos1)[z] = 0u;
    for (;;) {
        openfw_dir_batch_item_t b1[4];
        openfw_dir_batch_ctx_t ctx1 = {
            .batch        = b1,
            .cnt          = 0,
            .cap          = 4,
            .next_pos     = pos1,
            .direct_wavs  = 0u,
            .has_apmem    = 0u,
            .prefix_len   = 6, /* "/music" */
            .max_path_cap = OPENFW_MENU_DIR_CAP,
            .wdt_fn       = wdt_fn,
        };
        int rc1 = exfat_list_dir_resume(vol, &root_ent, &pos1, openfw_dir_batch_cb, 0, &ctx1);
        if (rc1 < 0) return 0;
        loose_wavs += ctx1.direct_wavs;
        loose_mp3s += ctx1.direct_mp3s;
        for (int i = 0; i < ctx1.cnt; i++) {
            exfat_entry_t d1_ent = {
                .size          = b1[i].size,
                .first_cluster = b1[i].first_cluster,
                .no_fat_chain  = b1[i].no_fat_chain,
                .is_dir        = 1u,
            };
            int d1_prefix = 7 + (int)b1[i].name_len;
            uint32_t d1_direct = 0u;
            uint32_t d1_mp3s   = 0u;
            exfat_dir_pos_t pos2;
            for (size_t z = 0u; z < sizeof(pos2); z++) ((uint8_t *)&pos2)[z] = 0u;
            for (;;) {
                openfw_dir_batch_item_t b2[4];
                openfw_dir_batch_ctx_t ctx2 = {
                    .batch        = b2,
                    .cnt          = 0,
                    .cap          = 4,
                    .next_pos     = pos2,
                    .direct_wavs  = 0u,
                    .has_apmem    = 0u,
                    .prefix_len   = d1_prefix,
                    .max_path_cap = OPENFW_MENU_DIR_CAP,
                    .wdt_fn       = wdt_fn,
                };
                int rc2 = exfat_list_dir_resume(vol, &d1_ent, &pos2, openfw_dir_batch_cb, 0, &ctx2);
                if (rc2 < 0) return 0;
                d1_direct += ctx2.direct_wavs;
                d1_mp3s   += ctx2.direct_mp3s;
                for (int j = 0; j < ctx2.cnt; j++) {
                    exfat_entry_t d2_ent = {
                        .size          = b2[j].size,
                        .first_cluster = b2[j].first_cluster,
                        .no_fat_chain  = b2[j].no_fat_chain,
                        .is_dir        = 1u,
                    };
                    openfw_leaf_count_ctx_t lc = { 0u, 0u, wdt_fn, 0u };
                    if (exfat_list_dir_entry(vol, &d2_ent, openfw_leaf_count_cb, &lc) < 0) {
                        return 0;
                    }
                    lc.wavs = openfw_dedup_mixed_audio_count(vol, &d2_ent, lc.wavs, lc.mp3s, wdt_fn);
                    if (lc.wavs > 0u && (b2[j].first_cluster & 0xC0000000u) == 0u) {
                        if (alb_seq >= skip_albums) {
                            if (rem < lc.wavs) {
                                char p1[OPENFW_MENU_DIR_CAP];
                                if (!openfw_browse_join_path(p1, (int)sizeof(p1), "/music", b1[i].name) ||
                                    !openfw_browse_join_path(out_dir, dir_cap, p1, b2[j].name)) {
                                    return 0;
                                }
                                openfw_utf8_copy_clean(out_ctx_artist, artist_cap, b1[i].name, -1);
                                *out_dir_ent    = d2_ent;
                                *out_alb_idx    = alb_seq;
                                *out_trk_idx    = (uint16_t)rem;
                                *out_alb_tracks = (lc.wavs > 0xFFFFu) ? 0xFFFFu : (uint16_t)lc.wavs;
                                *out_loose_rt   = 0;
                                return 1;
                            }
                            rem -= lc.wavs;
                        }
                        if (alb_seq < 0xFFFFu) alb_seq++;
                    }
                }
                if (rc2 != 1) break;
                pos2 = ctx2.next_pos;
            }
            d1_direct = openfw_dedup_mixed_audio_count(vol, &d1_ent, d1_direct, d1_mp3s, wdt_fn);
            if (d1_direct > 0u && (b1[i].first_cluster & 0xC0000000u) == 0u) {
                if (alb_seq >= skip_albums) {
                    if (rem < d1_direct) {
                        if (!openfw_browse_join_path(out_dir, dir_cap, "/music", b1[i].name)) {
                            return 0;
                        }
                        openfw_utf8_copy_clean(out_ctx_artist, artist_cap, b1[i].name, -1);
                        *out_dir_ent    = d1_ent;
                        *out_alb_idx    = alb_seq;
                        *out_trk_idx    = (uint16_t)rem;
                        *out_alb_tracks = (d1_direct > 0xFFFFu) ? 0xFFFFu : (uint16_t)d1_direct;
                        *out_loose_rt   = 0;
                        return 1;
                    }
                    rem -= d1_direct;
                }
                if (alb_seq < 0xFFFFu) alb_seq++;
            }
        }
        if (rc1 != 1) break;
        pos1 = ctx1.next_pos;
    }

    loose_wavs = openfw_dedup_mixed_audio_count(vol, &root_ent, loose_wavs, loose_mp3s, wdt_fn);
    if (loose_wavs > 0u && (root_ent.first_cluster & 0xC0000000u) == 0u &&
        alb_seq >= skip_albums && rem < loose_wavs) {
        openfw_shuffle_copy_str(out_dir, dir_cap, "/music");
        openfw_shuffle_copy_str(out_ctx_artist, artist_cap, "Loose tracks");
        *out_dir_ent    = root_ent;
        *out_alb_idx    = alb_seq;
        *out_trk_idx    = (uint16_t)rem;
        *out_alb_tracks = (loose_wavs > 0xFFFFu) ? 0xFFFFu : (uint16_t)loose_wavs;
        *out_loose_rt   = 1;
        return 1;
    }
    return 0;
}
