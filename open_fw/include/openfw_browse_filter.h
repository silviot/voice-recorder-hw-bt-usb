/*
 * File Browser Directory Filtering & Bounded Transitive WAV Discovery
 *
 * Keeps empty/nested-empty folder trees (e.g. stock firmware /DBROOT/ebook/,
 * LOST.DIR, or folders containing only unsupported files) out of the Files and
 * Books lists using a non-recursive worklist (safe with exfat.c's 2 KiB stack
 * buffer inside dir_walk).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_BROWSE_FILTER_H
#define OPENFW_BROWSE_FILTER_H

#include <stddef.h>
#include <stdint.h>
#include "openfw_fs.h"

#define OPENFW_BROWSE_WORKLIST_CAP 24u
#define OPENFW_BROWSE_MAX_VISITED  48u
#define OPENFW_BROWSE_MAX_DEPTH    4u

typedef void (*openfw_browse_wdt_fn_t)(void);

static inline size_t openfw_browse_strlen(const char *s)
{
    size_t n = 0u;
    if (!s) {
        return 0u;
    }
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static inline int openfw_browse_eq_ci(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) {
            return 0;
        }
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static inline int openfw_browse_starts_with_ci(const char *s, const char *prefix)
{
    if (!s || !prefix) {
        return 0;
    }
    while (*prefix != '\0') {
        char cs = *s++;
        char cp = *prefix++;
        if (cs == '\0') {
            return 0;
        }
        if (cs >= 'A' && cs <= 'Z') cs = (char)(cs + ('a' - 'A'));
        if (cp >= 'A' && cp <= 'Z') cp = (char)(cp + ('a' - 'A'));
        if (cs != cp) {
            return 0;
        }
    }
    return (*s == '\0' || *s == '/') ? 1 : 0;
}

static inline int openfw_browse_ends_with_ci(const char *name, const char *suffix)
{
    size_t nlen = openfw_browse_strlen(name);
    size_t slen = openfw_browse_strlen(suffix);
    if (slen == 0u || nlen < slen) {
        return 0;
    }
    return openfw_browse_eq_ci(name + (nlen - slen), suffix);
}

/* Returns 1 if parent/child fit strictly inside cap bytes (incl. NUL), else 0. */
static inline int openfw_browse_join_path(char *dst, int cap, const char *parent, const char *child)
{
    if (!dst || cap <= 1 || !child || child[0] == '\0') {
        if (dst && cap > 0) dst[0] = '\0';
        return 0;
    }
    int p = 0;
    if (!parent || parent[0] == '\0' || (parent[0] == '/' && parent[1] == '\0')) {
        if (p + 1 >= cap) {
            dst[0] = '\0';
            return 0;
        }
        dst[p++] = '/';
    } else {
        for (int i = 0; parent[i] != '\0'; i++) {
            if (p + 1 >= cap) {
                dst[0] = '\0';
                return 0;
            }
            dst[p++] = parent[i];
        }
        if (p > 0 && dst[p - 1] != '/') {
            if (p + 1 >= cap) {
                dst[0] = '\0';
                return 0;
            }
            dst[p++] = '/';
        }
    }
    for (int i = 0; child[i] != '\0'; i++) {
        if (p + 1 >= cap) {
            dst[0] = '\0';
            return 0;
        }
        dst[p++] = child[i];
    }
    dst[p] = '\0';
    return 1;
}

static inline int openfw_is_ignored_dir_name(const char *name)
{
    if (!name || name[0] == '\0' || name[0] == '.') {
        return 1;
    }
    if (openfw_browse_eq_ci(name, "System Volume Information") ||
        openfw_browse_eq_ci(name, "$RECYCLE.BIN") ||
        openfw_browse_eq_ci(name, "DBROOT") ||
        openfw_browse_eq_ci(name, "LOST.DIR")) {
        return 1;
    }
    return 0;
}

static inline int openfw_is_listable_wav_entry(const exfat_entry_t *e)
{
    return (e && !e->is_dir && e->name[0] != '.' && openfw_browse_ends_with_ci(e->name, ".wav")) ? 1 : 0;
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

static inline int openfw_browse_pass1_cb(const exfat_entry_t *entry, void *user)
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

static inline int openfw_browse_pass2_cb(const exfat_entry_t *entry, void *user)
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
static inline int openfw_dir_inspect_wavs(const exfat_vol_t *vol,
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

static inline int openfw_count_media_root_cb(const exfat_entry_t *entry, void *user)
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
static inline uint16_t openfw_count_media_root_wavs(const exfat_vol_t *vol,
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

#endif /* OPENFW_BROWSE_FILTER_H */
