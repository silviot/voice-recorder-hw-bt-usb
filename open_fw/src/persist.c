/*
 * Cassini OpenFW — Persistent Settings & Last-Played Resume State
 *
 * Stores a compact 64-byte CRC-16/CCITT-FALSE protected binary record at
 * /cassini/settings.bin on the exFAT microSD volume (zero NOR flash wear,
 * zero risk to HLKJ/PSMP, survives firmware reflashes).
 *
 * SPDX-License-Identifier: MIT
 */
#include <stddef.h>
#include <stdint.h>
#include "openfw_ui.h"
#include "openfw_crypto.h"

_Static_assert(sizeof(openfw_persist_t) == 64u, "openfw_persist_t must be 64 bytes");
_Static_assert(sizeof(openfw_persist_loc_t) == 128u, "openfw_persist_loc_t must be 128 bytes");
_Static_assert(sizeof(openfw_lib_cursor_t) == 236u, "openfw_lib_cursor_t must be 236 bytes");
_Static_assert(sizeof(openfw_persist_loc_v2_t) == 720u, "openfw_persist_loc_v2_t must be 720 bytes");
_Static_assert(offsetof(openfw_persist_loc_v2_t, crc16) == 718u,
               "openfw_persist_loc_v2_t crc16 offset must be 718");

static void persist_zero(void *dst, uint32_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

static void persist_copy_str(char *dst, uint32_t cap, const char *src)
{
    uint32_t i = 0u;
    if (!dst || cap == 0u) {
        return;
    }
    if (src) {
        while (src[i] != '\0' && (i + 1u) < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void persist_clamp_settings(ui_settings_t *dst, const ui_settings_t *src)
{
    dst->lang           = (src->lang < (uint8_t)UI_LANG_COUNT) ? src->lang : (uint8_t)UI_LANG_EN;
    dst->mic_gain       = (src->mic_gain <= 31u) ? src->mic_gain : 31u;
    dst->sound_mode     = (src->sound_mode <= 2u) ? src->sound_mode : AUDIO_DSP_DEFAULT_PROFILE;
    dst->channels       = (src->channels == 1u || src->channels == 2u) ? src->channels : 2u;
    dst->vor_enabled    = src->vor_enabled ? 1u : 0u;
    dst->brightness_idx = (src->brightness_idx <= 4u) ? src->brightness_idx : 3u;
    dst->screen_off_idx = (src->screen_off_idx <= 4u) ? src->screen_off_idx : UI_SCR_OFF_30S;
    dst->skip_mode      = (src->skip_mode == UI_SKIP_TRACK) ? UI_SKIP_TRACK : UI_SKIP_SPEED; /* old 5/10, 10/30 -> speed dial */
    dst->hp_vol         = (src->hp_vol <= 31u) ? src->hp_vol : 31u;
    dst->spk_vol        = (src->spk_vol <= 31u) ? src->spk_vol : 31u;
}

int ui_persist_load(exfat_vol_t *vol, ui_settings_t *cfg,
                    char *last_file, uint32_t *last_resume, int *has_last)
{
    if (!vol || !cfg) {
        return -1;
    }

    exfat_entry_t ent;
    if (exfat_find_path(vol, "/cassini/settings.bin", &ent) != 0 ||
        ent.is_dir || ent.size != sizeof(openfw_persist_t)) {
        return -1;
    }

    openfw_persist_t rec;
    uint32_t nread = 0u;
    if (exfat_read_file(vol, &ent, 0u, &rec, (uint32_t)sizeof(rec), &nread) != 0 ||
        nread != (uint32_t)sizeof(rec)) {
        return -1;
    }

    if (rec.magic != OPENFW_PERSIST_MAGIC || rec.version != OPENFW_PERSIST_VERSION) {
        return -1;
    }

    uint16_t want_crc = openfw_crc16_ccitt_false((const uint8_t *)&rec,
                                                 (uint32_t)(sizeof(rec) - sizeof(rec.crc16)));
    if (rec.crc16 != want_crc) {
        return -1;
    }

    persist_clamp_settings(cfg, &rec.cfg);

    rec.last_filename[sizeof(rec.last_filename) - 1u] = '\0';
    int valid_last = (rec.has_last != 0u && rec.last_filename[0] != '\0') ? 1 : 0;

    if (last_file) {
        persist_copy_str(last_file, (uint32_t)sizeof(rec.last_filename),
                         valid_last ? rec.last_filename : "");
    }
    if (last_resume) {
        *last_resume = valid_last ? rec.last_resume_sec : 0u;
    }
    if (has_last) {
        *has_last = valid_last;
    }

    return 0;
}

static int persist_write_atomic(exfat_vol_t *vol, const char *tmp_name, const char *bin_name,
                                const void *data, uint32_t size)
{
    if (exfat_mkdir(vol, "cassini") != 0) {
        return -1;
    }

    (void)exfat_delete_file(vol, "/cassini", tmp_name);

    exfat_writer_t w;
    if (exfat_create_file(vol, "/cassini", tmp_name, &w) != 0) {
        return -1;
    }
    if (exfat_write(&w, data, size) != 0) {
        (void)exfat_abort_writer(&w);
        (void)exfat_delete_file(vol, "/cassini", tmp_name);
        return -1;
    }
    if (exfat_close_file(&w) != 0) {
        (void)exfat_abort_writer(&w);
        (void)exfat_delete_file(vol, "/cassini", tmp_name);
        return -1;
    }
    if (exfat_replace_file(vol, "/cassini", tmp_name, bin_name) != 0) {
        (void)exfat_delete_file(vol, "/cassini", tmp_name);
        return -1;
    }
    return 0;
}

int ui_persist_save(exfat_vol_t *vol, const ui_settings_t *cfg,
                    const char *last_file, uint32_t last_resume, int has_last)
{
    if (!vol || !cfg) {
        return -1;
    }

    openfw_persist_t rec;
    persist_zero(&rec, (uint32_t)sizeof(rec));

    rec.magic   = OPENFW_PERSIST_MAGIC;
    rec.version = OPENFW_PERSIST_VERSION;
    persist_clamp_settings(&rec.cfg, cfg);

    if (has_last && last_file && last_file[0] != '\0') {
        rec.has_last        = 1u;
        rec.last_resume_sec = last_resume;
        persist_copy_str(rec.last_filename, (uint32_t)sizeof(rec.last_filename), last_file);
    } else {
        rec.has_last        = 0u;
        rec.last_resume_sec = 0u;
        rec.last_filename[0] = '\0';
    }

    rec.crc16 = openfw_crc16_ccitt_false((const uint8_t *)&rec,
                                         (uint32_t)(sizeof(rec) - sizeof(rec.crc16)));

    return persist_write_atomic(vol, "settings.tmp", "settings.bin", &rec, (uint32_t)sizeof(rec));
}

static char persist_ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int persist_dir_starts_with_ci(const char *dir, const char *prefix)
{
    if (!dir || !prefix) {
        return 0;
    }
    uint32_t i = 0u;
    while (prefix[i] != '\0') {
        if (dir[i] == '\0' || persist_ascii_lower(dir[i]) != persist_ascii_lower(prefix[i])) {
            return 0;
        }
        i++;
    }
    return (dir[i] == '\0' || dir[i] == '/') ? 1 : 0;
}

static uint8_t persist_lib_from_dir(const char *dir)
{
    if (persist_dir_starts_with_ci(dir, "/audiobooks")) {
        return (uint8_t)OPENFW_LIB_BOOKS;
    }
    if (persist_dir_starts_with_ci(dir, "/music")) {
        return (uint8_t)OPENFW_LIB_MUSIC;
    }
    return (uint8_t)OPENFW_LIB_FILES;
}

static int persist_is_valid_filename(const char *name)
{
    if (!name || name[0] == '\0' || name[0] == '.') {
        return 0;
    }
    for (uint32_t i = 0u; name[i] != '\0'; i++) {
        if (name[i] == '/' || name[i] == '\\') {
            return 0;
        }
    }
    return 1;
}

static int persist_is_valid_dir(const char *dir, uint8_t lib_idx)
{
    if (!dir || dir[0] == '\0') {
        return (lib_idx == OPENFW_LIB_FILES) ? 1 : 0;
    }
    if (dir[0] != '/') {
        return 0;
    }
    for (uint32_t i = 0u; dir[i] != '\0'; i++) {
        if (dir[i] == '\\') {
            return 0;
        }
        if (dir[i] == '/' && dir[i + 1u] == '/') {
            return 0;
        }
        if (dir[i] == '/' && dir[i + 1u] == '.' && dir[i + 2u] == '.' &&
            (dir[i + 3u] == '/' || dir[i + 3u] == '\0')) {
            return 0;
        }
    }
    if (persist_dir_starts_with_ci(dir, "/cassini")) {
        return 0;
    }
    if (lib_idx == OPENFW_LIB_BOOKS) {
        return persist_dir_starts_with_ci(dir, "/audiobooks");
    }
    if (lib_idx == OPENFW_LIB_MUSIC) {
        return persist_dir_starts_with_ci(dir, "/music");
    }
    if (persist_dir_starts_with_ci(dir, "/audiobooks") ||
        persist_dir_starts_with_ci(dir, "/music")) {
        return 0;
    }
    return 1;
}

static void persist_sanitize_cursor(openfw_lib_cursor_t *dst, const openfw_lib_cursor_t *src,
                                    uint8_t lib_idx)
{
    persist_zero(dst, (uint32_t)sizeof(*dst));
    if (!src || src->valid == 0u) {
        return;
    }
    char dir[sizeof(dst->dir)];
    char fname[sizeof(dst->filename)];
    persist_copy_str(dir, (uint32_t)sizeof(dir), src->dir);
    persist_copy_str(fname, (uint32_t)sizeof(fname), src->filename);
    if (!persist_is_valid_filename(fname) || !persist_is_valid_dir(dir, lib_idx)) {
        return;
    }
    persist_copy_str(dst->dir, (uint32_t)sizeof(dst->dir), dir);
    persist_copy_str(dst->filename, (uint32_t)sizeof(dst->filename), fname);
    dst->resume_sec = (lib_idx == OPENFW_LIB_MUSIC) ? 0u : src->resume_sec;
    dst->item_idx   = src->item_idx;
    dst->item_total = src->item_total;
    dst->valid      = 1u;
    dst->shuffle    = (lib_idx == OPENFW_LIB_MUSIC && src->shuffle != 0u) ? 1u : 0u;
    dst->reserved   = (dst->shuffle != 0u) ? src->reserved : 0u;
}

int ui_persist_load_loc_v2(exfat_vol_t *vol, openfw_persist_loc_v2_t *out)
{
    if (!vol || !out) {
        return -1;
    }

    exfat_entry_t ent;
    if (exfat_find_path(vol, "/cassini/last_loc.bin", &ent) != 0 || ent.is_dir) {
        return -1;
    }

    union {
        openfw_persist_loc_v2_t v2;
        openfw_persist_loc_t    v1;
    } buf;
    openfw_persist_loc_v2_t parsed;
    persist_zero(&parsed, (uint32_t)sizeof(parsed));
    parsed.magic   = OPENFW_PERSIST_LOC_MAGIC;
    parsed.version = OPENFW_PERSIST_LOC_VERSION;

    if (ent.size == sizeof(openfw_persist_loc_v2_t)) {
        uint32_t nread = 0u;
        if (exfat_read_file(vol, &ent, 0u, &buf.v2, (uint32_t)sizeof(buf.v2), &nread) != 0 ||
            nread != (uint32_t)sizeof(buf.v2)) {
            return -1;
        }
        if (buf.v2.magic != OPENFW_PERSIST_LOC_MAGIC ||
            buf.v2.version != OPENFW_PERSIST_LOC_VERSION) {
            return -1;
        }
        uint16_t want_crc = openfw_crc16_ccitt_false((const uint8_t *)&buf.v2,
                                                     (uint32_t)offsetof(openfw_persist_loc_v2_t, crc16));
        if (buf.v2.crc16 != want_crc) {
            return -1;
        }
        parsed.active_lib = (buf.v2.active_lib < OPENFW_LIB_COUNT)
                            ? buf.v2.active_lib
                            : (uint8_t)OPENFW_LIB_FILES;
        for (uint8_t i = 0u; i < OPENFW_LIB_COUNT; i++) {
            buf.v2.lib[i].dir[sizeof(buf.v2.lib[i].dir) - 1u]           = '\0';
            buf.v2.lib[i].filename[sizeof(buf.v2.lib[i].filename) - 1u] = '\0';
            persist_sanitize_cursor(&parsed.lib[i], &buf.v2.lib[i], i);
        }
        if (parsed.lib[OPENFW_LIB_MUSIC].valid != 0u &&
            parsed.lib[OPENFW_LIB_MUSIC].shuffle != 0u) {
            parsed.reserved0 = buf.v2.reserved0;
            parsed.reserved1 = buf.v2.reserved1;
        }
    } else if (ent.size == sizeof(openfw_persist_loc_t)) {
        uint32_t nread = 0u;
        if (exfat_read_file(vol, &ent, 0u, &buf.v1, (uint32_t)sizeof(buf.v1), &nread) != 0 ||
            nread != (uint32_t)sizeof(buf.v1)) {
            return -1;
        }
        if (buf.v1.magic != OPENFW_PERSIST_LOC_MAGIC_V1 ||
            buf.v1.version != OPENFW_PERSIST_LOC_VERSION_V1) {
            return -1;
        }
        uint16_t want_crc = openfw_crc16_ccitt_false((const uint8_t *)&buf.v1,
                                                     (uint32_t)offsetof(openfw_persist_loc_t, crc16));
        if (buf.v1.crc16 != want_crc) {
            return -1;
        }
        buf.v1.last_filename[sizeof(buf.v1.last_filename) - 1u] = '\0';
        buf.v1.last_dir[sizeof(buf.v1.last_dir) - 1u]           = '\0';
        uint8_t idx = persist_lib_from_dir(buf.v1.last_dir);
        parsed.active_lib = idx;
        if (buf.v1.has_last != 0u && buf.v1.last_filename[0] != '\0') {
            openfw_lib_cursor_t raw;
            persist_zero(&raw, (uint32_t)sizeof(raw));
            persist_copy_str(raw.dir, (uint32_t)sizeof(raw.dir), buf.v1.last_dir);
            persist_copy_str(raw.filename, (uint32_t)sizeof(raw.filename), buf.v1.last_filename);
            raw.resume_sec = buf.v1.last_resume_sec;
            raw.valid      = 1u;
            persist_sanitize_cursor(&parsed.lib[idx], &raw, idx);
        }
    } else {
        return -1;
    }

    parsed.crc16 = openfw_crc16_ccitt_false((const uint8_t *)&parsed,
                                            (uint32_t)offsetof(openfw_persist_loc_v2_t, crc16));
    *out = parsed;
    return 0;
}

int ui_persist_save_loc_v2(exfat_vol_t *vol, const openfw_persist_loc_v2_t *loc)
{
    if (!vol || !loc) {
        return -1;
    }

    openfw_persist_loc_v2_t rec;
    persist_zero(&rec, (uint32_t)sizeof(rec));
    rec.magic      = OPENFW_PERSIST_LOC_MAGIC;
    rec.version    = OPENFW_PERSIST_LOC_VERSION;
    rec.active_lib = (loc->active_lib < OPENFW_LIB_COUNT)
                     ? loc->active_lib
                     : (uint8_t)OPENFW_LIB_FILES;
    for (uint8_t i = 0u; i < OPENFW_LIB_COUNT; i++) {
        persist_sanitize_cursor(&rec.lib[i], &loc->lib[i], i);
    }
    if (rec.lib[OPENFW_LIB_MUSIC].valid != 0u &&
        rec.lib[OPENFW_LIB_MUSIC].shuffle != 0u) {
        rec.reserved0 = loc->reserved0;
        rec.reserved1 = loc->reserved1;
    }
    rec.crc16 = openfw_crc16_ccitt_false((const uint8_t *)&rec,
                                         (uint32_t)offsetof(openfw_persist_loc_v2_t, crc16));
    return persist_write_atomic(vol, "last_loc.tmp", "last_loc.bin", &rec, (uint32_t)sizeof(rec));
}

int ui_persist_load_loc(exfat_vol_t *vol, char *last_file, uint32_t file_cap,
                        char *last_dir, uint32_t dir_cap,
                        uint32_t *last_resume, int *has_last)
{
    if (!vol) {
        return -1;
    }

    openfw_persist_loc_v2_t v2;
    if (ui_persist_load_loc_v2(vol, &v2) != 0) {
        return -1;
    }

    uint8_t idx = (v2.active_lib < OPENFW_LIB_COUNT) ? v2.active_lib : (uint8_t)OPENFW_LIB_FILES;
    const openfw_lib_cursor_t *c = &v2.lib[idx];
    int valid_last = (c->valid != 0u && c->filename[0] != '\0') ? 1 : 0;

    if (last_file && file_cap > 0u) {
        persist_copy_str(last_file, file_cap, valid_last ? c->filename : "");
    }
    if (last_dir && dir_cap > 0u) {
        persist_copy_str(last_dir, dir_cap, valid_last ? c->dir : "");
    }
    if (last_resume) {
        *last_resume = valid_last ? c->resume_sec : 0u;
    }
    if (has_last) {
        *has_last = valid_last;
    }
    return 0;
}

int ui_persist_save_loc(exfat_vol_t *vol, const char *last_file,
                        const char *last_dir, uint32_t last_resume, int has_last)
{
    if (!vol) {
        return -1;
    }

    openfw_persist_loc_v2_t v2;
    if (ui_persist_load_loc_v2(vol, &v2) != 0) {
        persist_zero(&v2, (uint32_t)sizeof(v2));
    }

    if (has_last && last_file && last_file[0] != '\0') {
        uint8_t idx = persist_lib_from_dir(last_dir);
        v2.active_lib = idx;
        persist_zero(&v2.lib[idx], (uint32_t)sizeof(v2.lib[idx]));
        if (last_dir && last_dir[0] != '\0') {
            persist_copy_str(v2.lib[idx].dir, (uint32_t)sizeof(v2.lib[idx].dir), last_dir);
        }
        persist_copy_str(v2.lib[idx].filename, (uint32_t)sizeof(v2.lib[idx].filename), last_file);
        v2.lib[idx].resume_sec = (idx == OPENFW_LIB_MUSIC) ? 0u : last_resume;
        v2.lib[idx].valid      = 1u;
    } else {
        uint8_t idx = (v2.active_lib < OPENFW_LIB_COUNT) ? v2.active_lib : (uint8_t)OPENFW_LIB_FILES;
        persist_zero(&v2.lib[idx], (uint32_t)sizeof(v2.lib[idx]));
    }

    return ui_persist_save_loc_v2(vol, &v2);
}
