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
#include "openfw_ui.h"

#define OPENFW_MENU_MAX_FILES    160
#define OPENFW_MENU_DIR_CAP      160
#define OPENFW_MENU_MAX_CWX      160
#define OPENFW_MENU_VISIBLE_ROWS 3
#define OPENFW_MUSIC_ALBUM_CAP   128
#define OPENFW_WAV_DEBOUNCE_MS   80u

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

static inline int openfw_is_m4a_name(const char *name)
{
    return (openfw_browse_ends_with_ci(name, ".m4a") ||
            openfw_browse_ends_with_ci(name, ".m4b")) ? 1 : 0;
}

static inline int openfw_is_playable_audio_name(const char *name)
{
    return (openfw_browse_ends_with_ci(name, ".wav") ||
            openfw_browse_ends_with_ci(name, ".mp3") ||
            openfw_is_m4a_name(name)) ? 1 : 0;
}

static inline int openfw_is_listable_wav_entry(const exfat_entry_t *e)
{
    if (!e || e->is_dir || e->name_lossy || e->name[0] == '.') {
        return 0;
    }
    if (openfw_browse_ends_with_ci(e->name, ".wav")) {
        return 1;
    }
    if (openfw_browse_ends_with_ci(e->name, ".mp3") && e->size >= 24ull && e->size < 0xFFFFFFFFull) {
        return 1;
    }
    if (openfw_is_m4a_name(e->name) && e->size >= 32ull && e->size < 0xFFFFFFFFull) {
        return 1;
    }
    return 0;
}

static inline uint32_t openfw_unprobed_duration_sec(const exfat_entry_t *e)
{
    if (!e || openfw_browse_ends_with_ci(e->name, ".mp3") || openfw_is_m4a_name(e->name)) {
        return 0u;
    }
    return (e->size > 44ull) ? ((uint32_t)(e->size - 44ull) / 32000u) : 0u;
}

static inline int openfw_dir_has_wav_sibling(const exfat_vol_t *vol,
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

static inline int openfw_mixed_dup_cb(const exfat_entry_t *entry, void *user)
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

static inline uint32_t openfw_dedup_mixed_audio_count(const exfat_vol_t *vol,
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

/* =========================================================================
 * M2 Shared Helpers: Compact wav_loc_t, Natural Sort, Safe Title Strip,
 * UTF-8 Copy, 2-Level Scanner, /record+/record-ns Merge, Navigation & Feistel
 * ========================================================================= */

typedef struct {
    uint32_t size;
    uint32_t valid_data_len;
    uint32_t cluster_and_flags; /* bit 31 = no_fat_chain; bits 0..30 = first_cluster */
} openfw_wav_loc_t;
_Static_assert(sizeof(openfw_wav_loc_t) == 12u, "openfw_wav_loc_t must be 12 bytes");

static inline int openfw_wav_loc_can_pack(const exfat_entry_t *e)
{
    return (e && e->size <= 0xFFFFFFFFULL && (e->first_cluster & 0x80000000u) == 0u) ? 1 : 0;
}

static inline void openfw_wav_loc_pack(openfw_wav_loc_t *dst, const exfat_entry_t *e)
{
    uint64_t vdl = (e->valid_data_len > 0xFFFFFFFFULL) ? 0xFFFFFFFFULL : e->valid_data_len;
    dst->size = (uint32_t)e->size;
    dst->valid_data_len = (uint32_t)vdl;
    dst->cluster_and_flags = (e->first_cluster & 0x7FFFFFFFu) | (e->no_fat_chain ? 0x80000000u : 0u);
}

static inline void openfw_wav_loc_to_exfat(const openfw_wav_loc_t *src, exfat_entry_t *dst)
{
    dst->size           = (uint64_t)src->size;
    dst->valid_data_len = (uint64_t)src->valid_data_len;
    dst->first_cluster  = src->cluster_and_flags & 0x7FFFFFFFu;
    dst->no_fat_chain   = (uint8_t)((src->cluster_and_flags >> 31) & 1u);
}

static inline char openfw_ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

/* Overflow-free natural case-insensitive comparison. */
static inline int openfw_str_natcmp_ci(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    int first_z_tie = 0;
    while (*a != '\0' || *b != '\0') {
        unsigned char ua = (unsigned char)*a;
        unsigned char ub = (unsigned char)*b;
        if (ua >= '0' && ua <= '9' && ub >= '0' && ub <= '9') {
            size_t za = 0u, zb = 0u;
            while (*a == '0') { za++; a++; }
            while (*b == '0') { zb++; b++; }
            size_t la = 0u, lb = 0u;
            while (a[la] >= '0' && a[la] <= '9') la++;
            while (b[lb] >= '0' && b[lb] <= '9') lb++;
            if (la != lb) {
                return (la < lb) ? -1 : 1;
            }
            for (size_t k = 0u; k < la; k++) {
                if (a[k] != b[k]) {
                    return (a[k] < b[k]) ? -1 : 1;
                }
            }
            if (first_z_tie == 0 && za != zb) {
                first_z_tie = (za > zb) ? -1 : 1;
            }
            a += la;
            b += lb;
            continue;
        }
        unsigned char ca = (unsigned char)openfw_ascii_lower((char)ua);
        unsigned char cb = (unsigned char)openfw_ascii_lower((char)ub);
        if (ca != cb) {
            return (ca < cb) ? -1 : 1;
        }
        if (*a == '\0' && *b == '\0') {
            break;
        }
        a++;
        b++;
    }
    return first_z_tie;
}

static inline int openfw_utf8_seq_len(const char *s, int rem)
{
    if (!s || rem <= 0 || s[0] == '\0') return 0;
    uint8_t c0 = (uint8_t)s[0];
    if (c0 < 0x80u) return 1;
    if ((c0 & 0xE0u) == 0xC0u) {
        return (rem >= 2 && ((uint8_t)s[1] & 0xC0u) == 0x80u) ? 2 : 0;
    }
    if ((c0 & 0xF0u) == 0xE0u) {
        return (rem >= 3 && ((uint8_t)s[1] & 0xC0u) == 0x80u &&
                ((uint8_t)s[2] & 0xC0u) == 0x80u) ? 3 : 0;
    }
    if ((c0 & 0xF8u) == 0xF0u) {
        return (rem >= 4 && ((uint8_t)s[1] & 0xC0u) == 0x80u &&
                ((uint8_t)s[2] & 0xC0u) == 0x80u && ((uint8_t)s[3] & 0xC0u) == 0x80u) ? 4 : 0;
    }
    return 0;
}

/* UTF-8 codepoint-safe copy: maps '_' -> ' ', collapses spaces, trims ends, never splits UTF-8. */
static inline void openfw_utf8_copy_clean(char *dst, int cap, const char *src, int max_bytes)
{
    if (!dst || cap <= 0) return;
    if (!src || max_bytes == 0) {
        dst[0] = '\0';
        return;
    }
    int slen = (int)openfw_browse_strlen(src);
    if (max_bytes > 0 && max_bytes < slen) {
        slen = max_bytes;
    }
    int out = 0;
    int i   = 0;
    while (i < slen && src[i] != '\0') {
        int clen = openfw_utf8_seq_len(&src[i], slen - i);
        if (clen <= 0) break;
        if (clen == 1) {
            char c = src[i];
            if (c == '_') c = ' ';
            if (c == ' ') {
                if (out == 0 || dst[out - 1] == ' ') {
                    i++;
                    continue;
                }
            }
            if (out + 1 >= cap) break;
            dst[out++] = c;
            i++;
        } else {
            if (out + clen >= cap) break;
            for (int b = 0; b < clen; b++) {
                dst[out++] = src[i + b];
            }
            i += clen;
        }
    }
    while (out > 0 && dst[out - 1] == ' ') {
        out--;
    }
    dst[out] = '\0';
}

static inline void openfw_utf8_copy_raw(char *dst, int cap, const char *src, int max_bytes)
{
    if (!dst || cap <= 0) return;
    if (!src || src[0] == '\0') {
        dst[0] = '\0';
        return;
    }
    int slen = (int)openfw_browse_strlen(src);
    if (max_bytes >= 0 && max_bytes < slen) {
        slen = max_bytes;
    }
    int out = 0;
    int i   = 0;
    while (i < slen && src[i] != '\0') {
        int clen = openfw_utf8_seq_len(&src[i], slen - i);
        if (clen <= 0 || out + clen >= cap) break;
        for (int b = 0; b < clen; b++) {
            dst[out++] = src[i + b];
        }
        i += clen;
    }
    dst[out] = '\0';
}

static inline void openfw_format_browse_title(char *dst, int cap, const char *path)
{
    if (!dst || cap <= 0) return;
    if (!path || path[0] == '\0') {
        dst[0] = '\0';
        return;
    }
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' && p[1] != '\0') {
            base = p + 1;
        }
    }
    openfw_utf8_copy_clean(dst, cap, base, -1);
    if (dst[0] == '\0') {
        openfw_utf8_copy_raw(dst, cap, base, -1);
    }
}

static inline int openfw_stem_len(const char *name)
{
    int len = (int)openfw_browse_strlen(name);
    if (len >= 4 && openfw_is_playable_audio_name(name)) {
        len -= 4;
    }
    return len;
}

static inline void openfw_format_entry_title(char *dst, int cap, const ui_file_entry_t *e)
{
    if (!dst || cap <= 0) return;
    if (!e) {
        dst[0] = '\0';
        return;
    }
    int len  = (int)openfw_browse_strlen(e->filename);
    int off  = (int)e->title_off;
    if (off < 0 || off >= len) off = 0;
    int stem = openfw_stem_len(e->filename);
    int rem  = (stem > off) ? (stem - off) : 0;
    if (rem <= 0) {
        off = 0;
        rem = stem;
    }
    openfw_utf8_copy_clean(dst, cap, &e->filename[off], rem);
    if (dst[0] == '\0' && stem > 0) {
        openfw_utf8_copy_raw(dst, cap, e->filename, stem);
    }
}

static inline int openfw_is_sep_byte(char c)
{
    return (c == ' ' || c == '_' || c == '-' || c == '.' || c == ')' || c == ':') ? 1 : 0;
}

static inline int openfw_has_letter_in_range(const char *s, int start, int end)
{
    for (int i = start; i < end && s[i] != '\0'; i++) {
        uint8_t c = (uint8_t)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80u) {
            return 1;
        }
    }
    return 0;
}

static inline int openfw_match_leading_num(const char *s, int start, int end)
{
    int p = start;
    int digits = 0;
    while (p < end && s[p] >= '0' && s[p] <= '9') {
        digits++;
        p++;
        if (digits > 4) return start;
    }
    if (digits == 0 || p >= end) {
        return start;
    }
    int has_sep = 0;
    while (p < end) {
        if (openfw_is_sep_byte(s[p])) {
            has_sep = 1;
            p++;
        } else if (p + 1 < end && (uint8_t)s[p] == 0xC2u && (uint8_t)s[p + 1] == 0xB7u) {
            has_sep = 1;
            p += 2;
        } else {
            break;
        }
    }
    return (has_sep && p > start) ? p : start;
}

static inline char openfw_norm_char(char c)
{
    if (c == '_') return ' ';
    return openfw_ascii_lower(c);
}

static inline int openfw_norm_range_eq(const char *a, int a0, int a1, const char *b, int b0, int b1)
{
    int ia = a0, ib = b0;
    while (ia < a1 && openfw_norm_char(a[ia]) == ' ') ia++;
    while (ib < b1 && openfw_norm_char(b[ib]) == ' ') ib++;
    while (ia < a1 && ib < b1) {
        char ca = openfw_norm_char(a[ia]);
        char cb = openfw_norm_char(b[ib]);
        if (ca != cb) return 0;
        ia++;
        ib++;
        if (ca == ' ') {
            while (ia < a1 && openfw_norm_char(a[ia]) == ' ') ia++;
            while (ib < b1 && openfw_norm_char(b[ib]) == ' ') ib++;
        }
    }
    while (ia < a1 && openfw_norm_char(a[ia]) == ' ') ia++;
    while (ib < b1 && openfw_norm_char(b[ib]) == ' ') ib++;
    return (ia == a1 && ib == b1) ? 1 : 0;
}

static inline int openfw_parent_prefix_end(const char *raw, int start, int end, const char *parent_name)
{
    if (!parent_name || parent_name[0] == '\0') return start;
    int plen = (int)openfw_browse_strlen(parent_name);
    int ir = start, ip = 0;
    while (ip < plen && openfw_norm_char(parent_name[ip]) == ' ') ip++;
    while (ir < end && openfw_norm_char(raw[ir]) == ' ') ir++;
    while (ip < plen) {
        if (ir >= end) return start;
        char cp = openfw_norm_char(parent_name[ip]);
        char cr = openfw_norm_char(raw[ir]);
        if (cp != cr) return start;
        ip++;
        ir++;
        if (cp == ' ') {
            while (ip < plen && openfw_norm_char(parent_name[ip]) == ' ') ip++;
            while (ir < end && openfw_norm_char(raw[ir]) == ' ') ir++;
        }
    }
    if (ir >= end) return start;
    int sep_start = ir;
    while (ir < end) {
        if (openfw_is_sep_byte(raw[ir])) {
            ir++;
        } else if (ir + 1 < end && (uint8_t)raw[ir] == 0xC2u && (uint8_t)raw[ir + 1] == 0xB7u) {
            ir += 2;
        } else {
            break;
        }
    }
    return (ir > sep_start) ? ir : start;
}

static inline int openfw_explicit_delim_end(const char *s, int start, int pos, int end)
{
    /* Match explicit delimiter ending right before pos: " - ", ": ", " · " (or "_-_", etc.) */
    if (pos >= start + 3 &&
        openfw_norm_char(s[pos - 3]) == ' ' &&
        s[pos - 2] == '-' &&
        openfw_norm_char(s[pos - 1]) == ' ') {
        return pos;
    }
    if (pos >= start + 2 &&
        s[pos - 2] == ':' &&
        openfw_norm_char(s[pos - 1]) == ' ') {
        return pos;
    }
    if (pos >= start + 4 &&
        openfw_norm_char(s[pos - 4]) == ' ' &&
        (uint8_t)s[pos - 3] == 0xC2u && (uint8_t)s[pos - 2] == 0xB7u &&
        openfw_norm_char(s[pos - 1]) == ' ') {
        return pos;
    }
    (void)end;
    return start;
}

static inline void openfw_compute_title_strips(ui_file_entry_t *entries, int count, const char *parent_name)
{
    if (!entries || count <= 0) return;
    int track_idx[OPENFW_MENU_MAX_FILES];
    int stem_end[OPENFW_MENU_MAX_FILES];
    int offs[OPENFW_MENU_MAX_FILES];
    int nt = 0;

    for (int i = 0; i < count && nt < OPENFW_MENU_MAX_FILES; i++) {
        entries[i].title_off = 0u;
        entries[i].strip_num = 0u;
        if (!entries[i].is_dir && !entries[i].is_header && entries[i].mark != UI_MARK_SHUFFLE) {
            track_idx[nt] = i;
            stem_end[nt]  = openfw_stem_len(entries[i].filename);
            offs[nt]      = 0;
            nt++;
        }
    }
    if (nt <= 0) return;

    /* Pass 1: safe pre-number common prefix (N >= 2) */
    if (nt >= 2) {
        int cp_len = 0;
        int min_rem = stem_end[0] - offs[0];
        for (int t = 1; t < nt; t++) {
            int rem = stem_end[t] - offs[t];
            if (rem < min_rem) min_rem = rem;
        }
        const char *ref = entries[track_idx[0]].filename;
        while (cp_len < min_rem) {
            int clen = openfw_utf8_seq_len(&ref[offs[0] + cp_len], min_rem - cp_len);
            if (clen <= 0 || cp_len + clen > min_rem) break;
            int all_eq = 1;
            for (int t = 1; t < nt; t++) {
                const char *cur = entries[track_idx[t]].filename;
                for (int b = 0; b < clen; b++) {
                    char ca = (clen == 1) ? openfw_norm_char(ref[offs[0] + cp_len]) : ref[offs[0] + cp_len + b];
                    char cb = (clen == 1) ? openfw_norm_char(cur[offs[t] + cp_len]) : cur[offs[t] + cp_len + b];
                    if (ca != cb) { all_eq = 0; break; }
                }
                if (!all_eq) break;
            }
            if (!all_eq) break;
            cp_len += clen;
        }

        int chosen_add = 0;
        /* Check <ParentName> match first, then explicit delimiter, then pre-number separator */
        int p0 = openfw_parent_prefix_end(ref, offs[0], stem_end[0], parent_name);
        if (p0 > offs[0] && p0 - offs[0] <= cp_len) {
            int ok = 1;
            for (int t = 0; t < nt; t++) {
                int cand = offs[t] + (p0 - offs[0]);
                if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                    ok = 0; break;
                }
            }
            if (ok) chosen_add = p0 - offs[0];
        }
        if (chosen_add == 0 && cp_len > 0) {
            /* Walk backwards over codepoint-aligned prefixes within [1..cp_len] */
            for (int endp = cp_len; endp >= 2; endp--) {
                if (((uint8_t)ref[offs[0] + endp] & 0xC0u) == 0x80u && endp < cp_len) continue;
                int is_delim = (openfw_explicit_delim_end(ref, offs[0], offs[0] + endp, stem_end[0]) > offs[0]);
                int is_before_num = 0;
                if (!is_delim && openfw_is_sep_byte(ref[offs[0] + endp - 1])) {
                    is_before_num = 1;
                    for (int t = 0; t < nt; t++) {
                        const char *fn = entries[track_idx[t]].filename;
                        int ne = openfw_match_leading_num(fn, offs[t] + endp, stem_end[t]);
                        if (ne == offs[t] + endp || ne >= stem_end[t] ||
                            !openfw_has_letter_in_range(fn, ne, stem_end[t])) {
                            is_before_num = 0;
                            break;
                        }
                    }
                }
                if (is_delim || is_before_num) {
                    int ok = 1;
                    for (int t = 0; t < nt; t++) {
                        int cand = offs[t] + endp;
                        if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                            ok = 0; break;
                        }
                    }
                    if (ok) {
                        chosen_add = endp;
                        break;
                    }
                }
            }
        }
        if (chosen_add > 0) {
            for (int t = 0; t < nt; t++) {
                offs[t] += chosen_add;
            }
        }
    }

    /* Pass 2: Leading number strip with per-row non-empty, non-bare-digit, and pairwise-uniqueness guards */
    {
        int num_end[OPENFW_MENU_MAX_FILES];
        uint32_t kill_bits[(OPENFW_MENU_MAX_FILES + 31) / 32];
        for (size_t z = 0u; z < sizeof(kill_bits) / sizeof(kill_bits[0]); z++) {
            kill_bits[z] = 0u;
        }
        for (int t = 0; t < nt; t++) {
            const char *fn = entries[track_idx[t]].filename;
            num_end[t] = openfw_match_leading_num(fn, offs[t], stem_end[t]);
            int row_ok = (num_end[t] > offs[t] &&
                          num_end[t] < stem_end[t] &&
                          openfw_has_letter_in_range(fn, num_end[t], stem_end[t])) ? 1 : 0;
            entries[track_idx[t]].strip_num = (uint8_t)row_ok;
        }
        for (int i = 0; i < nt; i++) {
            for (int j = i + 1; j < nt; j++) {
                if (!entries[track_idx[i]].strip_num && !entries[track_idx[j]].strip_num) {
                    continue;
                }
                int si = entries[track_idx[i]].strip_num ? num_end[i] : offs[i];
                int sj = entries[track_idx[j]].strip_num ? num_end[j] : offs[j];
                if (openfw_norm_range_eq(entries[track_idx[i]].filename, si, stem_end[i],
                                         entries[track_idx[j]].filename, sj, stem_end[j])) {
                    kill_bits[i >> 5] |= (1u << (i & 31));
                    kill_bits[j >> 5] |= (1u << (j & 31));
                }
            }
        }
        for (int t = 0; t < nt; t++) {
            if (entries[track_idx[t]].strip_num &&
                !(kill_bits[t >> 5] & (1u << (t & 31)))) {
                offs[t] = num_end[t];
            } else {
                entries[track_idx[t]].strip_num = 0u;
            }
        }
    }

    /* Pass 3: Post-number common prefix (N >= 2, explicit delimiter or <ParentName> only) */
    if (nt >= 2) {
        int cp_len = 0;
        int min_rem = stem_end[0] - offs[0];
        for (int t = 1; t < nt; t++) {
            int rem = stem_end[t] - offs[t];
            if (rem < min_rem) min_rem = rem;
        }
        const char *ref = entries[track_idx[0]].filename;
        while (cp_len < min_rem) {
            int clen = openfw_utf8_seq_len(&ref[offs[0] + cp_len], min_rem - cp_len);
            if (clen <= 0 || cp_len + clen > min_rem) break;
            int all_eq = 1;
            for (int t = 1; t < nt; t++) {
                const char *cur = entries[track_idx[t]].filename;
                for (int b = 0; b < clen; b++) {
                    char ca = (clen == 1) ? openfw_norm_char(ref[offs[0] + cp_len]) : ref[offs[0] + cp_len + b];
                    char cb = (clen == 1) ? openfw_norm_char(cur[offs[t] + cp_len]) : cur[offs[t] + cp_len + b];
                    if (ca != cb) { all_eq = 0; break; }
                }
                if (!all_eq) break;
            }
            if (!all_eq) break;
            cp_len += clen;
        }

        int chosen_add = 0;
        int p0 = openfw_parent_prefix_end(ref, offs[0], stem_end[0], parent_name);
        if (p0 > offs[0] && p0 - offs[0] <= cp_len) {
            int ok = 1;
            for (int t = 0; t < nt; t++) {
                int cand = offs[t] + (p0 - offs[0]);
                if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                    ok = 0; break;
                }
            }
            if (ok) chosen_add = p0 - offs[0];
        }
        if (chosen_add == 0 && cp_len > 0) {
            for (int endp = cp_len; endp >= 2; endp--) {
                if (((uint8_t)ref[offs[0] + endp] & 0xC0u) == 0x80u && endp < cp_len) continue;
                if (openfw_explicit_delim_end(ref, offs[0], offs[0] + endp, stem_end[0]) > offs[0]) {
                    int ok = 1;
                    for (int t = 0; t < nt; t++) {
                        int cand = offs[t] + endp;
                        if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                            ok = 0; break;
                        }
                    }
                    if (ok) {
                        chosen_add = endp;
                        break;
                    }
                }
            }
        }
        if (chosen_add > 0) {
            for (int t = 0; t < nt; t++) {
                offs[t] += chosen_add;
            }
        }
    }

    for (int t = 0; t < nt; t++) {
        entries[track_idx[t]].title_off = (offs[t] > 255) ? 255u : (uint8_t)offs[t];
    }
}

/* =========================================================================
 * O(1) Entry Directory Reconstruction & Timestamp Comparison
 * ========================================================================= */
static inline void openfw_entry_dir(const ui_file_entry_t *items, int file_count,
                                    const char *browse_dir, const char *browse_root,
                                    int idx, char *out, int cap)
{
    if (!out || cap <= 0) return;
    char buf[OPENFW_MENU_DIR_CAP];
    buf[0] = '\0';
    if (items && idx >= 0 && idx < file_count) {
        const ui_file_entry_t *e = &items[idx];
        if (!e->is_header && e->mark != UI_MARK_SHUFFLE) {
            if (!browse_dir || browse_dir[0] == '\0') {
                const char *rec = e->in_record_dir ? "/record" : "/record-ns";
                int p = 0;
                while (rec[p] != '\0' && p + 1 < (int)sizeof(buf)) { buf[p] = rec[p]; p++; }
                buf[p] = '\0';
            } else if (browse_root && browse_root[0] != '\0' && openfw_browse_eq_ci(browse_dir, browse_root)) {
                if (e->loose_root || !e->is_dir) {
                    int p = 0;
                    while (browse_dir[p] != '\0' && p + 1 < (int)sizeof(buf)) { buf[p] = browse_dir[p]; p++; }
                    buf[p] = '\0';
                } else if (e->parent_hdr_idx == 0xFFu) {
                    (void)openfw_browse_join_path(buf, (int)sizeof(buf), browse_root, e->filename);
                } else {
                    uint8_t h = e->parent_hdr_idx;
                    if ((int)h < file_count && items[h].is_header) {
                        char tmp[OPENFW_MENU_DIR_CAP];
                        if (openfw_browse_join_path(tmp, (int)sizeof(tmp), browse_root, items[h].filename)) {
                            (void)openfw_browse_join_path(buf, (int)sizeof(buf), tmp, e->filename);
                        }
                    }
                }
            } else {
                int p = 0;
                while (browse_dir[p] != '\0' && p + 1 < (int)sizeof(buf)) { buf[p] = browse_dir[p]; p++; }
                buf[p] = '\0';
            }
        }
    }
    int p = 0;
    while (buf[p] != '\0' && p + 1 < cap) { out[p] = buf[p]; p++; }
    out[p] = '\0';
}

static inline int openfw_dt_cmp(const rtc_datetime_t *a, const rtc_datetime_t *b)
{
    if (a->year   != b->year)   return (a->year   < b->year)   ? -1 : 1;
    if (a->month  != b->month)  return (a->month  < b->month)  ? -1 : 1;
    if (a->day    != b->day)    return (a->day    < b->day)    ? -1 : 1;
    if (a->hour   != b->hour)   return (a->hour   < b->hour)   ? -1 : 1;
    if (a->minute != b->minute) return (a->minute < b->minute) ? -1 : 1;
    if (a->second != b->second) return (a->second < b->second) ? -1 : 1;
    return 0;
}

static inline int openfw_files_entry_cmp_desc(const ui_file_entry_t *a, const ui_file_entry_t *b)
{
    int dc = openfw_dt_cmp(&a->dt, &b->dt);
    if (dc != 0) return (dc > 0) ? -1 : 1;
    int nc = openfw_str_natcmp_ci(b->filename, a->filename);
    if (nc != 0) return nc;
    if (a->in_record_dir != b->in_record_dir) {
        return (a->in_record_dir > b->in_record_dir) ? -1 : 1;
    }
    return 0;
}

static inline uint64_t openfw_hash_dir_stem_ci(const char *dir, const char *name)
{
    uint64_t h = 14695981039346656037ULL;
    if (dir) {
        for (const char *p = dir; *p != '\0'; p++) {
            uint8_t c = (uint8_t)openfw_ascii_lower(*p);
            h ^= c;
            h *= 1099511628211ULL;
        }
    }
    h ^= 0xFFu;
    h *= 1099511628211ULL;
    int len = (int)openfw_browse_strlen(name);
    int stem_len = (len >= 4) ? (len - 4) : len;
    for (int i = 0; i < stem_len; i++) {
        uint8_t c = (uint8_t)openfw_ascii_lower(name[i]);
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

static inline int openfw_stem_eq_ci(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    int la = (int)openfw_browse_strlen(a);
    int lb = (int)openfw_browse_strlen(b);
    int sa = (la >= 4) ? (la - 4) : la;
    int sb = (lb >= 4) ? (lb - 4) : lb;
    if (sa != sb) {
        return 0;
    }
    for (int i = 0; i < sa; i++) {
        if (openfw_ascii_lower(a[i]) != openfw_ascii_lower(b[i])) {
            return 0;
        }
    }
    return 1;
}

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

static inline int openfw_cwx_match_cb(const exfat_entry_t *entry, void *user)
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

static inline void openfw_match_dir_cwx(const exfat_vol_t *vol,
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

static inline rtc_datetime_t openfw_dos_to_rtc(uint32_t stamp)
{
    rtc_datetime_t dt = {
        .year    = (uint16_t)(1980u + (stamp >> 25)),
        .month   = (uint8_t)((stamp >> 21) & 15u),
        .day     = (uint8_t)((stamp >> 16) & 31u),
        .hour    = (uint8_t)((stamp >> 11) & 31u),
        .minute  = (uint8_t)((stamp >> 5) & 63u),
        .second  = (uint8_t)((stamp & 31u) * 2u),
        .weekday = 0u,
    };
    if (dt.month < 1u || dt.month > 12u || dt.day < 1u || dt.day > 31u ||
        dt.hour > 23u || dt.minute > 59u || dt.second > 59u) {
        return (rtc_datetime_t){0};
    }
    return dt;
}

static inline rtc_datetime_t openfw_entry_datetime(const exfat_entry_t *entry)
{
    rtc_datetime_t modified = openfw_dos_to_rtc(entry->modified_timestamp);
    return modified.year ? modified : openfw_dos_to_rtc(entry->created_timestamp);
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

static inline int openfw_merged_find_worst(const ui_file_entry_t *items, int count)
{
    int worst = 0;
    for (int i = 1; i < count; i++) {
        if (openfw_files_entry_cmp_desc(&items[i], &items[worst]) > 0) {
            worst = i;
        }
    }
    return worst;
}

static inline int openfw_merged_files_cb(const exfat_entry_t *entry, void *user)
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
            openfw_stem_eq_ci(ctx->items[k].filename, entry->name)) {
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

static inline int openfw_scan_merged_files(const exfat_vol_t *vol,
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
 * 2-Level Iterative Library Scanner (/audiobooks & /music)
 * ========================================================================= */
typedef int (*openfw_book_summary_fn_t)(const exfat_vol_t *vol, const char *dir,
                                        uint16_t *total_ch, uint16_t *done_ch, uint16_t *cur_ch);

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

static inline int openfw_dir_batch_cb(const exfat_entry_t *entry, const exfat_dir_pos_t *next, void *user)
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

typedef struct {
    uint32_t               wavs;
    uint8_t                has_apmem;
    openfw_browse_wdt_fn_t wdt_fn;
    uint32_t               mp3s;
} openfw_leaf_count_ctx_t;

static inline int openfw_leaf_count_cb(const exfat_entry_t *entry, void *user)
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

static inline int openfw_scan_library_stats(const exfat_vol_t *vol,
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

static inline void openfw_reverse_items_locs(ui_file_entry_t *items, openfw_wav_loc_t *locs, int lo, int hi)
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
static inline void openfw_rotate_items_locs(ui_file_entry_t *items, openfw_wav_loc_t *locs, int lo, int mid, int hi)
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

static inline int openfw_collect_root_loose_cb(const exfat_entry_t *entry, void *user)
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
                    openfw_stem_eq_ci(ctx->items[k].filename, entry->name)) {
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

static inline int openfw_scan_library_root(const exfat_vol_t *vol,
                                           const char *root_dir,
                                           int is_music,
                                           ui_file_entry_t *items,
                                           openfw_wav_loc_t *locs,
                                           int max_items,
                                           uint16_t music_total_tracks,
                                           openfw_book_summary_fn_t book_sum_fn,
                                           openfw_browse_wdt_fn_t wdt_fn)
{
    if (!vol || !root_dir || !items || max_items <= 0) return 0;
    exfat_entry_t root_ent;
    if (exfat_find_path(vol, root_dir, &root_ent) != 0 || !root_ent.is_dir) {
        return 0;
    }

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
            int      hdr_idx   = -1;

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
    if (loose_wavs > 0u && count < max_items) {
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

/* =========================================================================
 * Universal List Navigation, Header-First Framing & 80 ms WAV Debounce
 * ========================================================================= */
static inline int openfw_list_step_item(const ui_file_entry_t *items, int count, int sel, int dir)
{
    if (!items || count <= 0) return 0;
    if (sel < 0) sel = 0;
    if (sel >= count) sel = count - 1;
    int step = (dir < 0) ? -1 : 1;
    int cand = sel + step;
    while (cand >= 0 && cand < count && items[cand].is_header) {
        cand += step;
    }
    if (cand >= 0 && cand < count && !items[cand].is_header) {
        return cand;
    }
    return sel;
}

static inline int openfw_list_jump_fast(const ui_file_entry_t *items, int count, int sel, int dir, int is_grouped)
{
    if (!items || count <= 0) return 0;
    if (sel < 0) sel = 0;
    if (sel >= count) sel = count - 1;

    if (!is_grouped) {
        int cand = sel + ((dir < 0) ? -5 : 5);
        if (cand < 0) cand = 0;
        if (cand >= count) cand = count - 1;
        if (items[cand].is_header) {
            int alt = openfw_list_step_item(items, count, cand, dir);
            if (!items[alt].is_header) return alt;
        }
        return cand;
    }

    if (dir < 0) {
        /* VOL+ Up: previous Author/Artist group, or Shuffle all at index 0 */
        int cur_hdr = sel;
        while (cur_hdr >= 0 && !items[cur_hdr].is_header) {
            cur_hdr--;
        }
        if (cur_hdr < 0) {
            return (items[0].mark == UI_MARK_SHUFFLE) ? 0 : sel;
        }
        int prev_hdr = cur_hdr - 1;
        while (prev_hdr >= 0 && !items[prev_hdr].is_header) {
            prev_hdr--;
        }
        if (prev_hdr >= 0 && prev_hdr + 1 < count && !items[prev_hdr + 1].is_header) {
            return prev_hdr + 1;
        }
        if (items[0].mark == UI_MARK_SHUFFLE) {
            return 0;
        }
        if (cur_hdr + 1 < count && !items[cur_hdr + 1].is_header) {
            return cur_hdr + 1;
        }
        return sel;
    }

    /* VOL- Down: next Author/Artist group's first item */
    for (int i = sel + 1; i < count; i++) {
        if (items[i].is_header) {
            for (int j = i + 1; j < count; j++) {
                if (!items[j].is_header) return j;
            }
        }
    }
    return sel;
}

static inline int openfw_list_frame_sel(const ui_file_entry_t *items, int count, int sel,
                                        int cur_scroll, int visible_rows, int header_first)
{
    if (count <= 0 || visible_rows <= 0) return 0;
    if (sel < 0) sel = 0;
    if (sel >= count) sel = count - 1;
    int max_scroll = (count > visible_rows) ? (count - visible_rows) : 0;
    int scroll = cur_scroll;

    if (items && header_first && sel > 0 && items[sel - 1].is_header) {
        scroll = sel - 1;
    } else {
        if (scroll < 0) scroll = 0;
        if (sel < scroll) {
            scroll = (items && sel > 0 && items[sel - 1].is_header) ? (sel - 1) : sel;
        } else if (sel >= scroll + visible_rows) {
            scroll = sel - (visible_rows - 1);
        }
    }
    int lim = max_scroll;
    if (items && header_first && sel > 0 && items[sel - 1].is_header) {
        int hf_lim = (count > 2) ? (count - 2) : 0;
        if (hf_lim > lim) lim = hf_lim;
    }
    if (scroll > lim) scroll = lim;
    if (scroll < 0) scroll = 0;
    if (sel < scroll) scroll = sel;
    if (sel >= scroll + visible_rows) scroll = sel - (visible_rows - 1);
    return scroll;
}

static inline void openfw_list_sel_counts(const ui_file_entry_t *items, int count, int sel,
                                          int *out_ord, int *out_total)
{
    if (out_ord) *out_ord = 0;
    if (out_total) *out_total = 0;
    if (!items || count <= 0) return;
    int total = 0;
    int ord   = 0;
    for (int i = 0; i < count; i++) {
        if (!items[i].is_header) {
            total++;
            if (i == sel) {
                ord = total;
            }
        }
    }
    if (ord == 0 && total > 0) ord = 1;
    if (out_ord) *out_ord = ord;
    if (out_total) *out_total = total;
}

static inline int openfw_wav_probe_due(int pending, uint32_t now_ms, uint32_t deadline_ms)
{
    return (pending && (int32_t)(now_ms - deadline_ms) >= 0) ? 1 : 0;
}

/* =========================================================================
 * 12-Byte Cycle-Walking Feistel Shuffle Engine
 * ========================================================================= */
typedef struct {
    uint32_t seed;
    uint16_t total_n;
    uint16_t cursor;
    uint16_t cur_album;
    uint16_t cur_track;
} music_shuffle_t;
_Static_assert(sizeof(music_shuffle_t) == 12u, "music_shuffle_t must be 12 bytes");

static inline uint32_t openfw_feistel_round_fn(uint32_t r, uint32_t rnd, uint32_t seed, uint32_t mask)
{
    uint32_t x = r ^ (seed + rnd * 0x9E3779B9u);
    x ^= x >> 16;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    x *= 0xC2B2AE35u;
    x ^= x >> 16;
    return x & mask;
}

static inline uint16_t openfw_feistel_permute(uint16_t x, uint16_t n, uint32_t seed)
{
    if (n <= 1u) return 0u;
    uint32_t half_bits = 1u;
    while ((1u << (half_bits * 2u)) < (uint32_t)n) {
        half_bits++;
    }
    uint32_t mask = (1u << half_bits) - 1u;
    uint32_t v = (uint32_t)x;
    do {
        uint32_t l = v >> half_bits;
        uint32_t r = v & mask;
        for (uint32_t rnd = 0u; rnd < 4u; rnd++) {
            uint32_t nr = l ^ openfw_feistel_round_fn(r, rnd, seed, mask);
            l = r;
            r = nr;
        }
        v = (l << half_bits) | r;
    } while (v >= (uint32_t)n);
    return (uint16_t)v;
}

static inline uint32_t openfw_shuffle_next_seed(uint32_t seed)
{
    uint32_t s = seed * 1664525u + 1013904223u;
    return s ? s : 1u;
}

static inline void openfw_shuffle_init(music_shuffle_t *sh, uint16_t total_n, uint32_t seed)
{
    if (!sh) return;
    sh->seed      = seed ? seed : 0xA5A55A5Au;
    sh->total_n   = total_n;
    sh->cursor    = 0u;
    sh->cur_album = 0u;
    sh->cur_track = 0u;
}

static inline uint16_t openfw_shuffle_current(const music_shuffle_t *sh)
{
    if (!sh || sh->total_n == 0u) return 0u;
    return openfw_feistel_permute(sh->cursor, sh->total_n, sh->seed);
}

static inline void openfw_shuffle_next(music_shuffle_t *sh)
{
    if (!sh || sh->total_n == 0u) return;
    if ((uint32_t)sh->cursor + 1u < (uint32_t)sh->total_n) {
        sh->cursor++;
    } else {
        sh->cursor = 0u;
        sh->seed   = openfw_shuffle_next_seed(sh->seed);
    }
}

static inline int openfw_shuffle_prev(music_shuffle_t *sh)
{
    if (!sh || sh->total_n == 0u || sh->cursor == 0u) return 0;
    sh->cursor--;
    return 1;
}

static inline int openfw_shuffle_resolve_album(const uint16_t *album_n, uint16_t album_cnt,
                                               uint16_t global_idx,
                                               uint16_t *out_album, uint16_t *out_track)
{
    if (!album_n || album_cnt == 0u) return 0;
    uint32_t rem = global_idx;
    for (uint16_t a = 0u; a < album_cnt; a++) {
        if (rem < (uint32_t)album_n[a]) {
            if (out_album) *out_album = a;
            if (out_track) *out_track = (uint16_t)rem;
            return 1;
        }
        rem -= album_n[a];
    }
    return 0;
}

static inline uint16_t openfw_shuffle_indexed_total(const uint16_t *album_n, uint16_t album_cnt)
{
    if (!album_n || album_cnt == 0u) return 0u;
    uint32_t sum = 0u;
    for (uint16_t i = 0u; i < album_cnt; i++) {
        sum += (uint32_t)album_n[i];
    }
    return (sum > 0xFFFFu) ? 0xFFFFu : (uint16_t)sum;
}

static inline void openfw_shuffle_copy_str(char *dst, int cap, const char *src)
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

static inline int openfw_shuffle_resolve_overflow(const exfat_vol_t *vol,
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

/*
 * Resolve which chapter index to focus upon entering a book/autoplay folder:
 * 1. Explicit non-DONE focus_name (preserves user's backed-out cursor & auto-next).
 * 2. Book summary cur_chapter_1based ONLY when that chapter has mark == UI_MARK_PLAY
 *    (fixes T3-02 while preserving T1-F04-05 when upcoming chapters are UI_MARK_NONE).
 * 3. When focus_name matched a stale UI_MARK_DONE chapter: first UI_MARK_PLAY chapter,
 *    else non-DONE loc_filename, else focus_idx.
 * 4. When focus_name is absent/deleted: non-DONE loc_filename, else first UI_MARK_PLAY,
 *    else loc_filename, else first chapter (0).
 */
static inline int openfw_resolve_book_entry_focus(const ui_file_entry_t *items,
                                                  int count,
                                                  const char *focus_name,
                                                  uint16_t cur_chapter_1based,
                                                  const char *loc_filename)
{
    if (!items || count <= 0) {
        return 0;
    }
    int first_chap      = -1;
    int focus_idx       = -1;
    int focus_stem_idx  = -1;
    int sum_idx         = -1;
    int loc_idx         = -1;
    int loc_stem_idx    = -1;
    int first_play_idx  = -1;
    uint16_t chap_num   = 0u;

    for (int i = 0; i < count; i++) {
        if (items[i].is_dir || items[i].is_header || items[i].mark == UI_MARK_SHUFFLE) {
            continue;
        }
        chap_num++;
        if (first_chap < 0) {
            first_chap = i;
        }
        if (focus_name && focus_name[0] != '\0') {
            if (focus_idx < 0 && openfw_browse_eq_ci(items[i].filename, focus_name)) {
                focus_idx = i;
            } else if (focus_stem_idx < 0 &&
                       openfw_is_playable_audio_name(items[i].filename) &&
                       openfw_is_playable_audio_name(focus_name) &&
                       openfw_stem_eq_ci(items[i].filename, focus_name)) {
                focus_stem_idx = i;
            }
        }
        if (sum_idx < 0 && cur_chapter_1based >= 1u && chap_num == cur_chapter_1based) {
            sum_idx = i;
        }
        if (loc_filename && loc_filename[0] != '\0') {
            if (loc_idx < 0 && openfw_browse_eq_ci(items[i].filename, loc_filename)) {
                loc_idx = i;
            } else if (loc_stem_idx < 0 &&
                       openfw_is_playable_audio_name(items[i].filename) &&
                       openfw_is_playable_audio_name(loc_filename) &&
                       openfw_stem_eq_ci(items[i].filename, loc_filename)) {
                loc_stem_idx = i;
            }
        }
        if (first_play_idx < 0 && items[i].mark == UI_MARK_PLAY) {
            first_play_idx = i;
        }
    }
    if (focus_idx < 0) focus_idx = focus_stem_idx;
    if (loc_idx < 0)   loc_idx   = loc_stem_idx;

    if (first_chap < 0) {
        return 0;
    }
    if (focus_idx >= 0 && items[focus_idx].mark != UI_MARK_DONE) {
        return focus_idx;
    }
    if (sum_idx >= 0 && items[sum_idx].mark == UI_MARK_PLAY) {
        return sum_idx;
    }
    if (focus_idx >= 0) {
        if (first_play_idx >= 0) {
            return first_play_idx;
        }
        if (loc_idx >= 0 && items[loc_idx].mark != UI_MARK_DONE) {
            return loc_idx;
        }
        return focus_idx;
    }
    if (loc_idx >= 0 && items[loc_idx].mark != UI_MARK_DONE) {
        return loc_idx;
    }
    if (first_play_idx >= 0) {
        return first_play_idx;
    }
    if (loc_idx >= 0) {
        return loc_idx;
    }
    return first_chap;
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

static inline int openfw_unsynced_p1_cb(const exfat_entry_t *entry, void *user)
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

static inline int openfw_unsynced_fast_cb(const exfat_entry_t *entry, void *user)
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

static inline int openfw_unsynced_wav_batch_cb(const exfat_entry_t *entry,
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

static inline int openfw_unsynced_cwx_mark_cb(const exfat_entry_t *entry, void *user)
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

static inline int openfw_has_record_cb(const exfat_entry_t *entry, void *user)
{
    openfw_has_record_ctx_t *ctx = (openfw_has_record_ctx_t *)user;
    if (entry && entry->is_dir && openfw_browse_eq_ci(entry->name, "record")) {
        ctx->has_record_dir = 1;
        return 1;
    }
    return 0;
}

/* Returns 0..99 unsynced WAV count under /record, or -1 on storage/read error. */
static inline int openfw_count_record_unsynced(const exfat_vol_t *vol,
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

static inline int openfw_entry_matches_identity(const exfat_entry_t *disk_ent,
                                                const ui_file_entry_t *ui_ent,
                                                const openfw_wav_loc_t *loc)
{
    if (!disk_ent || !ui_ent || !loc || disk_ent->is_dir) {
        return 0;
    }
    if (disk_ent->size > 0xFFFFFFFFULL || (uint32_t)disk_ent->size != loc->size) {
        return 0;
    }
    uint32_t exp_cls = loc->cluster_and_flags & 0x7FFFFFFFu;
    if ((disk_ent->first_cluster & 0x7FFFFFFFu) != exp_cls) {
        return 0;
    }
    rtc_datetime_t disk_dt = openfw_entry_datetime(disk_ent);
    return (openfw_dt_cmp(&disk_dt, &ui_ent->dt) == 0) ? 1 : 0;
}

static inline int openfw_delete_allowed(uint8_t bg_fs_dirty,
                                        const char *dir,
                                        const char *name,
                                        int rec_active,
                                        const char *rec_filename)
{
    if (bg_fs_dirty != 0u) {
        return 0;
    }
    if (rec_active && dir && name && rec_filename && rec_filename[0] != '\0' &&
        openfw_browse_eq_ci(dir, "/record") &&
        openfw_browse_eq_ci(rec_filename, name)) {
        return 0;
    }
    return 1;
}

#endif /* OPENFW_BROWSE_FILTER_H */
