/*
 * Smartlink SL6801 OpenFW Freestanding ISO-BMFF (.m4a/.m4b) Streaming Demuxer
 * & MPEG-4 AAC-LC (AudioObjectType 2) Decoder
 *
 * Cleanroom freestanding adaptation incorporating 0BSD (BSD Zero Clause /
 * public-domain-equivalent) AAC-LC specification tables and fast IMDCT stages
 * from John Regan's miniaac (https://buffering.party/software/miniaac/),
 * combined with an O(1) 8-bit prefix + canonical Huffman decoder, folded
 * lossless TDAC overlap state, and a streaming ISO-BMFF (stbl + chpl /
 * QuickTime tref-chap) container demuxer fitting inside g_openfw_mode_scratch
 * with zero permanent .bss or heap growth.
 *
 * Files >= 4 GiB, DRM-encrypted ('enca' / .aaxc) streams, fragmented MP4
 * ('moof' without stbl samples), and non-AAC-LC codecs are explicitly rejected.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_M4A_H
#define OPENFW_M4A_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M4A_SAMPLES_PER_FRAME     1024u
#define M4A_MAX_SAMPLES_PER_FRAME (1024u * 2u)
#define M4A_SCRUB_FRAMES          384u
#define M4A_MAX_FRAME_BYTES       2048u
#define M4A_MAX_TOTAL_SAMPLES     0xFFFF0000u
#define M4A_MAX_CHAPTERS          128u

#define M4A_STSC_CACHE_CAP        64u
#define M4A_STSZ_CACHE_CAP        128u
#define M4A_STCO_CACHE_CAP        64u

#define M4A_CHAP_NONE             0u
#define M4A_CHAP_QT_STTS          1u /* QuickTime tref/chap -> text/sbtl track stts */
#define M4A_CHAP_NERO_CHPL        2u /* Nero udta/chpl (100 ns timestamps) */

typedef int (*m4a_read_fn_t)(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got);

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;          /* 1 (mono) or 2 (stereo) */
    uint16_t samples_per_frame; /* 1024 */
    uint16_t lead_skip;         /* encoder delay in PCM frames (elst / iTunSMPB) */
    uint8_t  aot;               /* core AudioObjectType (2 = AAC-LC) */
    uint8_t  sr_idx;            /* MPEG-4 core samplingFrequencyIndex (0..11) */
    uint8_t  ch_cfg;            /* MPEG-4 channelConfiguration (0..2) */
    uint8_t  is_co64;           /* 0 = 32-bit stco, 1 = 64-bit co64 (< 4 GiB) */
    uint8_t  chap_kind;         /* M4A_CHAP_* */
    uint8_t  asc_len;           /* raw AudioSpecificConfig byte count */
    uint8_t  asc[32];           /* raw AudioSpecificConfig prefix */
    uint32_t file_size;         /* validated total file byte size (< 4 GiB) */
    uint32_t sample_count;      /* total AAC access units in audio track */
    uint32_t fixed_sample_size; /* >0 for constant-size stsz, 0 for table */
    uint32_t chunk_count;       /* stco / co64 entry count */
    uint32_t stsc_count;        /* stsc entry count */
    uint32_t stts_count;        /* stts entry count */
    uint32_t stsz_table_off;    /* byte offset of stsz per-sample array */
    uint32_t stco_table_off;    /* byte offset of stco/co64 chunk array */
    uint32_t stsc_table_off;    /* byte offset of stsc 12-byte entry array */
    uint32_t stts_table_off;    /* byte offset of stts 8-byte entry array */
    uint32_t chap_off;          /* byte offset of chapter stts array or chpl payload */
    uint32_t chap_len;          /* entry count (QT_STTS) or payload byte length (NERO_CHPL) */
    uint32_t chap_timescale;    /* mdhd timescale for QT_STTS (10000000 for NERO_CHPL) */
    uint32_t total_samples;     /* net playable PCM frames per channel (<= M4A_MAX_TOTAL_SAMPLES) */
    uint32_t duration_ms;
} m4a_stream_info_t;

typedef struct {
    uint32_t first_chunk;  /* 0-based chunk index */
    uint32_t spc;          /* samples_per_chunk */
    uint32_t first_sample; /* 0-based sample index at start of first_chunk */
} m4a_stsc_run_t;

typedef struct {
    m4a_stsc_run_t stsc_win[M4A_STSC_CACHE_CAP];
    uint32_t       stsz_win[M4A_STSZ_CACHE_CAP];
    uint32_t       stco_win[M4A_STCO_CACHE_CAP];
    uint32_t       chap_starts[M4A_MAX_CHAPTERS];
    uint32_t       stsc_win_base;
    uint32_t       stsc_next_first_sample; /* first_sample right after last entry in stsc_win */
    uint32_t       stsz_win_base;
    uint32_t       stco_win_base;
    uint32_t       cur_sample;             /* next sequential sample index */
    uint32_t       cur_chunk;              /* 0-based chunk index of cur_sample */
    uint32_t       chunk_first_sample;     /* 0-based first sample of cur_chunk */
    uint32_t       chunk_spc;              /* samples_per_chunk of cur_chunk */
    uint32_t       cur_byte_off;           /* physical file offset of cur_sample */
    uint16_t       stsc_win_cnt;
    uint16_t       stsz_win_cnt;
    uint16_t       stco_win_cnt;
    uint16_t       cur_stsc_slot;          /* active slot inside stsc_win */
    uint8_t        cursor_valid;
    uint8_t        chap_cnt;
    uint8_t        pad[2];
} m4a_demux_cache_t;

typedef struct {
    uint8_t  win;
    uint8_t  length;
    uint8_t  order;
    uint8_t  direction;
    uint8_t  coef_compress;
    uint8_t  coef_res;
    uint8_t  q_coef[16]; /* max AAC-LC TNS order is 12 (long) / 7 (short) */
} m4a_tns_filt_t;

typedef struct {
    uint8_t        window_sequence;
    uint8_t        window_shape;
    uint8_t        num_windows;
    uint8_t        num_window_groups;
    uint8_t        window_group_length[8];
    uint8_t        max_sfb;
    uint8_t        global_gain;
    uint8_t        pulse_present;
    uint8_t        num_pulse;
    uint8_t        pulse_start_sfb;
    uint8_t        pulse_off[4];
    uint8_t        pulse_amp[4];
    uint8_t        tns_n_filt;
    uint8_t        sfb_cb[128]; /* [g * 16 + sfb] for short (<=8*15=120), [sfb] for long (<=51) */
    int16_t        sf_idx[128]; /* scalefactor (0..255), IS pos, or PNS energy */
    m4a_tns_filt_t tns_filt[8]; /* max 3 filters (long) or 8*1=8 filters (short) */
} m4a_ics_t;

typedef struct {
    m4a_ics_t ics[2];
    uint8_t   ms_mask_present;
    uint8_t   common_window;
    uint8_t   ms_used[128];
    float     lpc[16];
} m4a_aac_work_t;

typedef struct {
    /*
     * Lossless IEEE-754 TDAC overlap state:
     *   - prev_long_right[c] == 1 (ONLY_LONG / LONG_STOP):
     *       overlap[c][0..511] stores unwindowed IMDCT samples[1024..1535]
     *       (since MDCT symmetry guarantees samples[1536 + k] == samples[1535 - k]);
     *       right-half windowing by prev_win_shape[c] is applied during next overlap-add.
     *   - prev_long_right[c] == 0 (LONG_START / EIGHT_SHORT):
     *       overlap[c][0..575] stores windowed samples[0..575] (576..1023 are identically 0).
     */
    float    overlap[2][576];
    uint32_t pns_rng;
    uint8_t  sr_idx;
    uint8_t  out_channels;
    uint8_t  prev_win_shape[2];
    uint8_t  prev_long_right[2];
    uint8_t  pad[2];
} m4a_aac_dec_t;

/*
 * Mutually-exclusive phased workspace (~23.1 KiB <= 24,832 B g_openfw_mode_scratch):
 *   Phase 1 (bitstream + M/S + IS + PNS + TNS): uses mid.io.in_buf, mid.io.u.work, spec0, spec1
 *   Phase 2 (2048-float in-place IMDCT + TDAC): uses contiguous {spec0[1024], mid.fb_hi[1024]} -> dec_pcm
 *   Phase 3 (normal mono expansion):           uses dec_pcm and mid.io.u.mono_tx
 * WSOLA spans phases: a grain must survive a decode to fetch the next block or overlap tail.
 */
typedef struct {
    union {
        float fb_work[2048] __attribute__((aligned(4)));
        struct {
            float spec0[1024] __attribute__((aligned(4)));
            union {
                float fb_hi[1024] __attribute__((aligned(4)));
                struct {
                    uint8_t in_buf[M4A_MAX_FRAME_BYTES] __attribute__((aligned(4)));
                    union {
                        int16_t        mono_tx[1024] __attribute__((aligned(4)));
                        m4a_aac_work_t work          __attribute__((aligned(4)));
                    } u;
                } io;
            } mid;
        };
    };
    float             spec1[1024]                   __attribute__((aligned(4)));
    int16_t           dec_pcm[M4A_MAX_SAMPLES_PER_FRAME] __attribute__((aligned(4)));
    m4a_aac_dec_t     dec                           __attribute__((aligned(4)));
    m4a_demux_cache_t demux                         __attribute__((aligned(4)));
    int16_t           scrub_tx[2 * M4A_SCRUB_FRAMES] __attribute__((aligned(4)));
} openfw_m4a_scratch_t;

_Static_assert(sizeof(m4a_aac_work_t) <= 2048u, "m4a_aac_work_t must fit inside 2048 B mono_tx union");
_Static_assert(sizeof(((openfw_m4a_scratch_t *)0)->fb_work) ==
               sizeof(((openfw_m4a_scratch_t *)0)->spec0) + sizeof(((openfw_m4a_scratch_t *)0)->mid.fb_hi),
               "fb_work must overlay spec0 + mid.fb_hi without changing scratch size");
_Static_assert((sizeof(openfw_m4a_scratch_t) % 4u) == 0u, "openfw_m4a_scratch_t must be 4-byte aligned");

/*
 * Probe an ISO-BMFF (.m4a / .m4b) stream in bounded I/O without loading moov/stbl
 * into RAM. Requires scratch_cap >= 256 bytes (e.g. caller's 512 B sector buffer).
 * Returns 0 on valid playable AAC-LC stream, -1 otherwise.
 */
int m4a_probe_stream(m4a_read_fn_t read_cb, void *user, uint64_t file_size,
                     uint8_t *scratch, uint32_t scratch_cap, m4a_stream_info_t *out);

/*
 * Initialize streaming stbl caches and load up to M4A_MAX_CHAPTERS chapter start
 * sample positions into demux->chap_starts[0..demux->chap_cnt-1].
 * scratch must point to >= 256 bytes of temporary read space (e.g. ws->mid.io.in_buf).
 */
int m4a_demux_init(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                   m4a_read_fn_t read_cb, void *user,
                   uint8_t *scratch, uint32_t scratch_cap);

/*
 * Resolve 0-based AAC access unit index fidx (< info->sample_count) to physical
 * byte offset and byte length. Sequential calls advance in O(1); random seeks
 * reload small stsc/stco/stsz windows on demand.
 */
int m4a_demux_locate(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                     m4a_read_fn_t read_cb, void *user, uint32_t fidx,
                     uint32_t *out_offset, uint32_t *out_size);

/*
 * Return 0-based chapter index containing net_sample (0 if chap_cnt == 0).
 */
uint8_t m4a_chapter_for_sample(const m4a_demux_cache_t *demux, uint32_t net_sample);

/*
 * Initialize / reset AAC-LC synthesis state (clears TDAC overlap & primes RNG).
 */
void m4a_aac_dec_init(m4a_aac_dec_t *dec, const m4a_stream_info_t *info);
void m4a_aac_dec_reset(m4a_aac_dec_t *dec);

/*
 * Decode one raw MP4 AAC-LC access unit of [frame_len] bytes located in
 * ws->mid.io.in_buf[0..frame_len-1], writing M4A_SAMPLES_PER_FRAME (1024)
 * interleaved PCM frames (dec->out_channels channels) into ws->dec_pcm[].
 * Returns 1024 on success, -1 on malformed/unsupported frame.
 */
int m4a_aac_decode_frame(openfw_m4a_scratch_t *ws, uint32_t frame_len);

#ifdef __cplusplus
}
#endif

#endif /* OPENFW_M4A_H */
