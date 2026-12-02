/*
 * Smartlink SL6801 OpenFW Block Device & Standalone exFAT Filesystem Interface
 *
 * Clean-room, allocation-free MBR + exFAT reader supporting both contiguous
 * (NoFatChain) and FAT-chained files/directories for microSD / eMMC.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_FS_H
#define OPENFW_FS_H

#include <stdint.h>

typedef struct {
    int (*read_sectors)(void *ctx, uint32_t lba, uint32_t count, void *buf);
    int (*write_sectors)(void *ctx, uint32_t lba, uint32_t count, const void *buf);
    uint32_t total_sectors;
    void *ctx;
} blkdev_t;

/* write_sectors() result: the device already retried (state recovery, re-initialisation) and gave up. Callers must
 * not retry on top of it (the time is already spent); exfat_write() passes it through. Any other non-zero = error. */
#define BLKDEV_ERR_FINAL (-2)

typedef struct {
    uint32_t first_cluster;
    uint32_t cluster_idx;
    uint32_t cluster;
} exfat_rd_cache_t;

typedef struct {
    const blkdev_t *dev;
    uint32_t part_lba;
    uint32_t fat_lba;
    uint32_t fat_sectors;
    uint32_t heap_lba;
    uint32_t cluster_count;
    uint32_t root_dir_cluster;
    uint32_t sectors_per_cluster;
    uint32_t cluster_size;
    uint8_t  spc_shift;
    uint32_t bitmap_cluster;
    uint32_t bitmap_bytes;
    uint32_t alloc_hint;
    /* Free-cluster count cache (docs/BT_SYNC_SPEED_AND_RECORDING.md F4): computed by the first exfat_stat_fs() after
     * exfat_mount() (which clears it), then kept by every bitmap change made through this volume (allocate / free).
     * Any bitmap I/O error drops it (recomputed by the next exfat_stat_fs). Writers that bypass this volume (USB MSC)
     * are followed by a remount (AGENTS.md MSC boundary), or by exfat_invalidate_free_cache(). */
    uint32_t free_clusters;
    uint8_t  free_valid;
    uint32_t default_timestamp;
    exfat_rd_cache_t rd_cache[4];
    uint8_t  rd_cache_rr;
    uint8_t  fat_cache_valid;
    uint32_t fat_cache_lba;
    uint8_t  fat_cache[512] __attribute__((aligned(4)));
    uint8_t  wr_final;        /* a device write returned BLKDEV_ERR_FINAL during the current exfat_write() */
    /* VolumeDirty (VolumeFlags bit 1 at offset 106 of the main boot sector), see exfat_sync().
     * dirty_found: the flag was already set at mount (a computer that was unplugged without eject, or a session of
     *              ours that was cut). Nothing here repairs a volume, so this driver never clears a flag it found.
     * dirty_set:   this mount set the flag before its first metadata change and has not cleared it yet.
     * dirty_stuck: a metadata change failed part-way in this mount: the flag stays set (a card check clears it).
     * open_writers: files between exfat_create_file() and a finished exfat_close_file() / exfat_abort_writer(). */
    uint8_t  dirty_found;
    uint8_t  dirty_set;
    uint8_t  dirty_stuck;
    uint8_t  op_wrote;        /* a device write was attempted since the current directory operation began */
    uint16_t open_writers;
    /* One writer parked by exfat_park_writer(): still counted in open_writers, closed and its file deleted by
     * exfat_drop_parked(). The tail that was still in the writer's sector buffer is not kept (the file goes). */
    struct {
        uint8_t  active;
        uint8_t  dir_slot;
        uint8_t  total_ents;
        uint32_t dir_lba;
        uint32_t first_cluster;
        uint64_t flushed;     /* bytes in sectors on the card: exactly the clusters the writer allocated */
        char     dir[16];
        char     name[24];
    } parked;
    uint8_t  io_buf[4u * 512u] __attribute__((aligned(4))); /* scratch buffer for cluster/bitmap scans */
} exfat_vol_t;

#define EXFAT_MAX_NAME 64u
#define EXFAT_ATTR_DIR 0x0010u

typedef struct {
    char     name[EXFAT_MAX_NAME];
    uint64_t size;
    uint64_t valid_data_len;
    uint32_t first_cluster;
    uint16_t file_attr;
    uint8_t  no_fat_chain;
    uint8_t  is_dir : 1;
    uint8_t  name_lossy : 1;
    uint8_t  reserved_flags : 6;
    uint32_t created_timestamp;
    uint32_t modified_timestamp;
} exfat_entry_t;

typedef struct {
    exfat_vol_t *vol;
    uint32_t     dir_lba;
    uint8_t      dir_slot;
    uint8_t      total_ents;
    uint8_t      active;
    uint32_t     first_cluster;
    uint32_t     cur_cluster;
    uint32_t     sec_in_cluster;
    uint32_t     sec_buf_used;
    uint64_t     bytes_written;
    uint8_t      sec_buf[512];
} exfat_writer_t;

/* Callback returns 0 to continue iteration, non-zero to stop early. */
typedef int (*exfat_dir_cb_t)(const exfat_entry_t *entry, void *user);

int exfat_mount(exfat_vol_t *vol, const blkdev_t *dev);
int exfat_list_dir(const exfat_vol_t *vol, uint32_t dir_cluster, uint8_t no_fat_chain,
                   exfat_dir_cb_t cb, void *user);
int exfat_list_dir_entry(const exfat_vol_t *vol, const exfat_entry_t *dir,
                         exfat_dir_cb_t cb, void *user);
int exfat_find_path(const exfat_vol_t *vol, const char *path, exfat_entry_t *out);

/* Resumable directory walks (XREC LS / GETS lookups while recording: a bounded amount of card reads per call).
 * A position names a directory slot; cls == 0 means the start of the directory. slot 16 / sec == sectors per cluster
 * mean "after the last one" and are normalised on resume. */
typedef struct {
    uint32_t cls;
    uint32_t cls_idx;   /* the cluster's index in the directory's chain */
    uint32_t sec;
    uint32_t slot;
} exfat_dir_pos_t;
/* next: the position right after this entry set (resume there to continue after it). Non-zero stops the walk. */
typedef int (*exfat_dir_pos_cb_t)(const exfat_entry_t *entry, const exfat_dir_pos_t *next, void *user);
/* Asked before each card read except the first one of a call, never inside an entry set: non-zero stops the walk. */
typedef int (*exfat_dir_yield_t)(void *user);
/* Walks dir from *pos. Returns 0 at the end of the directory, 1 when cb stopped it, 2 when yield stopped it (*pos is
 * then where to resume: every entry before it went to cb), -1 on a read error. *pos changes only on 2. */
int exfat_list_dir_resume(const exfat_vol_t *vol, const exfat_entry_t *dir, exfat_dir_pos_t *pos,
                          exfat_dir_pos_cb_t cb, exfat_dir_yield_t yield, void *user);
/* Looks name up in dir (case-insensitive, as exfat_find_path) from *pos. Returns 0 found (*out), 1 not in the
 * directory, 2 yielded (*pos: resume there), -1 on a read error. */
int exfat_find_in_dir_resume(const exfat_vol_t *vol, const exfat_entry_t *dir, const char *name,
                             exfat_dir_pos_t *pos, exfat_dir_yield_t yield, void *user, exfat_entry_t *out);
int exfat_read_file(const exfat_vol_t *vol, const exfat_entry_t *file,
                    uint64_t offset, void *dst, uint32_t len, uint32_t *bytes_read);

/* Write & maintenance operations (requires dev->write_sectors != NULL and 0x81 Allocation Bitmap) */
/*
 * VolumeDirty. A computer reads this flag at mount (Linux: "Volume was not properly unmounted"). The driver keeps it
 * by itself: the first metadata change after a clean state sets it (one boot sector write), and the end of the last
 * operation clears it (one more) when no writer is open and nothing failed part-way. An open writer (a recording)
 * keeps it set from exfat_create_file() to exfat_close_file(): no boot sector write per block, and a power cut leaves
 * it set, which is then true. File data written in place (exfat_overwrite_sector(), exfat_patch_header() after the
 * close) changes no metadata and does not touch it.
 *
 * exfat_sync() is the explicit check for the points where the card changes hands or power goes (USB mass storage,
 * power-off). It repeats a clear that failed earlier. Returns 0 when the flag is clear on the card, 1 when it is set
 * and stays set (found set at mount, a writer still open, or a failed metadata change), -1 on an I/O error or a
 * volume that is not mounted.
 */
int  exfat_sync(exfat_vol_t *vol);
/* Non-zero when the flag was already set at mount: this driver did not set it and will not clear it. */
int  exfat_dirty_at_mount(const exfat_vol_t *vol);
void exfat_set_timestamp(exfat_vol_t *vol, uint32_t dos_timestamp);
/* free_mb from the volume's free-cluster cache (one bitmap scan after a mount, then none); total_mb from the VBR. */
int  exfat_stat_fs(exfat_vol_t *vol, uint32_t *free_mb, uint32_t *total_mb);
/* The cached free-cluster count (scans the bitmap when the cache is not valid). */
int  exfat_free_clusters(exfat_vol_t *vol, uint32_t *out_free);
/* Uncached: counts the clear bits of the allocation bitmap (the reference the cache is tested against). */
int  exfat_count_free_scan(const exfat_vol_t *vol, uint32_t *out_free);
void exfat_invalidate_free_cache(exfat_vol_t *vol);
int  exfat_mkdir(exfat_vol_t *vol, const char *name);
int  exfat_create_file(exfat_vol_t *vol, const char *dir_path, const char *filename, exfat_writer_t *out);
int  exfat_write(exfat_writer_t *w, const void *data, uint32_t len);
int  exfat_patch_header(exfat_writer_t *w, const void *hdr, uint32_t len);
int  exfat_checkpoint_file(exfat_writer_t *w, const void *hdr, uint32_t hdr_len);
int  exfat_close_file(exfat_writer_t *w);
/*
 * Abort an active writer that failed to close before publishing to the directory.
 * Returns:
 *   0: writer was already inactive, or on-disk entry is still uncommitted
 *      (FirstCluster == 0 && DataLength == 0 && ValidDataLength == 0) —
 *      allocated clusters freed and w->active cleared to 0.
 *   1: on-disk entry already has committed data/clusters — preserves clusters
 *      and leaves w->active unchanged (caller MUST NOT delete the file).
 *  -1: I/O or directory entry error (w->active preserved for retry).
 */
int  exfat_abort_writer(exfat_writer_t *w);
/*
 * Parking: an open writer of a scratch file whose owner goes away while card work must wait (an XREC upload whose
 * Bluetooth session ends during a recording, docs/BT_SYNC_SPEED_AND_RECORDING.md F6).
 * exfat_park_writer() hands the writer to the volume with no card I/O: *w is inactive afterwards and its memory may
 * be reused or freed. The parked writer still counts as open, so VolumeDirty stays set (true: its last clusters may
 * not be published yet). One slot per volume. Returns 0, or -1 (slot taken, writer not active, names too long).
 * exfat_drop_parked() publishes what the parked writer put on the card, closes it and deletes its file (dir_path /
 * filename): no cluster is lost and VolumeDirty clears when nothing else is open. Call it once the work may run (no
 * recording). Returns 0 (nothing parked, or done), -1 when a card write failed: the writer is given up all the same
 * and the flag stays set for this mount (a card check clears it). exfat_sync() also drops a parked writer when it
 * is the only one left open.
 */
int  exfat_park_writer(exfat_writer_t *w, const char *dir_path, const char *filename);
int  exfat_drop_parked(exfat_vol_t *vol);
int  exfat_delete_file(exfat_vol_t *vol, const char *dir_path, const char *filename);
int  exfat_replace_file(exfat_vol_t *vol, const char *dir_path, const char *src_name, const char *dst_name);
/*
 * Overwrite one 512-byte sector of an existing file in place. offset must be
 * sector aligned and offset + 512 <= ValidDataLength. Touches nothing but that
 * data sector (no FAT, bitmap, directory entry or timestamp update).
 */
int  exfat_overwrite_sector(exfat_vol_t *vol, const exfat_entry_t *file, uint64_t offset,
                            const void *sec512);

#endif /* OPENFW_FS_H */
