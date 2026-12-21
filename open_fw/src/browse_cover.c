/* CPU0-only, incremental book and album cover.rgb reader.
 * SPDX-License-Identifier: MIT
 */
#include "openfw_browse_scan.h"

#define COVER_SETTLE_MS  150u
#define COVER_ROW_PAIR   (2u * UI_COVER_SIDE * 2u * 2u) /* two 80 px RGB565 rows */
#define COVER_FILE_BYTES (COVER_ROW_PAIR * UI_COVER_SIDE)
_Static_assert(UI_COVER_BYTES + COVER_ROW_PAIR <= CWR_PAGE_BYTES, "cover and row pair exceed producer page");
_Static_assert(COVER_FILE_BYTES < UINT16_MAX, "cover file offset");
_Static_assert(CWR_IO_BYTES % 512u == 0u, "whole-sector cover reads");

enum { IDLE, FIND_PARENT, FIND_FOLDER, FIND_FILE, READ_PIXELS, READY };

void openfw_cover_reset(openfw_cover_t *c, const exfat_vol_t *vol, uint8_t library)
{
    *c = (openfw_cover_t){ .selected = -1, .library = library };
    if (!vol || (library != OPENFW_LIB_MUSIC && library != OPENFW_LIB_BOOKS)) return;
    const char *path = library == OPENFW_LIB_BOOKS ? "/book-art" : "/art";
    exfat_entry_t root;
    if (!exfat_find_path(vol, path, &root) && root.is_dir && openfw_wav_loc_can_pack(&root))
        openfw_wav_loc_pack(&c->root, &root);
}

static const ui_file_entry_t *selected_folder(const openfw_cover_t *c, const ui_model_t *m)
{
    if (!m->files_is_grouped || m->files_lib != c->library || !m->files ||
        m->files_offset || m->file_sel < 0 || m->file_sel >= m->file_count ||
        (m->files_cap > 0 && m->file_sel >= m->files_cap)) return NULL;
    const ui_file_entry_t *e = &m->files[m->file_sel];
    if (e->is_header || !e->is_dir || e->loose_root || e->mark == UI_MARK_SHUFFLE) return NULL;
    int hdr = e->parent_hdr_idx;
    if (hdr != 0xFF && (hdr >= m->file_sel || !m->files[hdr].is_header)) return NULL;
    return e;
}

/* Called after navigation, before publishing any snapshot. Membership and
 * header indices belong to the full CPU0 table, not the four-row IPC window. */
int openfw_cover_focus(openfw_cover_t *c, ui_model_t *m, int browsing, uint32_t now)
{
    const ui_file_entry_t *e = browsing && c->root.cluster_and_flags ? selected_folder(c, m) : NULL;
    int sel = e ? m->file_sel : -1;
    if (c->selected == sel) return 0;
    c->selected = (int16_t)sel;
    c->phase = IDLE;
    m->cover_page = 0u;
    if (e) {
        m->cover_page = UI_COVER_NOTE;
        c->deadline = now + COVER_SETTLE_MS;
        c->entry = c->root;
        c->pos = (exfat_dir_pos_t){0};
        c->offset = 0;
        c->phase = e->parent_hdr_idx == 0xFFu ? FIND_FOLDER : FIND_PARENT;
    }
    return 1;
}

static int yield_after_sector(void *unused)
{
    (void)unused;
    return 1;
}

/* Average each channel separately, rounding the 2x2 box to the nearest
 * native RGB565 pixel. Both the card and the LVGL buffer are little-endian. */
static void downsample_pair(const uint8_t *src, uint8_t *dst)
{
    for (unsigned x = 0; x < UI_COVER_SIDE; x++) {
        unsigned r = 0, g = 0, b = 0;
        for (unsigned i = 0; i < 4; i++) {
            const uint8_t *p = src + x * 4 + (i & 1u) * 2 + (i >> 1) * (COVER_ROW_PAIR / 2);
            unsigned rgb = p[0] | ((unsigned)p[1] << 8);
            r += rgb >> 11;
            g += (rgb >> 5) & 63u;
            b += rgb & 31u;
        }
        unsigned rgb = ((r + 2) / 4 << 11) | ((g + 2) / 4 << 5) | ((b + 2) / 4);
        dst[2 * x] = (uint8_t)rgb;
        dst[2 * x + 1] = (uint8_t)(rgb >> 8);
    }
}

/* Each step yields to keys and REC after a directory sector (plus any
 * crossing entry set) or one aligned read. An error is final for this focus.
 * Only a subsequent idle turn can publish a completely decoded cover. */
int openfw_cover_step(openfw_cover_t *c, const exfat_vol_t *vol, ui_model_t *m, uint32_t now)
{
    if (!openfw_cover_due(c, now)) return 0;
    const ui_file_entry_t *e = selected_folder(c, m);
    if (!vol || !e || c->selected != m->file_sel || m->cover_page != UI_COVER_NOTE ||
        (c->phase == FIND_PARENT && e->parent_hdr_idx == 0xFFu)) {
        c->phase = IDLE;
        return 0;
    }
    if (c->phase == READY) {
        c->phase = IDLE;
        m->cover_page = CWR_PLAYER + 1u;
        return 1;
    }
    exfat_entry_t entry = {0};
    openfw_wav_loc_to_exfat(&c->entry, &entry);
    if (c->phase != READ_PIXELS) {
        entry.is_dir = 1u;
        const char *name = c->phase == FIND_PARENT ? m->files[e->parent_hdr_idx].filename :
                           c->phase == FIND_FOLDER ? e->filename : "cover.rgb";
        exfat_entry_t next;
        int rc = exfat_find_in_dir_resume(vol, &entry, name, &c->pos, yield_after_sector, NULL, &next);
        if (rc == 2) return 0;
        if (rc || next.name_lossy || !openfw_wav_loc_can_pack(&next) || (c->phase == FIND_FILE ?
                (next.is_dir || next.size != COVER_FILE_BYTES || next.valid_data_len != COVER_FILE_BYTES) :
                !next.is_dir)) {
            c->phase = IDLE;
            return 0;
        }
        openfw_wav_loc_pack(&c->entry, &next);
        c->pos = (exfat_dir_pos_t){0};
        c->phase++;
        return 0;
    }

    uint8_t *pixels = cwr_page(CWR_PLAYER);
    uint8_t *pair = pixels + UI_COVER_BYTES;
    uint8_t *input = cwr_page(CWR_IO);
    uint32_t n = COVER_FILE_BYTES - c->offset, got;
    if (n > CWR_IO_BYTES) n = CWR_IO_BYTES;
    if (exfat_read_file(vol, &entry, c->offset, input, n, &got) || got != n) {
        c->phase = IDLE;
        return 0;
    }
    for (unsigned i = 0; i < n; ) {
        unsigned carry = c->offset % COVER_ROW_PAIR;
        unsigned take = COVER_ROW_PAIR - carry;
        if (take > n - i) take = n - i;
        __builtin_memcpy(pair + carry, input + i, take);
        if (carry + take == COVER_ROW_PAIR) {
            downsample_pair(pair, pixels + (c->offset / COVER_ROW_PAIR) * UI_COVER_SIDE * 2);
        }
        c->offset += take;
        i += take;
    }
    if (c->offset == COVER_FILE_BYTES) c->phase = READY;
    return 0;
}
