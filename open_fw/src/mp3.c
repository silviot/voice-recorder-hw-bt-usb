/*
 * Smartlink SL6801 OpenFW Freestanding MPEG-1/2/2.5 Layer I/II/III Decoder & Stream Prober
 *
 * Cleanroom freestanding adaptation of CC0-1.0 / Public Domain minimp3
 * (https://github.com/lieff/minimp3, http://creativecommons.org/publicdomain/zero/1.0/)
 * tailored for SL6801 Cortex-M4F FPU, WebAssembly, and ASan/UBSan host verification.
 *
 * SPDX-License-Identifier: MIT
 */
#include "openfw_mp3.h"
#include "openfw_codec_sram.h"

/* The BT image uses the idle experiment arena for Layer III decode and synthesis.
 * Experiment-enabled images reserve that SRAM for uploaded code. */
#if OPENFW_CODEC_SRAM
#define MP3_HOT __attribute__((section(".mp3_fast.text"), noinline))
#define MP3_TABLE __attribute__((section(".mp3_fast.rodata")))
#else
#define MP3_HOT
#define MP3_TABLE
#endif

#define MP3_SHORT_BLOCK_TYPE   2u
#define MP3_STOP_BLOCK_TYPE    3u
#define MP3_MODE_MONO          3u
#define MP3_MODE_JOINT_STEREO  1u
#define MP3_HDR_SIZE           4
#define MP3_MAX_SYNC_MATCHES   10

#define HDR_IS_MONO(h)             ((((h)[3]) & 0xC0u) == 0xC0u)
#define HDR_IS_MS_STEREO(h)        ((((h)[3]) & 0xE0u) == 0x60u)
#define HDR_IS_I_STEREO(h)         ((((h)[3]) & 0xD0u) == 0x50u)
#define HDR_IS_FREE_FORMAT(h)      ((((h)[2]) & 0xF0u) == 0u)
#define HDR_IS_CRC(h)              (!(((h)[1]) & 1u))
#define HDR_TEST_PADDING(h)        (((h)[2]) & 0x2u)
#define HDR_TEST_MPEG1(h)          (((h)[1]) & 0x8u)
#define HDR_TEST_NOT_MPEG25(h)     (((h)[1]) & 0x10u)
#define HDR_TEST_MS_STEREO(h)      (((h)[3]) & 0x20u)
#define HDR_GET_STEREO_MODE(h)     ((((h)[3]) >> 6) & 3u)
#define HDR_GET_STEREO_MODE_EXT(h) ((((h)[3]) >> 4) & 3u)
#define HDR_GET_LAYER(h)           ((((h)[1]) >> 1) & 3u)
#define HDR_GET_BITRATE(h)         (((h)[2]) >> 4)
#define HDR_GET_SAMPLE_RATE(h)     ((((h)[2]) >> 2) & 3u)
#define HDR_GET_MY_SAMPLE_RATE(h)  (HDR_GET_SAMPLE_RATE(h) + ((((h)[1] >> 3) & 1u) + (((h)[1] >> 4) & 1u)) * 3u)
#define HDR_IS_FRAME_576(h)        ((((h)[1]) & 14u) == 2u)
#define HDR_IS_LAYER_1(h)          ((((h)[1]) & 6u) == 6u)

#define BITS_DEQUANTIZER_OUT       (-1)
#define MAX_SCF                    (255 + BITS_DEQUANTIZER_OUT * 4 - 210)
#define MAX_SCFI                   ((MAX_SCF + 3) & ~3)

#define MP3_MIN(a, b)              ((a) > (b) ? (b) : (a))
#define MP3_MAX(a, b)              ((a) < (b) ? (b) : (a))

/* Alias-safe freestanding memory helpers (no <string.h> dependency for BT=0 and WASM builds) */
typedef uint32_t __attribute__((__may_alias__)) mp3_u32_alias_t;

static void mp3_memset(void *dst, uint8_t val, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    if (val == 0u && (((uintptr_t)d & 3u) == 0u)) {
        mp3_u32_alias_t *w = (mp3_u32_alias_t *)(void *)d;
        while (n >= 4u) {
            *w++ = 0u;
            n -= 4u;
        }
        d = (uint8_t *)(void *)w;
    }
    while (n > 0u) {
        *d++ = val;
        n--;
    }
}

static void mp3_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        mp3_u32_alias_t *dw = (mp3_u32_alias_t *)(void *)d;
        const mp3_u32_alias_t *sw = (const mp3_u32_alias_t *)(const void *)s;
        while (n >= 4u) {
            *dw++ = *sw++;
            n -= 4u;
        }
        d = (uint8_t *)(void *)dw;
        s = (const uint8_t *)(const void *)sw;
    }
    while (n > 0u) {
        *d++ = *s++;
        n--;
    }
}

static void mp3_memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((uintptr_t)d == (uintptr_t)s || n == 0u) {
        return;
    }
    if ((uintptr_t)d < (uintptr_t)s) {
        mp3_memcpy(d, s, n);
    } else {
        d += n;
        s += n;
        while (n > 0u) {
            *--d = *--s;
            n--;
        }
    }
}

static int mp3_memeq(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0u; i < n; i++) {
        if (pa[i] != pb[i]) {
            return 0;
        }
    }
    return 1;
}

typedef struct {
    uint8_t tab_offset;
    uint8_t code_tab_width;
    uint8_t band_count;
} mp3_l12_subband_alloc_t;

static void bs_init(mp3_bs_t *bs, const uint8_t *data, int bytes)
{
    bs->buf   = data;
    bs->pos   = 0;
    bs->limit = bytes * 8;
}

static uint32_t get_bits(mp3_bs_t *bs, int n)
{
    if (n <= 0) {
        return 0u;
    }
    if (bs->pos > bs->limit || n > bs->limit - bs->pos) {
        bs->pos = bs->limit + 1;
        return 0u;
    }
    uint32_t next, cache = 0u, s = (uint32_t)(bs->pos & 7);
    int shl = n + (int)s;
    const uint8_t *p = bs->buf + (bs->pos >> 3);
    bs->pos += n;
    next = (uint32_t)(*p++) & (255u >> s);
    while ((shl -= 8) > 0) {
        cache |= next << (uint32_t)shl;
        next = *p++;
    }
    return cache | (next >> (uint32_t)(-shl));
}

static int hdr_valid(const uint8_t *h)
{
    return mp3_hdr_valid_bytes(h);
}

static int hdr_compare(const uint8_t *h1, const uint8_t *h2)
{
    return mp3_hdr_same_format(h1, h2);
}

static unsigned hdr_bitrate_kbps(const uint8_t *h)
{
    static const uint8_t halfrate[2][3][15] = {
        {
            { 0,4,8,12,16,20,24,28,32,40,48,56,64,72,80 },
            { 0,4,8,12,16,20,24,28,32,40,48,56,64,72,80 },
            { 0,16,24,28,32,40,48,56,64,72,80,88,96,112,128 }
        },
        {
            { 0,16,20,24,28,32,40,48,56,64,80,96,112,128,160 },
            { 0,16,24,28,32,40,48,56,64,80,96,112,128,160,192 },
            { 0,16,32,48,64,80,96,112,128,144,160,176,192,208,224 }
        },
    };
    return 2u * (unsigned)halfrate[!!HDR_TEST_MPEG1(h)][HDR_GET_LAYER(h) - 1u][HDR_GET_BITRATE(h)];
}

static unsigned hdr_sample_rate_hz(const uint8_t *h)
{
    static const unsigned g_hz[3] = { 44100u, 48000u, 32000u };
    return g_hz[HDR_GET_SAMPLE_RATE(h)] >> (int)!HDR_TEST_MPEG1(h) >> (int)!HDR_TEST_NOT_MPEG25(h);
}

static unsigned hdr_frame_samples(const uint8_t *h)
{
    return HDR_IS_LAYER_1(h) ? 384u : (1152u >> (int)HDR_IS_FRAME_576(h));
}

static int hdr_frame_bytes(const uint8_t *h, int free_format_size)
{
    int frame_bytes = (int)(hdr_frame_samples(h) * hdr_bitrate_kbps(h) * 125u / hdr_sample_rate_hz(h));
    if (HDR_IS_LAYER_1(h)) {
        frame_bytes &= ~3;
    }
    return frame_bytes ? frame_bytes : free_format_size;
}

static int hdr_padding(const uint8_t *h)
{
    return HDR_TEST_PADDING(h) ? (HDR_IS_LAYER_1(h) ? 4 : 1) : 0;
}

/* Layer I & II support */
static const mp3_l12_subband_alloc_t *L12_subband_alloc_table(const uint8_t *hdr,
                                                              uint8_t *out_total_bands,
                                                              uint8_t *out_stereo_bands)
{
    const mp3_l12_subband_alloc_t *alloc;
    unsigned mode = HDR_GET_STEREO_MODE(hdr);
    int nbands;
    int stereo_bands = (mode == MP3_MODE_MONO) ? 0
                     : (mode == MP3_MODE_JOINT_STEREO) ? (int)((HDR_GET_STEREO_MODE_EXT(hdr) << 2) + 4u)
                     : 32;

    if (HDR_IS_LAYER_1(hdr)) {
        static const mp3_l12_subband_alloc_t g_alloc_L1[] = { { 76, 4, 32 } };
        alloc  = g_alloc_L1;
        nbands = 32;
    } else if (!HDR_TEST_MPEG1(hdr)) {
        static const mp3_l12_subband_alloc_t g_alloc_L2M2[] = { { 60, 4, 4 }, { 44, 3, 7 }, { 44, 2, 19 } };
        alloc  = g_alloc_L2M2;
        nbands = 30;
    } else {
        static const mp3_l12_subband_alloc_t g_alloc_L2M1[] = { { 0, 4, 3 }, { 16, 4, 8 }, { 32, 3, 12 }, { 40, 2, 7 } };
        unsigned sample_rate_idx = HDR_GET_SAMPLE_RATE(hdr);
        unsigned kbps = hdr_bitrate_kbps(hdr) >> (int)(mode != MP3_MODE_MONO);
        if (!kbps) {
            kbps = 192u;
        }
        alloc  = g_alloc_L2M1;
        nbands = 27;
        if (kbps < 56u) {
            static const mp3_l12_subband_alloc_t g_alloc_L2M1_lowrate[] = { { 44, 4, 2 }, { 44, 3, 10 } };
            alloc  = g_alloc_L2M1_lowrate;
            nbands = (sample_rate_idx == 2u) ? 12 : 8;
        } else if (kbps >= 96u && sample_rate_idx != 1u) {
            nbands = 30;
        }
    }

    *out_total_bands  = (uint8_t)nbands;
    *out_stereo_bands = (uint8_t)MP3_MIN(stereo_bands, nbands);
    return alloc;
}

static void L12_read_scalefactors(mp3_bs_t *bs, const uint8_t *pba, const uint8_t *scfcod, int bands, float *scf)
{
    static const float g_deq_L12[18 * 3] = {
#define MP3_DQ(x) (9.53674316e-07f / (float)(x)), (7.56931807e-07f / (float)(x)), (6.00777173e-07f / (float)(x))
        MP3_DQ(3), MP3_DQ(7), MP3_DQ(15), MP3_DQ(31), MP3_DQ(63), MP3_DQ(127),
        MP3_DQ(255), MP3_DQ(511), MP3_DQ(1023), MP3_DQ(2047), MP3_DQ(4095), MP3_DQ(8191),
        MP3_DQ(16383), MP3_DQ(32767), MP3_DQ(65535), MP3_DQ(3), MP3_DQ(5), MP3_DQ(9)
#undef MP3_DQ
    };
    for (int i = 0; i < bands; i++) {
        float s = 0.0f;
        int ba = *pba++;
        int mask = ba ? (4 + ((19 >> scfcod[i]) & 3)) : 0;
        for (int m = 4; m; m >>= 1) {
            if (mask & m) {
                uint32_t b = get_bits(bs, 6);
                if (scf) {
                    s = g_deq_L12[ba * 3 - 6 + (int)(b % 3u)] * (float)(1u << (21u - (b / 3u)));
                }
            }
            if (scf) {
                *scf++ = s;
            }
        }
    }
}

static void L12_read_scale_info_ex(const uint8_t *hdr, mp3_bs_t *bs,
                                   uint8_t *out_total_bands, uint8_t *out_stereo_bands,
                                   uint8_t bitalloc[64], uint8_t scfcod[64], float *scf)
{
    static const uint8_t g_bitalloc_code_tab[] = {
        0,17, 3, 4, 5,6,7, 8,9,10,11,12,13,14,15,16,
        0,17,18, 3,19,4,5, 6,7, 8, 9,10,11,12,13,16,
        0,17,18, 3,19,4,5,16,
        0,17,18,16,
        0,17,18,19, 4,5,6, 7,8, 9,10,11,12,13,14,15,
        0,17,18, 3,19,4,5, 6,7, 8, 9,10,11,12,13,14,
        0, 2, 3, 4, 5,6,7, 8,9,10,11,12,13,14,15,16
    };
    const mp3_l12_subband_alloc_t *subband_alloc =
        L12_subband_alloc_table(hdr, out_total_bands, out_stereo_bands);
    int total_bands  = (int)(*out_total_bands);
    int stereo_bands = (int)(*out_stereo_bands);

    int k = 0, ba_bits = 0;
    const uint8_t *ba_code_tab = g_bitalloc_code_tab;

    for (int i = 0; i < total_bands; i++) {
        uint8_t ba;
        if (i == k) {
            k += subband_alloc->band_count;
            ba_bits = subband_alloc->code_tab_width;
            ba_code_tab = g_bitalloc_code_tab + subband_alloc->tab_offset;
            subband_alloc++;
        }
        ba = ba_code_tab[get_bits(bs, ba_bits)];
        bitalloc[2 * i] = ba;
        if (i < stereo_bands) {
            ba = ba_code_tab[get_bits(bs, ba_bits)];
        }
        bitalloc[2 * i + 1] = stereo_bands ? ba : 0u;
    }

    for (int i = 0; i < 2 * total_bands; i++) {
        scfcod[i] = (uint8_t)(bitalloc[i] ? (HDR_IS_LAYER_1(hdr) ? 2u : get_bits(bs, 2)) : 6u);
    }

    L12_read_scalefactors(bs, bitalloc, scfcod, total_bands * 2, scf);

    for (int i = stereo_bands; i < total_bands; i++) {
        bitalloc[2 * i + 1] = 0u;
    }
}

static void L12_read_scale_info(const uint8_t *hdr, mp3_bs_t *bs, mp3_l12_scale_info_t *sci)
{
    L12_read_scale_info_ex(hdr, bs, &sci->total_bands, &sci->stereo_bands,
                           sci->bitalloc, sci->scfcod, sci->scf);
}

static int L12_dequantize_granule(float *grbuf, mp3_bs_t *bs, const mp3_l12_scale_info_t *sci, int group_size)
{
    int choff = 576;
    for (int j = 0; j < 4; j++) {
        float *dst = grbuf + group_size * j;
        for (int i = 0; i < 2 * sci->total_bands; i++) {
            int ba = sci->bitalloc[i];
            if (ba != 0) {
                if (ba < 17) {
                    int half = (int)(1u << (uint32_t)(ba - 1)) - 1;
                    for (int k = 0; k < group_size; k++) {
                        dst[k] = (float)((int)get_bits(bs, ba) - half);
                    }
                } else {
                    unsigned mod = (2u << (uint32_t)(ba - 17)) + 1u;
                    unsigned code = get_bits(bs, (int)(mod + 2u - (mod >> 3)));
                    for (int k = 0; k < group_size; k++, code /= mod) {
                        dst[k] = (float)((int)(code % mod) - (int)(mod / 2u));
                    }
                }
            }
            dst += choff;
            choff = 18 - choff;
        }
    }
    return group_size * 4;
}

static void L12_apply_scf_384(const mp3_l12_scale_info_t *sci, const float *scf, float *dst)
{
    mp3_memcpy(dst + 576 + sci->stereo_bands * 18,
               dst + sci->stereo_bands * 18,
               (size_t)(sci->total_bands - sci->stereo_bands) * 18u * sizeof(float));
    for (int i = 0; i < sci->total_bands; i++, dst += 18, scf += 6) {
        for (int k = 0; k < 12; k++) {
            dst[k + 0]   *= scf[0];
            dst[k + 576] *= scf[3];
        }
    }
}

/* Layer III side info, scalefactors & Huffman */
static int L3_read_side_info(mp3_bs_t *bs, mp3_gr_info_t *gr, const uint8_t *hdr)
{
    static const uint8_t g_scf_long[8][23] = {
        { 6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54,0 },
        { 12,12,12,12,12,12,16,20,24,28,32,40,48,56,64,76,90,2,2,2,2,2,0 },
        { 6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54,0 },
        { 6,6,6,6,6,6,8,10,12,14,16,18,22,26,32,38,46,54,62,70,76,36,0 },
        { 6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54,0 },
        { 4,4,4,4,4,4,6,6,8,8,10,12,16,20,24,28,34,42,50,54,76,158,0 },
        { 4,4,4,4,4,4,6,6,6,8,10,12,16,18,22,28,34,40,46,54,54,192,0 },
        { 4,4,4,4,4,4,6,6,8,10,12,16,20,24,30,38,46,56,68,84,102,26,0 }
    };
    static const uint8_t g_scf_short[8][40] = {
        { 4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0 },
        { 8,8,8,8,8,8,8,8,8,12,12,12,16,16,16,20,20,20,24,24,24,28,28,28,36,36,36,2,2,2,2,2,2,2,2,2,26,26,26,0 },
        { 4,4,4,4,4,4,4,4,4,6,6,6,6,6,6,8,8,8,10,10,10,14,14,14,18,18,18,26,26,26,32,32,32,42,42,42,18,18,18,0 },
        { 4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,32,32,32,44,44,44,12,12,12,0 },
        { 4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0 },
        { 4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,22,22,22,30,30,30,56,56,56,0 },
        { 4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,6,6,6,10,10,10,12,12,12,14,14,14,16,16,16,20,20,20,26,26,26,66,66,66,0 },
        { 4,4,4,4,4,4,4,4,4,4,4,4,6,6,6,8,8,8,12,12,12,16,16,16,20,20,20,26,26,26,34,34,34,42,42,42,12,12,12,0 }
    };
    static const uint8_t g_scf_mixed[8][40] = {
        { 6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0 },
        { 12,12,12,12,12,12,12,12,12,16,16,16,20,20,20,24,24,24,28,28,28,36,36,36,2,2,2,2,2,2,2,2,2,26,26,26,0 },
        { 6,6,6,6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,14,14,14,18,18,18,26,26,26,32,32,32,42,42,42,18,18,18,0 },
        { 6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,32,32,32,44,44,44,12,12,12,0 },
        { 6,6,6,6,6,6,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,24,24,24,30,30,30,40,40,40,18,18,18,0 },
        { 4,4,4,4,4,4,6,6,4,4,4,6,6,6,8,8,8,10,10,10,12,12,12,14,14,14,18,18,18,22,22,22,30,30,30,56,56,56,0 },
        { 4,4,4,4,4,4,6,6,4,4,4,6,6,6,6,6,6,10,10,10,12,12,12,14,14,14,16,16,16,20,20,20,26,26,26,66,66,66,0 },
        { 4,4,4,4,4,4,6,6,4,4,4,6,6,6,8,8,8,12,12,12,16,16,16,20,20,20,26,26,26,34,34,34,42,42,42,12,12,12,0 }
    };

    uint32_t tables, scfsi = 0u;
    int main_data_begin, part_23_sum = 0;
    int gr_count = HDR_IS_MONO(hdr) ? 1 : 2;
    uint32_t sr_idx = HDR_GET_MY_SAMPLE_RATE(hdr);
    if (sr_idx != 0u) {
        sr_idx--;
    }

    if (HDR_TEST_MPEG1(hdr)) {
        gr_count *= 2;
        main_data_begin = (int)get_bits(bs, 9);
        scfsi = get_bits(bs, 7 + gr_count) & ((1u << (uint32_t)(gr_count * 2)) - 1u);
    } else {
        main_data_begin = (int)(get_bits(bs, 8 + gr_count) >> (uint32_t)gr_count);
    }

    do {
        if (HDR_IS_MONO(hdr)) {
            scfsi <<= 4;
        }
        gr->part_23_length = (uint16_t)get_bits(bs, 12);
        part_23_sum += gr->part_23_length;
        gr->big_values = (uint16_t)get_bits(bs, 9);
        if (gr->big_values > 288u) {
            return -1;
        }
        gr->global_gain = (uint8_t)get_bits(bs, 8);
        gr->scalefac_compress = (uint16_t)get_bits(bs, HDR_TEST_MPEG1(hdr) ? 4 : 9);
        gr->sfbtab      = g_scf_long[sr_idx];
        gr->n_long_sfb  = 22u;
        gr->n_short_sfb = 0u;
        if (get_bits(bs, 1)) {
            gr->block_type = (uint8_t)get_bits(bs, 2);
            if (!gr->block_type) {
                return -1;
            }
            gr->mixed_block_flag = (uint8_t)get_bits(bs, 1);
            gr->region_count[0]  = 7u;
            gr->region_count[1]  = 255u;
            gr->region_count[2]  = 255u;
            if (gr->block_type == MP3_SHORT_BLOCK_TYPE) {
                scfsi &= 0x0F0Fu;
                if (!gr->mixed_block_flag) {
                    gr->region_count[0] = 8u;
                    gr->sfbtab          = g_scf_short[sr_idx];
                    gr->n_long_sfb      = 0u;
                    gr->n_short_sfb     = 39u;
                } else {
                    gr->sfbtab      = g_scf_mixed[sr_idx];
                    gr->n_long_sfb  = HDR_TEST_MPEG1(hdr) ? 8u : 6u;
                    gr->n_short_sfb = 30u;
                }
            }
            tables = get_bits(bs, 10);
            tables <<= 5;
            gr->subblock_gain[0] = (uint8_t)get_bits(bs, 3);
            gr->subblock_gain[1] = (uint8_t)get_bits(bs, 3);
            gr->subblock_gain[2] = (uint8_t)get_bits(bs, 3);
        } else {
            gr->block_type       = 0u;
            gr->mixed_block_flag = 0u;
            tables               = get_bits(bs, 15);
            gr->region_count[0]  = (uint8_t)get_bits(bs, 4);
            gr->region_count[1]  = (uint8_t)get_bits(bs, 3);
            gr->region_count[2]  = 255u;
            gr->subblock_gain[0] = 0u;
            gr->subblock_gain[1] = 0u;
            gr->subblock_gain[2] = 0u;
        }
        gr->table_select[0] = (uint8_t)((tables >> 10) & 31u);
        gr->table_select[1] = (uint8_t)((tables >> 5) & 31u);
        gr->table_select[2] = (uint8_t)(tables & 31u);
        for (int r = 0; r < 3; r++) {
            if (gr->table_select[r] == 4u || gr->table_select[r] == 14u) {
                return -1;
            }
        }
        gr->preflag         = (uint8_t)(HDR_TEST_MPEG1(hdr) ? get_bits(bs, 1) : (gr->scalefac_compress >= 500u));
        gr->scalefac_scale  = (uint8_t)get_bits(bs, 1);
        gr->count1_table    = (uint8_t)get_bits(bs, 1);
        gr->scfsi           = (uint8_t)((scfsi >> 12) & 15u);
        scfsi <<= 4;
        gr++;
    } while (--gr_count);

    if (part_23_sum + bs->pos > bs->limit + main_data_begin * 8) {
        return -1;
    }
    return main_data_begin;
}

static void L3_read_scalefactors(uint8_t *scf, uint8_t *ist_pos,
                                 const uint8_t *scf_size, const uint8_t *scf_count,
                                 mp3_bs_t *bitbuf, int scfsi)
{
    for (int i = 0; i < 4 && scf_count[i]; i++, scfsi *= 2) {
        int cnt = scf_count[i];
        if (scfsi & 8) {
            mp3_memcpy(scf, ist_pos, (size_t)cnt);
        } else {
            int bits = scf_size[i];
            if (!bits) {
                mp3_memset(scf, 0u, (size_t)cnt);
                mp3_memset(ist_pos, 0u, (size_t)cnt);
            } else {
                int max_scf = (scfsi < 0) ? ((int)(1u << (uint32_t)bits) - 1) : -1;
                for (int k = 0; k < cnt; k++) {
                    int s = (int)get_bits(bitbuf, bits);
                    ist_pos[k] = (uint8_t)((s == max_scf) ? 0xFFu : (uint8_t)s);
                    scf[k]     = (uint8_t)s;
                }
            }
        }
        ist_pos += cnt;
        scf     += cnt;
    }
    scf[0] = scf[1] = scf[2] = 0u;
}

static float L3_ldexp_q2(float y, int exp_q2)
{
    static const float g_expfrac[4] = {
        9.31322575e-10f, 7.83145814e-10f, 6.58544508e-10f, 5.53767716e-10f
    };
    do {
        int e = MP3_MIN(30 * 4, exp_q2);
        if (e < 0) {
            e = 0;
        }
        y *= g_expfrac[e & 3] * (float)(1u << (uint32_t)(30 - (e >> 2)));
        exp_q2 -= e;
    } while (exp_q2 > 0);
    return y;
}

static void L3_decode_scalefactors(const uint8_t *hdr, uint8_t *ist_pos, mp3_bs_t *bs,
                                   const mp3_gr_info_t *gr, float *scf, int ch)
{
    static const uint8_t g_scf_partitions[3][28] = {
        { 6,5,5, 5,6,5,5,5,6,5, 7,3,11,10,0,0, 7, 7, 7,0, 6, 6,6,3, 8, 8,5,0 },
        { 8,9,6,12,6,9,9,9,6,9,12,6,15,18,0,0, 6,15,12,0, 6,12,9,6, 6,18,9,0 },
        { 9,9,6,12,9,9,9,9,9,9,12,6,18,18,0,0,12,12,12,0,12, 9,9,6,15,12,9,0 }
    };
    const uint8_t *scf_partition = g_scf_partitions[!!gr->n_short_sfb + !gr->n_long_sfb];
    uint8_t scf_size[4], iscf[40];
    mp3_memset(iscf, 0u, sizeof(iscf));
    int scf_shift = (int)gr->scalefac_scale + 1;
    int gain_exp;
    int scfsi = (int)gr->scfsi;
    float gain;

    if (HDR_TEST_MPEG1(hdr)) {
        static const uint8_t g_scfc_decode[16] = { 0,1,2,3, 12,5,6,7, 9,10,11,13, 14,15,18,19 };
        int part = g_scfc_decode[gr->scalefac_compress & 15u];
        scf_size[1] = scf_size[0] = (uint8_t)(part >> 2);
        scf_size[3] = scf_size[2] = (uint8_t)(part & 3);
    } else {
        static const uint8_t g_mod[6 * 4] = { 5,5,4,4,5,5,4,1,4,3,1,1,5,6,6,1,4,4,4,1,4,3,1,1 };
        int k, modprod, sfc, ist = (HDR_IS_I_STEREO(hdr) && ch) ? 1 : 0;
        sfc = (int)(gr->scalefac_compress >> ist);
        for (k = ist * 3 * 4; sfc >= 0; sfc -= modprod, k += 4) {
            modprod = 1;
            for (int i = 3; i >= 0; i--) {
                scf_size[i] = (uint8_t)(sfc / modprod % g_mod[k + i]);
                modprod *= g_mod[k + i];
            }
        }
        scf_partition += k;
        scfsi = -16;
    }
    L3_read_scalefactors(iscf, ist_pos, scf_size, scf_partition, bs, scfsi);

    if (gr->n_short_sfb) {
        uint32_t sh = (uint32_t)(3 - scf_shift);
        for (int i = 0; i < (int)gr->n_short_sfb && ((int)gr->n_long_sfb + i + 2) < 40; i += 3) {
            iscf[gr->n_long_sfb + i + 0] = (uint8_t)(iscf[gr->n_long_sfb + i + 0] + (gr->subblock_gain[0] << sh));
            iscf[gr->n_long_sfb + i + 1] = (uint8_t)(iscf[gr->n_long_sfb + i + 1] + (gr->subblock_gain[1] << sh));
            iscf[gr->n_long_sfb + i + 2] = (uint8_t)(iscf[gr->n_long_sfb + i + 2] + (gr->subblock_gain[2] << sh));
        }
    } else if (gr->preflag) {
        static const uint8_t g_preamp[10] = { 1,1,1,1,2,2,3,3,3,2 };
        for (int i = 0; i < 10; i++) {
            iscf[11 + i] = (uint8_t)(iscf[11 + i] + g_preamp[i]);
        }
    }

    gain_exp = (int)gr->global_gain + BITS_DEQUANTIZER_OUT * 4 - 210 - (HDR_IS_MS_STEREO(hdr) ? 2 : 0);
    gain = L3_ldexp_q2((float)(1u << (MAX_SCFI / 4)), MAX_SCFI - gain_exp);
    int total_sfb = (int)(gr->n_long_sfb + gr->n_short_sfb);
    if (total_sfb > 40) {
        total_sfb = 40;
    }
    for (int i = 0; i < total_sfb; i++) {
        scf[i] = L3_ldexp_q2(gain, (int)((uint32_t)iscf[i] << (uint32_t)scf_shift));
    }
}

static const float g_pow43[129 + 16] MP3_TABLE = {
    0.0f,-1.0f,-2.519842f,-4.326749f,-6.349604f,-8.549880f,-10.902724f,-13.390518f,-16.000000f,-18.720754f,-21.544347f,-24.463781f,-27.473142f,-30.567351f,-33.741992f,-36.993181f,
    0.0f,1.0f,2.519842f,4.326749f,6.349604f,8.549880f,10.902724f,13.390518f,16.000000f,18.720754f,21.544347f,24.463781f,27.473142f,30.567351f,33.741992f,36.993181f,
    40.317474f,43.711787f,47.173345f,50.699631f,54.288352f,57.937408f,61.644865f,65.408941f,69.227979f,73.100443f,77.024898f,81.000000f,85.024491f,89.097188f,93.216975f,97.382800f,
    101.593667f,105.848633f,110.146801f,114.487321f,118.869381f,123.292209f,127.755065f,132.257246f,136.798076f,141.376907f,145.993119f,150.646117f,155.335327f,160.060199f,164.820202f,169.614826f,
    174.443577f,179.305980f,184.201575f,189.129918f,194.090580f,199.083145f,204.107210f,209.162385f,214.248292f,219.364564f,224.510845f,229.686789f,234.892058f,240.126328f,245.389280f,250.680604f,
    256.000000f,261.347174f,266.721841f,272.123723f,277.552547f,283.008049f,288.489971f,293.998060f,299.532071f,305.091761f,310.676898f,316.287249f,321.922592f,327.582707f,333.267377f,338.976394f,
    344.709550f,350.466646f,356.247482f,362.051866f,367.879608f,373.730522f,379.604427f,385.501143f,391.420496f,397.362314f,403.326427f,409.312672f,415.320884f,421.350905f,427.402579f,433.475750f,
    439.570269f,445.685987f,451.822757f,457.980436f,464.158883f,470.357960f,476.577530f,482.817459f,489.077615f,495.357868f,501.658090f,507.978156f,514.317941f,520.677324f,527.056184f,533.454404f,
    539.871867f,546.308458f,552.764065f,559.238575f,565.731879f,572.243870f,578.774440f,585.323483f,591.890898f,598.476581f,605.080431f,611.702349f,618.342238f,625.000000f,631.675540f,638.368763f,645.079578f
};

static float L3_pow_43(int x)
{
    int mult = 256;
    if (x < 129) {
        return g_pow43[16 + x];
    }
    if (x < 1024) {
        mult = 16;
        x <<= 3;
    }
    int sign = (2 * x) & 64;
    float frac = (float)((x & 63) - sign) / (float)((x & ~63) + sign);
    int idx = (x + sign) >> 6;
    if (idx > 128) {
        idx = 128;
    }
    return g_pow43[16 + idx] * (1.0f + frac * ((4.0f / 3.0f) + frac * (2.0f / 9.0f))) * (float)mult;
}

/* Also used by mp3_validate_stream() in the browser, even after AAC playback. */
static const int16_t g_l3_huff_tabs[] CODEC_SHARED_TABLE = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    785,785,785,785,784,784,784,784,513,513,513,513,513,513,513,513,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,
    -255,1313,1298,1282,785,785,785,785,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,290,288,
    -255,1313,1298,1282,769,769,769,769,529,529,529,529,529,529,529,529,528,528,528,528,528,528,528,528,512,512,512,512,512,512,512,512,290,288,
    -253,-318,-351,-367,785,785,785,785,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,819,818,547,547,275,275,275,275,561,560,515,546,289,274,288,258,
    -254,-287,1329,1299,1314,1312,1057,1057,1042,1042,1026,1026,784,784,784,784,529,529,529,529,529,529,529,529,769,769,769,769,768,768,768,768,563,560,306,306,291,259,
    -252,-413,-477,-542,1298,-575,1041,1041,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-383,-399,1107,1092,1106,1061,849,849,789,789,1104,1091,773,773,1076,1075,341,340,325,309,834,804,577,577,532,532,516,516,832,818,803,816,561,561,531,531,515,546,289,289,288,258,
    -252,-429,-493,-559,1057,1057,1042,1042,529,529,529,529,529,529,529,529,784,784,784,784,769,769,769,769,512,512,512,512,512,512,512,512,-382,1077,-415,1106,1061,1104,849,849,789,789,1091,1076,1029,1075,834,834,597,581,340,340,339,324,804,833,532,532,832,772,818,803,817,787,816,771,290,290,290,290,288,258,
    -253,-349,-414,-447,-463,1329,1299,-479,1314,1312,1057,1057,1042,1042,1026,1026,785,785,785,785,784,784,784,784,769,769,769,769,768,768,768,768,-319,851,821,-335,836,850,805,849,341,340,325,336,533,533,579,579,564,564,773,832,578,548,563,516,321,276,306,291,304,259,
    -251,-572,-733,-830,-863,-879,1041,1041,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-511,-527,-543,1396,1351,1381,1366,1395,1335,1380,-559,1334,1138,1138,1063,1063,1350,1392,1031,1031,1062,1062,1364,1363,1120,1120,1333,1348,881,881,881,881,375,374,359,373,343,358,341,325,791,791,1123,1122,-703,1105,1045,-719,865,865,790,790,774,774,1104,1029,338,293,323,308,-799,-815,833,788,772,818,803,816,322,292,307,320,561,531,515,546,289,274,288,258,
    -251,-525,-605,-685,-765,-831,-846,1298,1057,1057,1312,1282,785,785,785,785,784,784,784,784,769,769,769,769,512,512,512,512,512,512,512,512,1399,1398,1383,1367,1382,1396,1351,-511,1381,1366,1139,1139,1079,1079,1124,1124,1364,1349,1363,1333,882,882,882,882,807,807,807,807,1094,1094,1136,1136,373,341,535,535,881,775,867,822,774,-591,324,338,-671,849,550,550,866,864,609,609,293,336,534,534,789,835,773,-751,834,804,308,307,833,788,832,772,562,562,547,547,305,275,560,515,290,290,
    -252,-397,-477,-557,-622,-653,-719,-735,-750,1329,1299,1314,1057,1057,1042,1042,1312,1282,1024,1024,785,785,785,785,784,784,784,784,769,769,769,769,-383,1127,1141,1111,1126,1140,1095,1110,869,869,883,883,1079,1109,882,882,375,374,807,868,838,881,791,-463,867,822,368,263,852,837,836,-543,610,610,550,550,352,336,534,534,865,774,851,821,850,805,593,533,579,564,773,832,578,578,548,548,577,577,307,276,306,291,516,560,259,259,
    -250,-2107,-2507,-2764,-2909,-2974,-3007,-3023,1041,1041,1040,1040,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-767,-1052,-1213,-1277,-1358,-1405,-1469,-1535,-1550,-1582,-1614,-1647,-1662,-1694,-1726,-1759,-1774,-1807,-1822,-1854,-1886,1565,-1919,-1935,-1951,-1967,1731,1730,1580,1717,-1983,1729,1564,-1999,1548,-2015,-2031,1715,1595,-2047,1714,-2063,1610,-2079,1609,-2095,1323,1323,1457,1457,1307,1307,1712,1547,1641,1700,1699,1594,1685,1625,1442,1442,1322,1322,-780,-973,-910,1279,1278,1277,1262,1276,1261,1275,1215,1260,1229,-959,974,974,989,989,-943,735,478,478,495,463,506,414,-1039,1003,958,1017,927,942,987,957,431,476,1272,1167,1228,-1183,1256,-1199,895,895,941,941,1242,1227,1212,1135,1014,1014,490,489,503,487,910,1013,985,925,863,894,970,955,1012,847,-1343,831,755,755,984,909,428,366,754,559,-1391,752,486,457,924,997,698,698,983,893,740,740,908,877,739,739,667,667,953,938,497,287,271,271,683,606,590,712,726,574,302,302,738,736,481,286,526,725,605,711,636,724,696,651,589,681,666,710,364,467,573,695,466,466,301,465,379,379,709,604,665,679,316,316,634,633,436,436,464,269,424,394,452,332,438,363,347,408,393,448,331,422,362,407,392,421,346,406,391,376,375,359,1441,1306,-2367,1290,-2383,1337,-2399,-2415,1426,1321,-2431,1411,1336,-2447,-2463,-2479,1169,1169,1049,1049,1424,1289,1412,1352,1319,-2495,1154,1154,1064,1064,1153,1153,416,390,360,404,403,389,344,374,373,343,358,372,327,357,342,311,356,326,1395,1394,1137,1137,1047,1047,1365,1392,1287,1379,1334,1364,1349,1378,1318,1363,792,792,792,792,1152,1152,1032,1032,1121,1121,1046,1046,1120,1120,1030,1030,-2895,1106,1061,1104,849,849,789,789,1091,1076,1029,1090,1060,1075,833,833,309,324,532,532,832,772,818,803,561,561,531,560,515,546,289,274,288,258,
    -250,-1179,-1579,-1836,-1996,-2124,-2253,-2333,-2413,-2477,-2542,-2574,-2607,-2622,-2655,1314,1313,1298,1312,1282,785,785,785,785,1040,1040,1025,1025,768,768,768,768,-766,-798,-830,-862,-895,-911,-927,-943,-959,-975,-991,-1007,-1023,-1039,-1055,-1070,1724,1647,-1103,-1119,1631,1767,1662,1738,1708,1723,-1135,1780,1615,1779,1599,1677,1646,1778,1583,-1151,1777,1567,1737,1692,1765,1722,1707,1630,1751,1661,1764,1614,1736,1676,1763,1750,1645,1598,1721,1691,1762,1706,1582,1761,1566,-1167,1749,1629,767,766,751,765,494,494,735,764,719,749,734,763,447,447,748,718,477,506,431,491,446,476,461,505,415,430,475,445,504,399,460,489,414,503,383,474,429,459,502,502,746,752,488,398,501,473,413,472,486,271,480,270,-1439,-1455,1357,-1471,-1487,-1503,1341,1325,-1519,1489,1463,1403,1309,-1535,1372,1448,1418,1476,1356,1462,1387,-1551,1475,1340,1447,1402,1386,-1567,1068,1068,1474,1461,455,380,468,440,395,425,410,454,364,467,466,464,453,269,409,448,268,432,1371,1473,1432,1417,1308,1460,1355,1446,1459,1431,1083,1083,1401,1416,1458,1445,1067,1067,1370,1457,1051,1051,1291,1430,1385,1444,1354,1415,1400,1443,1082,1082,1173,1113,1186,1066,1185,1050,-1967,1158,1128,1172,1097,1171,1081,-1983,1157,1112,416,266,375,400,1170,1142,1127,1065,793,793,1169,1033,1156,1096,1141,1111,1155,1080,1126,1140,898,898,808,808,897,897,792,792,1095,1152,1032,1125,1110,1139,1079,1124,882,807,838,881,853,791,-2319,867,368,263,822,852,837,866,806,865,-2399,851,352,262,534,534,821,836,594,594,549,549,593,593,533,533,848,773,579,579,564,578,548,563,276,276,577,576,306,291,516,560,305,305,275,259,
    -251,-892,-2058,-2620,-2828,-2957,-3023,-3039,1041,1041,1040,1040,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-511,-527,-543,-559,1530,-575,-591,1528,1527,1407,1526,1391,1023,1023,1023,1023,1525,1375,1268,1268,1103,1103,1087,1087,1039,1039,1523,-604,815,815,815,815,510,495,509,479,508,463,507,447,431,505,415,399,-734,-782,1262,-815,1259,1244,-831,1258,1228,-847,-863,1196,-879,1253,987,987,748,-767,493,493,462,477,414,414,686,669,478,446,461,445,474,429,487,458,412,471,1266,1264,1009,1009,799,799,-1019,-1276,-1452,-1581,-1677,-1757,-1821,-1886,-1933,-1997,1257,1257,1483,1468,1512,1422,1497,1406,1467,1496,1421,1510,1134,1134,1225,1225,1466,1451,1374,1405,1252,1252,1358,1480,1164,1164,1251,1251,1238,1238,1389,1465,-1407,1054,1101,-1423,1207,-1439,830,830,1248,1038,1237,1117,1223,1148,1236,1208,411,426,395,410,379,269,1193,1222,1132,1235,1221,1116,976,976,1192,1162,1177,1220,1131,1191,963,963,-1647,961,780,-1663,558,558,994,993,437,408,393,407,829,978,813,797,947,-1743,721,721,377,392,844,950,828,890,706,706,812,859,796,960,948,843,934,874,571,571,-1919,690,555,689,421,346,539,539,944,779,918,873,932,842,903,888,570,570,931,917,674,674,-2575,1562,-2591,1609,-2607,1654,1322,1322,1441,1441,1696,1546,1683,1593,1669,1624,1426,1426,1321,1321,1639,1680,1425,1425,1305,1305,1545,1668,1608,1623,1667,1592,1638,1666,1320,1320,1652,1607,1409,1409,1304,1304,1288,1288,1664,1637,1395,1395,1335,1335,1622,1636,1394,1394,1319,1319,1606,1621,1392,1392,1137,1137,1137,1137,345,390,360,375,404,373,1047,-2751,-2767,-2783,1062,1121,1046,-2799,1077,-2815,1106,1061,789,789,1105,1104,263,355,310,340,325,354,352,262,339,324,1091,1076,1029,1090,1060,1075,833,833,788,788,1088,1028,818,818,803,803,561,561,531,531,816,771,546,546,289,274,288,258,
    -253,-317,-381,-446,-478,-509,1279,1279,-811,-1179,-1451,-1756,-1900,-2028,-2189,-2253,-2333,-2414,-2445,-2511,-2526,1313,1298,-2559,1041,1041,1040,1040,1025,1025,1024,1024,1022,1007,1021,991,1020,975,1019,959,687,687,1018,1017,671,671,655,655,1016,1015,639,639,758,758,623,623,757,607,756,591,755,575,754,559,543,543,1009,783,-575,-621,-685,-749,496,-590,750,749,734,748,974,989,1003,958,988,973,1002,942,987,957,972,1001,926,986,941,971,956,1000,910,985,925,999,894,970,-1071,-1087,-1102,1390,-1135,1436,1509,1451,1374,-1151,1405,1358,1480,1420,-1167,1507,1494,1389,1342,1465,1435,1450,1326,1505,1310,1493,1373,1479,1404,1492,1464,1419,428,443,472,397,736,526,464,464,486,457,442,471,484,482,1357,1449,1434,1478,1388,1491,1341,1490,1325,1489,1463,1403,1309,1477,1372,1448,1418,1433,1476,1356,1462,1387,-1439,1475,1340,1447,1402,1474,1324,1461,1371,1473,269,448,1432,1417,1308,1460,-1711,1459,-1727,1441,1099,1099,1446,1386,1431,1401,-1743,1289,1083,1083,1160,1160,1458,1445,1067,1067,1370,1457,1307,1430,1129,1129,1098,1098,268,432,267,416,266,400,-1887,1144,1187,1082,1173,1113,1186,1066,1050,1158,1128,1143,1172,1097,1171,1081,420,391,1157,1112,1170,1142,1127,1065,1169,1049,1156,1096,1141,1111,1155,1080,1126,1154,1064,1153,1140,1095,1048,-2159,1125,1110,1137,-2175,823,823,1139,1138,807,807,384,264,368,263,868,838,853,791,867,822,852,837,866,806,865,790,-2319,851,821,836,352,262,850,805,849,-2399,533,533,835,820,336,261,578,548,563,577,532,532,832,772,562,562,547,547,305,275,560,515,290,290,288,258
};
static const uint8_t g_l3_tab32[] = {
    130,162,193,209,44,28,76,140,9,9,9,9,9,9,9,9,190,254,222,238,126,94,157,157,109,61,173,205
};
static const uint8_t g_l3_tab33[] = {
    252,236,220,204,188,172,156,140,124,108,92,76,60,44,28,12
};
static const int16_t g_l3_tabindex[2 * 16] = {
    0,32,64,98,0,132,180,218,292,364,426,538,648,746,0,1126,
    1460,1460,1460,1460,1460,1460,1460,1460,1842,1842,1842,1842,1842,1842,1842,1842
};
static const uint8_t g_l3_linbits[32] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,4,6,8,10,13,4,5,6,7,8,9,11,13
};

static void L3_huffman(float *dst, mp3_bs_t *bs, const mp3_gr_info_t *gr_info,
                       const float *scf, int layer3gr_limit, const uint8_t *bs_end_guard)
{
    const int16_t * const tabs      = g_l3_huff_tabs;
    const uint8_t * const tab32     = g_l3_tab32;
    const uint8_t * const tab33     = g_l3_tab33;
    const int16_t * const tabindex  = g_l3_tabindex;
    const uint8_t * const g_linbits = g_l3_linbits;

#define PEEK_BITS(n)  (bs_cache >> (32u - (uint32_t)(n)))
#define FLUSH_BITS(n) do { uint32_t fn_ = (uint32_t)(n); bs_cache = (fn_ < 32u) ? (bs_cache << fn_) : 0u; bs_sh += (int)fn_; bit_pos += (int)fn_; } while (0)
#define CHECK_BITS    while (bs_sh >= 0) { uint32_t b_ = (bs_next_ptr < bs_end_guard) ? (uint32_t)(*bs_next_ptr++) : 0u; bs_cache |= (b_ << (uint32_t)bs_sh); bs_sh -= 8; }
#define BSPOS         (bit_pos)

    float *dst_limit = dst + 576;
    float one = 0.0f;
    int ireg = 0, big_val_cnt = (int)gr_info->big_values;
    int bit_pos = bs->pos;
    const uint8_t *sfb = gr_info->sfbtab;
    const uint8_t *bs_next_ptr = bs->buf + (bs->pos >> 3);
    uint32_t b0 = (bs_next_ptr + 0 < bs_end_guard) ? bs_next_ptr[0] : 0u;
    uint32_t b1 = (bs_next_ptr + 1 < bs_end_guard) ? bs_next_ptr[1] : 0u;
    uint32_t b2 = (bs_next_ptr + 2 < bs_end_guard) ? bs_next_ptr[2] : 0u;
    uint32_t b3 = (bs_next_ptr + 3 < bs_end_guard) ? bs_next_ptr[3] : 0u;
    uint32_t bs_cache = (((b0 * 256u + b1) * 256u + b2) * 256u + b3) << (uint32_t)(bs->pos & 7);
    int pairs_to_decode, np, bs_sh = (bs->pos & 7) - 8;
    bs_next_ptr += 4;
    if (bs_next_ptr > bs_end_guard) {
        bs_next_ptr = bs_end_guard;
    }

    while (big_val_cnt > 0 && ireg < 3 && BSPOS < layer3gr_limit) {
        int tab_num = gr_info->table_select[ireg] & 31u;
        int sfb_cnt = gr_info->region_count[ireg++];
        const int16_t *codebook = tabs + tabindex[tab_num];
        int linbits = g_linbits[tab_num];
        if (linbits) {
            do {
                np = (*sfb++) / 2;
                if (!np) {
                    big_val_cnt = 0;
                    break;
                }
                pairs_to_decode = MP3_MIN(big_val_cnt, np);
                one = *scf++;
                do {
                    if (BSPOS >= layer3gr_limit) {
                        big_val_cnt = 0;
                        sfb_cnt = -1;
                        break;
                    }
                    int w = 5;
                    int leaf = codebook[PEEK_BITS(w)];
                    while (leaf < 0) {
                        FLUSH_BITS(w);
                        if (BSPOS >= layer3gr_limit) {
                            break;
                        }
                        w = leaf & 7;
                        leaf = codebook[(int)PEEK_BITS(w) - (leaf >> 3)];
                    }
                    if (leaf < 0) {
                        big_val_cnt = 0;
                        sfb_cnt = -1;
                        break;
                    }
                    FLUSH_BITS(leaf >> 8);
                    CHECK_BITS;
                    {
                        int l0 = leaf & 0x0F, l1 = (leaf >> 4) & 0x0F;
                        int need = (l0 == 15 ? (linbits + 1) : (l0 != 0)) +
                                   (l1 == 15 ? (linbits + 1) : (l1 != 0));
                        if (BSPOS + need > layer3gr_limit) {
                            big_val_cnt = 0;
                            sfb_cnt = -1;
                            break;
                        }
                    }

                    for (int j = 0; j < 2 && dst < dst_limit; j++, dst++, leaf >>= 4) {
                        int lsb = leaf & 0x0F;
                        if (lsb == 15) {
                            lsb += (int)PEEK_BITS(linbits);
                            FLUSH_BITS(linbits);
                            CHECK_BITS;
                            *dst = one * L3_pow_43(lsb) * ((bs_cache & 0x80000000u) ? -1.0f : 1.0f);
                        } else {
                            *dst = g_pow43[16 + lsb - 16 * (int)(bs_cache >> 31)] * one;
                        }
                        if (lsb) {
                            FLUSH_BITS(1);
                        }
                    }
                    CHECK_BITS;
                } while (--pairs_to_decode);
            } while (big_val_cnt > 0 && (big_val_cnt -= np) > 0 && --sfb_cnt >= 0);
        } else {
            do {
                np = (*sfb++) / 2;
                if (!np) {
                    big_val_cnt = 0;
                    break;
                }
                pairs_to_decode = MP3_MIN(big_val_cnt, np);
                one = *scf++;
                do {
                    if (BSPOS >= layer3gr_limit) {
                        big_val_cnt = 0;
                        sfb_cnt = -1;
                        break;
                    }
                    int w = 5;
                    int leaf = codebook[PEEK_BITS(w)];
                    while (leaf < 0) {
                        FLUSH_BITS(w);
                        if (BSPOS >= layer3gr_limit) {
                            break;
                        }
                        w = leaf & 7;
                        leaf = codebook[(int)PEEK_BITS(w) - (leaf >> 3)];
                    }
                    if (leaf < 0) {
                        big_val_cnt = 0;
                        sfb_cnt = -1;
                        break;
                    }
                    FLUSH_BITS(leaf >> 8);
                    CHECK_BITS;
                    {
                        int need = ((leaf & 0x0F) != 0) + (((leaf >> 4) & 0x0F) != 0);
                        if (BSPOS + need > layer3gr_limit) {
                            big_val_cnt = 0;
                            sfb_cnt = -1;
                            break;
                        }
                    }

                    for (int j = 0; j < 2 && dst < dst_limit; j++, dst++, leaf >>= 4) {
                        int lsb = leaf & 0x0F;
                        *dst = g_pow43[16 + lsb - 16 * (int)(bs_cache >> 31)] * one;
                        if (lsb) {
                            FLUSH_BITS(1);
                        }
                    }
                    CHECK_BITS;
                } while (--pairs_to_decode);
            } while (big_val_cnt > 0 && (big_val_cnt -= np) > 0 && --sfb_cnt >= 0);
        }
    }

    for (np = 1 - big_val_cnt; dst < dst_limit && BSPOS < layer3gr_limit; dst += 4) {
        const uint8_t *codebook_count1 = gr_info->count1_table ? tab33 : tab32;
        int leaf = codebook_count1[PEEK_BITS(4)];
        if (!(leaf & 8)) {
            uint32_t cw = (uint32_t)(leaf & 3);
            uint32_t idx = cw ? ((bs_cache << 4) >> (32u - cw)) : 0u;
            leaf = codebook_count1[(uint32_t)(leaf >> 3) + idx];
        }
        int hlen  = leaf & 7;
        int signs = ((leaf >> 7) & 1) + ((leaf >> 6) & 1) + ((leaf >> 5) & 1) + ((leaf >> 4) & 1);
        if (BSPOS + hlen + signs > layer3gr_limit) {
            break;
        }
        FLUSH_BITS(hlen);
#define RELOAD_SCALEFACTOR if (!--np) { np = (*sfb++) / 2; if (!np) break; one = *scf++; }
#define DEQ_COUNT1(s)      do { if ((dst + (s)) < dst_limit && (leaf & (128 >> (s)))) { dst[s] = (bs_cache & 0x80000000u) ? -one : one; FLUSH_BITS(1); } } while (0)
        RELOAD_SCALEFACTOR;
        DEQ_COUNT1(0);
        DEQ_COUNT1(1);
        RELOAD_SCALEFACTOR;
        DEQ_COUNT1(2);
        DEQ_COUNT1(3);
        CHECK_BITS;
#undef RELOAD_SCALEFACTOR
#undef DEQ_COUNT1
    }

#undef PEEK_BITS
#undef FLUSH_BITS
#undef CHECK_BITS
#undef BSPOS

    bs->pos = layer3gr_limit;
}

static void L3_midside_stereo(float *left, int n)
{
    float *right = left + 580;
    for (int i = 0; i < n; i++) {
        float a = left[i];
        float b = right[i];
        left[i]  = a + b;
        right[i] = a - b;
    }
}

static void L3_intensity_stereo_band(float *left, int n, float kl, float kr)
{
    float *right = left + 580;
    for (int i = 0; i < n; i++) {
        right[i] = left[i] * kr;
        left[i]  = left[i] * kl;
    }
}

static void L3_stereo_top_band(const float *right, const uint8_t *sfb, int nbands, int max_band[3])
{
    max_band[0] = max_band[1] = max_band[2] = -1;
    for (int i = 0; i < nbands; i++) {
        for (int k = 0; k < sfb[i]; k += 2) {
            if (right[k] != 0.0f || right[k + 1] != 0.0f) {
                max_band[i % 3] = i;
                break;
            }
        }
        right += sfb[i];
    }
}

static void L3_stereo_process(float *left, const uint8_t *ist_pos, const uint8_t *sfb,
                              const uint8_t *hdr, const int max_band[3], int mpeg2_sh)
{
    static const float g_pan[7 * 2] = {
        0.0f, 1.0f, 0.21132487f, 0.78867513f, 0.36602540f, 0.63397460f,
        0.5f, 0.5f, 0.63397460f, 0.36602540f, 0.78867513f, 0.21132487f, 1.0f, 0.0f
    };
    const uint8_t mpeg1 = HDR_TEST_MPEG1(hdr) ? 1u : 0u;
    unsigned max_pos = mpeg1 ? 7u : 64u;

    for (unsigned i = 0u; sfb[i]; i++) {
        unsigned ipos = ist_pos[i];
        if ((int)i > max_band[i % 3u] && ipos < max_pos) {
            float kl, kr, s = HDR_TEST_MS_STEREO(hdr) ? 1.41421356f : 1.0f;
            if (mpeg1) {
                kl = g_pan[2u * ipos];
                kr = g_pan[2u * ipos + 1u];
            } else {
                kl = 1.0f;
                kr = L3_ldexp_q2(1.0f, (int)(((ipos + 1u) >> 1) << (uint32_t)mpeg2_sh));
                if (ipos & 1u) {
                    kl = kr;
                    kr = 1.0f;
                }
            }
            L3_intensity_stereo_band(left, sfb[i], kl * s, kr * s);
        } else if (HDR_TEST_MS_STEREO(hdr)) {
            L3_midside_stereo(left, sfb[i]);
        }
        left += sfb[i];
    }
}

static void L3_intensity_stereo(float *left, uint8_t *ist_pos, const mp3_gr_info_t *gr, const uint8_t *hdr)
{
    int max_band[3];
    int n_sfb = (int)(gr->n_long_sfb + gr->n_short_sfb);
    int max_blocks = gr->n_short_sfb ? 3 : 1;

    L3_stereo_top_band(left + 580, gr->sfbtab, n_sfb, max_band);
    if (gr->n_long_sfb) {
        max_band[0] = max_band[1] = max_band[2] = MP3_MAX(MP3_MAX(max_band[0], max_band[1]), max_band[2]);
    }
    for (int i = 0; i < max_blocks; i++) {
        uint8_t default_pos = HDR_TEST_MPEG1(hdr) ? 3u : 0u;
        int itop = n_sfb - max_blocks + i;
        int prev = itop - max_blocks;
        if (itop >= 0 && itop < 40 && prev >= 0) {
            ist_pos[itop] = (max_band[i] >= prev) ? default_pos : ist_pos[prev];
        }
    }
    L3_stereo_process(left, ist_pos, gr->sfbtab, hdr, max_band, (int)(gr[1].scalefac_compress & 1u));
}

static void L3_reorder(float *grbuf, const float *gr_end, float *scratch198, const uint8_t *sfb)
{
    int len;
    float *band = grbuf;
    for (; 0 != (len = *sfb); sfb += 3, band += 3 * len) {
        if (3 * len > 198 || band + 3 * len > gr_end) {
            break;
        }
        float *dst = scratch198;
        const float *src = band;
        for (int i = 0; i < len; i++, src++) {
            *dst++ = src[0 * len];
            *dst++ = src[1 * len];
            *dst++ = src[2 * len];
        }
        mp3_memcpy(band, scratch198, (size_t)(3 * len) * sizeof(float));
    }
}

static void L3_antialias(float *grbuf, int nbands)
{
    static const float g_aa[2][8] = {
        { 0.85749293f,0.88174200f,0.94962865f,0.98331459f,0.99551782f,0.99916056f,0.99989920f,0.99999316f },
        { 0.51449576f,0.47173197f,0.31337745f,0.18191320f,0.09457419f,0.04096558f,0.01419856f,0.00369997f }
    };

    for (; nbands > 0; nbands--, grbuf += 18) {
        for (int i = 0; i < 8; i++) {
            float u = grbuf[18 + i];
            float d = grbuf[17 - i];
            grbuf[18 + i] = u * g_aa[0][i] - d * g_aa[1][i];
            grbuf[17 - i] = u * g_aa[1][i] + d * g_aa[0][i];
        }
    }
}

static void L3_dct3_9(float *y)
{
    float s0, s1, s2, s3, s4, s5, s6, s7, s8, t0, t2, t4;

    s0 = y[0]; s2 = y[2]; s4 = y[4]; s6 = y[6]; s8 = y[8];
    t0 = s0 + s6 * 0.5f;
    s0 -= s6;
    t4 = (s4 + s2) * 0.93969262f;
    t2 = (s8 + s2) * 0.76604444f;
    s6 = (s4 - s8) * 0.17364818f;
    s4 += s8 - s2;

    s2 = s0 - s4 * 0.5f;
    y[4] = s4 + s0;
    s8 = t0 - t2 + s6;
    s0 = t0 - t4 + t2;
    s4 = t0 + t4 - s6;

    s1 = y[1]; s3 = y[3]; s5 = y[5]; s7 = y[7];

    s3 *= 0.86602540f;
    t0 = (s5 + s1) * 0.98480775f;
    t4 = (s5 - s7) * 0.34202014f;
    t2 = (s1 + s7) * 0.64278761f;
    s1 = (s1 - s5 - s7) * 0.86602540f;

    s5 = t0 - s3 - t2;
    s7 = t4 - s3 - t0;
    s3 = t4 + s3 - t2;

    y[0] = s4 - s7;
    y[1] = s2 + s1;
    y[2] = s0 - s3;
    y[3] = s8 + s5;
    y[5] = s8 - s5;
    y[6] = s0 + s3;
    y[7] = s2 - s1;
    y[8] = s4 + s7;
}

static MP3_HOT void L3_imdct36(float *grbuf, float *overlap, const float *window, int nbands)
{
    static const float g_twid9[18] = {
        0.73727734f,0.79335334f,0.84339145f,0.88701083f,0.92387953f,0.95371695f,0.97629601f,0.99144486f,0.99904822f,
        0.67559021f,0.60876143f,0.53729961f,0.46174861f,0.38268343f,0.30070580f,0.21643961f,0.13052619f,0.04361938f
    };

    for (int j = 0; j < nbands; j++, grbuf += 18, overlap += 9) {
        float co[9], si[9];
        co[0] = -grbuf[0];
        si[0] = grbuf[17];
        for (int i = 0; i < 4; i++) {
            si[8 - 2 * i] =  grbuf[4 * i + 1] - grbuf[4 * i + 2];
            co[1 + 2 * i] =  grbuf[4 * i + 1] + grbuf[4 * i + 2];
            si[7 - 2 * i] =  grbuf[4 * i + 4] - grbuf[4 * i + 3];
            co[2 + 2 * i] = -(grbuf[4 * i + 3] + grbuf[4 * i + 4]);
        }
        L3_dct3_9(co);
        L3_dct3_9(si);

        si[1] = -si[1];
        si[3] = -si[3];
        si[5] = -si[5];
        si[7] = -si[7];

        for (int i = 0; i < 9; i++) {
            float ovl      = overlap[i];
            float sum      = co[i] * g_twid9[9 + i] + si[i] * g_twid9[0 + i];
            overlap[i]     = co[i] * g_twid9[0 + i] - si[i] * g_twid9[9 + i];
            grbuf[i]       = ovl * window[0 + i] - sum * window[9 + i];
            grbuf[17 - i]  = ovl * window[9 + i] + sum * window[0 + i];
        }
    }
}

static void L3_idct3(float x0, float x1, float x2, float *dst)
{
    float m1 = x1 * 0.86602540f;
    float a1 = x0 - x2 * 0.5f;
    dst[1] = x0 + x2;
    dst[0] = a1 + m1;
    dst[2] = a1 - m1;
}

static void L3_imdct12(const float *x, float *dst, float *overlap)
{
    static const float g_twid3[6] = {
        0.79335334f, 0.92387953f, 0.99144486f, 0.60876143f, 0.38268343f, 0.13052619f
    };
    float co[3], si[3];

    L3_idct3(-x[0], x[6] + x[3], x[12] + x[9], co);
    L3_idct3(x[15], x[12] - x[9], x[6] - x[3], si);
    si[1] = -si[1];

    for (int i = 0; i < 3; i++) {
        float ovl      = overlap[i];
        float sum      = co[i] * g_twid3[3 + i] + si[i] * g_twid3[0 + i];
        overlap[i]     = co[i] * g_twid3[0 + i] - si[i] * g_twid3[3 + i];
        dst[i]         = ovl * g_twid3[2 - i] - sum * g_twid3[5 - i];
        dst[5 - i]     = ovl * g_twid3[5 - i] + sum * g_twid3[2 - i];
    }
}

static void L3_imdct_short(float *grbuf, float *overlap, int nbands)
{
    for (; nbands > 0; nbands--, overlap += 9, grbuf += 18) {
        float tmp[18];
        mp3_memcpy(tmp, grbuf, sizeof(tmp));
        mp3_memcpy(grbuf, overlap, 6u * sizeof(float));
        L3_imdct12(tmp, grbuf + 6, overlap + 6);
        L3_imdct12(tmp + 1, grbuf + 12, overlap + 6);
        L3_imdct12(tmp + 2, overlap, overlap + 6);
    }
}

static void L3_change_sign(float *grbuf)
{
    for (int b = 0, off = 18; b < 32; b += 2, off += 36) {
        for (int i = 1; i < 18; i += 2) {
            grbuf[off + i] = -grbuf[off + i];
        }
    }
}

static void L3_imdct_gr(float *grbuf, float *overlap, unsigned block_type, unsigned n_long_bands)
{
    static const float g_mdct_window[2][18] MP3_TABLE = {
        {
            0.99904822f,0.99144486f,0.97629601f,0.95371695f,0.92387953f,0.88701083f,0.84339145f,0.79335334f,0.73727734f,
            0.04361938f,0.13052619f,0.21643961f,0.30070580f,0.38268343f,0.46174861f,0.53729961f,0.60876143f,0.67559021f
        },
        {
            1.0f,1.0f,1.0f,1.0f,1.0f,1.0f,0.99144486f,0.92387953f,0.79335334f,
            0.0f,0.0f,0.0f,0.0f,0.0f,0.0f,0.13052619f,0.38268343f,0.60876143f
        }
    };
    if (n_long_bands) {
        L3_imdct36(grbuf, overlap, g_mdct_window[0], (int)n_long_bands);
        grbuf   += 18u * n_long_bands;
        overlap += 9u * n_long_bands;
    }
    if (block_type == MP3_SHORT_BLOCK_TYPE) {
        L3_imdct_short(grbuf, overlap, (int)(32u - n_long_bands));
    } else {
        L3_imdct36(grbuf, overlap, g_mdct_window[block_type == MP3_STOP_BLOCK_TYPE], (int)(32u - n_long_bands));
    }
}

static void L3_save_reservoir(mp3_dec_t *h, const mp3_scratch_t *s)
{
    int pos     = (s->bs.pos + 7) / 8;
    int remains = (s->bs.limit / 8) - pos;
    if (remains > MP3_MAX_BITRESERVOIR) {
        pos    += remains - MP3_MAX_BITRESERVOIR;
        remains = MP3_MAX_BITRESERVOIR;
    }
    if (remains > 0 && pos >= 0) {
        mp3_memmove(h->reserv_buf, s->u.maindata + pos, (size_t)remains);
        h->reserv = remains;
    } else {
        h->reserv = 0;
    }
}

static int L3_restore_reservoir(mp3_dec_t *h, const mp3_bs_t *bs, mp3_scratch_t *s,
                                int main_data_begin, const uint8_t **out_end_guard)
{
    int frame_bytes = (bs->limit - bs->pos) / 8;
    if (frame_bytes < 0 || frame_bytes > MP3_MAX_FRAME_PAYLOAD) {
        return 0;
    }
    int bytes_have = MP3_MIN(h->reserv, main_data_begin);
    if (bytes_have > 0) {
        mp3_memcpy(s->u.maindata, h->reserv_buf + MP3_MAX(0, h->reserv - main_data_begin), (size_t)bytes_have);
    }
    if (frame_bytes > 0) {
        mp3_memcpy(s->u.maindata + bytes_have, bs->buf + (bs->pos / 8), (size_t)frame_bytes);
    }
    int total = bytes_have + frame_bytes;
    mp3_memset(s->u.maindata + total, 0u, 16u);
    bs_init(&s->bs, s->u.maindata, total);
    *out_end_guard = s->u.maindata + total + 16;
    return h->reserv >= main_data_begin;
}

static MP3_HOT void L3_decode(mp3_dec_t *h, mp3_scratch_t *s, mp3_gr_info_t *gr_info,
                      int nch, const uint8_t *bs_end_guard)
{
    for (int ch = 0; ch < nch; ch++) {
        int saved_limit = s->bs.limit;
        int layer3gr_limit = s->bs.pos + (int)gr_info[ch].part_23_length;
        if (layer3gr_limit > saved_limit) {
            layer3gr_limit = saved_limit;
        }
        s->bs.limit = layer3gr_limit;
        L3_decode_scalefactors(h->header, s->ist_pos[ch], &s->bs, gr_info + ch, s->scf, ch);
        if (s->bs.pos > layer3gr_limit) {
            s->bs.pos = layer3gr_limit;
        }
        const uint8_t *gr_guard = s->bs.buf + ((layer3gr_limit + 7) >> 3);
        if (gr_guard > bs_end_guard) {
            gr_guard = bs_end_guard;
        }
        L3_huffman(s->grbuf + ch * 580, &s->bs, gr_info + ch, s->scf, layer3gr_limit, gr_guard);
        s->bs.limit = saved_limit;
        s->bs.pos   = layer3gr_limit;
    }

    if (nch == 2) {
        if (HDR_IS_I_STEREO(h->header)) {
            L3_intensity_stereo(s->grbuf, s->ist_pos[1], gr_info, h->header);
        } else if (HDR_IS_MS_STEREO(h->header)) {
            L3_midside_stereo(s->grbuf, 576);
        }
    }

    for (int ch = 0; ch < nch; ch++, gr_info++) {
        float *ch_gr     = s->grbuf + ch * 580;
        int aa_bands     = 31;
        int n_long_bands = (gr_info->mixed_block_flag ? 2 : 0) << (int)(HDR_GET_MY_SAMPLE_RATE(h->header) == 2u);

        if (gr_info->n_short_sfb) {
            aa_bands = n_long_bands - 1;
            L3_reorder(ch_gr + n_long_bands * 18, ch_gr + 576,
                       s->reorder, gr_info->sfbtab + gr_info->n_long_sfb);
        }

        L3_antialias(ch_gr, aa_bands);
        L3_imdct_gr(ch_gr, h->mdct_overlap[ch], gr_info->block_type, (unsigned)n_long_bands);
        L3_change_sign(ch_gr);
    }
}

static void mp3d_DCT_II(float *grbuf, int n)
{
    static const float g_sec[24] = {
        10.19000816f,0.50060302f,0.50241929f,3.40760851f,0.50547093f,0.52249861f,
        2.05778098f,0.51544732f,0.56694406f,1.48416460f,0.53104258f,0.64682180f,
        1.16943991f,0.55310392f,0.78815460f,0.97256821f,0.58293498f,1.06067765f,
        0.83934963f,0.62250412f,1.72244716f,0.74453628f,0.67480832f,5.10114861f
    };

    for (int k = 0; k < n; k++) {
        float t[4 * 8], *x, *y = grbuf + k;

        for (int i = 0; i < 8; i++) {
            x = &t[i];
            float x0 = y[i * 18];
            float x1 = y[(15 - i) * 18];
            float x2 = y[(16 + i) * 18];
            float x3 = y[(31 - i) * 18];
            float t0 = x0 + x3;
            float t1 = x1 + x2;
            float t2 = (x1 - x2) * g_sec[3 * i + 0];
            float t3 = (x0 - x3) * g_sec[3 * i + 1];
            x[0]  = t0 + t1;
            x[8]  = (t0 - t1) * g_sec[3 * i + 2];
            x[16] = t3 + t2;
            x[24] = (t3 - t2) * g_sec[3 * i + 2];
        }
        for (int i = 0; i < 4; i++) {
            x = &t[i * 8];
            float x0 = x[0], x1 = x[1], x2 = x[2], x3 = x[3];
            float x4 = x[4], x5 = x[5], x6 = x[6], x7 = x[7], xt;
            xt = x0 - x7; x0 += x7;
            x7 = x1 - x6; x1 += x6;
            x6 = x2 - x5; x2 += x5;
            x5 = x3 - x4; x3 += x4;
            x4 = x0 - x3; x0 += x3;
            x3 = x1 - x2; x1 += x2;
            x[0] = x0 + x1;
            x[4] = (x0 - x1) * 0.70710677f;
            x5   = x5 + x6;
            x6   = (x6 + x7) * 0.70710677f;
            x7   = x7 + xt;
            x3   = (x3 + x4) * 0.70710677f;
            x5  -= x7 * 0.198912367f;
            x7  += x5 * 0.382683432f;
            x5  -= x7 * 0.198912367f;
            x0   = xt - x6; xt += x6;
            x[1] = (xt + x7) * 0.50979561f;
            x[2] = (x4 + x3) * 0.54119611f;
            x[3] = (x0 - x5) * 0.60134488f;
            x[5] = (x0 + x5) * 0.89997619f;
            x[6] = (x4 - x3) * 1.30656302f;
            x[7] = (xt - x7) * 2.56291556f;
        }
        for (int i = 0; i < 7; i++, y += 4 * 18) {
            y[0 * 18] = t[0 * 8 + i];
            y[1 * 18] = t[2 * 8 + i] + t[3 * 8 + i] + t[3 * 8 + i + 1];
            y[2 * 18] = t[1 * 8 + i] + t[1 * 8 + i + 1];
            y[3 * 18] = t[2 * 8 + i + 1] + t[3 * 8 + i] + t[3 * 8 + i + 1];
        }
        y[0 * 18] = t[0 * 8 + 7];
        y[1 * 18] = t[2 * 8 + 7] + t[3 * 8 + 7];
        y[2 * 18] = t[1 * 8 + 7];
        y[3 * 18] = t[3 * 8 + 7];
    }
}

static inline int16_t mp3d_scale_pcm(float sample)
{
    if (!(sample == sample)) {
        return 0;
    }
    if (sample >= 32766.5f) {
        return (int16_t)32767;
    }
    if (sample <= -32767.5f) {
        return (int16_t)-32768;
    }
    int32_t s = (int32_t)(sample + (sample < 0.0f ? -0.5f : 0.5f));
    return (int16_t)s;
}

static MP3_HOT void mp3d_synth_pair(int16_t *pcm, int nch, const float *z)
{
    float a;
    a  = (z[14 * 64] - z[0])       * 29.0f;
    a += (z[1 * 64]  + z[13 * 64]) * 213.0f;
    a += (z[12 * 64] - z[2 * 64])  * 459.0f;
    a += (z[3 * 64]  + z[11 * 64]) * 2037.0f;
    a += (z[10 * 64] - z[4 * 64])  * 5153.0f;
    a += (z[5 * 64]  + z[9 * 64])  * 6574.0f;
    a += (z[8 * 64]  - z[6 * 64])  * 37489.0f;
    a +=  z[7 * 64]                * 75038.0f;
    pcm[0] = mp3d_scale_pcm(a);

    z += 2;
    a  = z[14 * 64] * 104.0f;
    a += z[12 * 64] * 1567.0f;
    a += z[10 * 64] * 9727.0f;
    a += z[8 * 64]  * 64019.0f;
    a += z[6 * 64]  * -9975.0f;
    a += z[4 * 64]  * -45.0f;
    a += z[2 * 64]  * 146.0f;
    a += z[0 * 64]  * -5.0f;
    pcm[16 * nch] = mp3d_scale_pcm(a);
}

static void mp3d_synth(const float *xl, const float *xr, int16_t *dstl, int nch, float *lins)
{
    static const float g_win[15 * 16] MP3_TABLE = {
        -1.0f,26.0f,-31.0f,208.0f,218.0f,401.0f,-519.0f,2063.0f,2000.0f,4788.0f,-5517.0f,7134.0f,5959.0f,35640.0f,-39336.0f,74992.0f,
        -1.0f,24.0f,-35.0f,202.0f,222.0f,347.0f,-581.0f,2080.0f,1952.0f,4425.0f,-5879.0f,7640.0f,5288.0f,33791.0f,-41176.0f,74856.0f,
        -1.0f,21.0f,-38.0f,196.0f,225.0f,294.0f,-645.0f,2087.0f,1893.0f,4063.0f,-6237.0f,8092.0f,4561.0f,31947.0f,-43006.0f,74630.0f,
        -1.0f,19.0f,-41.0f,190.0f,227.0f,244.0f,-711.0f,2085.0f,1822.0f,3705.0f,-6589.0f,8492.0f,3776.0f,30112.0f,-44821.0f,74313.0f,
        -1.0f,17.0f,-45.0f,183.0f,228.0f,197.0f,-779.0f,2075.0f,1739.0f,3351.0f,-6935.0f,8840.0f,2935.0f,28289.0f,-46617.0f,73908.0f,
        -1.0f,16.0f,-49.0f,176.0f,228.0f,153.0f,-848.0f,2057.0f,1644.0f,3004.0f,-7271.0f,9139.0f,2037.0f,26482.0f,-48390.0f,73415.0f,
        -2.0f,14.0f,-53.0f,169.0f,227.0f,111.0f,-919.0f,2032.0f,1535.0f,2663.0f,-7597.0f,9389.0f,1082.0f,24694.0f,-50137.0f,72835.0f,
        -2.0f,13.0f,-58.0f,161.0f,224.0f,72.0f,-991.0f,2001.0f,1414.0f,2330.0f,-7910.0f,9592.0f,70.0f,22929.0f,-51853.0f,72169.0f,
        -2.0f,11.0f,-63.0f,154.0f,221.0f,36.0f,-1064.0f,1962.0f,1280.0f,2006.0f,-8209.0f,9750.0f,-998.0f,21189.0f,-53534.0f,71420.0f,
        -2.0f,10.0f,-68.0f,147.0f,215.0f,2.0f,-1137.0f,1919.0f,1131.0f,1692.0f,-8491.0f,9863.0f,-2122.0f,19478.0f,-55178.0f,70590.0f,
        -3.0f,9.0f,-73.0f,139.0f,208.0f,-29.0f,-1210.0f,1870.0f,970.0f,1388.0f,-8755.0f,9935.0f,-3300.0f,17799.0f,-56778.0f,69679.0f,
        -3.0f,8.0f,-79.0f,132.0f,200.0f,-57.0f,-1283.0f,1817.0f,794.0f,1095.0f,-8998.0f,9966.0f,-4533.0f,16155.0f,-58333.0f,68692.0f,
        -4.0f,7.0f,-85.0f,125.0f,189.0f,-83.0f,-1356.0f,1759.0f,605.0f,814.0f,-9219.0f,9959.0f,-5818.0f,14548.0f,-59838.0f,67629.0f,
        -4.0f,7.0f,-91.0f,117.0f,177.0f,-106.0f,-1428.0f,1698.0f,402.0f,545.0f,-9416.0f,9916.0f,-7154.0f,12980.0f,-61289.0f,66494.0f,
        -5.0f,6.0f,-97.0f,111.0f,163.0f,-127.0f,-1498.0f,1634.0f,185.0f,288.0f,-9585.0f,9838.0f,-8540.0f,11455.0f,-62684.0f,65290.0f
    };

    int16_t *dstr = dstl + (nch - 1);
    float *zlin   = lins + 15 * 64;
    const float *w = g_win;

    zlin[4 * 15]     = xl[18 * 16];
    zlin[4 * 15 + 1] = xr[18 * 16];
    zlin[4 * 15 + 2] = xl[0];
    zlin[4 * 15 + 3] = xr[0];

    zlin[4 * 31]     = xl[1 + 18 * 16];
    zlin[4 * 31 + 1] = xr[1 + 18 * 16];
    zlin[4 * 31 + 2] = xl[1];
    zlin[4 * 31 + 3] = xr[1];

    if (nch == 2) {
        mp3d_synth_pair(dstr, 2, lins + 4 * 15 + 1);
        mp3d_synth_pair(dstr + 64, 2, lins + 4 * 15 + 64 + 1);
    }
    mp3d_synth_pair(dstl, nch, lins + 4 * 15);
    mp3d_synth_pair(dstl + 32 * nch, nch, lins + 4 * 15 + 64);

    for (int i = 14; i >= 0; i--) {
#define MP3_LOAD(k) float w0 = *w++; float w1 = *w++; const float *vz = &zlin[4 * i - (k) * 64]; const float *vy = &zlin[4 * i - (15 - (k)) * 64];
#define MP3_S0(k)   do { MP3_LOAD(k); for (int j = 0; j < 4; j++) { b[j]  = vz[j] * w1 + vy[j] * w0; a[j]  = vz[j] * w0 - vy[j] * w1; } } while (0)
#define MP3_S1(k)   do { MP3_LOAD(k); for (int j = 0; j < 4; j++) { b[j] += vz[j] * w1 + vy[j] * w0; a[j] += vz[j] * w0 - vy[j] * w1; } } while (0)
#define MP3_S2(k)   do { MP3_LOAD(k); for (int j = 0; j < 4; j++) { b[j] += vz[j] * w1 + vy[j] * w0; a[j] += vy[j] * w1 - vz[j] * w0; } } while (0)
        float a[4], b[4];

        zlin[4 * i]            = xl[18 * (31 - i)];
        zlin[4 * i + 1]        = xr[18 * (31 - i)];
        zlin[4 * i + 2]        = xl[1 + 18 * (31 - i)];
        zlin[4 * i + 3]        = xr[1 + 18 * (31 - i)];
        zlin[4 * (i + 16)]     = xl[1 + 18 * (1 + i)];
        zlin[4 * (i + 16) + 1] = xr[1 + 18 * (1 + i)];
        zlin[4 * (i - 16) + 2] = xl[18 * (1 + i)];
        zlin[4 * (i - 16) + 3] = xr[18 * (1 + i)];

        MP3_S0(0); MP3_S2(1); MP3_S1(2); MP3_S2(3);
        MP3_S1(4); MP3_S2(5); MP3_S1(6); MP3_S2(7);

        if (nch == 2) {
            dstr[(15 - i) * 2] = mp3d_scale_pcm(a[1]);
            dstr[(17 + i) * 2] = mp3d_scale_pcm(b[1]);
            dstr[(47 - i) * 2] = mp3d_scale_pcm(a[3]);
            dstr[(49 + i) * 2] = mp3d_scale_pcm(b[3]);
        }
        dstl[(15 - i) * nch] = mp3d_scale_pcm(a[0]);
        dstl[(17 + i) * nch] = mp3d_scale_pcm(b[0]);
        dstl[(47 - i) * nch] = mp3d_scale_pcm(a[2]);
        dstl[(49 + i) * nch] = mp3d_scale_pcm(b[2]);
#undef MP3_LOAD
#undef MP3_S0
#undef MP3_S1
#undef MP3_S2
    }
}

/* Note: grbuf is a flat float[2 * 580] buffer with stride 580 between ch0 and ch1 */
static MP3_HOT void mp3d_synth_granule(mp3_dec_t *dec, float *grbuf, int nbands, int nch, int16_t *pcm)
{
    if (nch == 2 && dec->last_nch == 1u) {
        for (int k = 1; k < 15 * 64; k += 2) {
            dec->qmf_state[k] = 0.0f;
        }
    }
    dec->last_nch = (uint8_t)nch;

    for (int ch = 0; ch < nch; ch++) {
        mp3d_DCT_II(grbuf + ch * 580, nbands);
    }

    for (int i = 0; i < nbands; i += 2) {
        mp3_memset(dec->qmf_state + 15 * 64, 0u, 2u * 64u * sizeof(float));
        const float *xl = grbuf + i;
        const float *xr = (nch == 2) ? (grbuf + 580 + i) : xl;
        mp3d_synth(xl, xr, pcm + 32 * nch * i, nch, dec->qmf_state);
        mp3_memmove(dec->qmf_state, dec->qmf_state + 2 * 64, 15u * 64u * sizeof(float));
    }
}

int mp3_hdr_frame_total_bytes(const uint8_t *h)
{
    if (!h || !mp3_hdr_valid_bytes(h)) {
        return 0;
    }
    int fb = hdr_frame_bytes(h, 0);
    if (fb <= 0) {
        return 0;
    }
    int total = fb + hdr_padding(h);
    return (total <= MP3_MAX_CODED_FRAME_BYTES) ? total : 0;
}

static int hdr_is_null(const uint8_t *hdr)
{
    return !hdr[0] && !hdr[1] && !hdr[2] && !hdr[3];
}

static int hdr_is_end_marker(const uint8_t *hdr, int bytes_left)
{
    if (bytes_left >= 4 && hdr_is_null(hdr)) {
        return 1;
    }
    if (bytes_left >= 3 && (mp3_memeq(hdr, "TAG", 3u) || mp3_memeq(hdr, "ID3", 3u))) {
        return 1;
    }
    if (bytes_left >= 8 && (mp3_memeq(hdr, "APETAGEX", 8u) || mp3_memeq(hdr, "LYRICSBE", 8u))) {
        return 1;
    }
    return 0;
}

/* Return result of frame chain match: 1 = matched, 0 = mismatch, -1 = need more input (!at_eof) */
static int mp3d_match_frame(const uint8_t *hdr, int mp3_bytes, int at_eof)
{
    int i = 0, nmatch = 0;
    for (; nmatch < MP3_MAX_SYNC_MATCHES; nmatch++) {
        int step = mp3_hdr_frame_total_bytes(hdr + i);
        if (step <= 0) {
            return 0;
        }
        i += step;
        if (i + MP3_HDR_SIZE > mp3_bytes) {
            if (nmatch > 0) {
                return 1;
            }
            return at_eof ? 0 : -1;
        }
        if (hdr_is_end_marker(hdr + i, mp3_bytes - i)) {
            return nmatch > 0;
        }
        if (!hdr_compare(hdr, hdr + i)) {
            return 0;
        }
    }
    return 1;
}

static int mp3d_find_frame(const uint8_t *mp3, int mp3_bytes, int at_eof, int *ptr_frame_bytes)
{
    for (int i = 0; i <= mp3_bytes - MP3_HDR_SIZE; i++, mp3++) {
        if (hdr_valid(mp3)) {
            int frame_and_padding = mp3_hdr_frame_total_bytes(mp3);
            if (frame_and_padding <= 0) {
                continue;
            }
            if (i + frame_and_padding > mp3_bytes) {
                if (!at_eof) {
                    /* Candidate frame extends past current streaming window; ask caller to slide i bytes and top up */
                    *ptr_frame_bytes = 0;
                    return i;
                }
                continue;
            }
            int m = mp3d_match_frame(mp3, mp3_bytes - i, at_eof);
            if (m < 0) {
                /* Need >= 4 lookahead bytes after candidate frame to confirm next header */
                *ptr_frame_bytes = 0;
                return i;
            }
            if (m > 0 ||
                (at_eof && i == 0 &&
                 (frame_and_padding + MP3_HDR_SIZE > mp3_bytes ||
                  hdr_is_end_marker(mp3 + frame_and_padding, mp3_bytes - frame_and_padding)))) {
                *ptr_frame_bytes = frame_and_padding;
                return i;
            }
        }
    }
    *ptr_frame_bytes = 0;
    return (mp3_bytes > MP3_HDR_SIZE) ? (mp3_bytes - (MP3_HDR_SIZE - 1)) : 0;
}

void mp3_dec_init(mp3_dec_t *dec)
{
    if (dec) {
        mp3_memset(dec, 0u, sizeof(*dec));
    }
}

int mp3_decode_frame_ex(mp3_dec_t *dec, mp3_scratch_t *scratch,
                        const uint8_t *mp3, int mp3_bytes, int at_eof,
                        int16_t *pcm, mp3_frame_info_t *info)
{
    if (!dec || !scratch || !info) {
        return 0;
    }
    mp3_memset(info, 0u, sizeof(*info));
    if (!mp3 || mp3_bytes < MP3_HDR_SIZE) {
        return 0;
    }

    int i = 0, frame_size = 0, success = 1;
    mp3_memset(scratch->ist_pos, 0u, sizeof(scratch->ist_pos));

    if (dec->header[0] == 0xFFu && hdr_compare(dec->header, mp3)) {
        int cand = mp3_hdr_frame_total_bytes(mp3);
        if (cand > 0 && cand <= mp3_bytes) {
            if (cand + MP3_HDR_SIZE <= mp3_bytes) {
                if (hdr_compare(mp3, mp3 + cand) || hdr_is_end_marker(mp3 + cand, mp3_bytes - cand)) {
                    frame_size = cand;
                }
            } else if (at_eof) {
                /* Final complete frame followed by 0..3 trailing bytes at physical EOF */
                frame_size = cand;
            } else {
                /* Streaming buffer lacks lookahead after this frame; preserve decoder state and request top-up */
                info->frame_bytes = 0;
                return 0;
            }
        } else if (cand > mp3_bytes && !at_eof) {
            /* Frame straddles streaming buffer end; preserve decoder state and request top-up */
            info->frame_bytes = 0;
            return 0;
        }
    }
    if (!frame_size) {
        mp3_memset(dec, 0u, sizeof(*dec));
        i = mp3d_find_frame(mp3, mp3_bytes, at_eof, &frame_size);
        if (!frame_size || i + frame_size > mp3_bytes) {
            info->frame_bytes = i;
            return 0;
        }
    }

    const uint8_t *hdr = mp3 + i;
    int nch   = HDR_IS_MONO(hdr) ? 1 : 2;
    int layer = (int)(4u - HDR_GET_LAYER(hdr));
    int crc_bytes  = HDR_IS_CRC(hdr) ? 2 : 0;
    int min_header = MP3_HDR_SIZE + crc_bytes +
                     ((layer == 3)
                      ? (HDR_TEST_MPEG1(hdr) ? ((nch == 1) ? 17 : 32) : ((nch == 1) ? 9 : 17))
                      : 4);
    if (frame_size < min_header) {
        mp3_dec_init(dec);
        info->frame_bytes = i + frame_size;
        return 0;
    }

    mp3_memcpy(dec->header, hdr, MP3_HDR_SIZE);
    info->frame_bytes  = i + frame_size;
    info->frame_offset = i;
    info->channels     = nch;
    info->hz           = (int)hdr_sample_rate_hz(hdr);
    info->layer        = layer;
    info->bitrate_kbps = (int)hdr_bitrate_kbps(hdr);

    if (!pcm) {
        return (int)hdr_frame_samples(hdr);
    }

    openfw_codec_select(OPENFW_CODEC_MP3);
    if (nch == 2 && dec->last_nch == 1u) {
        mp3_memset(dec->mdct_overlap[1], 0u, sizeof(dec->mdct_overlap[1]));
    }

    mp3_bs_t bs_frame;
    bs_init(&bs_frame, hdr + MP3_HDR_SIZE, frame_size - MP3_HDR_SIZE);
    if (HDR_IS_CRC(hdr)) {
        (void)get_bits(&bs_frame, 16);
    }

    if (layer == 3) {
        int main_data_begin = L3_read_side_info(&bs_frame, scratch->gr_info, hdr);
        if (main_data_begin < 0 || bs_frame.pos > bs_frame.limit) {
            mp3_dec_init(dec);
            return 0;
        }
        const uint8_t *bs_end_guard = (const uint8_t *)0;
        success = L3_restore_reservoir(dec, &bs_frame, scratch, main_data_begin, &bs_end_guard);
        if (success) {
            int ngr = HDR_TEST_MPEG1(hdr) ? 2 : 1;
            for (int igr = 0; igr < ngr; igr++, pcm += 576 * info->channels) {
                mp3_memset(scratch->grbuf, 0u, sizeof(scratch->grbuf));
                L3_decode(dec, scratch, scratch->gr_info + igr * info->channels, info->channels, bs_end_guard);
                mp3d_synth_granule(dec, scratch->grbuf, 18, info->channels, pcm);
            }
        }
        L3_save_reservoir(dec, scratch);
    } else {
        mp3_l12_scale_info_t *sci = &scratch->u.l12_sci;
        mp3_memset(sci, 0u, sizeof(*sci));
        L12_read_scale_info(hdr, &bs_frame, sci);
        if (bs_frame.pos > bs_frame.limit) {
            mp3_dec_init(dec);
            return 0;
        }

        mp3_memset(scratch->grbuf, 0u, sizeof(scratch->grbuf));
        for (int acc = 0, igr = 0; igr < 3; igr++) {
            /* Flat float[2 * 580]: L12 packs [0..575] + [576..1151], then moves right channel to [580..1155] */
            acc += L12_dequantize_granule(&scratch->grbuf[acc], &bs_frame, sci, info->layer | 1);
            if (bs_frame.pos > bs_frame.limit) {
                mp3_dec_init(dec);
                return 0;
            }
            if (acc == 12) {
                acc = 0;
                L12_apply_scf_384(sci, sci->scf + igr, scratch->grbuf);
                mp3_memmove(scratch->grbuf + 580, scratch->grbuf + 576, 576u * sizeof(float));
                mp3d_synth_granule(dec, scratch->grbuf, 12, info->channels, pcm);
                mp3_memset(scratch->grbuf, 0u, sizeof(scratch->grbuf));
                pcm += 384 * info->channels;
            }
        }
    }
    return success ? (int)hdr_frame_samples(dec->header) : 0;
}

int mp3_decode_frame(mp3_dec_t *dec, mp3_scratch_t *scratch,
                     const uint8_t *mp3, int mp3_bytes,
                     int16_t *pcm, mp3_frame_info_t *info)
{
    return mp3_decode_frame_ex(dec, scratch, mp3, mp3_bytes, 1, pcm, info);
}

/* =========================================================================
 * Stream Prober (ID3v2 + APEv2/Lyrics3v2/ID3v1 + Xing/Info/LAME/VBRI) & Seek
 * ========================================================================= */

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint32_t rd_be_n(const uint8_t *p, uint32_t n)
{
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        v = (v << 8) | (uint32_t)p[i];
    }
    return v;
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Validate 10-byte ID3v2.2..2.4 header; returns 1 if valid, 0 if not "ID3", -1 if malformed "ID3" */
static int mp3_parse_id3v2_hdr(const uint8_t *b, uint32_t *out_payload_sz, int *out_has_footer)
{
    if (b[0] != 'I' || b[1] != 'D' || b[2] != '3') {
        return 0;
    }
    uint8_t ver   = b[3];
    uint8_t rev   = b[4];
    uint8_t flags = b[5];
    if (ver < 2u || ver > 4u || rev == 0xFFu) {
        return -1;
    }
    if ((ver == 2u && (flags & 0x3Fu) != 0u) ||
        (ver == 3u && (flags & 0x1Fu) != 0u) ||
        (ver == 4u && (flags & 0x0Fu) != 0u)) {
        return -1;
    }
    if (((b[6] | b[7] | b[8] | b[9]) & 0x80u) != 0u) {
        return -1;
    }
    *out_payload_sz = ((uint32_t)b[6] << 21) |
                      ((uint32_t)b[7] << 14) |
                      ((uint32_t)b[8] << 7)  |
                      (uint32_t)b[9];
    *out_has_footer = (ver == 4u && (flags & 0x10u) != 0u) ? 1 : 0;
    return 1;
}

static int mp3_is_all_zero_range(mp3_read_fn_t read_cb, void *user,
                                 uint64_t start, uint64_t end)
{
    if (end < start || end - start > 4096ull) {
        return 0;
    }
    uint8_t zbuf[64];
    for (uint64_t pos = start; pos < end; ) {
        uint32_t want = (uint32_t)MP3_MIN(64ull, end - pos);
        uint32_t got  = 0u;
        if (read_cb(user, pos, zbuf, want, &got) != 0 || got != want) {
            return 0;
        }
        for (uint32_t i = 0u; i < got; i++) {
            if (zbuf[i] != 0u) {
                return 0;
            }
        }
        pos += got;
    }
    return 1;
}

static int mp3_validate_ape_tag(mp3_read_fn_t read_cb, void *user,
                                uint64_t pos, uint64_t end_pos,
                                const uint8_t ftr[32], uint64_t *out_ape_total)
{
    uint32_t ape_ver   = rd_le32(&ftr[8]);
    uint32_t ape_sz    = rd_le32(&ftr[12]);
    uint32_t item_cnt  = rd_le32(&ftr[16]);
    uint32_t ape_flags = rd_le32(&ftr[20]);
    if ((ape_ver != 1000u && ape_ver != 2000u) || ape_sz < 32u || ape_sz > 16u * 1024u * 1024u) {
        return 0;
    }
    if ((ape_flags & 0x20000000u) != 0u || (ape_flags & 0x1FFFFFF8u) != 0u) {
        return 0;
    }
    for (uint32_t r = 24u; r < 32u; r++) {
        if (ftr[r] != 0u) {
            return 0;
        }
    }
    uint32_t body_bytes = ape_sz - 32u;
    if (item_cnt > 4096u || item_cnt > body_bytes / 10u || (item_cnt == 0u && body_bytes != 0u)) {
        return 0;
    }
    int has_hdr = (ape_ver == 2000u && (ape_flags & 0x80000000u) != 0u) ? 1 : 0;
    uint64_t ape_total = (uint64_t)ape_sz + (has_hdr ? 32ull : 0ull);
    if (end_pos - pos < ape_total + 24ull) {
        return 0;
    }
    if (has_hdr) {
        uint8_t ahdr[32];
        uint32_t hgot = 0u;
        if (read_cb(user, end_pos - ape_total, ahdr, 32u, &hgot) != 0 || hgot != 32u ||
            !mp3_memeq(ahdr, "APETAGEX", 8u) ||
            rd_le32(&ahdr[8])  != ape_ver ||
            rd_le32(&ahdr[12]) != ape_sz  ||
            rd_le32(&ahdr[16]) != item_cnt) {
            return 0;
        }
        uint32_t hflags = rd_le32(&ahdr[20]);
        if ((hflags & 0xA0000000u) != 0xA0000000u || (hflags & 0x1FFFFFF8u) != 0u) {
            return 0;
        }
        for (uint32_t r = 24u; r < 32u; r++) {
            if (ahdr[r] != 0u) {
                return 0;
            }
        }
    }
    uint64_t items_end = end_pos - 32ull;
    uint64_t ipos      = end_pos - (uint64_t)ape_sz;
    uint8_t  ibuf[264];
    for (uint32_t it = 0u; it < item_cnt; it++) {
        if (items_end - ipos < 10ull) {
            return 0;
        }
        uint32_t want = (uint32_t)MP3_MIN((uint64_t)sizeof(ibuf), items_end - ipos);
        uint32_t igot = 0u;
        if (read_cb(user, ipos, ibuf, want, &igot) != 0 || igot != want) {
            return 0;
        }
        uint32_t val_len = rd_le32(&ibuf[0]);
        uint32_t iflags  = rd_le32(&ibuf[4]);
        if ((iflags & 0xFFFFFFF8u) != 0u) {
            return 0;
        }
        uint32_t klen = 0u;
        int found_nul = 0;
        for (uint32_t k = 8u; k < igot && k < 8u + 256u; k++) {
            if (ibuf[k] == 0u) {
                found_nul = 1;
                break;
            }
            if (ibuf[k] < 0x20u || ibuf[k] > 0x7Eu) {
                return 0;
            }
            klen++;
        }
        if (!found_nul || klen < 1u) {
            return 0;
        }
        uint64_t after_key = ipos + 8ull + (uint64_t)klen + 1ull;
        if (after_key > items_end || (uint64_t)val_len > items_end - after_key) {
            return 0;
        }
        ipos = after_key + (uint64_t)val_len;
    }
    if (ipos != items_end) {
        return 0;
    }
    *out_ape_total = ape_total;
    return 1;
}

static int mp3_frame_min_valid(const uint8_t *buf, uint32_t avail, uint32_t frame_len)
{
    if (avail < 4u || frame_len < 24u) {
        return 0;
    }
    int nch   = HDR_IS_MONO(buf) ? 1 : 2;
    int layer = (int)(4u - HDR_GET_LAYER(buf));
    int crc   = HDR_IS_CRC(buf) ? 2 : 0;
    uint32_t side = (layer == 3)
                  ? (HDR_TEST_MPEG1(buf) ? ((nch == 1) ? 17u : 32u) : ((nch == 1) ? 9u : 17u))
                  : 4u;
    uint32_t min_len = 4u + (uint32_t)crc + side;
    if (frame_len < min_len) {
        return 0;
    }
    if (layer == 3 && avail >= min_len) {
        mp3_bs_t bs;
        mp3_gr_info_t gr[4];
        mp3_memset(gr, 0u, sizeof(gr));
        bs_init(&bs, buf + 4u + crc, (int)(frame_len - 4u - (uint32_t)crc));
        if (L3_read_side_info(&bs, gr, buf) < 0 || bs.pos > (int)(side * 8u)) {
            return 0;
        }
    }
    return 1;
}

static int mp3_locate_stream_bounds(mp3_read_fn_t read_cb, void *user, uint64_t file_size,
                                    uint64_t *out_post_id3, uint64_t *out_post_tag_end)
{
    uint64_t pos = 0ull;
    /* 1. Skip up to 32 valid chained ID3v2.2..2.4 headers in O(1); reject malformed or >32 chains */
    for (int tag_iter = 0; tag_iter < 32 && pos + 10ull <= file_size; tag_iter++) {
        uint8_t id3_hdr[10];
        uint32_t got = 0u;
        if (read_cb(user, pos, id3_hdr, 10u, &got) != 0 || got < 10u) {
            return -1;
        }
        uint32_t tag_sz = 0u;
        int has_ftr = 0;
        int rc = mp3_parse_id3v2_hdr(id3_hdr, &tag_sz, &has_ftr);
        if (rc < 0) {
            return -1;
        }
        if (rc == 0) {
            break;
        }
        uint64_t total_tag = 10ull + (uint64_t)tag_sz + (has_ftr ? 10ull : 0ull);
        if (pos + total_tag > file_size) {
            return -1;
        }
        if (has_ftr) {
            uint8_t ftr[10];
            uint32_t fgot = 0u;
            if (read_cb(user, pos + 10ull + (uint64_t)tag_sz, ftr, 10u, &fgot) != 0 || fgot < 10u ||
                ftr[0] != '3' || ftr[1] != 'D' || ftr[2] != 'I' ||
                ftr[3] != id3_hdr[3] || ftr[4] != id3_hdr[4] || ftr[5] != id3_hdr[5] ||
                !mp3_memeq(&ftr[6], &id3_hdr[6], 4u)) {
                return -1;
            }
        }
        pos += total_tag;
    }

    if (pos + 24ull > file_size) {
        return -1;
    }
    {
        uint8_t chk[4];
        uint32_t cgot = 0u;
        if (read_cb(user, pos, chk, 4u, &cgot) != 0 || cgot < 4u) {
            return -1;
        }
        /* Reject >32 chained ID3v2 tags rather than scanning inside tag #33 */
        if (chk[0] == 'I' && chk[1] == 'D' && chk[2] == '3') {
            return -1;
        }
    }

    /* 2. Strip optional trailing ID3v1 / ID3v1-Enhanced / APEv1 / APEv2 / Lyrics3v2 tags (any order) */
    uint64_t end_pos = file_size;
    int prev_was_id3v1 = 0;
    for (int tail_iter = 0; tail_iter < 8; tail_iter++) {
        int stripped = 0;
        uint8_t tbuf[32];
        uint32_t tgot = 0u;

        /* ID3v1 Enhanced ("TAG+", 227 B) immediately precedes a just-stripped 128-byte ID3v1 tag */
        if (prev_was_id3v1 && end_pos - pos >= 251ull &&
            read_cb(user, end_pos - 227ull, tbuf, 4u, &tgot) == 0 && tgot >= 4u &&
            mp3_memeq(tbuf, "TAG+", 4u)) {
            end_pos -= 227ull;
            prev_was_id3v1 = 0;
            stripped = 1;
            continue;
        }
        prev_was_id3v1 = 0;

        /* ID3v1 (128 B; byte 3 is title[0] and may legally be '+') */
        if (end_pos - pos >= 152ull &&
            read_cb(user, end_pos - 128ull, tbuf, 3u, &tgot) == 0 && tgot >= 3u &&
            mp3_memeq(tbuf, "TAG", 3u)) {
            end_pos -= 128ull;
            prev_was_id3v1 = 1;
            stripped = 1;
            continue;
        }
        /* APEv1 / APEv2 (32 B footer starting with "APETAGEX", verified header & item framing) */
        if (end_pos - pos >= 56ull &&
            read_cb(user, end_pos - 32ull, tbuf, 32u, &tgot) == 0 && tgot == 32u &&
            mp3_memeq(tbuf, "APETAGEX", 8u)) {
            uint64_t ape_total = 0ull;
            if (mp3_validate_ape_tag(read_cb, user, pos, end_pos, tbuf, &ape_total)) {
                end_pos -= ape_total;
                stripped = 1;
                continue;
            }
        }
        /* Lyrics3v2 (6-digit ASCII size + "LYRICS200" at end_pos - 15) */
        if (end_pos - pos >= 39ull &&
            read_cb(user, end_pos - 15ull, tbuf, 15u, &tgot) == 0 && tgot == 15u &&
            mp3_memeq(&tbuf[6], "LYRICS200", 9u)) {
            uint32_t lsz = 0u;
            int digits_ok = 1;
            for (int d = 0; d < 6; d++) {
                if (tbuf[d] < '0' || tbuf[d] > '9') {
                    digits_ok = 0;
                    break;
                }
                lsz = lsz * 10u + (uint32_t)(tbuf[d] - '0');
            }
            if (digits_ok && lsz >= 11u && end_pos - pos >= (uint64_t)lsz + 15ull + 24ull) {
                uint8_t lhdr[11];
                uint32_t lgot = 0u;
                if (read_cb(user, end_pos - 15ull - (uint64_t)lsz, lhdr, 11u, &lgot) == 0 &&
                    lgot == 11u && mp3_memeq(lhdr, "LYRICSBEGIN", 11u)) {
                    end_pos -= (uint64_t)lsz + 15ull;
                    stripped = 1;
                    continue;
                }
            }
        }
        if (!stripped) {
            break;
        }
    }

    *out_post_id3     = pos;
    *out_post_tag_end = end_pos;
    return 0;
}

int mp3_probe_stream(mp3_read_fn_t read_cb, void *user, uint64_t file_size,
                     uint8_t *work_buf, uint32_t work_cap,
                     mp3_stream_info_t *out)
{
    if (!read_cb || !work_buf || work_cap < 256u || !out ||
        file_size < 24ull || file_size >= 0xFFFFFFFFull) {
        return -1;
    }
    mp3_memset(out, 0u, sizeof(*out));

    uint64_t pos = 0ull, end_pos = 0ull;
    if (mp3_locate_stream_bounds(read_cb, user, file_size, &pos, &end_pos) != 0) {
        return -1;
    }

    /* 3. Scan up to 16 KiB from `pos` for a verified MPEG frame header */
    uint64_t scan_limit = pos + 16384ull;
    if (scan_limit > end_pos) {
        scan_limit = end_pos;
    }

    uint64_t found_off = UINT64_MAX;
    uint8_t  first_hdr[4] = { 0u, 0u, 0u, 0u };
    uint32_t first_len = 0u;

    uint32_t step_win = (work_cap > 4096u) ? 4096u : work_cap;
    for (uint64_t woff = pos; woff + 4ull <= scan_limit; ) {
        uint32_t want = (uint32_t)((scan_limit - woff > (uint64_t)step_win) ? step_win : (scan_limit - woff));
        uint32_t got  = 0u;
        if (read_cb(user, woff, work_buf, want, &got) != 0 || got < 4u) {
            return -1;
        }
        for (uint32_t i = 0u; i + 4u <= got; i++) {
            const uint8_t *h1 = &work_buf[i];
            if (!hdr_valid(h1)) {
                continue;
            }
            int f1 = mp3_hdr_frame_total_bytes(h1);
            if (f1 < 24 || (uint64_t)f1 > (end_pos - (woff + i))) {
                continue;
            }
            if (!mp3_frame_min_valid(h1, got - i, (uint32_t)f1)) {
                continue;
            }
            uint64_t next_off = woff + (uint64_t)i + (uint64_t)f1;
            int match_ok = 0;
            if (next_off + 4ull > end_pos) {
                /* Single-frame valid MP3 clip (allowed only at exact post-tag start with 0..3 zero pad bytes) */
                if (woff + (uint64_t)i == pos && end_pos - next_off < 4ull) {
                    match_ok = 1;
                    end_pos  = next_off;
                }
            } else {
                uint8_t h2_buf[4];
                const uint8_t *h2 = (const uint8_t *)0;
                if ((uint64_t)i + (uint64_t)f1 + 4ull <= (uint64_t)got) {
                    h2 = &work_buf[i + (uint32_t)f1];
                } else {
                    uint32_t g2 = 0u;
                    if (read_cb(user, next_off, h2_buf, 4u, &g2) == 0 && g2 == 4u) {
                        h2 = h2_buf;
                    }
                }
                if (h2) {
                    if (hdr_compare(h1, h2)) {
                        match_ok = 1;
                    } else if (woff + (uint64_t)i == pos && hdr_is_null(h2) && (end_pos - next_off) <= 512ull) {
                        /* Single-frame clip padded with trailing zero bytes */
                        uint8_t zchk[64];
                        int all_zero = 1;
                        for (uint64_t zpos = next_off; zpos < end_pos; ) {
                            uint32_t zw = (uint32_t)MP3_MIN(64ull, end_pos - zpos);
                            uint32_t zg = 0u;
                            if (read_cb(user, zpos, zchk, zw, &zg) != 0 || zg != zw) {
                                all_zero = 0;
                                break;
                            }
                            for (uint32_t zi = 0u; zi < zg; zi++) {
                                if (zchk[zi] != 0u) {
                                    all_zero = 0;
                                    break;
                                }
                            }
                            if (!all_zero) {
                                break;
                            }
                            zpos += zg;
                        }
                        if (all_zero) {
                            match_ok = 1;
                            end_pos  = next_off;
                        }
                    }
                }
            }
            if (match_ok) {
                found_off = woff + (uint64_t)i;
                mp3_memcpy(first_hdr, h1, 4u);
                first_len = (uint32_t)f1;
                break;
            }
        }
        if (found_off != UINT64_MAX || got < 4u || woff + got >= scan_limit) {
            break;
        }
        woff += (uint64_t)(got - 3u);
    }

    if (found_off == UINT64_MAX || found_off > 0xFFFFFFFFull) {
        return -1;
    }

    /* Validate side-info of first frame fully if previous window only held a partial prefix */
    {
        uint32_t f1_chk = (first_len > work_cap) ? work_cap : first_len;
        uint32_t f1_got = 0u;
        if (read_cb(user, found_off, work_buf, f1_chk, &f1_got) != 0 || f1_got != f1_chk ||
            !mp3_frame_min_valid(work_buf, f1_got, first_len)) {
            return -1;
        }
    }

    uint32_t sr       = hdr_sample_rate_hz(first_hdr);
    uint16_t ch       = HDR_IS_MONO(first_hdr) ? 1u : 2u;
    uint16_t spf      = (uint16_t)hdr_frame_samples(first_hdr);
    uint16_t br_kbps  = (uint16_t)hdr_bitrate_kbps(first_hdr);
    uint8_t  layer    = (uint8_t)(4u - HDR_GET_LAYER(first_hdr));
    if (sr == 0u || spf == 0u || br_kbps == 0u) {
        return -1;
    }

    out->sample_rate       = sr;
    out->channels          = ch;
    out->samples_per_frame = spf;
    out->bitrate_kbps      = br_kbps;
    out->layer             = layer;
    mp3_memcpy(out->mpeg_hdr, first_hdr, 4u);

    uint64_t audio_start   = found_off;
    uint32_t hdr_skip      = 0u;
    uint32_t total_frames  = 0u;
    uint32_t vbr_bytes_raw = 0u; /* raw advertised stream bytes from found_off (includes hdr_skip) */
    uint16_t enc_delay     = 0u;
    uint16_t enc_pad       = 0u;
    int      have_lame_gap = 0;

    /* 4. Check Frame 0 (already loaded in work_buf) for Xing / Info / LAME / VBRI metadata */
    if (layer == 3u) {
        uint32_t fgot = (first_len > work_cap) ? work_cap : first_len;
        uint32_t side_len = HDR_TEST_MPEG1(first_hdr)
                          ? ((ch == 1u) ? 17u : 32u)
                          : ((ch == 1u) ? 9u  : 17u);
        uint32_t xoff = 4u + (HDR_IS_CRC(first_hdr) ? 2u : 0u) + side_len;
        if (xoff + 8u <= fgot &&
            (mp3_memeq(&work_buf[xoff], "Xing", 4u) || mp3_memeq(&work_buf[xoff], "Info", 4u))) {
            int is_xing_vbr = mp3_memeq(&work_buf[xoff], "Xing", 4u);
            uint32_t flags = rd_be32(&work_buf[xoff + 4u]);
            uint32_t p = xoff + 8u;
            if ((flags & 0x01u) && p + 4u <= fgot) {
                total_frames = rd_be32(&work_buf[p]);
                p += 4u;
            }
            if ((flags & 0x02u) && p + 4u <= fgot) {
                vbr_bytes_raw = rd_be32(&work_buf[p]);
                p += 4u;
            }
            if ((flags & 0x04u) && p + 100u <= fgot) {
                int mono_ok = 1;
                for (uint32_t k = 0u; k + 1u < 100u; k++) {
                    if (work_buf[p + k] > work_buf[p + k + 1u]) {
                        mono_ok = 0;
                        break;
                    }
                }
                if (mono_ok) {
                    mp3_memcpy(out->toc, &work_buf[p], 100u);
                    out->has_toc = 1u;
                }
                p += 100u;
            }
            if ((flags & 0x08u) && p + 4u <= fgot) {
                p += 4u; /* vbr_scale */
            }
            /* Optional LAME / Lavc / Lavf / GOGO extension tag: 24-bit [enc_delay:12 | enc_pad:12] at p+21..23 */
            if (p + 24u <= fgot &&
                (mp3_memeq(&work_buf[p], "LAME", 4u) ||
                 mp3_memeq(&work_buf[p], "Lavc", 4u) ||
                 mp3_memeq(&work_buf[p], "Lavf", 4u) ||
                 mp3_memeq(&work_buf[p], "GOGO", 4u))) {
                uint16_t d = (uint16_t)(((uint16_t)work_buf[p + 21u] << 4) |
                                        ((uint16_t)work_buf[p + 22u] >> 4));
                uint16_t e = (uint16_t)((((uint16_t)work_buf[p + 22u] & 0x0Fu) << 8) |
                                        (uint16_t)work_buf[p + 23u]);
                if (d <= 2880u && e <= 5760u) {
                    enc_delay     = d;
                    enc_pad       = e;
                    have_lame_gap = 1;
                }
            }
            out->is_vbr = is_xing_vbr ? 1u : 0u;
            if (found_off + (uint64_t)first_len < end_pos) {
                audio_start = found_off + (uint64_t)first_len;
                hdr_skip    = first_len;
            }
        } else {
            uint32_t voff = 4u + (HDR_IS_CRC(first_hdr) ? 2u : 0u) + 32u;
            if (voff + 26u <= fgot && mp3_memeq(&work_buf[voff], "VBRI", 4u) &&
                rd_be16(&work_buf[voff + 4u]) == 1u) {
                uint16_t vbri_delay = rd_be16(&work_buf[voff + 6u]);
                vbr_bytes_raw       = rd_be32(&work_buf[voff + 10u]);
                total_frames        = rd_be32(&work_buf[voff + 14u]);
                uint16_t num_ent    = rd_be16(&work_buf[voff + 18u]);
                uint16_t scale      = rd_be16(&work_buf[voff + 20u]);
                uint16_t ent_bytes  = rd_be16(&work_buf[voff + 22u]);
                uint16_t f_per_ent  = rd_be16(&work_buf[voff + 24u]);
                out->is_vbr         = 1u;

                if (vbri_delay <= 2880u && vbri_delay > 0u) {
                    enc_delay     = vbri_delay;
                    enc_pad       = 0u;
                    have_lame_gap = 1;
                }
                if (found_off + (uint64_t)first_len < end_pos) {
                    audio_start = found_off + (uint64_t)first_len;
                    hdr_skip    = first_len;
                }

                /* Parse VBRI v1 segment table (strictly num_ent declared entries covering total_frames
                 * and matching physical/advertised stream extent) into normalized 100-entry monotonic TOC */
                uint32_t tbl_off = voff + 26u;
                uint64_t vbri_phys_span = (end_pos > found_off) ? (end_pos - found_off) : 0ull;
                if (num_ent > 0u && scale > 0u && ent_bytes >= 1u && ent_bytes <= 4u &&
                    f_per_ent > 0u && total_frames > 0u &&
                    tbl_off + (uint32_t)num_ent * (uint32_t)ent_bytes <= fgot &&
                    (uint64_t)(num_ent - 1u) * (uint64_t)f_per_ent < (uint64_t)total_frames &&
                    (uint64_t)num_ent * (uint64_t)f_per_ent >= (uint64_t)total_frames) {
                    uint32_t actual_ent = (uint32_t)num_ent;
                    uint64_t cum_total  = 0ull;
                    for (uint32_t e = 0u; e < actual_ent; e++) {
                        cum_total += (uint64_t)rd_be_n(&work_buf[tbl_off + e * ent_bytes], ent_bytes) *
                                     (uint64_t)scale;
                    }
                    int cum_ok = (cum_total > (uint64_t)hdr_skip &&
                                  cum_total <= vbri_phys_span &&
                                  (vbri_phys_span - cum_total) <= 4096ull);
                    if (cum_ok && vbr_bytes_raw > 0u) {
                        uint64_t diff_vbr = (cum_total >= (uint64_t)vbr_bytes_raw)
                                          ? (cum_total - (uint64_t)vbr_bytes_raw)
                                          : ((uint64_t)vbr_bytes_raw - cum_total);
                        if (diff_vbr > 4096ull) {
                            cum_ok = 0;
                        }
                    }
                    if (cum_ok && cum_total < vbri_phys_span &&
                        !mp3_is_all_zero_range(read_cb, user, found_off + cum_total, end_pos)) {
                        cum_ok = 0;
                    }
                    if (cum_ok) {
                        for (uint32_t pct = 0u; pct < 100u; pct++) {
                            uint64_t tf   = ((uint64_t)pct * (uint64_t)total_frames) / 100ull;
                            uint64_t seg  = tf / (uint64_t)f_per_ent;
                            uint64_t rem  = tf % (uint64_t)f_per_ent;
                            uint64_t boff = 0ull;
                            uint32_t lim  = (seg < (uint64_t)actual_ent) ? (uint32_t)seg : actual_ent;
                            for (uint32_t e = 0u; e < lim; e++) {
                                boff += (uint64_t)rd_be_n(&work_buf[tbl_off + e * ent_bytes], ent_bytes) *
                                        (uint64_t)scale;
                            }
                            if (lim < actual_ent && rem > 0ull) {
                                uint64_t seg_b = (uint64_t)rd_be_n(&work_buf[tbl_off + lim * ent_bytes], ent_bytes) *
                                                 (uint64_t)scale;
                                uint64_t seg_frames = (uint64_t)f_per_ent;
                                if (lim + 1u == actual_ent) {
                                    uint64_t tail_f = (uint64_t)total_frames - (uint64_t)lim * (uint64_t)f_per_ent;
                                    if (tail_f > 0ull && tail_f < seg_frames) {
                                        seg_frames = tail_f;
                                    }
                                }
                                boff += (seg_b * rem) / seg_frames;
                            }
                            uint64_t tval = (boff * 256ull) / cum_total;
                            out->toc[pct] = (uint8_t)((tval > 255ull) ? 255u : tval);
                        }
                        out->has_toc = 1u;
                        if (vbr_bytes_raw == 0u) {
                            vbr_bytes_raw = (cum_total > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)cum_total;
                        }
                    }
                }
            }
        }
    }

    if (audio_start >= end_pos || audio_start > 0xFFFFFFFFull) {
        return -1;
    }

    /* If we skipped Frame 0 (Xing/Info/VBRI), verify Frame 1 at audio_start matches the stream format */
    if (hdr_skip > 0u) {
        uint8_t a1_hdr[4];
        uint32_t a1_got = 0u;
        if (read_cb(user, audio_start, a1_hdr, 4u, &a1_got) != 0 || a1_got < 4u ||
            !hdr_compare(first_hdr, a1_hdr)) {
            return -1;
        }
        mp3_memcpy(first_hdr, a1_hdr, 4u);
        mp3_memcpy(out->mpeg_hdr, first_hdr, 4u);
        out->bitrate_kbps = (uint16_t)hdr_bitrate_kbps(first_hdr);
        br_kbps           = out->bitrate_kbps;
    }

    uint64_t phys_with_hdr = end_pos - found_off;
    uint64_t phys_avail    = end_pos - audio_start;

    /* Validate Xing/Info/VBRI vbr_bytes_raw before allowing it to trim or anchor TOC/duration */
    int vbr_meta_trusted = 1;
    uint32_t toc_span = (uint32_t)phys_with_hdr;
    if (vbr_bytes_raw > 0u) {
        if ((uint64_t)vbr_bytes_raw <= (uint64_t)hdr_skip ||
            (uint64_t)vbr_bytes_raw > phys_with_hdr) {
            /* Corrupt or truncated stream relative to Xing/VBRI byte count */
            vbr_meta_trusted = 0;
            vbr_bytes_raw    = 0u;
        } else if (phys_with_hdr - (uint64_t)vbr_bytes_raw > 4096ull) {
            /* Do not allow stale metadata to silently discard > 4 KiB of physical file */
            vbr_meta_trusted = 0;
            vbr_bytes_raw    = 0u;
        } else {
            /* Any suffix after vbr_bytes_raw (<= 4 KiB) MUST be all-zero; keep phys_avail as the physical
             * post-tag extent so an under-reported vbr_bytes_raw never bisects a valid frame whose tail is 0x00. */
            if ((uint64_t)vbr_bytes_raw < phys_with_hdr &&
                !mp3_is_all_zero_range(read_cb, user, found_off + (uint64_t)vbr_bytes_raw, end_pos)) {
                vbr_meta_trusted = 0;
                vbr_bytes_raw    = 0u;
            }
            if (vbr_meta_trusted) {
                toc_span = vbr_bytes_raw;
            }
        }
    }

    if (!vbr_meta_trusted) {
        total_frames  = 0u;
        out->has_toc  = 0u;
        have_lame_gap = 0;
    }

    /* Validate total_frames plausibility against playable byte extent [16..2884 bytes/frame] */
    if (total_frames > 0u) {
        if ((uint64_t)total_frames * 16ull > phys_avail + 16ull ||
            (uint64_t)total_frames * 2884ull < phys_avail) {
            total_frames  = 0u;
            out->has_toc  = 0u;
            have_lame_gap = 0;
        }
    }

    out->audio_offset    = (uint32_t)audio_start;
    out->audio_bytes     = (uint32_t)phys_avail;
    out->hdr_frame_bytes = (uint16_t)((hdr_skip > 0xFFFFu) ? 0xFFFFu : hdr_skip);
    out->toc_bytes       = out->has_toc ? toc_span : out->audio_bytes;

    /* 5. Walk up to 64 audio frames to verify short clips (including Xing/VBRI frame count) and classify streams */
    uint64_t samples64 = 0ull;
    {
        uint64_t cur        = audio_start;
        uint64_t audio_end  = audio_start + phys_avail;
        uint32_t n_walked   = 0u;
        uint64_t sum_bytes  = 0ull;
        int      same_br    = 1;
        int      padded_any = 0;
        int      hit_eof    = 0;

        uint64_t buf_base = 0ull;
        uint32_t buf_len  = 0u;
        while (n_walked < 64u) {
            if (cur >= audio_end) {
                hit_eof = 1;
                break;
            }
            if (audio_end - cur < 4ull) {
                if (mp3_is_all_zero_range(read_cb, user, cur, audio_end)) {
                    out->audio_bytes = (uint32_t)(cur - audio_start);
                    hit_eof = 1;
                }
                break;
            }
            if (buf_len == 0u || cur < buf_base || cur + 8ull > buf_base + (uint64_t)buf_len) {
                uint32_t want = (uint32_t)MP3_MIN((uint64_t)work_cap, audio_end - cur);
                if (read_cb(user, cur, work_buf, want, &buf_len) != 0 || buf_len < 4u) {
                    break;
                }
                buf_base = cur;
            }
            const uint8_t *fh = &work_buf[cur - buf_base];
            uint32_t rem_buf  = buf_len - (uint32_t)(cur - buf_base);
            if (rem_buf >= 4u && hdr_is_null(fh) && audio_end - cur <= 4096ull) {
                if (mp3_is_all_zero_range(read_cb, user, cur, audio_end)) {
                    out->audio_bytes = (uint32_t)(cur - audio_start);
                    hit_eof = 1;
                }
                break;
            }
            if (!hdr_compare(first_hdr, fh)) {
                break;
            }
            int flen = mp3_hdr_frame_total_bytes(fh);
            if (flen <= 0 || cur + (uint64_t)flen > audio_end) {
                if (audio_end - cur < (uint64_t)((flen > 0) ? flen : 4)) {
                    /* Lenient probe trim for playback of slightly truncated tail; mp3_validate_stream uses raw end */
                    out->audio_bytes = (uint32_t)(cur - audio_start);
                    hit_eof = 1;
                }
                break;
            }
            if ((uint16_t)hdr_bitrate_kbps(fh) != br_kbps) {
                same_br = 0;
            }
            if (hdr_padding(fh) != 0) {
                padded_any = 1;
            }
            sum_bytes += (uint64_t)flen;
            cur       += (uint64_t)flen;
            n_walked++;
        }

        if (n_walked == 0u || out->audio_bytes == 0u) {
            return -1;
        }
        if (hit_eof && total_frames > 0u && n_walked != total_frames) {
            /* Physical short stream contradicted advertised Xing/VBRI frame count: trust physical frames */
            total_frames  = 0u;
            out->has_toc  = 0u;
            have_lame_gap = 0;
        }

        if (total_frames > 0u) {
            samples64 = (uint64_t)total_frames * (uint64_t)spf;
            if (have_lame_gap && layer == 3u) {
                uint32_t lead = (uint32_t)enc_delay + 529u;
                uint32_t tail = (enc_pad > 529u) ? ((uint32_t)enc_pad - 529u) : 0u;
                if (lead <= 0xFFFFu && tail <= 0xFFFFu && samples64 > (uint64_t)lead + (uint64_t)tail) {
                    out->lead_skip = (uint16_t)lead;
                    out->tail_trim = (uint16_t)tail;
                    samples64     -= (uint64_t)lead + (uint64_t)tail;
                }
            }
            out->declared_frames = total_frames;
            /* Only mark duration_exact = 1 when all frames to physical EOF were walked; for >64-frame streams
             * total_frames stays an advertised estimate until EOF verifies it (prevents premature cutoff). */
            out->duration_exact  = hit_eof ? 1u : 0u;
            if (samples64 > 0ull) {
                uint64_t avg_kbps = ((uint64_t)out->audio_bytes * 8ull * (uint64_t)sr) / (samples64 * 1000ull);
                if (avg_kbps >= 8ull && avg_kbps <= 640ull) {
                    out->bitrate_kbps = (uint16_t)avg_kbps;
                }
            }
        } else if (hit_eof) {
            samples64           = (uint64_t)n_walked * (uint64_t)spf;
            out->is_vbr         = same_br ? 0u : 1u;
            out->duration_exact = 1u;
            uint64_t avg_kbps   = ((uint64_t)out->audio_bytes * 8ull * (uint64_t)sr) / (samples64 * 1000ull);
            if (avg_kbps >= 8ull && avg_kbps <= 640ull) {
                out->bitrate_kbps = (uint16_t)avg_kbps;
            }
        } else if (!same_br) {
            /* Untagged VBR: estimate duration from 64-frame mean, explicitly marked non-exact */
            uint64_t est_frames = ((uint64_t)out->audio_bytes * (uint64_t)n_walked + (sum_bytes / 2ull)) / sum_bytes;
            if (est_frames == 0ull) {
                est_frames = (uint64_t)n_walked;
            }
            samples64           = est_frames * (uint64_t)spf;
            out->is_vbr         = 1u;
            out->duration_exact = 0u;
            uint64_t avg_kbps   = ((uint64_t)out->audio_bytes * 8ull * (uint64_t)sr) / (samples64 * 1000ull);
            if (avg_kbps >= 8ull && avg_kbps <= 640ull) {
                out->bitrate_kbps = (uint16_t)avg_kbps;
            }
        } else {
            /* 64-frame prefix had uniform bitrate, but stream continues beyond frame 64 without Xing/Info/VBRI */
            int base_fb = hdr_frame_bytes(first_hdr, 0);
            if (!padded_any && base_fb > 0) {
                uint64_t cbr_frames = (uint64_t)out->audio_bytes / (uint64_t)base_fb;
                samples64           = cbr_frames * (uint64_t)spf;
            } else {
                uint64_t slot_num   = (uint64_t)spf * (uint64_t)br_kbps * 125ull;
                uint64_t cbr_frames = ((uint64_t)out->audio_bytes * (uint64_t)sr + (slot_num / 2ull)) / slot_num;
                samples64           = cbr_frames * (uint64_t)spf;
            }
            out->duration_exact = 0u;
            out->is_vbr         = 0u;
        }
    }
    if (!out->has_toc) {
        out->toc_bytes = out->audio_bytes;
    }

    if (samples64 == 0ull || samples64 > (uint64_t)MP3_MAX_TOTAL_SAMPLES) {
        return -1;
    }
    out->total_samples = (uint32_t)samples64;
    uint64_t dur_ms    = (samples64 * 1000ull) / (uint64_t)sr;
    out->duration_ms   = (dur_ms > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)dur_ms;
    return 0;
}

static int mp3_validate_l12_frame_bits(const uint8_t *fh, uint32_t avail, uint32_t frame_len)
{
    uint32_t crc = HDR_IS_CRC(fh) ? 2u : 0u;
    if (frame_len < 4u + crc + 4u || avail < frame_len) {
        return 0;
    }
    mp3_bs_t bs;
    uint8_t total_bands  = 0u;
    uint8_t stereo_bands = 0u;
    uint8_t bitalloc[64];
    uint8_t scfcod[64];
    mp3_memset(bitalloc, 0u, sizeof(bitalloc));
    mp3_memset(scfcod, 0u, sizeof(scfcod));
    bs_init(&bs, fh + 4u + crc, (int)(frame_len - 4u - crc));
    L12_read_scale_info_ex(fh, &bs, &total_bands, &stereo_bands, bitalloc, scfcod, (float *)0);
    if (bs.pos > bs.limit) {
        return 0;
    }
    int layer      = (int)(4u - HDR_GET_LAYER(fh));
    int group_size = layer | 1;
    uint32_t group_bits = 0u;
    for (int i = 0; i < 2 * (int)total_bands; i++) {
        int ba = (int)bitalloc[i];
        if (layer == 1 && ba == 16) {
            /* Raw 4-bit allocation code 0xF is forbidden in ISO/IEC 11172-3 Layer I */
            return 0;
        }
        if (ba != 0) {
            if (ba < 17) {
                group_bits += (uint32_t)(ba * group_size);
            } else {
                unsigned mod = (2u << (uint32_t)(ba - 17)) + 1u;
                group_bits += (uint32_t)(mod + 2u - (mod >> 3));
            }
        }
    }
    /* Both Layer I (group_size = 1, 384 samples) and Layer II (group_size = 3, 1152 samples) decode 3 * 4 = 12 sample groups. */
    uint64_t total_sample_bits = (uint64_t)group_bits * 12ull;
    return ((uint64_t)(uint32_t)bs.pos + total_sample_bits <= (uint64_t)(uint32_t)bs.limit) ? 1 : 0;
}

static uint32_t mp3_l3_part2_bits(const uint8_t *hdr, const mp3_gr_info_t *gr, int ch)
{
    static const uint8_t g_scf_part[3][28] = {
        { 6,5,5, 5,6,5,5,5,6,5, 7,3,11,10,0,0, 7, 7, 7,0, 6, 6,6,3, 8, 8,5,0 },
        { 8,9,6,12,6,9,9,9,6,9,12,6,15,18,0,0, 6,15,12,0, 6,12,9,6, 6,18,9,0 },
        { 9,9,6,12,9,9,9,9,9,9,12,6,18,18,0,0,12,12,12,0,12, 9,9,6,15,12,9,0 }
    };
    const uint8_t *scf_count = g_scf_part[!!gr->n_short_sfb + !gr->n_long_sfb];
    uint8_t scf_size[4] = { 0u, 0u, 0u, 0u };
    int scfsi = (int)gr->scfsi;

    if (HDR_TEST_MPEG1(hdr)) {
        static const uint8_t g_scfc_dec[16] = { 0,1,2,3, 12,5,6,7, 9,10,11,13, 14,15,18,19 };
        int part = g_scfc_dec[gr->scalefac_compress & 15u];
        scf_size[1] = scf_size[0] = (uint8_t)(part >> 2);
        scf_size[3] = scf_size[2] = (uint8_t)(part & 3);
    } else {
        static const uint8_t g_mod[6 * 4] = { 5,5,4,4,5,5,4,1,4,3,1,1,5,6,6,1,4,4,4,1,4,3,1,1 };
        int k, modprod, ist = (HDR_IS_I_STEREO(hdr) && ch) ? 1 : 0;
        int sfc = (int)(gr->scalefac_compress >> ist);
        for (k = ist * 3 * 4; sfc >= 0; sfc -= modprod, k += 4) {
            modprod = 1;
            for (int i = 3; i >= 0; i--) {
                scf_size[i] = (uint8_t)(sfc / modprod % g_mod[k + i]);
                modprod *= g_mod[k + i];
            }
        }
        scf_count += k;
        scfsi = -16;
    }

    uint32_t part2 = 0u;
    for (int i = 0; i < 4 && scf_count[i]; i++, scfsi *= 2) {
        if (!(scfsi & 8)) {
            part2 += (uint32_t)scf_count[i] * (uint32_t)scf_size[i];
        }
    }
    return part2;
}

static int mp3_l3_validate_granule_bits(const uint8_t *hdr, const mp3_gr_info_t *gr,
                                        int ch, mp3_bs_t *bs, const uint8_t *bs_end_guard)
{
    int layer3gr_limit = bs->pos + (int)gr->part_23_length;
    if (layer3gr_limit > bs->limit) {
        return 0;
    }
    uint32_t part2_bits = mp3_l3_part2_bits(hdr, gr, ch);
    if (part2_bits > (uint32_t)gr->part_23_length) {
        return 0;
    }
    int bit_pos = bs->pos + (int)part2_bits;
    const uint8_t *gr_guard = bs->buf + ((layer3gr_limit + 7) >> 3);
    if (gr_guard > bs_end_guard) {
        gr_guard = bs_end_guard;
    }

    const uint8_t *bs_next_ptr = bs->buf + (bit_pos >> 3);
    uint32_t b0 = (bs_next_ptr + 0 < gr_guard) ? bs_next_ptr[0] : 0u;
    uint32_t b1 = (bs_next_ptr + 1 < gr_guard) ? bs_next_ptr[1] : 0u;
    uint32_t b2 = (bs_next_ptr + 2 < gr_guard) ? bs_next_ptr[2] : 0u;
    uint32_t b3 = (bs_next_ptr + 3 < gr_guard) ? bs_next_ptr[3] : 0u;
    uint32_t bs_cache = (((b0 * 256u + b1) * 256u + b2) * 256u + b3) << (uint32_t)(bit_pos & 7);
    int bs_sh = (bit_pos & 7) - 8;
    bs_next_ptr += 4;
    if (bs_next_ptr > gr_guard) {
        bs_next_ptr = gr_guard;
    }

#define V_PEEK(n)  (bs_cache >> (32u - (uint32_t)(n)))
#define V_FLUSH(n) do { uint32_t fn_ = (uint32_t)(n); bs_cache = (fn_ < 32u) ? (bs_cache << fn_) : 0u; bs_sh += (int)fn_; bit_pos += (int)fn_; } while (0)
#define V_CHECK    while (bs_sh >= 0) { uint32_t b_ = (bs_next_ptr < gr_guard) ? (uint32_t)(*bs_next_ptr++) : 0u; bs_cache |= (b_ << (uint32_t)bs_sh); bs_sh -= 8; }

    int big_val_cnt    = (int)gr->big_values;
    const uint8_t *sfb = gr->sfbtab;
    int ireg           = 0;
    while (big_val_cnt > 0 && ireg < 3 && sfb) {
        int tab_num = (int)(gr->table_select[ireg] & 31u);
        int sfb_cnt = (int)gr->region_count[ireg++];
        const int16_t *codebook = g_l3_huff_tabs + g_l3_tabindex[tab_num];
        int linbits = (int)g_l3_linbits[tab_num];
        int np = 0;
        do {
            np = (int)(*sfb++) / 2;
            if (!np) {
                big_val_cnt = 0;
                break;
            }
            int pairs = (big_val_cnt < np) ? big_val_cnt : np;
            if (tab_num != 0) {
                for (int p = 0; p < pairs; p++) {
                    if (bit_pos >= layer3gr_limit) {
                        return 0;
                    }
                    int w = 5;
                    int leaf = codebook[V_PEEK(w)];
                    while (leaf < 0) {
                        if (bit_pos + w >= layer3gr_limit) {
                            return 0;
                        }
                        V_FLUSH(w);
                        V_CHECK;
                        w = leaf & 7;
                        leaf = codebook[(int)V_PEEK(w) - (leaf >> 3)];
                    }
                    int hlen = leaf >> 8;
                    if (hlen <= 0 || bit_pos + hlen > layer3gr_limit) {
                        return 0;
                    }
                    V_FLUSH(hlen);
                    V_CHECK;
                    int l0 = leaf & 0x0F;
                    int l1 = (leaf >> 4) & 0x0F;
                    int n0 = (l0 == 15) ? (linbits + 1) : (l0 != 0);
                    int n1 = (l1 == 15) ? (linbits + 1) : (l1 != 0);
                    if (bit_pos + n0 + n1 > layer3gr_limit) {
                        return 0;
                    }
                    if (n0 > 0) {
                        V_FLUSH(n0);
                        V_CHECK;
                    }
                    if (n1 > 0) {
                        V_FLUSH(n1);
                        V_CHECK;
                    }
                }
            }
        } while (big_val_cnt > 0 && (big_val_cnt -= np) > 0 && --sfb_cnt >= 0);
    }
    if (big_val_cnt > 0) {
        return 0;
    }

    const uint8_t *cb_c1 = gr->count1_table ? g_l3_tab33 : g_l3_tab32;
    for (int line = (int)gr->big_values * 2; line < 576 && bit_pos < layer3gr_limit; line += 4) {
        int leaf = (int)cb_c1[V_PEEK(4)];
        if (!(leaf & 8)) {
            uint32_t cw  = (uint32_t)(leaf & 3);
            uint32_t idx = cw ? ((bs_cache << 4) >> (32u - cw)) : 0u;
            leaf = (int)cb_c1[(uint32_t)(leaf >> 3) + idx];
        }
        int hlen = leaf & 7;
        int s01  = ((leaf >> 7) & 1) + ((leaf >> 6) & 1);
        int s23  = (line + 2 < 576) ? (((leaf >> 5) & 1) + ((leaf >> 4) & 1)) : 0;
        if (bit_pos + hlen > layer3gr_limit) {
            int rem = layer3gr_limit - bit_pos;
            if (V_PEEK(rem) != ((1u << (uint32_t)rem) - 1u)) {
                return 0;
            }
            break;
        }
        if (bit_pos + hlen + s01 + s23 > layer3gr_limit) {
            return 0;
        }
        V_FLUSH(hlen + s01 + s23);
        V_CHECK;
    }

#undef V_PEEK
#undef V_FLUSH
#undef V_CHECK

    bs->pos = layer3gr_limit;
    return 1;
}

int mp3_validate_stream(mp3_read_fn_t read_cb, void *user, uint64_t file_size,
                        uint8_t *work_buf, uint32_t work_cap,
                        mp3_stream_info_t *out)
{
    enum { MAIN_BUF_BYTES = MP3_MAX_BITRESERVOIR + MP3_MAX_FRAME_PAYLOAD + 17 };
    _Static_assert(MP3_VALIDATE_WORK_MIN >= (uint32_t)MAIN_BUF_BYTES + 512u, "MP3_VALIDATE_WORK_MIN");
    if (!read_cb || !work_buf || work_cap < MP3_VALIDATE_WORK_MIN ||
        file_size < 24ull || file_size >= 0xFFFFFFFFull) {
        return -1;
    }
    uint64_t post_id3_pos = 0ull, post_tag_end = 0ull;
    if (mp3_locate_stream_bounds(read_cb, user, file_size, &post_id3_pos, &post_tag_end) != 0) {
        return -1;
    }
    mp3_stream_info_t tmp_info;
    mp3_stream_info_t *info = out ? out : &tmp_info;
    if (mp3_probe_stream(read_cb, user, file_size, work_buf, work_cap, info) != 0) {
        return -1;
    }

    uint64_t found_off = (uint64_t)info->audio_offset;
    if ((uint64_t)info->hdr_frame_bytes > found_off) {
        return -1;
    }
    found_off -= (uint64_t)info->hdr_frame_bytes;
    if (found_off < post_id3_pos || found_off - post_id3_pos > 4096ull ||
        (found_off > post_id3_pos && !mp3_is_all_zero_range(read_cb, user, post_id3_pos, found_off))) {
        return -1;
    }

    /* Partition caller-supplied work_buf into main_buf (2,128 B) + io_buf (>= 512 B) so zero large buffer sits on stack */
    uint8_t *main_buf          = work_buf;
    uint8_t *io_buf            = work_buf + MAIN_BUF_BYTES;
    uint32_t io_cap            = work_cap - (uint32_t)MAIN_BUF_BYTES;
    int      has_raw_decl_frames = 0;
    uint32_t raw_decl_frames     = 0u;
    if (info->layer == 3u) {
        /* Independently inspect Frame 0 at found_off regardless of whether lenient mp3_probe_stream skipped it
         * (hdr_frame_bytes > 0) or left hdr_frame_bytes == 0 on a metadata-only Xing/Info/VBRI stream. */
        uint8_t f0_hdr[4];
        uint32_t f0_hgot = 0u;
        if (post_tag_end - found_off < 4ull ||
            read_cb(user, found_off, f0_hdr, 4u, &f0_hgot) != 0 || f0_hgot != 4u ||
            !hdr_valid(f0_hdr)) {
            return -1;
        }
        int f0_len_i = hdr_frame_bytes(f0_hdr, 0);
        if (f0_len_i < 24 || (uint64_t)(uint32_t)f0_len_i > post_tag_end - found_off ||
            (uint32_t)f0_len_i > (uint32_t)MAIN_BUF_BYTES) {
            return -1;
        }
        uint32_t hlen = (uint32_t)f0_len_i;
        uint32_t hgot = 0u;
        if (read_cb(user, found_off, main_buf, hlen, &hgot) != 0 || hgot != hlen) {
            return -1;
        }
        uint32_t h_crc  = HDR_IS_CRC(main_buf) ? 2u : 0u;
        uint32_t h_side = HDR_TEST_MPEG1(main_buf)
                        ? ((info->channels == 1u) ? 17u : 32u)
                        : ((info->channels == 1u) ? 9u  : 17u);
        uint32_t xoff   = 4u + h_crc + h_side;
        uint32_t voff   = 4u + h_crc + 32u;
        int      is_meta_frame0     = 0;
        int      has_raw_decl_bytes = 0;
        uint32_t raw_decl_bytes     = 0u;
        if (xoff + 8u <= hgot && (mp3_memeq(&main_buf[xoff], "Xing", 4u) || mp3_memeq(&main_buf[xoff], "Info", 4u))) {
            is_meta_frame0  = 1;
            uint32_t xflags = rd_be32(&main_buf[xoff + 4u]);
            uint32_t xp     = xoff + 8u;
            if (xflags & 0x01u) {
                if (xp + 4u > hgot) {
                    return -1;
                }
                has_raw_decl_frames = 1;
                raw_decl_frames     = rd_be32(&main_buf[xp]);
                xp += 4u;
            }
            if (xflags & 0x02u) {
                if (xp + 4u > hgot) {
                    return -1;
                }
                has_raw_decl_bytes = 1;
                raw_decl_bytes     = rd_be32(&main_buf[xp]);
            }
        } else if (voff + 26u <= hgot && mp3_memeq(&main_buf[voff], "VBRI", 4u) &&
                   rd_be16(&main_buf[voff + 4u]) == 1u) {
            is_meta_frame0      = 1;
            has_raw_decl_bytes  = 1;
            raw_decl_bytes      = rd_be32(&main_buf[voff + 10u]);
            has_raw_decl_frames = 1;
            raw_decl_frames     = rd_be32(&main_buf[voff + 14u]);
        }
        if (is_meta_frame0 && info->hdr_frame_bytes == 0u) {
            /* Metadata-only Xing/Info/VBRI stream with zero following playable audio frames */
            return -1;
        }
        if (has_raw_decl_bytes && raw_decl_bytes > 0u) {
            uint64_t phys_span = post_tag_end - found_off;
            if ((uint64_t)raw_decl_bytes <= (uint64_t)hlen ||
                (uint64_t)raw_decl_bytes > phys_span ||
                phys_span - (uint64_t)raw_decl_bytes > 4096ull ||
                ((uint64_t)raw_decl_bytes < phys_span &&
                 !mp3_is_all_zero_range(read_cb, user, found_off + (uint64_t)raw_decl_bytes, post_tag_end))) {
                return -1;
            }
        }
    }

    /* Walk the un-trimmed physical post-tag extent [audio_offset .. post_tag_end), rejecting partial frames,
     * non-zero trailing garbage, cut/underflowing bit-reservoir references, and corrupt Huffman/subband payloads. */
    uint64_t audio_start   = (uint64_t)info->audio_offset;
    uint64_t audio_end     = post_tag_end;
    if (audio_start >= audio_end) {
        return -1;
    }
    uint64_t cur           = audio_start;
    uint64_t walked_frames = 0ull;
    uint64_t buf_base      = 0ull;
    uint32_t buf_len       = 0u;
    uint8_t  first_br_same = 1u;
    uint32_t avail_reserv  = 0u;
    uint32_t max_reserv    = HDR_TEST_MPEG1(info->mpeg_hdr) ? 511u : 255u;

    while (cur < audio_end) {
        uint64_t rem_stream = audio_end - cur;
        if (rem_stream < 4ull) {
            if (!mp3_is_all_zero_range(read_cb, user, cur, audio_end)) {
                return -1;
            }
            break;
        }
        uint32_t need_min = (uint32_t)MP3_MIN(40ull, rem_stream);
        if (buf_len == 0u || cur < buf_base || cur + (uint64_t)need_min > buf_base + (uint64_t)buf_len) {
            uint32_t want = (uint32_t)MP3_MIN((uint64_t)io_cap, rem_stream);
            if (read_cb(user, cur, io_buf, want, &buf_len) != 0 || buf_len < need_min) {
                return -1;
            }
            buf_base = cur;
        }
        const uint8_t *fh = &io_buf[cur - buf_base];
        uint32_t avail    = buf_len - (uint32_t)(cur - buf_base);
        if (hdr_is_null(fh)) {
            if (rem_stream > 4096ull || !mp3_is_all_zero_range(read_cb, user, cur, audio_end)) {
                return -1;
            }
            break;
        }
        if (!mp3_hdr_same_format(info->mpeg_hdr, fh)) {
            return -1;
        }
        int flen = mp3_hdr_frame_total_bytes(fh);
        if (flen < 24 || (uint64_t)flen > rem_stream) {
            return -1;
        }
        uint8_t fhdr[4];
        mp3_memcpy(fhdr, fh, 4u);
        if (info->layer == 3u) {
            uint32_t crc  = HDR_IS_CRC(fhdr) ? 2u : 0u;
            uint32_t side = HDR_TEST_MPEG1(fhdr)
                          ? ((info->channels == 1u) ? 17u : 32u)
                          : ((info->channels == 1u) ? 9u  : 17u);
            uint32_t ovh  = 4u + crc + side;
            if ((uint32_t)flen < ovh || avail < ovh) {
                return -1;
            }
            uint32_t fmain = (uint32_t)flen - ovh;
            if (fmain > (uint32_t)MP3_MAX_FRAME_PAYLOAD) {
                return -1;
            }
            mp3_bs_t bs;
            mp3_gr_info_t gr[4];
            mp3_memset(gr, 0u, sizeof(gr));
            bs_init(&bs, fh + 4u + crc, (int)((uint32_t)flen - 4u - crc));
            int mdb = L3_read_side_info(&bs, gr, fhdr);
            if (mdb < 0 || bs.pos > (int)(side * 8u) || (uint32_t)mdb > avail_reserv) {
                return -1;
            }
            if ((uint32_t)mdb > 0u && (uint32_t)mdb < avail_reserv) {
                mp3_memmove(main_buf, main_buf + (avail_reserv - (uint32_t)mdb), (size_t)mdb);
            }
            if (fmain > 0u) {
                if (avail >= (uint32_t)flen) {
                    mp3_memcpy(main_buf + (uint32_t)mdb, fh + ovh, (size_t)fmain);
                } else {
                    uint32_t mgot = 0u;
                    if (read_cb(user, cur + (uint64_t)ovh, main_buf + (uint32_t)mdb, fmain, &mgot) != 0 ||
                        mgot != fmain) {
                        return -1;
                    }
                }
            }
            uint32_t total_main_b = (uint32_t)mdb + fmain;
            mp3_memset(main_buf + total_main_b, 0u, 16u);
            mp3_bs_t mbs;
            bs_init(&mbs, main_buf, (int)total_main_b);
            const uint8_t *end_guard = main_buf + total_main_b + 16u;
            uint32_t ngr = HDR_TEST_MPEG1(fhdr) ? 2u : 1u;
            uint32_t p23 = 0u;
            for (uint32_t g = 0u; g < ngr * (uint32_t)info->channels; g++) {
                p23 += (uint32_t)gr[g].part_23_length;
                if (p23 > total_main_b * 8u ||
                    !mp3_l3_validate_granule_bits(fhdr, &gr[g], (int)(g % (uint32_t)info->channels),
                                                  &mbs, end_guard)) {
                    return -1;
                }
            }
            uint32_t used_b     = (p23 + 7u) / 8u;
            uint32_t rem_b      = total_main_b - used_b;
            uint32_t new_reserv = (rem_b > max_reserv) ? max_reserv : rem_b;
            if (new_reserv > 0u) {
                mp3_memmove(main_buf, main_buf + (total_main_b - new_reserv), (size_t)new_reserv);
            }
            avail_reserv = new_reserv;
        } else {
            const uint8_t *l12_ptr = fh;
            uint32_t l12_avail     = avail;
            if (l12_avail < (uint32_t)flen) {
                if ((uint32_t)flen <= io_cap) {
                    uint32_t want = (uint32_t)MP3_MIN((uint64_t)io_cap, rem_stream);
                    if (read_cb(user, cur, io_buf, want, &buf_len) != 0 || buf_len < (uint32_t)flen) {
                        return -1;
                    }
                    buf_base  = cur;
                    l12_ptr   = io_buf;
                    l12_avail = buf_len;
                } else if ((uint32_t)flen <= (uint32_t)MAIN_BUF_BYTES) {
                    uint32_t lgot = 0u;
                    if (read_cb(user, cur, main_buf, (uint32_t)flen, &lgot) != 0 || lgot != (uint32_t)flen) {
                        return -1;
                    }
                    l12_ptr   = main_buf;
                    l12_avail = lgot;
                } else {
                    return -1;
                }
            }
            if (!mp3_validate_l12_frame_bits(l12_ptr, l12_avail, (uint32_t)flen)) {
                return -1;
            }
        }
        if ((uint16_t)hdr_bitrate_kbps(fhdr) != info->bitrate_kbps) {
            first_br_same = 0u;
        }
        cur += (uint64_t)flen;
        walked_frames++;
    }

    uint32_t verified_audio_bytes = (uint32_t)(cur - audio_start);
    if (walked_frames == 0ull || verified_audio_bytes < 24u) {
        return -1;
    }
    if ((has_raw_decl_frames && (raw_decl_frames == 0u || walked_frames != (uint64_t)raw_decl_frames)) ||
        (info->declared_frames > 0u && walked_frames != (uint64_t)info->declared_frames)) {
        return -1;
    }
    uint64_t raw_samples = walked_frames * (uint64_t)info->samples_per_frame;
    uint64_t trim_total  = (uint64_t)info->lead_skip + (uint64_t)info->tail_trim;
    if (raw_samples <= trim_total) {
        return -1;
    }
    uint64_t net_samples = raw_samples - trim_total;
    if (net_samples == 0ull || net_samples > (uint64_t)MP3_MAX_TOTAL_SAMPLES) {
        return -1;
    }
    if (!first_br_same) {
        info->is_vbr = 1u;
    }
    info->audio_bytes = verified_audio_bytes;
    if (!info->has_toc) {
        info->toc_bytes = verified_audio_bytes;
    }
    info->total_samples  = (uint32_t)net_samples;
    info->duration_exact = 1u;
    uint64_t dur_ms      = (net_samples * 1000ull) / (uint64_t)info->sample_rate;
    info->duration_ms    = (dur_ms > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)dur_ms;
    return 0;
}

uint32_t mp3_seek_byte_offset(const mp3_stream_info_t *info, uint32_t target_sample)
{
    if (!info || info->total_samples == 0u || info->audio_bytes == 0u || target_sample == 0u) {
        return 0u;
    }
    if (target_sample >= info->total_samples) {
        return info->audio_bytes;
    }
    if (info->has_toc && info->toc_bytes > (uint32_t)info->hdr_frame_bytes) {
        /* Xing / VBRI TOC: 100 entries in [0..255] mapping 0%..99% of duration to byte/256 fraction
         * of toc_bytes (measured from the metadata frame origin, before skipping hdr_frame_bytes). */
        uint64_t pct_q16 = ((uint64_t)target_sample * 100ull * 65536ull) / (uint64_t)info->total_samples;
        uint32_t idx     = (uint32_t)(pct_q16 >> 16);
        uint32_t frac    = (uint32_t)(pct_q16 & 0xFFFFull);
        if (idx >= 100u) {
            idx  = 99u;
            frac = 65535u;
        }
        uint32_t fa = (uint32_t)info->toc[idx];
        uint32_t fb = (idx + 1u < 100u) ? (uint32_t)info->toc[idx + 1u] : 256u;
        if (fb < fa) {
            fb = fa;
        }
        uint64_t f_q16   = ((uint64_t)fa << 16) + (uint64_t)(fb - fa) * (uint64_t)frac;
        uint64_t raw_off = ((uint64_t)info->toc_bytes * f_q16) >> 24;
        uint64_t off     = (raw_off > (uint64_t)info->hdr_frame_bytes)
                         ? (raw_off - (uint64_t)info->hdr_frame_bytes)
                         : 0ull;
        return (off >= (uint64_t)info->audio_bytes) ? (info->audio_bytes - 1u) : (uint32_t)off;
    }
    uint64_t off = ((uint64_t)target_sample * (uint64_t)info->audio_bytes) / (uint64_t)info->total_samples;
    return (off >= (uint64_t)info->audio_bytes) ? (info->audio_bytes - 1u) : (uint32_t)off;
}
