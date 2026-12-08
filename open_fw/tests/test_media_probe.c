/* CPU0 browser probing against in-memory file contents. SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "openfw_media_probe.h"
#include "openfw_wav.h"
#include "mp3_test_vec.h"
#include "m4a_test_vec.h"

static const uint8_t *contents;
static exfat_vol_t volume;

int exfat_read_file(const exfat_vol_t *vol, const exfat_entry_t *file, uint64_t offset,
                    void *dst, uint32_t len, uint32_t *got)
{
    assert(vol == &volume);
    *got = 0;
    if (offset >= file->size) return 0;
    if (len > file->size - offset) len = (uint32_t)(file->size - offset);
    memcpy(dst, contents + offset, len);
    *got = len;
    return 0;
}

static ui_file_entry_t probe(const uint8_t *data, uint32_t size, const char *name, int playable)
{
    contents = data;
    exfat_entry_t file = { .size = size };
    ui_file_entry_t row = { .resume_sec = 37u };
    media_read_metadata(&volume, &file, &row);
    assert(media_entry_is_playable(&volume, &file, name) == playable);
    assert(row.resume_sec == 37u);
    return row;
}

int main(void)
{
    /* A complete header describes duration even when the audio payload is missing. */
    uint8_t pcm[44 + 32000] = {0};
    assert(wav_build_header(pcm, 8000, 2, 16, 32000) == 0);
    ui_file_entry_t row = probe(pcm, sizeof(pcm), "clip.wav", 1);
    assert(row.duration_known && row.duration_sec == 1 && row.channels == 2);
    row = probe(pcm, 44, "short.wav", 0);
    assert(row.duration_known && row.duration_sec == 1);

    /* Insert a JUNK chunk so neither fmt nor data fits in the first sector. */
    uint8_t padded[sizeof(pcm) + 520] = {0};
    memcpy(padded, pcm, 12);
    uint32_t riff_size = sizeof(padded) - 8;
    padded[4] = (uint8_t)riff_size;
    padded[5] = (uint8_t)(riff_size >> 8);
    memcpy(padded + 12, "JUNK\0\2\0\0", 8);
    memcpy(padded + 532, pcm + 12, sizeof(pcm) - 12);
    row = probe(padded, sizeof(padded), "padded.wav", 1);
    assert(row.duration_known && row.duration_sec == 1 && row.channels == 2);
    row = probe(padded, 532, "truncated.wav", 0);
    assert(!row.duration_known && row.duration_sec == 0 && row.channels == 1);

    row = probe(g_test_m4b_16k_3chap, sizeof(g_test_m4b_16k_3chap), "book.M4B", 1);
    assert(row.duration_known && row.duration_sec >= 4 && row.channels == 1);
    row = probe(g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono), "track.MP3", 1);
    assert(row.duration_sec == 0 && row.channels == 1);  /* 432 ms rounded */
    puts("Media probe tests passed");
    return 0;
}
