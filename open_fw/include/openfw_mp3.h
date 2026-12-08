/*
 * Smartlink SL6801 OpenFW Freestanding MPEG-1/2/2.5 Layer I/II/III Decoder & Stream Prober
 *
 * Cleanroom adaptation of CC0-1.0 / Public Domain minimp3 (https://github.com/lieff/minimp3)
 * with explicit caller-owned scratch buffers (zero large stack frames on FreeRTOS tasks),
 * hardware single-precision float math (Cortex-M4F FPU), O(1) ID3v2/APEv2/ID3v1 tag handling,
 * LAME/Lavf gapless delay/padding accounting, and Xing / Info / VBRI VBR TOC seeking.
 *
 * Free-format bitstreams (bitrate_index == 0) and files >= 4 GiB are explicitly unsupported.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_MP3_H
#define OPENFW_MP3_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MP3_MAX_SAMPLES_PER_FRAME (1152 * 2)
#define MP3_MAX_BITRESERVOIR      511
#define MP3_MAX_FRAME_PAYLOAD     1600
#define MP3_MAX_CODED_FRAME_BYTES 2040
#define MP3_MAX_TOTAL_SAMPLES     0xFFFF0000u

typedef struct {
    int frame_bytes;
    int frame_offset;
    int channels;
    int hz;
    int layer;
    int bitrate_kbps;
} mp3_frame_info_t;

typedef struct {
    float   mdct_overlap[2][9 * 32];
    float   qmf_state[17 * 2 * 32];
    int     reserv;
    int     free_format_bytes;
    uint8_t last_nch;
    uint8_t header[4];
    uint8_t reserv_buf[MP3_MAX_BITRESERVOIR];
} mp3_dec_t;

typedef struct {
    const uint8_t *buf;
    int            pos;
    int            limit;
} mp3_bs_t;

typedef struct {
    const uint8_t *sfbtab;
    uint16_t       part_23_length;
    uint16_t       big_values;
    uint16_t       scalefac_compress;
    uint8_t        global_gain;
    uint8_t        block_type;
    uint8_t        mixed_block_flag;
    uint8_t        n_long_sfb;
    uint8_t        n_short_sfb;
    uint8_t        table_select[3];
    uint8_t        region_count[3];
    uint8_t        subblock_gain[3];
    uint8_t        preflag;
    uint8_t        scalefac_scale;
    uint8_t        count1_table;
    uint8_t        scfsi;
} mp3_gr_info_t;

typedef struct {
    float   scf[3 * 64];
    uint8_t total_bands;
    uint8_t stereo_bands;
    uint8_t bitalloc[64];
    uint8_t scfcod[64];
} mp3_l12_scale_info_t;

typedef struct {
    mp3_bs_t      bs;
    union {
        uint8_t              maindata[MP3_MAX_BITRESERVOIR + MP3_MAX_FRAME_PAYLOAD + 17];
        mp3_l12_scale_info_t l12_sci;
    } u;
    mp3_gr_info_t gr_info[4];
    float         grbuf[2 * 580];
    float         reorder[198];
    float         scf[40];
    uint8_t       ist_pos[2][40];
} mp3_scratch_t;

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t samples_per_frame;
    uint16_t bitrate_kbps;
    uint16_t lead_skip;       /* leading decoded PCM samples to skip (LAME enc_delay + 529 decoder delay) */
    uint16_t tail_trim;       /* trailing decoded PCM samples to trim at verified EOF (LAME enc_pad - 529) */
    uint16_t hdr_frame_bytes; /* byte size of skipped Xing/Info/VBRI metadata frame (0 if none) */
    uint8_t  layer;
    uint8_t  mpeg_hdr[4];     /* canonical 4-byte MPEG header of stream's first audio frame */
    uint8_t  is_vbr;
    uint8_t  has_toc;
    uint8_t  duration_exact;  /* 1 = physically walked/verified to EOF; 0 = prefix/metadata estimate */
    uint8_t  toc[100];
    uint32_t declared_frames; /* advertised Xing/Info/VBRI audio frame count (0 if untagged) */
    uint32_t audio_offset;    /* byte offset of first playable audio frame */
    uint32_t audio_bytes;     /* playable audio byte extent (excluding leading/trailing tags) */
    uint32_t toc_bytes;       /* byte extent covered by toc[0..99] (includes hdr_frame_bytes) */
    uint32_t total_samples;   /* net playable PCM frames per channel (<= MP3_MAX_TOTAL_SAMPLES) */
    uint32_t duration_ms;
} mp3_stream_info_t;

typedef int (*mp3_read_fn_t)(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got);

/* Valid non-free-format 4-byte MPEG-1/2/2.5 Layer I/II/III frame header check. */
static inline int mp3_hdr_valid_bytes(const uint8_t *h)
{
    return h[0] == 0xFFu &&
           ((h[1] & 0xF0u) == 0xF0u || (h[1] & 0xFEu) == 0xE2u) &&
           (((h[1] >> 1) & 3u) != 0u) &&
           ((h[2] >> 4) != 0u) &&
           ((h[2] >> 4) != 15u) &&
           (((h[2] >> 2) & 3u) != 3u);
}

/* True iff h1 and h2 are valid MPEG headers with identical version, layer, sample rate, and channel count. */
static inline int mp3_hdr_same_format(const uint8_t *h1, const uint8_t *h2)
{
    return mp3_hdr_valid_bytes(h2) &&
           (((h1[1] ^ h2[1]) & 0xFEu) == 0u) &&
           (((h1[2] ^ h2[2]) & 0x0Cu) == 0u) &&
           (((h1[3] & 0xC0u) == 0xC0u) == ((h2[3] & 0xC0u) == 0xC0u));
}

/* Compute exact byte length (header + payload + padding) of a valid non-free-format MPEG frame header, or 0. */
int      mp3_hdr_frame_total_bytes(const uint8_t *h);

void     mp3_dec_init(mp3_dec_t *dec);
int      mp3_decode_frame(mp3_dec_t *dec, mp3_scratch_t *scratch,
                          const uint8_t *mp3, int mp3_bytes,
                          int16_t *pcm, mp3_frame_info_t *info);
int      mp3_decode_frame_ex(mp3_dec_t *dec, mp3_scratch_t *scratch,
                             const uint8_t *mp3, int mp3_bytes, int at_eof,
                             int16_t *pcm, mp3_frame_info_t *info);

int      mp3_probe_stream(mp3_read_fn_t read_cb, void *user, uint64_t file_size,
                          uint8_t *work_buf, uint32_t work_cap,
                          mp3_stream_info_t *out);

/* Minimum scratch buffer bytes required by mp3_validate_stream (2,128 B bit-reservoir scratch + >= 512 B I/O window). */
#define MP3_VALIDATE_WORK_MIN 2640u

/* Full-stream integrity check: probes stream metadata and verifies every MPEG frame header,
 * Layer-III side-info/Huffman granules, and trailing zero padding across 100% of audio_bytes. */
int      mp3_validate_stream(mp3_read_fn_t read_cb, void *user, uint64_t file_size,
                             uint8_t *work_buf, uint32_t work_cap,
                             mp3_stream_info_t *out);

uint32_t mp3_seek_byte_offset(const mp3_stream_info_t *info, uint32_t target_sample);

#ifdef __cplusplus
}
#endif

#endif /* OPENFW_MP3_H */
