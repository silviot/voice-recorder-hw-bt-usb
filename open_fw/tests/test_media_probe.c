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

    /* >512 B WAV with odd-sized fmt chunk (17 B + 1 pad byte) preserves RIFF alignment in synth[]. */
    uint8_t odd_fmt[532 + 12 + 26 + 8 + 32000] = {0};
    memcpy(odd_fmt, "RIFF", 4);
    uint32_t odd_riff = (uint32_t)(sizeof(odd_fmt) - 8u);
    odd_fmt[4] = (uint8_t)odd_riff;
    odd_fmt[5] = (uint8_t)(odd_riff >> 8);
    memcpy(odd_fmt + 8, "WAVEJUNK\0\2\0\0", 12);
    memcpy(odd_fmt + 532, "fmt \x11\0\0\0", 8); /* csize = 17 (odd) */
    memcpy(odd_fmt + 540, pcm + 20, 16);        /* 8 kHz, 2ch, 16-bit PCM */
    odd_fmt[556] = 0;                           /* 17th fmt byte */
    odd_fmt[557] = 0;                           /* RIFF even pad byte */
    memcpy(odd_fmt + 558, pcm + 36, 8);         /* data header (32000 B) */
    row = probe(odd_fmt, sizeof(odd_fmt), "odd_fmt.wav", 1);
    assert(row.duration_known && row.duration_sec == 1 && row.channels == 2);

    /* RIFF-wrapped MP3 (wFormatTag = 0x0055) and misnamed containers match player.c content dispatch. */
    uint8_t riff_mp3[44 + sizeof(g_test_mp3_16k_mono)] = {0};
    memcpy(riff_mp3, "RIFF", 4);
    uint32_t rm_sz = (uint32_t)(sizeof(riff_mp3) - 8u);
    riff_mp3[4] = (uint8_t)rm_sz;
    riff_mp3[5] = (uint8_t)(rm_sz >> 8);
    memcpy(riff_mp3 + 8, "WAVEfmt \x10\0\0\0\x55\0\x01\0\x80\x3E\0\0\x80\x0FA\0\x01\0\0\0data", 32);
    uint32_t mp3_sz = (uint32_t)sizeof(g_test_mp3_16k_mono);
    riff_mp3[40] = (uint8_t)mp3_sz;
    riff_mp3[41] = (uint8_t)(mp3_sz >> 8);
    memcpy(riff_mp3 + 44, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
    row = probe(riff_mp3, sizeof(riff_mp3), "wrapped.mp3", 1);
    assert(row.channels == 1);
    row = probe(riff_mp3, sizeof(riff_mp3), "wrapped.wav", 1);
    assert(row.channels == 1);
    row = probe(g_test_m4b_16k_3chap, sizeof(g_test_m4b_16k_3chap), "misnamed.wav", 1);
    assert(row.duration_known && row.duration_sec >= 4);

    /* 0-full-block stereo IMA-ADPCM: 15 B ((15-8)&7 != 0) is unplayable; 16 B (8 B hdr + 8 B word) is playable. */
    uint8_t ima_st[64] = {0};
    memcpy(ima_st, "RIFF\x38\0\0\0WAVEfmt \x14\0\0\0", 20);
    ima_st[20] = WAV_FMT_IMA_ADPCM;
    ima_st[22] = 2; /* stereo */
    ima_st[24] = 0x80; ima_st[25] = 0x3E; /* 16000 Hz */
    ima_st[28] = 0x80; ima_st[29] = 0x3E;
    ima_st[32] = 0x00; ima_st[33] = 0x01; /* block_align = 256 */
    ima_st[34] = 4;
    ima_st[36] = 2;
    ima_st[38] = 249; /* spb = 249 */
    memcpy(ima_st + 40, "data\x0F\0\0\0", 8);
    (void)probe(ima_st, 48 + 15, "bad_ima15.wav", 0);
    ima_st[44] = 16;
    (void)probe(ima_st, 48 + 16, "ok_ima16.wav", 1);

    puts("Media probe tests passed");
    return 0;
}
