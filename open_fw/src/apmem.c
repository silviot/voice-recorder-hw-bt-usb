/*
 * Cassini OpenFW — per-folder autoplay memory (see include/openfw_apmem.h)
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include "openfw_apmem.h"

#define HDR_BYTES    16u
#define SLOT_BYTES   16u
#define OFF_MAGIC    0u
#define OFF_SEQ      4u
#define OFF_LSEC     8u
#define OFF_VER      9u
#define OFF_CRC      10u

_Static_assert(HDR_BYTES + APMEM_SLOTS_PER_SEC * SLOT_BYTES == 512u, "slot sector layout");
_Static_assert(HDR_BYTES + APMEM_FOCUS_CAP + 8u + 156u <= 512u, "header sector layout");

/* Logical 0 payload bytes 72..227 (physical sector bytes 88..243): 156-byte WAL migration journal
 * {phase u16, flags u16, old_hash u32, old_tag u32, new_hash u32, new_tag u32, orig_pos u32,
 *  orig_new_pos u32, old_name[64], new_name[64]}; all-zero (MIG_PHASE_IDLE) when idle. */
#define OFF_MIG_JOURNAL    (HDR_BYTES + APMEM_FOCUS_CAP + 8u)
#define MIG_JOURNAL_BYTES  156u
#define MIG_PHASE_IDLE     0u
#define MIG_PHASE_COPY     1u
#define MIG_PHASE_CLEAN    2u
#define MIG_FLAG_FOCUS     (1u << 0)
#define MIG_FLAG_CHECK_FS  (1u << 1)

/* One A/B pair; static so the player-loop save path does not need 1 KiB of stack. */
static uint8_t g_pair[1024] __attribute__((aligned(4)));

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void bzero_n(uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

/* ------------------------------------------------------------------------- */
/* Record format                                                             */
/* ------------------------------------------------------------------------- */

uint32_t apmem_name_hash(const char *name)
{
    uint32_t h = 2166136261u;
    if (name) {
        for (; *name != '\0'; name++) {
            h ^= (uint8_t)lower(*name);
            h *= 16777619u;
        }
    }
    return h ? h : 1u; /* 0 marks an empty slot */
}

uint32_t apmem_slot_lsec(uint32_t hash)
{
    return 1u + (hash % APMEM_SLOT_LSECS);
}

/* CRC-16/CCITT-FALSE over the sector with the crc field (bytes 10..11) skipped */
static uint16_t sec_crc(const uint8_t sec[512])
{
    uint16_t crc = 0xFFFFu;
    for (uint32_t i = 0u; i < 512u; i++) {
        if (i == OFF_CRC || i == OFF_CRC + 1u) {
            continue;
        }
        crc ^= (uint16_t)((uint16_t)sec[i] << 8);
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

void apmem_sec_empty(uint8_t sec[512], uint32_t lsec)
{
    bzero_n(sec, 512u);
    sec[OFF_LSEC] = (uint8_t)lsec;
}

void apmem_sec_seal(uint8_t sec[512], uint32_t lsec, uint32_t seq)
{
    wr32(sec + OFF_MAGIC, APMEM_MAGIC);
    wr32(sec + OFF_SEQ, seq);
    sec[OFF_LSEC] = (uint8_t)lsec;
    sec[OFF_VER]  = (uint8_t)APMEM_VERSION;
    uint16_t crc = sec_crc(sec);
    sec[OFF_CRC]      = (uint8_t)crc;
    sec[OFF_CRC + 1u] = (uint8_t)(crc >> 8);
}

int apmem_sec_valid(const uint8_t sec[512], uint32_t lsec, uint32_t *seq)
{
    if (rd32(sec + OFF_MAGIC) != APMEM_MAGIC || sec[OFF_LSEC] != (uint8_t)lsec ||
        sec[OFF_VER] != (uint8_t)APMEM_VERSION) {
        return 0;
    }
    uint16_t crc = (uint16_t)(sec[OFF_CRC] | ((uint16_t)sec[OFF_CRC + 1u] << 8));
    if (crc != sec_crc(sec)) {
        return 0;
    }
    if (seq) {
        *seq = rd32(sec + OFF_SEQ);
    }
    return 1;
}

int apmem_pick_copy(const uint8_t pair[1024], uint32_t lsec, uint32_t *seq)
{
    uint32_t sa = 0u, sb = 0u;
    int va = apmem_sec_valid(pair, lsec, &sa);
    int vb = apmem_sec_valid(pair + 512, lsec, &sb);
    int pick = -1;
    if (va && vb) {
        pick = ((int32_t)(sb - sa) > 0) ? 1 : 0; /* wrap-safe newest */
    } else if (va) {
        pick = 0;
    } else if (vb) {
        pick = 1;
    }
    if (seq) {
        *seq = (pick == 0) ? sa : (pick == 1) ? sb : 0u;
    }
    return pick;
}

static uint8_t *slot_at(uint8_t *sec, uint32_t i)
{
    return sec + HDR_BYTES + i * SLOT_BYTES;
}

int apmem_slot_get(const uint8_t sec[512], uint32_t hash, uint32_t size_tag, uint32_t *pos)
{
    for (uint32_t i = 0u; i < APMEM_SLOTS_PER_SEC; i++) {
        const uint8_t *s = sec + HDR_BYTES + i * SLOT_BYTES;
        if (rd32(s) == hash && rd32(s + 4u) == size_tag) {
            if (pos) {
                *pos = rd32(s + 8u);
            }
            return 1;
        }
    }
    return 0;
}

static int slot_has_hash(const uint8_t sec[512], uint32_t hash)
{
    for (uint32_t i = 0u; i < APMEM_SLOTS_PER_SEC; i++) {
        const uint8_t *s = sec + HDR_BYTES + i * SLOT_BYTES;
        if (rd32(s) == hash) {
            return 1;
        }
    }
    return 0;
}

static int slot_set_ex(uint8_t sec[512], uint32_t hash, uint32_t size_tag,
                       uint32_t pos, uint32_t stamp,
                       uint32_t prot_hash, uint32_t prot_tag)
{
    int empty = -1, oldest = -1;
    uint32_t oldest_stamp = 0u;
    for (uint32_t i = 0u; i < APMEM_SLOTS_PER_SEC; i++) {
        uint8_t *s = slot_at(sec, i);
        uint32_t h = rd32(s);
        uint32_t t = rd32(s + 4u);
        if (h == hash && t == size_tag) {
            if (pos == 0u) {
                bzero_n(s, SLOT_BYTES);
                return 1;
            }
            if (rd32(s + 8u) == pos) {
                return 0;
            }
            wr32(s + 8u, pos);
            wr32(s + 12u, stamp);
            return 1;
        }
        if (h == 0u) {
            if (empty < 0) {
                empty = (int)i;
            }
        } else if (!(prot_hash != 0u && h == prot_hash && t == prot_tag)) {
            if (oldest < 0 || (int32_t)(rd32(s + 12u) - oldest_stamp) < 0) {
                oldest       = (int)i;
                oldest_stamp = rd32(s + 12u);
            }
        }
    }
    if (pos == 0u || (empty < 0 && oldest < 0)) {
        return 0; /* nothing stored, nothing to clear */
    }
    uint8_t *s = slot_at(sec, (uint32_t)((empty >= 0) ? empty : oldest));
    wr32(s, hash);
    wr32(s + 4u, size_tag);
    wr32(s + 8u, pos);
    wr32(s + 12u, stamp);
    return 1;
}

int apmem_slot_set(uint8_t sec[512], uint32_t hash, uint32_t size_tag, uint32_t pos, uint32_t stamp)
{
    return slot_set_ex(sec, hash, size_tag, pos, stamp, 0u, 0u);
}

void apmem_hdr_get_focus(const uint8_t sec[512], char *out, uint32_t cap)
{
    if (!out || cap == 0u) {
        return;
    }
    uint32_t i = 0u;
    while (i + 1u < cap && i < APMEM_FOCUS_CAP - 1u && sec[HDR_BYTES + i] != 0u) {
        out[i] = (char)sec[HDR_BYTES + i];
        i++;
    }
    out[i] = '\0';
}

int apmem_hdr_set_focus(uint8_t sec[512], const char *name)
{
    uint8_t buf[APMEM_FOCUS_CAP];
    bzero_n(buf, APMEM_FOCUS_CAP);
    for (uint32_t i = 0u; name && name[i] != '\0' && i < APMEM_FOCUS_CAP - 1u; i++) {
        buf[i] = (uint8_t)name[i];
    }
    int changed = 0;
    for (uint32_t i = 0u; i < APMEM_FOCUS_CAP; i++) {
        if (sec[HDR_BYTES + i] != buf[i]) {
            sec[HDR_BYTES + i] = buf[i];
            changed = 1;
        }
    }
    return changed;
}

void apmem_hdr_get_book_summary(const uint8_t sec[512], apmem_book_summary_t *out)
{
    if (!sec || !out) {
        return;
    }
    const uint8_t *p = sec + HDR_BYTES + APMEM_FOCUS_CAP;
    out->total_chapters     = rd16(p + 0u);
    out->done_chapters      = rd16(p + 2u);
    out->cur_chapter_1based = rd16(p + 4u);
}

int apmem_hdr_set_book_summary(uint8_t sec[512], const apmem_book_summary_t *sum)
{
    if (!sec || !sum) {
        return 0;
    }
    uint8_t buf[6];
    wr16(buf + 0u, sum->total_chapters);
    wr16(buf + 2u, sum->done_chapters);
    wr16(buf + 4u, sum->cur_chapter_1based);
    uint8_t *p = sec + HDR_BYTES + APMEM_FOCUS_CAP;
    int changed = 0;
    for (uint32_t i = 0u; i < 6u; i++) {
        if (p[i] != buf[i]) {
            p[i] = buf[i];
            changed = 1;
        }
    }
    return changed;
}

/* ------------------------------------------------------------------------- */
/* Behaviour policy                                                          */
/* ------------------------------------------------------------------------- */

static uint32_t tail_sec_for(uint32_t dur_sec)
{
    uint32_t t = dur_sec / 10u;
    return (t < APMEM_TAIL_SEC) ? t : APMEM_TAIL_SEC;
}

uint32_t apmem_resume_pos(uint32_t saved_sec, uint32_t dur_sec)
{
    if (saved_sec == 0u || saved_sec == APMEM_POS_DONE || dur_sec == 0u) {
        return 0u; /* unknown length or finished: restart at 0:00 */
    }
    uint32_t tail = tail_sec_for(dur_sec);
    if (saved_sec >= dur_sec - tail) {
        return 0u; /* past the end or in the closing seconds: treat as finished */
    }
    return saved_sec;
}

uint32_t apmem_store_pos(uint32_t pos_sec, uint32_t dur_sec, int ended)
{
    if (ended) {
        return APMEM_POS_DONE;
    }
    if (dur_sec == 0u) {
        return 0u;
    }
    uint32_t tail = tail_sec_for(dur_sec);
    if (pos_sec >= dur_sec - tail) {
        return APMEM_POS_DONE;
    }
    return pos_sec;
}

void apmem_sched_start(apmem_sched_t *s, uint32_t now_ms, uint32_t pos_sec)
{
    s->last_save_ms = now_ms;
    s->saved_pos    = pos_sec;
    s->prev_state   = 0u;
}

int apmem_sched_tick(apmem_sched_t *s, uint32_t now_ms, uint32_t pos_sec,
                     uint8_t play_state, uint16_t batt_mv)
{
    uint8_t prev = s->prev_state;
    s->prev_state = play_state;
    if (pos_sec == s->saved_pos) {
        return 0;
    }
    uint32_t since = (uint32_t)(now_ms - s->last_save_ms);
    if (play_state == 1u) {
        /* Pause edge: the listener may walk away now. Skips while paused are
         * coalesced to one write per APMEM_PAUSED_COALESCE_MS. */
        return (prev != 1u || since >= APMEM_PAUSED_COALESCE_MS) ? 1 : 0;
    }
    if (play_state != 0u) {
        return 0; /* ended: the caller stores 0 when the track is left */
    }
    uint32_t period = (batt_mv != 0u && batt_mv < APMEM_LOWBAT_MV) ? APMEM_SAVE_LOWBAT_MS
                                                                    : APMEM_SAVE_PERIOD_MS;
    return (since >= period) ? 1 : 0;
}

void apmem_sched_saved(apmem_sched_t *s, uint32_t now_ms, uint32_t pos_sec)
{
    s->last_save_ms = now_ms;
    s->saved_pos    = pos_sec;
}

/* ------------------------------------------------------------------------- */
/* Storage                                                                   */
/* ------------------------------------------------------------------------- */

static int join_path(char *out, uint32_t cap, const char *dir, const char *name)
{
    uint32_t p = 0u;
    if (!dir || !name || dir[0] == '\0') {
        return -1;
    }
    if (dir[0] != '/') {
        if (p + 1u >= cap) return -1;
        out[p++] = '/';
    }
    for (uint32_t i = 0u; dir[i] != '\0'; i++) {
        if (p + 1u >= cap) return -1;
        out[p++] = dir[i];
    }
    if (p > 0u && out[p - 1u] != '/') {
        if (p + 1u >= cap) return -1;
        out[p++] = '/';
    }
    for (uint32_t i = 0u; name[i] != '\0'; i++) {
        if (p + 1u >= cap) return -1;
        out[p++] = name[i];
    }
    out[p] = '\0';
    return 0;
}

int apmem_file_tag(exfat_vol_t *vol, const char *dir, const char *name, uint32_t *tag)
{
    char path[EXFAT_MAX_NAME + 160];
    exfat_entry_t ent;
    if (!vol || join_path(path, (uint32_t)sizeof(path), dir, name) != 0 ||
        exfat_find_path(vol, path, &ent) != 0 || ent.is_dir) {
        return -1;
    }
    if (tag) {
        *tag = (uint32_t)ent.size;
    }
    return 0;
}

/* Cached .autoplay.state directory entry so periodic 60 s saves avoid re-walking directories. */
static struct {
    const exfat_vol_t *vol;
    const blkdev_t    *dev;
    uint32_t           part_lba;
    uint32_t           heap_lba;
    uint32_t           cluster_count;
    char               dir[160];
    exfat_entry_t      ent;
    uint8_t            valid;
    uint8_t            mig_checked;
} g_state_cache;

void apmem_invalidate_cache(void)
{
    g_state_cache.valid       = 0u;
    g_state_cache.mig_checked = 0u;
}

static int state_usable(const exfat_entry_t *ent)
{
    return !ent->is_dir && ent->size == APMEM_FILE_BYTES &&
           ent->valid_data_len >= APMEM_FILE_BYTES && ent->first_cluster >= 2u;
}

static int dir_eq_ci(const char *a, const char *b)
{
    uint32_t i = 0u;
    while (a[i] != '\0' && b[i] != '\0') {
        if (lower(a[i]) != lower(b[i])) {
            return 0;
        }
        i++;
    }
    return a[i] == '\0' && b[i] == '\0';
}

static int cache_matches(const exfat_vol_t *vol, const char *dir)
{
    return g_state_cache.valid &&
           g_state_cache.vol == vol &&
           g_state_cache.dev == vol->dev &&
           g_state_cache.part_lba == vol->part_lba &&
           g_state_cache.heap_lba == vol->heap_lba &&
           g_state_cache.cluster_count == vol->cluster_count &&
           dir_eq_ci(g_state_cache.dir, dir);
}

static void cache_store(const exfat_vol_t *vol, const char *dir, const exfat_entry_t *ent)
{
    if (!vol || !dir || !ent || !state_usable(ent)) {
        return;
    }
    uint32_t i = 0u;
    while (dir[i] != '\0') {
        if (i + 1u >= (uint32_t)sizeof(g_state_cache.dir)) {
            g_state_cache.valid = 0u;
            return;
        }
        g_state_cache.dir[i] = dir[i];
        i++;
    }
    g_state_cache.dir[i]        = '\0';
    g_state_cache.vol           = vol;
    g_state_cache.dev           = vol->dev;
    g_state_cache.part_lba      = vol->part_lba;
    g_state_cache.heap_lba      = vol->heap_lba;
    g_state_cache.cluster_count = vol->cluster_count;
    g_state_cache.ent           = *ent;
    g_state_cache.valid         = 1u;
    g_state_cache.mig_checked   = 0u;
}

/* Tri-state directory traversal to resolve dir into its directory entry (*out_dir):
 *   0 = found directory
 *   1 = confirmed absent (or a component is a regular file)
 *  -1 = storage I/O error or invalid arguments */
static int open_dir_tri(exfat_vol_t *vol, const char *dir, exfat_entry_t *out_dir)
{
    if (!vol || !dir || dir[0] == '\0' || !out_dir) {
        return -1;
    }
    exfat_entry_t cur = {
        .first_cluster = vol->root_dir_cluster,
        .no_fat_chain  = 0u,
        .is_dir        = 1u,
    };
    uint32_t p = 0u;
    while (dir[p] != '\0') {
        while (dir[p] == '/') {
            p++;
        }
        if (dir[p] == '\0') {
            break;
        }
        char comp[EXFAT_MAX_NAME];
        uint32_t clen = 0u;
        while (dir[p] != '\0' && dir[p] != '/') {
            if (clen + 1u >= (uint32_t)sizeof(comp)) {
                return -1;
            }
            comp[clen++] = dir[p++];
        }
        comp[clen] = '\0';
        exfat_dir_pos_t dpos = {0};
        exfat_entry_t next;
        int rc = exfat_find_in_dir_resume(vol, &cur, comp, &dpos, 0, 0, &next);
        if (rc == 1) {
            return 1;
        }
        if (rc != 0) {
            return -1;
        }
        if (!next.is_dir) {
            return 1;
        }
        cur = next;
    }
    *out_dir = cur;
    return 0;
}

/* Tri-state exact-identity file check in dir:
 *   1 = regular file exists with (uint32_t)ent.size == size_tag
 *   0 = confirmed absent (or is_dir, or different size_tag)
 *  -1 = storage I/O error */
static int file_exists_exact_tri(exfat_vol_t *vol, const char *dir, const char *name, uint32_t size_tag)
{
    if (!name || name[0] == '\0') {
        return 0;
    }
    exfat_entry_t dir_ent;
    int drc = open_dir_tri(vol, dir, &dir_ent);
    if (drc < 0) {
        return -1;
    }
    if (drc != 0) {
        return 0;
    }
    exfat_dir_pos_t fpos = {0};
    exfat_entry_t fent;
    int frc = exfat_find_in_dir_resume(vol, &dir_ent, name, &fpos, 0, 0, &fent);
    if (frc == 1) {
        return 0;
    }
    if (frc != 0) {
        return -1;
    }
    if (fent.is_dir || (uint32_t)fent.size != size_tag) {
        return 0;
    }
    return 1;
}

/* Tri-state read-only .autoplay.state lookup:
 *   0 = found and usable (*ent populated)
 *   1 = confirmed absent (missing parent dir, missing .autoplay.state, or incomplete truncated file)
 *  -1 = storage I/O error or invalid arguments */
static int state_open_tri(exfat_vol_t *vol, const char *dir, exfat_entry_t *ent)
{
    if (!vol || !dir || dir[0] == '\0' || !ent) {
        return -1;
    }
    if (cache_matches(vol, dir) && state_usable(&g_state_cache.ent)) {
        *ent = g_state_cache.ent;
        return 0;
    }
    exfat_entry_t cur;
    int drc = open_dir_tri(vol, dir, &cur);
    if (drc != 0) {
        return drc;
    }
    exfat_dir_pos_t spos = {0};
    int src = exfat_find_in_dir_resume(vol, &cur, APMEM_STATE_NAME, &spos, 0, 0, ent);
    if (src == 1) {
        return 1;
    }
    if (src != 0) {
        return -1;
    }
    if (!state_usable(ent)) {
        return 1;
    }
    cache_store(vol, dir, ent);
    return 0;
}

/* Find (and with create != 0, create once) the folder's state file. */
static int state_open(exfat_vol_t *vol, const char *dir, int create, exfat_entry_t *ent)
{
    char path[EXFAT_MAX_NAME + 160];
    if (!vol || join_path(path, (uint32_t)sizeof(path), dir, APMEM_STATE_NAME) != 0) {
        return -1;
    }
    if (!create && cache_matches(vol, dir) && state_usable(&g_state_cache.ent)) {
        *ent = g_state_cache.ent;
        return 0;
    }
    if (exfat_find_path(vol, path, ent) == 0) {
        if (state_usable(ent)) {
            cache_store(vol, dir, ent);
            return 0;
        }
        if (!create || ent->is_dir) {
            return -1;
        }
        apmem_invalidate_cache();
        /* Truncated by a power cut during the one-time creation: start over */
        if (exfat_delete_file(vol, dir, APMEM_STATE_NAME) != 0) {
            return -1;
        }
    } else if (!create) {
        return -1;
    }

    apmem_invalidate_cache();
    exfat_writer_t w;
    if (exfat_create_file(vol, dir, APMEM_STATE_NAME, &w) != 0) {
        return -1;
    }
    bzero_n(g_pair, 512u);
    int rc = 0;
    for (uint32_t i = 0u; i < APMEM_LSECS * 2u && rc == 0; i++) {
        rc = exfat_write(&w, g_pair, 512u);
    }
    if (exfat_close_file(&w) != 0 || rc != 0) {
        (void)exfat_abort_writer(&w);
        (void)exfat_delete_file(vol, dir, APMEM_STATE_NAME);
        return -1;
    }
    if (exfat_find_path(vol, path, ent) != 0 || !state_usable(ent)) {
        return -1;
    }
    cache_store(vol, dir, ent);
    g_state_cache.mig_checked = 1u; /* freshly zeroed file has no pending journal */
    return 0;
}

/* Load logical sector lsec into g_pair; returns newest copy index or -1. */
static int load_pair(exfat_vol_t *vol, const exfat_entry_t *ent, uint32_t lsec, uint32_t *seq)
{
    uint32_t got = 0u;
    if (exfat_read_file(vol, ent, (uint64_t)lsec * 1024u, g_pair, 1024u, &got) != 0 || got != 1024u) {
        apmem_invalidate_cache();
        bzero_n(g_pair, 1024u);
        return -2;
    }
    return apmem_pick_copy(g_pair, lsec, seq);
}

typedef int (*apmem_edit_fn)(uint8_t *sec, uint32_t stamp, const void *arg);

static int edit_lsec_ent(exfat_vol_t *vol, const exfat_entry_t *ent, uint32_t lsec,
                         apmem_edit_fn edit, const void *arg)
{
    uint32_t seq = 0u;
    int cur = load_pair(vol, ent, lsec, &seq);
    if (cur == -2) {
        return -1;
    }
    uint8_t *work = (cur == 1) ? g_pair + 512 : g_pair;
    if (cur < 0) {
        apmem_sec_empty(work, lsec);
    }
    uint32_t new_seq = seq + 1u;
    if (!edit(work, new_seq, arg)) {
        return 0; /* unchanged: no write at all */
    }
    apmem_sec_seal(work, lsec, new_seq);
    uint32_t target = (cur == 0) ? 1u : 0u; /* overwrite the older / invalid copy */
    if (exfat_overwrite_sector(vol, ent, (uint64_t)(lsec * 2u + target) * 512u, work) != 0) {
        apmem_invalidate_cache();
        return -1;
    }
    return 0;
}

/* Read-modify-write of one logical sector: exactly one data-sector write. */
static int edit_lsec(exfat_vol_t *vol, const char *dir, uint32_t lsec, int may_create,
                     apmem_edit_fn edit, const void *arg)
{
    exfat_entry_t ent;
    if (state_open(vol, dir, 0, &ent) != 0) {
        if (!may_create || state_open(vol, dir, 1, &ent) != 0) {
            return may_create ? -1 : 0;
        }
    }
    return edit_lsec_ent(vol, &ent, lsec, edit, arg);
}

int apmem_load_pos(exfat_vol_t *vol, const char *dir, const char *name, uint32_t size_tag,
                   uint32_t *pos)
{
    exfat_entry_t ent;
    if (!name || state_open(vol, dir, 0, &ent) != 0) {
        return -1;
    }
    uint32_t hash = apmem_name_hash(name);
    uint32_t lsec = apmem_slot_lsec(hash);
    int cur = load_pair(vol, &ent, lsec, 0);
    if (cur == -2) {
        return -2;
    }
    if (cur < 0) {
        return -1;
    }
    return apmem_slot_get(g_pair + (cur ? 512 : 0), hash, size_tag, pos) ? 0 : -1;
}

static void copy_fixed_name(char dst[APMEM_FOCUS_CAP], const char *src)
{
    bzero_n((uint8_t *)dst, APMEM_FOCUS_CAP);
    if (!src) {
        return;
    }
    for (uint32_t i = 0u; i + 1u < APMEM_FOCUS_CAP && src[i] != '\0'; i++) {
        dst[i] = src[i];
    }
}

static void read_fixed_name(const uint8_t *src, char *out, uint32_t cap)
{
    if (!out || cap == 0u) {
        return;
    }
    uint32_t lim = (cap - 1u < APMEM_FOCUS_CAP - 1u) ? (cap - 1u) : (APMEM_FOCUS_CAP - 1u);
    uint32_t i = 0u;
    for (; i < lim && src[i] != 0u; i++) {
        out[i] = (char)src[i];
    }
    out[i] = '\0';
}

int apmem_load_focus(exfat_vol_t *vol, const char *dir, char *out, uint32_t cap)
{
    exfat_entry_t ent;
    if (!out || cap == 0u) {
        return -1;
    }
    out[0] = '\0';
    if (state_open(vol, dir, 0, &ent) != 0) {
        return -1;
    }
    int cur = load_pair(vol, &ent, 0u, 0);
    if (cur < 0) {
        return -1;
    }
    const uint8_t *sec = g_pair + (cur ? 512 : 0);
    apmem_hdr_get_focus(sec, out, cap);
    const uint8_t *jp = sec + OFF_MIG_JOURNAL;
    uint16_t phase = rd16(jp + 0u);
    uint16_t flags = rd16(jp + 2u);
    if ((phase == MIG_PHASE_COPY || phase == MIG_PHASE_CLEAN) && (flags & MIG_FLAG_FOCUS) != 0u) {
        uint32_t j_old_t = rd32(jp + 8u);
        uint32_t j_new_t = rd32(jp + 16u);
        char j_old_name[APMEM_FOCUS_CAP];
        char j_new_name[APMEM_FOCUS_CAP];
        read_fixed_name(jp + 28u, j_old_name, (uint32_t)sizeof(j_old_name));
        read_fixed_name(jp + 92u, j_new_name, (uint32_t)sizeof(j_new_name));
        if (j_old_name[0] != '\0' && j_new_name[0] != '\0' && dir_eq_ci(out, j_old_name)) {
            int forward_focus = 1;
            if ((flags & MIG_FLAG_CHECK_FS) != 0u) {
                forward_focus = (file_exists_exact_tri(vol, dir, j_old_name, j_old_t) == 0 &&
                                 file_exists_exact_tri(vol, dir, j_new_name, j_new_t) == 1) ? 1 : 0;
            }
            if (forward_focus) {
                uint32_t i = 0u;
                for (; i + 1u < cap && j_new_name[i] != '\0'; i++) {
                    out[i] = j_new_name[i];
                }
                out[i] = '\0';
            }
        }
    }
    return (out[0] != '\0') ? 0 : -1;
}

typedef struct {
    uint32_t hash;
    uint32_t tag;
    uint32_t pos;
    uint32_t prot_hash;
    uint32_t prot_tag;
} pos_arg_t;

static int edit_pos(uint8_t *sec, uint32_t stamp, const void *arg)
{
    const pos_arg_t *a = (const pos_arg_t *)arg;
    return slot_set_ex(sec, a->hash, a->tag, a->pos, stamp, a->prot_hash, a->prot_tag);
}

static int edit_focus(uint8_t *sec, uint32_t stamp, const void *arg)
{
    (void)stamp;
    return apmem_hdr_set_focus(sec, (const char *)arg);
}

typedef struct {
    uint16_t    phase;
    uint16_t    flags;
    uint32_t    old_hash;
    uint32_t    old_tag;
    uint32_t    new_hash;
    uint32_t    new_tag;
    uint32_t    orig_pos;
    uint32_t    orig_new_pos;
    const char *old_name;
    const char *new_name;
    int         apply_focus;
} mig_hdr_arg_t;

static int edit_mig_hdr(uint8_t *sec, uint32_t stamp, const void *arg)
{
    (void)stamp;
    const mig_hdr_arg_t *a = (const mig_hdr_arg_t *)arg;
    uint8_t *jp = sec + OFF_MIG_JOURNAL;
    uint8_t  want[MIG_JOURNAL_BYTES];
    bzero_n(want, (uint32_t)sizeof(want));
    if (a->phase != MIG_PHASE_IDLE) {
        wr16(want + 0u,  a->phase);
        wr16(want + 2u,  a->flags);
        wr32(want + 4u,  a->old_hash);
        wr32(want + 8u,  a->old_tag);
        wr32(want + 12u, a->new_hash);
        wr32(want + 16u, a->new_tag);
        wr32(want + 20u, a->orig_pos);
        wr32(want + 24u, a->orig_new_pos);
        copy_fixed_name((char *)(void *)(want + 28u), a->old_name);
        copy_fixed_name((char *)(void *)(want + 92u), a->new_name);
    }
    int changed = 0;
    for (uint32_t i = 0u; i < MIG_JOURNAL_BYTES; i++) {
        if (jp[i] != want[i]) {
            jp[i]   = want[i];
            changed = 1;
        }
    }
    if (a->apply_focus && a->old_name && a->new_name &&
        a->old_name[0] != '\0' && a->new_name[0] != '\0') {
        char cur_focus[APMEM_FOCUS_CAP];
        apmem_hdr_get_focus(sec, cur_focus, (uint32_t)sizeof(cur_focus));
        if (dir_eq_ci(cur_focus, a->old_name)) {
            if (apmem_hdr_set_focus(sec, a->new_name)) {
                changed = 1;
            }
        }
    }
    return changed;
}

static int recover_mig_journal(exfat_vol_t *vol, const char *dir, const exfat_entry_t *ent);

int apmem_save_pos(exfat_vol_t *vol, const char *dir, const char *name, uint32_t size_tag,
                   uint32_t pos)
{
    if (!vol || !name || name[0] == '\0') {
        return -1;
    }
    pos_arg_t a = { apmem_name_hash(name), size_tag, pos, 0u, 0u };
    if (pos == 0u) {
        /* Clearing a position never creates the state file; recover any outstanding WAL journal first
         * so an explicit user reset to 0 linearizes after the pending migration and never resurrects. */
        exfat_entry_t ent;
        int st = state_open_tri(vol, dir, &ent);
        if (st == 1) {
            return 0;
        }
        if (st < 0) {
            return -1;
        }
        if (recover_mig_journal(vol, dir, &ent) != 0) {
            return -1;
        }
        return edit_lsec_ent(vol, &ent, apmem_slot_lsec(a.hash), edit_pos, &a);
    }
    exfat_entry_t ent;
    int st = state_open_tri(vol, dir, &ent);
    if (st < 0) {
        return -1;
    }
    if (st == 0) {
        if (!cache_matches(vol, dir) || !g_state_cache.mig_checked) {
            if (recover_mig_journal(vol, dir, &ent) != 0) {
                return -1;
            }
        }
        return edit_lsec_ent(vol, &ent, apmem_slot_lsec(a.hash), edit_pos, &a);
    }
    if (state_open(vol, dir, 1, &ent) != 0) {
        return -1;
    }
    return edit_lsec_ent(vol, &ent, apmem_slot_lsec(a.hash), edit_pos, &a);
}

int apmem_save_focus(exfat_vol_t *vol, const char *dir, const char *name)
{
    if (!vol || !name || name[0] == '\0') {
        return -1;
    }
    exfat_entry_t ent;
    int st = state_open_tri(vol, dir, &ent);
    if (st < 0) {
        return -1;
    }
    if (st == 0) {
        if (!cache_matches(vol, dir) || !g_state_cache.mig_checked) {
            if (recover_mig_journal(vol, dir, &ent) != 0) {
                return -1;
            }
        }
        return edit_lsec_ent(vol, &ent, 0u, edit_focus, name);
    }
    if (state_open(vol, dir, 1, &ent) != 0) {
        return -1;
    }
    return edit_lsec_ent(vol, &ent, 0u, edit_focus, name);
}

int apmem_load_book_summary(exfat_vol_t *vol, const char *dir, apmem_book_summary_t *out)
{
    exfat_entry_t ent;
    if (!vol || !dir || !out) {
        return -1;
    }
    if (state_open(vol, dir, 0, &ent) != 0) {
        return -1;
    }
    int cur = load_pair(vol, &ent, 0u, 0);
    if (cur == -2) {
        return -2;
    }
    if (cur < 0) {
        return -1;
    }
    apmem_hdr_get_book_summary(g_pair + (cur ? 512 : 0), out);
    return 0;
}

int apmem_load_book_batch(exfat_vol_t *vol, const char *dir,
                          const char *const *names, const uint32_t *size_tags,
                          uint32_t count, uint32_t *out_pos)
{
    if (!vol || !dir || (!out_pos && count > 0u)) {
        return -1;
    }
    for (uint32_t i = 0u; i < count; i++) {
        out_pos[i] = 0u;
    }
    if (count == 0u || !names || !size_tags) {
        return 0;
    }
    exfat_entry_t ent;
    if (state_open(vol, dir, 0, &ent) != 0) {
        return -1;
    }
    uint16_t needed_mask = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        if (names[i] && names[i][0] != '\0') {
            uint32_t lsec = apmem_slot_lsec(apmem_name_hash(names[i]));
            needed_mask |= (uint16_t)(1u << lsec);
        }
    }
    for (uint32_t lsec = 1u; lsec <= APMEM_SLOT_LSECS; lsec++) {
        if ((needed_mask & (uint16_t)(1u << lsec)) == 0u) {
            continue;
        }
        int cur = load_pair(vol, &ent, lsec, 0);
        if (cur == -2) {
            return -2;
        }
        if (cur < 0) {
            continue;
        }
        const uint8_t *sec = g_pair + (cur ? 512 : 0);
        for (uint32_t i = 0u; i < count; i++) {
            if (!names[i] || names[i][0] == '\0') {
                continue;
            }
            uint32_t h = apmem_name_hash(names[i]);
            if (apmem_slot_lsec(h) == lsec) {
                uint32_t pos = 0u;
                if (apmem_slot_get(sec, h, size_tags[i], &pos)) {
                    out_pos[i] = pos;
                }
            }
        }
    }
    return 0;
}

static int recover_mig_journal(exfat_vol_t *vol, const char *dir, const exfat_entry_t *ent)
{
    int fcur = load_pair(vol, ent, 0u, 0);
    if (fcur == -2) {
        return -1;
    }
    if (fcur < 0) {
        if (cache_matches(vol, dir)) {
            g_state_cache.mig_checked = 1u;
        }
        return 0;
    }
    const uint8_t *jp = (g_pair + (fcur ? 512 : 0)) + OFF_MIG_JOURNAL;
    uint16_t phase    = rd16(jp + 0u);
    uint16_t flags    = rd16(jp + 2u);
    if (phase != MIG_PHASE_COPY && phase != MIG_PHASE_CLEAN) {
        if (cache_matches(vol, dir)) {
            g_state_cache.mig_checked = 1u;
        }
        return 0;
    }
    uint32_t j_old_h        = rd32(jp + 4u);
    uint32_t j_old_t        = rd32(jp + 8u);
    uint32_t j_new_h        = rd32(jp + 12u);
    uint32_t j_new_t        = rd32(jp + 16u);
    uint32_t j_pos          = rd32(jp + 20u);
    uint32_t j_orig_new_pos = rd32(jp + 24u);
    char j_old_name[APMEM_FOCUS_CAP];
    char j_new_name[APMEM_FOCUS_CAP];
    read_fixed_name(jp + 28u, j_old_name, (uint32_t)sizeof(j_old_name));
    read_fixed_name(jp + 92u, j_new_name, (uint32_t)sizeof(j_new_name));

    int do_rollback = 0;
    int new_present = 1;
    if ((flags & MIG_FLAG_CHECK_FS) != 0u) {
        int old_st = file_exists_exact_tri(vol, dir, j_old_name, j_old_t);
        if (old_st < 0) {
            return -1;
        }
        if (old_st == 1) {
            do_rollback = 1;
        } else {
            int new_st = file_exists_exact_tri(vol, dir, j_new_name, j_new_t);
            if (new_st < 0) {
                return -1;
            }
            new_present = (new_st == 1) ? 1 : 0;
        }
    }

    if (do_rollback) {
        /* Source file was not unlinked: restore destination slot to its pre-prepare value (protecting source)
         * and restore source slot from j_pos if it was ever missing, then clear journal to IDLE. */
        if (j_new_h != 0u) {
            pos_arg_t ra = { j_new_h, j_new_t, j_orig_new_pos, j_old_h, j_old_t };
            if (edit_lsec_ent(vol, ent, apmem_slot_lsec(j_new_h), edit_pos, &ra) != 0) {
                return -1;
            }
        }
        if (j_old_h != 0u && j_pos != 0u) {
            uint32_t old_lsec = apmem_slot_lsec(j_old_h);
            int ocur = load_pair(vol, ent, old_lsec, 0);
            if (ocur == -2) {
                return -1;
            }
            uint32_t cur_old_pos = 0u;
            int have_old = (ocur >= 0) ? apmem_slot_get(g_pair + (ocur ? 512 : 0), j_old_h, j_old_t, &cur_old_pos) : 0;
            if (!have_old) {
                pos_arg_t sa = { j_old_h, j_old_t, j_pos, 0u, 0u };
                if (edit_lsec_ent(vol, ent, old_lsec, edit_pos, &sa) != 0) {
                    return -1;
                }
            }
        }
        mig_hdr_arg_t to_idle = { MIG_PHASE_IDLE, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0, 0, 0 };
        if (edit_lsec_ent(vol, ent, 0u, edit_mig_hdr, &to_idle) != 0) {
            return -1;
        }
        if (cache_matches(vol, dir)) {
            g_state_cache.mig_checked = 1u;
        }
        return 0;
    }

    if (!new_present) {
        /* Both source and replacement files are absent on disk: clean slots without pointing focus at missing file */
        if (j_old_h != 0u) {
            pos_arg_t ca = { j_old_h, j_old_t, 0u, 0u, 0u };
            if (edit_lsec_ent(vol, ent, apmem_slot_lsec(j_old_h), edit_pos, &ca) != 0) {
                return -1;
            }
        }
        if (j_new_h != 0u) {
            pos_arg_t ra = { j_new_h, j_new_t, j_orig_new_pos, 0u, 0u };
            if (edit_lsec_ent(vol, ent, apmem_slot_lsec(j_new_h), edit_pos, &ra) != 0) {
                return -1;
            }
        }
        mig_hdr_arg_t to_idle = { MIG_PHASE_IDLE, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0, 0, 0 };
        if (edit_lsec_ent(vol, ent, 0u, edit_mig_hdr, &to_idle) != 0) {
            return -1;
        }
        if (cache_matches(vol, dir)) {
            g_state_cache.mig_checked = 1u;
        }
        return 0;
    }

    if (phase == MIG_PHASE_COPY) {
        uint32_t target_pos = (j_orig_new_pos != 0u) ? j_orig_new_pos : j_pos;
        if (j_new_h != 0u && target_pos != 0u) {
            uint32_t new_lsec = apmem_slot_lsec(j_new_h);
            int ncur = load_pair(vol, ent, new_lsec, 0);
            if (ncur == -2) {
                return -1;
            }
            uint32_t cur_new_pos = 0u;
            int have_new = (ncur >= 0) ? apmem_slot_get(g_pair + (ncur ? 512 : 0), j_new_h, j_new_t, &cur_new_pos) : 0;
            if (!have_new) {
                pos_arg_t pa = { j_new_h, j_new_t, target_pos, j_old_h, j_old_t };
                if (edit_lsec_ent(vol, ent, new_lsec, edit_pos, &pa) != 0) {
                    return -1;
                }
            }
        }
        mig_hdr_arg_t to_clean = {
            MIG_PHASE_CLEAN, flags, j_old_h, j_old_t, j_new_h, j_new_t,
            j_pos, j_orig_new_pos, j_old_name, j_new_name, 0
        };
        if (edit_lsec_ent(vol, ent, 0u, edit_mig_hdr, &to_clean) != 0) {
            return -1;
        }
    }

    if (j_old_h != 0u) {
        pos_arg_t ca = { j_old_h, j_old_t, 0u, 0u, 0u };
        if (edit_lsec_ent(vol, ent, apmem_slot_lsec(j_old_h), edit_pos, &ca) != 0) {
            return -1;
        }
    }

    mig_hdr_arg_t to_idle = {
        MIG_PHASE_IDLE, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        ((flags & MIG_FLAG_FOCUS) != 0u) ? j_old_name : 0,
        ((flags & MIG_FLAG_FOCUS) != 0u) ? j_new_name : 0,
        ((flags & MIG_FLAG_FOCUS) != 0u) ? 1 : 0
    };
    if (edit_lsec_ent(vol, ent, 0u, edit_mig_hdr, &to_idle) != 0) {
        return -1;
    }
    if (cache_matches(vol, dir)) {
        g_state_cache.mig_checked = 1u;
    }
    return 0;
}

static int migrate_begin_internal(exfat_vol_t *vol, const char *dir,
                                  const char *old_name, uint32_t old_size_tag,
                                  const char *new_name, uint32_t new_size_tag,
                                  int two_stage_check_fs)
{
    if (!vol || !dir || !old_name || old_name[0] == '\0' || !new_name || new_name[0] == '\0') {
        return -1;
    }
    exfat_entry_t ent;
    int st = state_open_tri(vol, dir, &ent);
    if (st == 1) {
        return 0;
    }
    if (st < 0) {
        return -1;
    }

    /* Always complete or roll back any outstanding interrupted journal first */
    if (recover_mig_journal(vol, dir, &ent) != 0) {
        return -1;
    }
    if (dir_eq_ci(old_name, new_name) && old_size_tag == new_size_tag) {
        return 0;
    }

    uint32_t old_hash = apmem_name_hash(old_name);
    uint32_t old_lsec = apmem_slot_lsec(old_hash);
    uint32_t new_hash = apmem_name_hash(new_name);
    uint32_t new_lsec = apmem_slot_lsec(new_hash);

    int fcur = load_pair(vol, &ent, 0u, 0);
    if (fcur == -2) {
        return -1;
    }
    int focus_matches = 0;
    if (fcur >= 0) {
        char raw_focus[APMEM_FOCUS_CAP];
        apmem_hdr_get_focus(g_pair + (fcur ? 512 : 0), raw_focus, (uint32_t)sizeof(raw_focus));
        if (dir_eq_ci(raw_focus, old_name)) {
            focus_matches = 1;
        }
    }

    int ocur = load_pair(vol, &ent, old_lsec, 0);
    if (ocur == -2) {
        return -1;
    }
    uint32_t old_pos = 0u;
    int have_old = 0;
    int have_other_old_tag = 0;
    if (ocur >= 0) {
        const uint8_t *osec = g_pair + (ocur ? 512 : 0);
        have_old = apmem_slot_get(osec, old_hash, old_size_tag, &old_pos);
        if (!have_old) {
            have_other_old_tag = slot_has_hash(osec, old_hash);
        }
    }

    int ncur = (new_lsec == old_lsec) ? ocur : load_pair(vol, &ent, new_lsec, 0);
    if (ncur == -2) {
        return -1;
    }
    uint32_t new_pos = 0u;
    int have_new = (ncur >= 0) ? apmem_slot_get(g_pair + (ncur ? 512 : 0), new_hash, new_size_tag, &new_pos) : 0;
    uint32_t orig_new_pos = have_new ? new_pos : 0u;

    int migrate_focus = focus_matches && (have_old || !have_other_old_tag);
    if (!have_old && !migrate_focus) {
        return 0;
    }
    if (!two_stage_check_fs && !have_old) {
        if (migrate_focus) {
            if (edit_lsec_ent(vol, &ent, 0u, edit_focus, new_name) != 0) {
                return -1;
            }
        }
        return 0;
    }

    uint16_t flags = (uint16_t)((two_stage_check_fs ? MIG_FLAG_CHECK_FS : 0u) |
                                (migrate_focus ? MIG_FLAG_FOCUS : 0u));
    uint16_t init_phase = (have_old && !have_new && old_pos != 0u) ? MIG_PHASE_COPY : MIG_PHASE_CLEAN;
    mig_hdr_arg_t j_begin = {
        init_phase, flags, old_hash, old_size_tag, new_hash, new_size_tag,
        have_old ? old_pos : 0u, orig_new_pos, old_name, new_name,
        (!two_stage_check_fs && migrate_focus) ? 1 : 0
    };
    g_state_cache.mig_checked = 0u;
    if (edit_lsec_ent(vol, &ent, 0u, edit_mig_hdr, &j_begin) != 0) {
        return -1;
    }

    if (two_stage_check_fs) {
        /* Copy destination slot BEFORE source unlink and advance journal to MIG_PHASE_CLEAN,
         * while retaining {old_hash, old_size_tag} and focus intact until unlink is confirmed. */
        if (init_phase == MIG_PHASE_COPY) {
            pos_arg_t pa = { new_hash, new_size_tag, old_pos, old_hash, old_size_tag };
            if (edit_lsec_ent(vol, &ent, new_lsec, edit_pos, &pa) != 0) {
                return -1;
            }
            mig_hdr_arg_t to_clean = {
                MIG_PHASE_CLEAN, flags, old_hash, old_size_tag, new_hash, new_size_tag,
                old_pos, orig_new_pos, old_name, new_name, 0
            };
            if (edit_lsec_ent(vol, &ent, 0u, edit_mig_hdr, &to_clean) != 0) {
                return -1;
            }
        }
        return 0;
    }

    return recover_mig_journal(vol, dir, &ent);
}

int apmem_migrate_prepare(exfat_vol_t *vol, const char *dir,
                          const char *old_name, uint32_t old_size_tag,
                          const char *new_name, uint32_t new_size_tag)
{
    return migrate_begin_internal(vol, dir, old_name, old_size_tag, new_name, new_size_tag, 1);
}

int apmem_migrate_finalize(exfat_vol_t *vol, const char *dir)
{
    if (!vol || !dir) {
        return -1;
    }
    exfat_entry_t ent;
    int st = state_open_tri(vol, dir, &ent);
    if (st == 1) {
        return 0;
    }
    if (st < 0) {
        return -1;
    }
    return recover_mig_journal(vol, dir, &ent);
}

int apmem_migrate_file(exfat_vol_t *vol, const char *dir,
                       const char *old_name, uint32_t old_size_tag,
                       const char *new_name, uint32_t new_size_tag)
{
    return migrate_begin_internal(vol, dir, old_name, old_size_tag, new_name, new_size_tag, 0);
}

static int edit_book_summary(uint8_t *sec, uint32_t stamp, const void *arg)
{
    (void)stamp;
    return apmem_hdr_set_book_summary(sec, (const apmem_book_summary_t *)arg);
}

int apmem_save_book_summary(exfat_vol_t *vol, const char *dir, const apmem_book_summary_t *sum)
{
    if (!vol || !dir || !sum) {
        return -1;
    }
    int may_create = (sum->total_chapters != 0u || sum->done_chapters != 0u ||
                      sum->cur_chapter_1based != 0u) ? 1 : 0;
    return edit_lsec(vol, dir, 0u, may_create, edit_book_summary, sum);
}
