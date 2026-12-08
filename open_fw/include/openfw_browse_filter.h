/* Browser path, filename and compact location helpers; no storage I/O.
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

#endif /* OPENFW_BROWSE_FILTER_H */
