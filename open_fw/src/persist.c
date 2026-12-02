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
_Static_assert(sizeof(openfw_crash_bc_t) == 32u, "openfw_crash_bc_t must be 32 bytes");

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
    dst->skip_mode      = (src->skip_mode == UI_SKIP_TRACK) ? UI_SKIP_TRACK : UI_SKIP_JUMP; /* old 5/10, 10/30 -> jump */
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

/* =========================================================================
 * Persistent Crash & Watchdog Diagnostics (/cassini/crash.log)
 * ========================================================================= */
int openfw_crash_bc_is_valid(const openfw_crash_bc_t *bc)
{
    if (!bc) {
        return 0;
    }
    uint32_t magic = *(const volatile uint32_t *)&bc->magic;
    uint16_t guard = *(const volatile uint16_t *)&bc->guard;
    return (magic == OPENFW_CRASH_BC_MAGIC &&
            guard == OPENFW_CRASH_BC_GUARD) ? 1 : 0;
}

static uint32_t crash_str_len(const char *s)
{
    uint32_t n = 0u;
    if (s) {
        while (s[n] != '\0') {
            n++;
        }
    }
    return n;
}

static void crash_put_ch(char *dst, uint32_t *pos, uint32_t cap, char c)
{
    if (*pos + 1u < cap) {
        dst[*pos] = c;
        (*pos)++;
        dst[*pos] = '\0';
    }
}

static void crash_put_str(char *dst, uint32_t *pos, uint32_t cap, const char *s)
{
    if (!s) {
        return;
    }
    while (*s != '\0') {
        crash_put_ch(dst, pos, cap, *s++);
    }
}

static void crash_put_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v)
{
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        crash_put_ch(dst, pos, cap, '0');
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) {
        crash_put_ch(dst, pos, cap, tmp[--n]);
    }
}

static void crash_put_2d(char *dst, uint32_t *pos, uint32_t cap, uint32_t v)
{
    crash_put_ch(dst, pos, cap, (char)('0' + ((v / 10u) % 10u)));
    crash_put_ch(dst, pos, cap, (char)('0' + (v % 10u)));
}

static void crash_put_hex(char *dst, uint32_t *pos, uint32_t cap, uint32_t v, int nibbles)
{
    static const char hex[] = "0123456789ABCDEF";
    crash_put_ch(dst, pos, cap, '0');
    crash_put_ch(dst, pos, cap, 'x');
    for (int s = (nibbles - 1) * 4; s >= 0; s -= 4) {
        crash_put_ch(dst, pos, cap, hex[(v >> s) & 0xFu]);
    }
}

static char crash_sanitize_char(char c)
{
    uint8_t b = (uint8_t)c;
    if (b == (uint8_t)'\n' || b == (uint8_t)'\r' || b == (uint8_t)'\t' ||
        (b >= 0x20u && b <= 0x7Eu)) {
        return c;
    }
    return '.';
}

static const char *crash_reason_name(uint32_t fault_code)
{
    if (fault_code == OPENFW_FAULT_WDT_TIMEOUT) {
        return "WDT_TIMEOUT";
    }
    if (fault_code == OPENFW_FAULT_EXP_TIMEOUT) {
        return "EXP_TIMEOUT";
    }
    if ((fault_code & 0xFFFFFF00u) == OPENFW_FAULT_CPU1_BASE) {
        return "CPU1_FAULT";
    }
    if ((fault_code & 0xFFFFFF00u) == OPENFW_FAULT_MAGIC_BASE) {
        switch (fault_code & 0xFFu) {
        case 2u:    return "NMI";
        case 3u:    return "HARDFAULT";
        case 4u:    return "MEMMANAGE";
        case 5u:    return "BUSFAULT";
        case 6u:    return "USAGEFAULT";
        case 0xF0u: return "RTOS_ASSERT";
        case 0xF1u: return "RTOS_MALLOC";
        case 0xF2u: return "RTOS_STACK_OVF";
        case 0xF3u: return "LVGL_ASSERT";
        case (OPENFW_FAULT_BT & 0xFFu):     return "BT_FAULT";
        case (OPENFW_FAULT_BT_REC & 0xFFu): return "BT_FAULT_REC";
        default:    return "IRQ_FAULT";
        }
    }
    return "UNKNOWN";
}

static const char *crash_screen_name(uint8_t scr)
{
    static const char *const k_names[] = {
        "HOME", "REC", "SAVED", "FILES", "PLAYER", "DELETE", "SETTINGS",
        "ABOUT", "USB", "BT", "CHARGE", "POWER", "OFF", "HSPROBE", "LIST"
    };
    uint32_t n = (uint32_t)(sizeof(k_names) / sizeof(k_names[0]));
    return ((uint32_t)scr < n) ? k_names[scr] : "?";
}

static int crash_write_ring_slice(exfat_writer_t *w, const char *buf,
                                  uint32_t start, uint32_t len)
{
    char chunk[256];
    uint32_t off = 0u;
    while (off < len) {
        uint32_t n = len - off;
        if (n > (uint32_t)sizeof(chunk)) {
            n = (uint32_t)sizeof(chunk);
        }
        for (uint32_t i = 0u; i < n; i++) {
            chunk[i] = crash_sanitize_char(buf[start + off + i]);
        }
        if (exfat_write(w, chunk, n) != 0) {
            return -1;
        }
        off += n;
    }
    return 0;
}

/* Copy the tail of a capped text log into its replacement: whatever of the old file still fits under max_bytes
 * next to new_bytes of new text, cut at a line start, behind k_trunc when something was dropped. */
static int log_copy_old_tail(exfat_vol_t *vol, const exfat_entry_t *old_ent,
                             uint32_t new_bytes, uint32_t max_bytes, const char *k_trunc, exfat_writer_t *w)
{
    uint32_t trunc_len = crash_str_len(k_trunc);
    uint64_t old_size  = old_ent->size;
    uint64_t keep_off  = 0ull;
    int      truncated = 0;

    if (new_bytes >= max_bytes) {
        return 0;
    }

    uint32_t max_old_untrunc = max_bytes - new_bytes;
    if (old_size > (uint64_t)max_old_untrunc) {
        if (max_old_untrunc <= trunc_len + 32u) {
            return 0;
        }
        uint32_t budget = max_old_untrunc - trunc_len;
        keep_off  = old_size - (uint64_t)budget;
        truncated = 1;

        /* Align retained tail to the next newline within 256 bytes */
        uint8_t probe[256];
        uint32_t got = 0u;
        uint32_t want = (old_size - keep_off > sizeof(probe))
                      ? (uint32_t)sizeof(probe)
                      : (uint32_t)(old_size - keep_off);
        if (want > 0u) {
            if (exfat_read_file(vol, old_ent, keep_off, probe, want, &got) != 0 || got == 0u) {
                return -1;
            }
            for (uint32_t i = 0u; i < got; i++) {
                if (probe[i] == (uint8_t)'\n') {
                    if ((uint64_t)i + 1ull < (old_size - keep_off)) {
                        keep_off += (uint64_t)i + 1ull;
                    }
                    break;
                }
            }
        }
    }

    if (truncated && exfat_write(w, k_trunc, trunc_len) != 0) {
        return -1;
    }

    /* Guaranteed <= max_old_untrunc (<= max_bytes) even if old_ent->size was corrupt */
    uint32_t copy_rem = (uint32_t)(old_size - keep_off);
    uint8_t  chunk[256];
    uint64_t off = keep_off;
    while (copy_rem > 0u) {
        uint32_t want = (copy_rem > (uint32_t)sizeof(chunk)) ? (uint32_t)sizeof(chunk) : copy_rem;
        uint32_t got  = 0u;
        if (exfat_read_file(vol, old_ent, off, chunk, want, &got) != 0 || got == 0u) {
            return -1;
        }
        if (got > copy_rem) {
            got = copy_rem;
        }
        if (exfat_write(w, chunk, got) != 0) {
            return -1;
        }
        off      += (uint64_t)got;
        copy_rem -= got;
    }
    return 0;
}

static int crash_copy_old_tail(exfat_vol_t *vol, const exfat_entry_t *old_ent,
                               uint32_t new_bytes, exfat_writer_t *w)
{
    return log_copy_old_tail(vol, old_ent, new_bytes, OPENFW_CRASH_LOG_MAX_BYTES,
                             "[... older crash entries truncated ...]\n", w);
}

/* The /cassini directory, made when missing. A missing directory (1) is told from a root-directory read failure
 * (-1) so a transient sector read glitch never allocates a duplicate /cassini entry. */
static int persist_cassini_dir(exfat_vol_t *vol, exfat_entry_t *cas_dir)
{
    exfat_entry_t root_dir;
    persist_zero(&root_dir, (uint32_t)sizeof(root_dir));
    root_dir.first_cluster = vol->root_dir_cluster;
    root_dir.is_dir        = 1u;
    exfat_dir_pos_t rpos   = { 0 };
    int rrc = exfat_find_in_dir_resume(vol, &root_dir, "cassini", &rpos, 0, 0, cas_dir);
    if (rrc < 0) {
        return -1;
    }
    if (rrc == 1) {
        if (exfat_mkdir(vol, "cassini") != 0 ||
            exfat_find_path(vol, "/cassini", cas_dir) != 0) {
            return -1;
        }
    }
    return cas_dir->is_dir ? 0 : -1;
}

/* =========================================================================
 * Bluetooth session log (/cassini/bt.log)
 *
 * The 4 KiB SRAM log ring is the only record of a Bluetooth session, and the next session overwrites it. The app
 * (main.c, CPU0, never while a recording is open) appends what the ring gained since the last call to a text file
 * capped at OPENFW_BT_LOG_MAX_BYTES; the oldest lines go first. Staged like crash.log: bt.tmp, then replace, so a
 * failed or interrupted write keeps the old file. *saved_widx is the ring position already in the file; it moves
 * only when the append succeeded. Returns 0 (also when there is nothing new), -1 on a card error.
 * ========================================================================= */
int openfw_bt_log_append(exfat_vol_t *vol, const openfw_log_t *ring, openfw_bt_log_pos_t *pos,
                         const rtc_datetime_t *dt, uint32_t uptime_ms)
{
    if (!vol || !ring || !pos || !dt) {
        return -1;
    }
    uint32_t ring_magic = *(const volatile uint32_t *)&ring->magic;
    uint32_t ring_size  = *(const volatile uint32_t *)&ring->size;
    if (ring_magic != OPENFW_LOG_MAGIC || ring_size != OPENFW_LOG_SIZE) {
        return -1;
    }
    /* gen before widx: a reset between the two reads shows as a write_idx below the saved one (handled below) */
    uint32_t gen   = *(const volatile uint32_t *)&ring->reset_gen;
    uint32_t widx  = *(const volatile uint32_t *)&ring->write_idx;
    uint32_t fresh = widx - pos->widx;
    uint32_t lost  = 0u;
    int      reset = 0;
    if (gen != pos->gen || fresh > 0x80000000u) {
        /* The ring was reset since (XREC LOG,CLEAR, an invalid ring): all of it is new, also once write_idx has
         * passed the saved position again. What the old ring held past the saved position is gone: counted when it
         * is known (exactly one reset), and the header says RESET in any case. */
        reset = 1;
        fresh = widx;
        uint32_t tail = *(const volatile uint32_t *)&ring->reset_widx - pos->widx;
        if (gen == pos->gen + 1u && tail < 0x80000000u) {
            lost = (tail > OPENFW_LOG_SIZE) ? OPENFW_LOG_SIZE : tail;   /* the old ring held at most its size */
        }
    }
    if (fresh > OPENFW_LOG_SIZE) {
        lost += fresh - OPENFW_LOG_SIZE;     /* the ring wrapped before this call: these bytes are gone */
        fresh = OPENFW_LOG_SIZE;
    }
    if (fresh == 0u && lost == 0u) {
        pos->widx = widx;                    /* nothing new (also a reset that lost nothing): no block */
        pos->gen  = gen;
        return 0;
    }

    char     hdr[96];
    uint32_t hp = 0u;
    uint32_t yr = dt->year;
    hdr[0] = '\0';
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), "--- BT LOG ");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), yr);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '-');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), dt->month);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '-');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), dt->day);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), ' ');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), dt->hour);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), ':');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), dt->minute);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), ':');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), dt->second);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " UP_MS=");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), uptime_ms);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " BYTES=");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), fresh);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " LOST=");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), lost);
    if (reset) {
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " RESET");
    }
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " ---\n");

    uint32_t start   = (widx - fresh) & (OPENFW_LOG_SIZE - 1u);
    int      need_nl = (fresh > 0u && ring->buf[(widx - 1u) & (OPENFW_LOG_SIZE - 1u)] != '\n') ? 1 : 0;
    uint32_t new_bytes = hp + fresh + (uint32_t)need_nl;

    exfat_entry_t cas_dir;
    if (persist_cassini_dir(vol, &cas_dir) != 0) {
        return -1;
    }
    /* a read failure (-1) is not "no file" (1): readable history is never replaced by a shorter file */
    exfat_dir_pos_t dpos = { 0 };
    exfat_entry_t   old_ent;
    int find_rc = exfat_find_in_dir_resume(vol, &cas_dir, "bt.log", &dpos, 0, 0, &old_ent);
    if (find_rc < 0 || (find_rc == 0 && old_ent.is_dir)) {
        return -1;
    }

    (void)exfat_delete_file(vol, "/cassini", "bt.tmp");
    exfat_writer_t w;
    if (exfat_create_file(vol, "/cassini", "bt.tmp", &w) != 0) {
        return -1;
    }
    if (find_rc == 0 && old_ent.size > 0u &&
        log_copy_old_tail(vol, &old_ent, new_bytes, OPENFW_BT_LOG_MAX_BYTES,
                          "[... older Bluetooth log lines truncated ...]\n", &w) != 0) {
        goto fail_writer;
    }
    if (exfat_write(&w, hdr, hp) != 0) {
        goto fail_writer;
    }
    uint32_t first_len = OPENFW_LOG_SIZE - start;
    if (first_len > fresh) {
        first_len = fresh;
    }
    if (crash_write_ring_slice(&w, ring->buf, start, first_len) != 0 ||
        (fresh > first_len && crash_write_ring_slice(&w, ring->buf, 0u, fresh - first_len) != 0)) {
        goto fail_writer;
    }
    if (need_nl && exfat_write(&w, "\n", 1u) != 0) {
        goto fail_writer;
    }
    if (exfat_close_file(&w) != 0) {
        goto fail_writer;
    }
    if (exfat_replace_file(vol, "/cassini", "bt.tmp", "bt.log") != 0) {
        (void)exfat_delete_file(vol, "/cassini", "bt.tmp");
        return -1;
    }
    pos->widx = widx;
    pos->gen  = gen;
    return 0;

fail_writer:
    (void)exfat_abort_writer(&w);
    (void)exfat_delete_file(vol, "/cassini", "bt.tmp");
    return -1;
}

#define BT_LOG_KEEP_MAGIC 0x4B474C42u   /* 'BLGK' */
#define BT_LOG_KEEP_SALT  0x5EC7B10Bu

void openfw_bt_log_keep_set(openfw_bt_log_keep_t *keep, const openfw_bt_log_pos_t *pos)
{
    if (!keep || !pos) {
        return;
    }
    keep->magic = 0u;                    /* a reset in the middle leaves an invalid record, not a mixed one */
    keep->pos   = *pos;
    keep->check = BT_LOG_KEEP_SALT ^ pos->widx ^ (pos->gen * 0x9E3779B1u);
    keep->magic = BT_LOG_KEEP_MAGIC;
}

int openfw_bt_log_pos_resume(const openfw_bt_log_keep_t *keep, const openfw_log_t *ring, int ring_valid,
                             openfw_bt_log_pos_t *out)
{
    if (!out) {
        return 0;
    }
    out->widx = 0u;
    out->gen  = 0u;
    if (!ring || !ring_valid) {
        return 0;
    }
    out->widx = ring->write_idx;
    out->gen  = ring->reset_gen;
    if (!keep || keep->magic != BT_LOG_KEEP_MAGIC ||
        keep->check != (BT_LOG_KEEP_SALT ^ keep->pos.widx ^ (keep->pos.gen * 0x9E3779B1u))) {
        return 0;                        /* cold boot (SRAM lost) or an image without the record */
    }
    uint32_t unsaved = ring->write_idx - keep->pos.widx;
    if (keep->pos.gen != ring->reset_gen || unsaved == 0u || unsaved > 0x80000000u) {
        return 0;                        /* nothing unsaved, or a position that does not belong to this ring */
    }
    *out = keep->pos;                    /* bt_log_append counts what the ring lost (LOST=) if it wrapped since */
    return 1;
}

int openfw_crash_log_append(exfat_vol_t *vol, const openfw_crash_report_t *rep,
                            const openfw_log_t *log_ring)
{
    if (!vol || !rep) {
        return -1;
    }

    exfat_entry_t cas_dir;
    if (persist_cassini_dir(vol, &cas_dir) != 0) {
        return -1;
    }

    uint32_t ring_magic = log_ring ? *(const volatile uint32_t *)&log_ring->magic : 0u;
    uint32_t ring_size  = log_ring ? *(const volatile uint32_t *)&log_ring->size  : 0u;
    int ring_ok = (log_ring != NULL &&
                   ring_magic == OPENFW_LOG_MAGIC &&
                   ring_size == OPENFW_LOG_SIZE) ? 1 : 0;
    uint32_t widx     = ring_ok ? log_ring->write_idx : 0u;
    uint32_t drop     = ring_ok ? log_ring->dropped_bytes : 0u;
    int      wrapped  = (ring_ok && (rep->ring_wrapped != 0u || widx > OPENFW_LOG_SIZE)) ? 1 : 0;
    uint32_t ring_len = !ring_ok ? 0u : (wrapped ? OPENFW_LOG_SIZE : widx);

    char hdr[512];
    uint32_t hp = 0u;
    hdr[0] = '\0';

    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), "=== CASSINI CRASH REPORT ===\nTIME=");
    uint32_t yr = (rep->dt.year >= 2000u && rep->dt.year <= 2199u) ? rep->dt.year : 2000u;
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), yr);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '-');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), rep->dt.month);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '-');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), rep->dt.day);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), ' ');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), rep->dt.hour);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), ':');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), rep->dt.minute);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), ':');
    crash_put_2d(hdr, &hp, (uint32_t)sizeof(hdr), rep->dt.second);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " FW=");
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr),
                  (rep->fw_ver && rep->fw_ver[0] != '\0') ? rep->fw_ver : "unknown");
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " REASON=");
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), crash_reason_name(rep->fault_code));
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '\n');

    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), "FAULT=");
    crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->fault_code, 8);
    if (rep->fault_code == OPENFW_FAULT_EXP_TIMEOUT) {
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " NOW_MS=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->pc);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " DEADLINE_MS=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->lr);
    } else if (rep->fault_code == OPENFW_FAULT_BT || rep->fault_code == OPENFW_FAULT_BT_REC) {
        /* a deliberate reboot, not an exception: the two words are no PC / LR (a reader took PC=0x00000006 for one) */
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " BT_REASON=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->pc);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " DETAIL=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->lr);
    } else {
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " PC=");
        crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->pc, 8);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " LR=");
        crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->lr, 8);
        if (rep->fault_code == OPENFW_FAULT_WDT_TIMEOUT) {
            crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " NOW_MS=");
            crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->cfsr);
            crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " LAST_FED_MS=");
            crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->bfar);
        } else {
            crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " CFSR=");
            crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->cfsr, 8);
            crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " BFAR=");
            crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->bfar, 8);
        }
    }
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " IN_EXP=");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->in_exp);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " STRIKE=");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->strike);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '\n');

    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), "PMU_PON=");
    crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->pmu_pon0, 2);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '/');
    crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->pmu_pon1, 2);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " PMU_POFF=");
    crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->pmu_poff, 2);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " PMU_24=");
    crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->pmu_24, 2);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " PMU_26=");
    crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->pmu_26, 2);
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " VBAT_MV=");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->vbat_mv);
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '\n');

    int bc_ok = (rep->has_bc && openfw_crash_bc_is_valid(&rep->bc)) ? 1 : 0;
    crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), "BC_VALID=");
    crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), (uint32_t)bc_ok);
    if (bc_ok) {
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " SCR=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->bc.screen);
        crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '(');
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), crash_screen_name(rep->bc.screen));
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), ") LIB=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->bc.active_lib);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " FLAGS=");
        crash_put_hex(hdr, &hp, (uint32_t)sizeof(hdr), rep->bc.flags, 2);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " UP_MS=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->bc.uptime_ms);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " BC_VBAT=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), rep->bc.vbat_mv);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " TAG=");
        for (uint32_t i = 0u; i < (uint32_t)sizeof(rep->bc.tag) && rep->bc.tag[i] != '\0'; i++) {
            crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), crash_sanitize_char(rep->bc.tag[i]));
        }
    }
    crash_put_ch(hdr, &hp, (uint32_t)sizeof(hdr), '\n');

    if (ring_ok) {
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), "--- LOG RING (widx=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), widx);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " drop=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), drop);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), " len=");
        crash_put_u32(hdr, &hp, (uint32_t)sizeof(hdr), ring_len);
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), ") ---\n");
    } else {
        crash_put_str(hdr, &hp, (uint32_t)sizeof(hdr), "--- LOG RING (unavailable) ---\n");
    }

    int need_nl = 0;
    if (ring_len > 0u) {
        char last_c = log_ring->buf[(widx - 1u) & (OPENFW_LOG_SIZE - 1u)];
        if (last_c != '\n') {
            need_nl = 1;
        }
    }
    const char *ftr = need_nl ? "\n=== END CRASH REPORT ===\n\n"
                              : "=== END CRASH REPORT ===\n\n";
    uint32_t ftr_len   = crash_str_len(ftr);
    uint32_t new_bytes = hp + ring_len + ftr_len;

    /* Distinguish missing crash.log (1) from transient SD read failure (-1) so
     * a temporary read glitch can never overwrite readable crash history. */
    exfat_dir_pos_t dpos = { 0 };
    exfat_entry_t   old_ent;
    int find_rc = exfat_find_in_dir_resume(vol, &cas_dir, "crash.log", &dpos, 0, 0, &old_ent);
    if (find_rc < 0) {
        return -1;
    }
    if (find_rc == 0 && old_ent.is_dir) {
        return -1;
    }
    int have_old = (find_rc == 0 && old_ent.size > 0u) ? 1 : 0;

    /* Idempotency guard: if a prior exfat_replace_file() already published this exact
     * report before post-publish cleanup failed, avoid appending a duplicate copy. */
    if (have_old && old_ent.size >= (uint64_t)new_bytes &&
        old_ent.valid_data_len >= old_ent.size && hp > 0u) {
        char     chk[256];
        uint32_t chk_want = (hp < (uint32_t)sizeof(chk)) ? hp : (uint32_t)sizeof(chk);
        uint32_t chk_got  = 0u;
        uint64_t rep_off  = old_ent.size - (uint64_t)new_bytes;
        if (exfat_read_file(vol, &old_ent, rep_off, chk, chk_want, &chk_got) != 0) {
            return -1;
        }
        if (chk_got == chk_want) {
            int same = 1;
            for (uint32_t i = 0u; i < chk_want; i++) {
                if (chk[i] != hdr[i]) {
                    same = 0;
                    break;
                }
            }
            if (same) {
                (void)exfat_delete_file(vol, "/cassini", "crash.tmp");
                return 0;
            }
        }
    }

    (void)exfat_delete_file(vol, "/cassini", "crash.tmp");
    exfat_writer_t w;
    if (exfat_create_file(vol, "/cassini", "crash.tmp", &w) != 0) {
        return -1;
    }

    if (have_old) {
        if (crash_copy_old_tail(vol, &old_ent, new_bytes, &w) != 0) {
            goto fail_writer;
        }
    }

    if (exfat_write(&w, hdr, hp) != 0) {
        goto fail_writer;
    }
    if (ring_len > 0u) {
        if (!wrapped) {
            if (crash_write_ring_slice(&w, log_ring->buf, 0u, ring_len) != 0) {
                goto fail_writer;
            }
        } else {
            uint32_t start     = widx & (OPENFW_LOG_SIZE - 1u);
            uint32_t first_len = OPENFW_LOG_SIZE - start;
            if (crash_write_ring_slice(&w, log_ring->buf, start, first_len) != 0 ||
                (start > 0u && crash_write_ring_slice(&w, log_ring->buf, 0u, start) != 0)) {
                goto fail_writer;
            }
        }
    }
    if (exfat_write(&w, ftr, ftr_len) != 0) {
        goto fail_writer;
    }
    if (exfat_close_file(&w) != 0) {
        goto fail_writer;
    }
    if (exfat_replace_file(vol, "/cassini", "crash.tmp", "crash.log") != 0) {
        (void)exfat_delete_file(vol, "/cassini", "crash.tmp");
        return -1;
    }
    return 0;

fail_writer:
    (void)exfat_abort_writer(&w);
    (void)exfat_delete_file(vol, "/cassini", "crash.tmp");
    return -1;
}
