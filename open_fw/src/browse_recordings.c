/* CPU0 merged Recordings list and transcript sidecar matching.
 * SPDX-License-Identifier: MIT
 */
#include "openfw_browse_scan.h"

typedef struct {
    ui_file_entry_t       *items;
    int                    count;
    const uint64_t        *target_hashes;
    int                    target_in_record;
    int                    target_total;
    int                    matched;
    const char            *dir_path;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_cwx_match_ctx_t;

static int openfw_cwx_match_cb(const exfat_entry_t *entry, void *user)
{
    openfw_cwx_match_ctx_t *ctx = (openfw_cwx_match_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (entry->is_dir || entry->name[0] == '.' || !openfw_browse_ends_with_ci(entry->name, ".cwx")) {
        return 0;
    }
    uint64_t h = openfw_hash_dir_stem_ci(ctx->dir_path, entry->name);
    for (int i = 0; i < ctx->count; i++) {
        if (ctx->target_in_record >= 0 && (int)ctx->items[i].in_record_dir != ctx->target_in_record) {
            continue;
        }
        if (ctx->items[i].has_transcript) {
            continue;
        }
        if (ctx->target_hashes[i] == h && openfw_stem_eq_ci(ctx->items[i].filename, entry->name)) {
            ctx->items[i].has_transcript = 1u;
            ctx->matched++;
            if (ctx->matched >= ctx->target_total) {
                return 1;
            }
        }
    }
    return 0;
}

void openfw_match_dir_cwx(const exfat_vol_t *vol,
                          const exfat_entry_t *dir_ent,
                          const char *dir_path,
                          ui_file_entry_t *items,
                          int count,
                          uint64_t *target_hashes,
                          int target_in_record,
                          openfw_browse_wdt_fn_t wdt_fn)
{
    if (!vol || !dir_ent || !dir_path || !items || !target_hashes || count <= 0) {
        return;
    }
    int target_total = 0;
    for (int i = 0; i < count; i++) {
        if (target_in_record < 0 || (int)items[i].in_record_dir == target_in_record) {
            if (!items[i].has_transcript) {
                target_hashes[i] = openfw_hash_dir_stem_ci(dir_path, items[i].filename);
                target_total++;
            }
        }
    }
    if (target_total <= 0) {
        return;
    }
    openfw_cwx_match_ctx_t mctx = {
        .items            = items,
        .count            = count,
        .target_hashes    = target_hashes,
        .target_in_record = target_in_record,
        .target_total     = target_total,
        .matched          = 0,
        .dir_path         = dir_path,
        .wdt_fn           = wdt_fn,
    };
    (void)exfat_list_dir_entry(vol, dir_ent, openfw_cwx_match_cb, &mctx);
}

/* =========================================================================
 * Merged /record + /record-ns Flat Files Scanner (dt descending, <= max_items)
 * ========================================================================= */
typedef struct {
    const exfat_vol_t   *vol;
    const exfat_entry_t *cur_dir_ent;
    ui_file_entry_t *items;
    openfw_wav_loc_t *locs;
    uint64_t        *cwx_hashes;
    int              cwx_count;
    int              cwx_cap;
    int              cwx_overflow;
    int              count;
    int              max_items;
    int              worst_idx;
    const char      *dir_path;
    uint8_t          in_record_dir;
    uint8_t          in_record_ns;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_merged_files_ctx_t;

static int openfw_merged_find_worst(const ui_file_entry_t *items, int count)
{
    int worst = 0;
    for (int i = 1; i < count; i++) {
        if (openfw_files_entry_cmp_desc(&items[i], &items[worst]) > 0) {
            worst = i;
        }
    }
    return worst;
}

static int openfw_merged_files_cb(const exfat_entry_t *entry, void *user)
{
    openfw_merged_files_ctx_t *ctx = (openfw_merged_files_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (entry->is_dir || entry->name[0] == '.') {
        return 0;
    }
    if (openfw_browse_ends_with_ci(entry->name, ".cwx")) {
        if (ctx->cwx_hashes && ctx->cwx_count < ctx->cwx_cap) {
            ctx->cwx_hashes[ctx->cwx_count++] = openfw_hash_dir_stem_ci(ctx->dir_path, entry->name);
        } else {
            ctx->cwx_overflow = 1;
        }
        return 0;
    }
    if (!openfw_is_listable_wav_entry(entry) || !openfw_wav_loc_can_pack(entry)) {
        return 0;
    }

    ui_file_entry_t cand;
    for (size_t z = 0u; z < sizeof(cand); z++) ((uint8_t *)&cand)[z] = 0u;
    {
        int i = 0;
        while (entry->name[i] != '\0' && i + 1 < (int)sizeof(cand.filename)) {
            cand.filename[i] = entry->name[i];
            i++;
        }
        cand.filename[i] = '\0';
    }
    cand.dt            = openfw_entry_datetime(entry);
    cand.duration_sec  = openfw_unprobed_duration_sec(entry);
    cand.unplayed      = 1u;
    cand.channels      = 1u;
    cand.in_record_dir  = ctx->in_record_dir;
    cand.in_record_ns   = ctx->in_record_ns;
    cand.parent_hdr_idx = 0xFFu;

    int cand_is_mp3 = openfw_browse_ends_with_ci(entry->name, ".mp3");
    if (cand_is_mp3 && ctx->vol && ctx->cur_dir_ent &&
        openfw_dir_has_wav_sibling(ctx->vol, ctx->cur_dir_ent, entry->name)) {
        /* Canonical .wav sibling exists in this directory: skip .mp3 before bounded top-N admission
         * so a newer .mp3 timestamp never evicts unrelated recordings before its .wav arrives. */
        return 0;
    }
    for (int k = 0; k < ctx->count; k++) {
        if (!ctx->items[k].is_dir && !ctx->items[k].is_header &&
            ctx->items[k].in_record_dir == ctx->in_record_dir &&
            ctx->items[k].in_record_ns == ctx->in_record_ns &&
            openfw_is_playable_audio_name(ctx->items[k].filename) &&
            (openfw_browse_eq_ci(ctx->items[k].filename, entry->name) ||
             openfw_is_wav_mp3_pair(ctx->items[k].filename, entry->name))) {
            if (!cand_is_mp3 && openfw_browse_ends_with_ci(ctx->items[k].filename, ".mp3")) {
                ctx->items[k] = cand;
                openfw_wav_loc_pack(&ctx->locs[k], entry);
                if (ctx->count == ctx->max_items) {
                    ctx->worst_idx = openfw_merged_find_worst(ctx->items, ctx->count);
                }
            }
            return 0;
        }
    }

    if (ctx->count < ctx->max_items) {
        int idx = ctx->count++;
        ctx->items[idx] = cand;
        openfw_wav_loc_pack(&ctx->locs[idx], entry);
        if (ctx->count == ctx->max_items) {
            ctx->worst_idx = openfw_merged_find_worst(ctx->items, ctx->count);
        }
    } else if (ctx->max_items > 0) {
        if (openfw_files_entry_cmp_desc(&cand, &ctx->items[ctx->worst_idx]) < 0) {
            ctx->items[ctx->worst_idx] = cand;
            openfw_wav_loc_pack(&ctx->locs[ctx->worst_idx], entry);
            ctx->worst_idx = openfw_merged_find_worst(ctx->items, ctx->count);
        }
    }
    return 0;
}

int openfw_scan_merged_files(const exfat_vol_t *vol,
                             ui_file_entry_t *items,
                             openfw_wav_loc_t *locs,
                             int max_items,
                             uint64_t *cwx_hashes,
                             int cwx_cap,
                             int *out_cwx_count,
                             int *out_cwx_overflow,
                             openfw_browse_wdt_fn_t wdt_fn)
{
    if (out_cwx_count) *out_cwx_count = 0;
    if (out_cwx_overflow) *out_cwx_overflow = 0;
    if (!vol || !items || !locs || max_items <= 0) return 0;

    openfw_merged_files_ctx_t ctx = {
        .vol           = vol,
        .cur_dir_ent   = 0,
        .items         = items,
        .locs          = locs,
        .cwx_hashes    = cwx_hashes,
        .cwx_count     = 0,
        .cwx_cap       = cwx_cap,
        .cwx_overflow  = 0,
        .count         = 0,
        .max_items     = max_items,
        .worst_idx     = 0,
        .dir_path      = "/record",
        .in_record_dir = 1u,
        .in_record_ns  = 0u,
        .wdt_fn        = wdt_fn,
    };

    exfat_entry_t rec_ent;
    exfat_entry_t rec_ns_ent;
    int have_rec    = 0;
    int have_rec_ns = 0;
    if (exfat_find_path(vol, "/record", &rec_ent) == 0 && rec_ent.is_dir) {
        have_rec          = 1;
        ctx.cur_dir_ent   = &rec_ent;
        ctx.dir_path      = "/record";
        ctx.in_record_dir = 1u;
        ctx.in_record_ns  = 0u;
        (void)exfat_list_dir_entry(vol, &rec_ent, openfw_merged_files_cb, &ctx);
    }
    if (exfat_find_path(vol, "/record-ns", &rec_ns_ent) == 0 && rec_ns_ent.is_dir) {
        have_rec_ns       = 1;
        ctx.cur_dir_ent   = &rec_ns_ent;
        ctx.dir_path      = "/record-ns";
        ctx.in_record_dir = 0u;
        ctx.in_record_ns  = 1u;
        (void)exfat_list_dir_entry(vol, &rec_ns_ent, openfw_merged_files_cb, &ctx);
    }

    /* Insertion sort descending by dt (tie-break natcmp desc, in_record_dir desc) */
    for (int i = 1; i < ctx.count; i++) {
        ui_file_entry_t kf = items[i];
        openfw_wav_loc_t kl = locs[i];
        int j = i - 1;
        while (j >= 0 && openfw_files_entry_cmp_desc(&items[j], &kf) > 0) {
            items[j + 1] = items[j];
            locs[j + 1]  = locs[j];
            j--;
        }
        items[j + 1] = kf;
        locs[j + 1]  = kl;
    }

    if (!ctx.cwx_overflow) {
        for (int i = 0; i < ctx.count; i++) {
            int has_cwx = 0;
            if (cwx_hashes && ctx.cwx_count > 0) {
                uint64_t h = openfw_hash_dir_stem_ci(items[i].in_record_dir ? "/record" : "/record-ns",
                                                       items[i].filename);
                for (int c = 0; c < ctx.cwx_count; c++) {
                    if (cwx_hashes[c] == h) {
                        has_cwx = 1;
                        break;
                    }
                }
            }
            items[i].has_transcript = has_cwx ? 1u : 0u;
        }
    } else if (cwx_hashes && cwx_cap >= ctx.count) {
        for (int i = 0; i < ctx.count; i++) {
            items[i].has_transcript = 0u;
        }
        if (have_rec) {
            openfw_match_dir_cwx(vol, &rec_ent, "/record", items, ctx.count, cwx_hashes, 1, wdt_fn);
        }
        if (have_rec_ns) {
            openfw_match_dir_cwx(vol, &rec_ns_ent, "/record-ns", items, ctx.count, cwx_hashes, 0, wdt_fn);
        }
    } else {
        for (int i = 0; i < ctx.count; i++) {
            int has_cwx = 0;
            char cpath[OPENFW_MENU_DIR_CAP + 64];
            const char *ed = items[i].in_record_dir ? "/record" : "/record-ns";
            if (openfw_browse_join_path(cpath, (int)sizeof(cpath), ed, items[i].filename)) {
                int plen = (int)openfw_browse_strlen(cpath);
                if (plen >= 5 && cpath[plen - 4] == '.') {
                    cpath[plen - 3] = 'c';
                    cpath[plen - 2] = 'w';
                    cpath[plen - 1] = 'x';
                    exfat_entry_t cent;
                    if (exfat_find_path(vol, cpath, &cent) == 0 && !cent.is_dir) {
                        has_cwx = 1;
                    }
                }
            }
            items[i].has_transcript = has_cwx ? 1u : 0u;
        }
    }

    if (out_cwx_count) *out_cwx_count = ctx.cwx_count;
    if (out_cwx_overflow) *out_cwx_overflow = ctx.cwx_overflow;
    return ctx.count;
}

/* =========================================================================
 * Linear O(N) /record Unsynced WAV Counter (0 B .bss_hi, <= 99u cap)
 * ========================================================================= */
typedef struct {
    uint64_t              *hashes;
    int                    count;
    int                    cap;
    int                    overflow;
    uint32_t               wav_seen;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_unsynced_p1_ctx_t;

static int openfw_unsynced_p1_cb(const exfat_entry_t *entry, void *user)
{
    openfw_unsynced_p1_ctx_t *ctx = (openfw_unsynced_p1_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (entry->is_dir || entry->name[0] == '.') {
        return 0;
    }
    if (openfw_browse_ends_with_ci(entry->name, ".cwx")) {
        if (ctx->count < ctx->cap) {
            ctx->hashes[ctx->count++] = openfw_hash_dir_stem_ci("/record", entry->name);
        } else {
            ctx->overflow = 1;
        }
        return 0;
    }
    if (openfw_is_listable_wav_entry(entry)) {
        ctx->wav_seen++;
    }
    return 0;
}

typedef struct {
    const uint64_t        *cwx_hashes;
    int                    cwx_count;
    uint64_t              *unsynced_stems;
    uint8_t                unsynced;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_unsynced_fast_ctx_t;

static int openfw_unsynced_fast_cb(const exfat_entry_t *entry, void *user)
{
    openfw_unsynced_fast_ctx_t *ctx = (openfw_unsynced_fast_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (!openfw_is_listable_wav_entry(entry)) {
        return 0;
    }
    uint64_t h = openfw_hash_dir_stem_ci("/record", entry->name);
    for (int i = 0; i < ctx->cwx_count; i++) {
        if (ctx->cwx_hashes[i] == h) {
            return 0;
        }
    }
    for (uint8_t u = 0u; u < ctx->unsynced; u++) {
        if (ctx->unsynced_stems[u] == h) {
            return 0;
        }
    }
    if (ctx->unsynced < 99u) {
        ctx->unsynced_stems[ctx->unsynced++] = h;
        if (ctx->unsynced >= 99u) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    uint64_t              *wav_hashes;
    int                    cnt;
    int                    cap;
    exfat_dir_pos_t        next_pos;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_unsynced_wav_batch_ctx_t;

static int openfw_unsynced_wav_batch_cb(const exfat_entry_t *entry,
                                               const exfat_dir_pos_t *next,
                                               void *user)
{
    openfw_unsynced_wav_batch_ctx_t *ctx = (openfw_unsynced_wav_batch_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (!openfw_is_listable_wav_entry(entry)) {
        return 0;
    }
    if (ctx->cnt < ctx->cap) {
        ctx->wav_hashes[ctx->cnt++] = openfw_hash_dir_stem_ci("/record", entry->name);
        if (ctx->cnt == ctx->cap) {
            ctx->next_pos = *next;
            return 1;
        }
    }
    return 0;
}

typedef struct {
    const uint64_t        *wav_hashes;
    int                    wav_cnt;
    uint32_t              *matched_bits;
    int                    matched_cnt;
    openfw_browse_wdt_fn_t wdt_fn;
} openfw_unsynced_cwx_mark_ctx_t;

static int openfw_unsynced_cwx_mark_cb(const exfat_entry_t *entry, void *user)
{
    openfw_unsynced_cwx_mark_ctx_t *ctx = (openfw_unsynced_cwx_mark_ctx_t *)user;
    if (ctx->wdt_fn) ctx->wdt_fn();
    if (entry->is_dir || entry->name[0] == '.' || !openfw_browse_ends_with_ci(entry->name, ".cwx")) {
        return 0;
    }
    uint64_t h = openfw_hash_dir_stem_ci("/record", entry->name);
    for (int i = 0; i < ctx->wav_cnt; i++) {
        uint32_t word = (uint32_t)i >> 5;
        uint32_t bit  = 1u << ((uint32_t)i & 31u);
        if ((ctx->matched_bits[word] & bit) == 0u && ctx->wav_hashes[i] == h) {
            ctx->matched_bits[word] |= bit;
            ctx->matched_cnt++;
            if (ctx->matched_cnt >= ctx->wav_cnt) {
                return 1;
            }
        }
    }
    return 0;
}

typedef struct {
    int has_record_dir;
    int err;
} openfw_has_record_ctx_t;

static int openfw_has_record_cb(const exfat_entry_t *entry, void *user)
{
    openfw_has_record_ctx_t *ctx = (openfw_has_record_ctx_t *)user;
    if (entry && entry->is_dir && openfw_browse_eq_ci(entry->name, "record")) {
        ctx->has_record_dir = 1;
        return 1;
    }
    return 0;
}

/* Returns 0..99 unsynced WAV count under /record, or -1 on storage/read error. */
int openfw_count_record_unsynced(const exfat_vol_t *vol,
                                 uint64_t *scratch_hashes,
                                 int scratch_cap,
                                 openfw_browse_wdt_fn_t wdt_fn)
{
    if (!vol || !scratch_hashes || scratch_cap <= 0) {
        return -1;
    }
    int eff_cap = (scratch_cap > OPENFW_MENU_MAX_CWX) ? OPENFW_MENU_MAX_CWX : scratch_cap;
    exfat_entry_t rec_dir;
    if (exfat_find_path(vol, "/record", &rec_dir) != 0) {
        openfw_has_record_ctx_t rctx = { 0, 0 };
        int rrc = exfat_list_dir(vol, vol->root_dir_cluster, 0u, openfw_has_record_cb, &rctx);
        if (rrc < 0) {
            return -1;
        }
        return rctx.has_record_dir ? -1 : 0;
    }
    if (!rec_dir.is_dir) {
        return 0;
    }

    openfw_unsynced_p1_ctx_t p1 = {
        .hashes   = scratch_hashes,
        .count    = 0,
        .cap      = eff_cap,
        .overflow = 0,
        .wav_seen = 0u,
        .wdt_fn   = wdt_fn,
    };
    if (exfat_list_dir_entry(vol, &rec_dir, openfw_unsynced_p1_cb, &p1) < 0) {
        return -1;
    }
    if (p1.wav_seen == 0u) {
        return 0;
    }
    uint64_t unsynced_stems[99];
    if (!p1.overflow) {
        openfw_unsynced_fast_ctx_t fctx = {
            .cwx_hashes     = scratch_hashes,
            .cwx_count      = p1.count,
            .unsynced_stems = unsynced_stems,
            .unsynced       = 0u,
            .wdt_fn         = wdt_fn,
        };
        if (exfat_list_dir_entry(vol, &rec_dir, openfw_unsynced_fast_cb, &fctx) < 0) {
            return -1;
        }
        return (int)fctx.unsynced;
    }

    exfat_dir_pos_t wav_pos;
    for (size_t z = 0u; z < sizeof(wav_pos); z++) ((uint8_t *)&wav_pos)[z] = 0u;
    uint32_t unsynced = 0u;
    for (;;) {
        openfw_unsynced_wav_batch_ctx_t bctx = {
            .wav_hashes = scratch_hashes,
            .cnt        = 0,
            .cap        = eff_cap,
            .next_pos   = wav_pos,
            .wdt_fn     = wdt_fn,
        };
        int rc = exfat_list_dir_resume(vol, &rec_dir, &wav_pos,
                                       openfw_unsynced_wav_batch_cb, 0, &bctx);
        if (rc < 0) {
            return -1;
        }
        if (bctx.cnt == 0) {
            break;
        }

        uint32_t matched_bits[(OPENFW_MENU_MAX_CWX + 31) / 32];
        for (size_t z = 0u; z < sizeof(matched_bits) / sizeof(matched_bits[0]); z++) {
            matched_bits[z] = 0u;
        }
        openfw_unsynced_cwx_mark_ctx_t mctx = {
            .wav_hashes   = scratch_hashes,
            .wav_cnt      = bctx.cnt,
            .matched_bits = matched_bits,
            .matched_cnt  = 0,
            .wdt_fn       = wdt_fn,
        };
        if (exfat_list_dir_entry(vol, &rec_dir, openfw_unsynced_cwx_mark_cb, &mctx) < 0) {
            return -1;
        }
        for (int i = 0; i < bctx.cnt; i++) {
            uint32_t word = (uint32_t)i >> 5;
            uint32_t bit  = 1u << ((uint32_t)i & 31u);
            if ((matched_bits[word] & bit) != 0u) {
                continue;
            }
            uint64_t h = scratch_hashes[i];
            int dup = 0;
            for (uint32_t u = 0u; u < unsynced; u++) {
                if (unsynced_stems[u] == h) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                unsynced_stems[unsynced++] = h;
                if (unsynced >= 99u) {
                    return 99;
                }
            }
        }
        if (rc != 1) {
            break;
        }
        wav_pos = bctx.next_pos;
    }
    return (int)unsynced;
}
