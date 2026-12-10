/* CPU0 recovery of paths not in the visible list: a legacy book bookmark
 * identifies a file by name; the shuffle index identifies an album by cluster.
 * SPDX-License-Identifier: MIT
 */
#include "openfw_browse_scan.h"

/* Yield directory entries in disk order. Finish the exFAT walk before visiting
 * a child: nested dir-walk callbacks would multiply the sector-buffer stack. */
typedef struct {
    openfw_dir_batch_item_t items[4];
    exfat_dir_pos_t pos;
    int next, count, finished;
} children_t;

static const openfw_dir_batch_item_t *next_child(children_t *it, const exfat_vol_t *vol,
                                                 const exfat_entry_t *dir, int prefix_len,
                                                 int path_cap, openfw_browse_wdt_fn_t wdt)
{
    if (it->next == it->count) {
        if (it->finished) return NULL;
        openfw_dir_batch_ctx_t batch = {
            .batch = it->items, .cap = sizeof(it->items) / sizeof(it->items[0]),
            .next_pos = it->pos, .prefix_len = prefix_len, .max_path_cap = path_cap, .wdt_fn = wdt,
        };
        int rc = exfat_list_dir_resume(vol, dir, &it->pos, openfw_dir_batch_cb, NULL, &batch);
        it->finished = rc != 1;
        it->pos = batch.next_pos;
        it->next = 0;
        it->count = batch.cnt;
        if (!it->count) return NULL;
    }
    return &it->items[it->next++];
}

static exfat_entry_t directory_entry(const openfw_dir_batch_item_t *item)
{
    return (exfat_entry_t){ .size = item->size, .first_cluster = item->first_cluster,
                            .no_fat_chain = item->no_fat_chain, .is_dir = 1u };
}

/* group is NULL at the root; below it, group names the first component. */
typedef int (*match_dir_fn)(const exfat_entry_t *dir, const char *group, void *ctx);

static int find_library_dir(const exfat_vol_t *vol, const char *root, char *path, int cap,
                            match_dir_fn match, void *ctx, openfw_browse_wdt_fn_t wdt)
{
    exfat_entry_t root_dir;
    int root_len = (int)openfw_browse_strlen(root);
    if (cap <= root_len || exfat_find_path(vol, root, &root_dir) != 0 || !root_dir.is_dir) return 0;
    if (match(&root_dir, NULL, ctx)) {
        for (int i = 0; i <= root_len; i++) path[i] = root[i];
        return 1;
    }

    children_t parents = {0};
    const openfw_dir_batch_item_t *parent;
    while ((parent = next_child(&parents, vol, &root_dir, root_len, cap, wdt))) {
        char parent_path[OPENFW_MENU_DIR_CAP];
        if (!openfw_browse_join_path(parent_path, sizeof(parent_path), root, parent->name)) continue;
        exfat_entry_t parent_dir = directory_entry(parent);
        if (match(&parent_dir, parent->name, ctx)) {
            return openfw_browse_join_path(path, cap, root, parent->name);
        }
        children_t leaves = {0};
        const openfw_dir_batch_item_t *leaf;
        while ((leaf = next_child(&leaves, vol, &parent_dir, root_len + 1 + parent->name_len, cap, wdt))) {
            exfat_entry_t leaf_dir = directory_entry(leaf);
            if (match(&leaf_dir, parent->name, ctx)) {
                return openfw_browse_join_path(path, cap, parent_path, leaf->name);
            }
        }
    }
    return 0;
}

typedef struct {
    const exfat_vol_t *vol;
    const char *name;
    exfat_entry_t *entry;
    openfw_browse_wdt_fn_t wdt;
    int found;
} book_lookup_t;

static int match_filename(const exfat_entry_t *entry, void *user)
{
    book_lookup_t *q = user;
    if (q->wdt) q->wdt();
    if (entry->is_dir || entry->name_lossy || entry->name[0] == '.' ||
        !openfw_browse_eq_ci(entry->name, q->name)) return 0;
    *q->entry = *entry;
    q->found = 1;
    return 1;
}

static int contains_track(const exfat_entry_t *dir, const char *group, void *user)
{
    (void)group;
    book_lookup_t *q = user;
    (void)exfat_list_dir_entry(q->vol, dir, match_filename, q);
    return q->found;
}

int openfw_find_book_track(const exfat_vol_t *vol, const char *filename, exfat_entry_t *entry,
                           char *path, int cap, openfw_browse_wdt_fn_t wdt)
{
    if (!vol || !filename || !filename[0] || !entry || !path) return 0;
    book_lookup_t q = { .vol = vol, .name = filename, .entry = entry, .wdt = wdt };
    return find_library_dir(vol, "/audiobooks", path, cap, contains_track, &q, wdt);
}

typedef struct {
    uint32_t cluster;
    int loose;
    exfat_entry_t *entry;
    char *artist;
    int artist_cap;
} album_lookup_t;

static int match_album(const exfat_entry_t *dir, const char *group, void *user)
{
    album_lookup_t *q = user;
    if (q->loose ? group != NULL : (!group || dir->first_cluster != q->cluster)) return 0;
    *q->entry = *dir;
    openfw_utf8_copy_clean(q->artist, q->artist_cap, group ? group : "Loose tracks", -1);
    return 1;
}

int openfw_find_music_album(const exfat_vol_t *vol, uint32_t cluster, int loose, exfat_entry_t *entry,
                            char *path, int cap, char *artist, int artist_cap, openfw_browse_wdt_fn_t wdt)
{
    if (!vol || !entry || !path || !artist || artist_cap <= 0) return 0;
    album_lookup_t q = { .cluster = cluster, .loose = loose, .entry = entry,
                         .artist = artist, .artist_cap = artist_cap };
    return find_library_dir(vol, "/music", path, cap, match_album, &q, wdt);
}
