/* CPU0 track scans within a single directory. The folder view keeps the first
 * N names in natural order; shuffle can page past N using the same row buffers.
 * SPDX-License-Identifier: MIT
 */
#include "openfw_browse_scan.h"
#include "openfw_apmem.h"

rtc_datetime_t openfw_track_datetime(const exfat_entry_t *entry)
{
    rtc_datetime_t modified = rtc_from_dos_timestamp(entry->modified_timestamp);
    return modified.year ? modified : rtc_from_dos_timestamp(entry->created_timestamp);
}

/* exFAT already bounds decoded names to one row, including its terminator. */
static void store_track(ui_file_entry_t *row, openfw_wav_loc_t *loc, const exfat_entry_t *entry)
{
    _Static_assert(sizeof(entry->name) <= sizeof(row->filename), "track name must fit a row");
    *row = (ui_file_entry_t){0};
    for (size_t i = 0; entry->name[i]; i++) row->filename[i] = entry->name[i];
    row->dt = openfw_track_datetime(entry);
    row->duration_sec = openfw_unprobed_duration_sec(entry);
    row->unplayed = 1u;
    row->channels = 1u;
    row->parent_hdr_idx = 0xFFu;
    openfw_wav_loc_pack(loc, entry);
}

static void sort_tracks(ui_file_entry_t *items, openfw_wav_loc_t *locs, int count)
{
    for (int i = 1; i < count; i++) {
        ui_file_entry_t kf = items[i];
        openfw_wav_loc_t kl = locs[i];
        int j = i - 1;
        while (j >= 0 && openfw_str_natcmp_ci(items[j].filename, kf.filename) > 0) {
            items[j + 1] = items[j];
            locs[j + 1] = locs[j];
            j--;
        }
        items[j + 1] = kf;
        locs[j + 1] = kl;
    }
}

typedef struct {
    const exfat_vol_t *vol;
    openfw_browse_wdt_fn_t wdt_fn;
    ui_file_entry_t *items;
    openfw_wav_loc_t *locs;
    uint64_t *cwx_hashes;
    int cwx_count;
    int cwx_cap;
    int cwx_overflow;
    int count;
    int max_items;
    const exfat_entry_t *dir_ent;
    const char *dir_path;
    uint8_t has_apmem;
    uint8_t truncated;
} folder_scan_t;

static void store_folder_track(folder_scan_t *ctx, int idx, const exfat_entry_t *entry)
{
    store_track(&ctx->items[idx], &ctx->locs[idx], entry);
    ctx->items[idx].in_record_dir = openfw_browse_eq_ci(ctx->dir_path, "/record");
    ctx->items[idx].in_record_ns = openfw_browse_eq_ci(ctx->dir_path, "/record-ns");
}

static int collect_folder_track(const exfat_entry_t *entry, void *user)
{
    folder_scan_t *ctx = (folder_scan_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (entry->is_dir) {
        return 0;
    }
    if (openfw_browse_eq_ci(entry->name, APMEM_STATE_NAME)) {
        ctx->has_apmem = 1u;
        return 0;
    }
    if (entry->name[0] == '.') {
        return 0;
    }
    if (openfw_browse_ends_with_ci(entry->name, ".cwx")) {
        if (ctx->cwx_count < ctx->cwx_cap) {
            ctx->cwx_hashes[ctx->cwx_count++] = openfw_hash_dir_stem_ci(ctx->dir_path, entry->name);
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
    int is_mp3 = openfw_browse_ends_with_ci(entry->name, ".mp3");
    if (is_mp3 && ctx->vol && ctx->dir_ent &&
        openfw_dir_has_wav_sibling(ctx->vol, ctx->dir_ent, entry->name)) {
        return 0;
    }
    for (int k = 0; k < ctx->count; k++) {
        if (openfw_browse_eq_ci(ctx->items[k].filename, entry->name) ||
            openfw_is_wav_mp3_pair(ctx->items[k].filename, entry->name)) {
            if (!is_mp3 && openfw_browse_ends_with_ci(ctx->items[k].filename, ".mp3")) {
                store_folder_track(ctx, k, entry);
            }
            return 0;
        }
    }
    /* When full, retain the naturally first N tracks regardless of disk order. */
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
    store_folder_track(ctx, idx, entry);
    return 0;
}

int openfw_scan_folder(const exfat_vol_t *vol, const exfat_entry_t *dir_ent, const char *path,
                       ui_file_entry_t *items, openfw_wav_loc_t *locs, int capacity,
                       uint64_t *cwx_hashes, int cwx_capacity, openfw_folder_scan_t *result,
                       openfw_browse_wdt_fn_t wdt_fn)
{
    if (!result) return -1;
    *result = (openfw_folder_scan_t){0};
    if (!vol || !dir_ent || !path || !items || !locs || capacity <= 0 || !cwx_hashes ||
        cwx_capacity < capacity) return -1;
    folder_scan_t ctx = {
        .vol = vol, .dir_ent = dir_ent, .dir_path = path, .wdt_fn = wdt_fn,
        .items = items, .locs = locs, .max_items = capacity,
        .cwx_hashes = cwx_hashes, .cwx_cap = cwx_capacity,
    };
    int rc = exfat_list_dir_entry(vol, dir_ent, collect_folder_track, &ctx);
    sort_tracks(items, locs, ctx.count);
    if (ctx.cwx_overflow) {
        /* Reuse the hash buffer for the retained rows instead of all sidecars. */
        openfw_match_dir_cwx(vol, dir_ent, path, items, ctx.count, cwx_hashes, -1, wdt_fn);
    } else if (ctx.cwx_count) {
        for (int i = 0; i < ctx.count; i++) {
            uint64_t h = openfw_hash_dir_stem_ci(path, items[i].filename);
            for (int c = 0; c < ctx.cwx_count; c++) {
                if (cwx_hashes[c] == h) {
                    items[i].has_transcript = 1u;
                    break;
                }
            }
        }
    }
    result->count = ctx.count;
    result->truncated = ctx.truncated;
    result->has_apmem = ctx.has_apmem;
    return rc;
}

typedef struct {
    const exfat_vol_t *vol;
    openfw_browse_wdt_fn_t wdt_fn;
    const exfat_entry_t *dir_ent;
    ui_file_entry_t *items;
    openfw_wav_loc_t *locs;
    int count;
    int max_items;
    const char *after_name;
    uint32_t total_seen;
    int wav_checked, has_wav;
} shuffle_window_t;

static int find_shuffle_wav(const exfat_entry_t *entry, const exfat_dir_pos_t *next, void *user)
{
    (void)next;
    shuffle_window_t *ctx = (shuffle_window_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    return !entry->is_dir && !entry->name_lossy && openfw_browse_ends_with_ci(entry->name, ".wav");
}

static int collect_shuffle_track(const exfat_entry_t *entry, void *user)
{
    shuffle_window_t *ctx = (shuffle_window_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (!openfw_is_listable_wav_entry(entry) || !openfw_wav_loc_can_pack(entry)) {
        return 0;
    }
    if (openfw_browse_ends_with_ci(entry->name, ".mp3")) {
        /* A full search per MP3 is quadratic on ordinary music albums.
         * Only a complete, error-free walk can rule out all companions. */
        if (!ctx->wav_checked) {
            exfat_dir_pos_t pos = {0};
            ctx->has_wav = exfat_list_dir_resume(ctx->vol, ctx->dir_ent, &pos,
                                                  find_shuffle_wav, NULL, ctx) != 0;
            ctx->wav_checked = 1;
        }
        if (ctx->has_wav && openfw_dir_has_wav_sibling(ctx->vol, ctx->dir_ent, entry->name)) {
            return 0;
        }
    }
    if (ctx->after_name[0] != '\0' &&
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
        ctx->items[ins] = ctx->items[ins - 1];
        ctx->locs[ins]  = ctx->locs[ins - 1];
        ins--;
    }
    if (n < ctx->max_items) {
        ctx->count++;
    }
    store_track(&ctx->items[ins], &ctx->locs[ins], entry);
    return 0;
}

int openfw_scan_shuffle_track(const exfat_vol_t *vol, const exfat_entry_t *dir_ent,
                              const char *artist, uint16_t track_index, ui_file_entry_t *items,
                              openfw_wav_loc_t *locs, int capacity, int *out_slot,
                              openfw_browse_wdt_fn_t wdt_fn)
{
    if (!vol || !dir_ent || !items || !locs || capacity <= 0 || !out_slot) return 0;
    char prev_max[sizeof(items[0].filename)] = {0};
    uint32_t rem = track_index;
    shuffle_window_t wctx = {
        .dir_ent = dir_ent, .items = items, .locs = locs, .max_items = capacity,
        .vol = vol, .wdt_fn = wdt_fn, .after_name = prev_max,
    };
    for (;;) {
        wctx.count = 0;
        wctx.total_seen = 0u;
        if (exfat_list_dir_entry(vol, dir_ent, collect_shuffle_track, &wctx) < 0 ||
            wctx.count == 0) {
            return 0;
        }
        if (rem < (uint32_t)wctx.count) {
            openfw_compute_title_strips(items, wctx.count, artist);
            if (!openfw_browse_eq_ci(dir_ent->name, "music"))
                openfw_music_titles(items, wctx.count, dir_ent->name);
            *out_slot = (int)rem;
            return 1;
        }
        if (wctx.count < capacity || wctx.total_seen <= (uint32_t)capacity) {
            return 0;
        }
        for (size_t i = 0; i < sizeof(prev_max); i++) prev_max[i] = items[capacity - 1].filename[i];
        rem -= (uint32_t)capacity;
    }
}
