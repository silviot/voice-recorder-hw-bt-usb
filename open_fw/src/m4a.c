/*
 * Smartlink SL6801 OpenFW Freestanding ISO-BMFF (.m4a/.m4b) Streaming Demuxer
 * & MPEG-4 AAC-LC (AudioObjectType 2) Decoder
 *
 * Cleanroom freestanding implementation incorporating 0BSD (BSD Zero Clause)
 * AAC-LC tables and fast IMDCT butterfly stages from John Regan's miniaac
 * (https://buffering.party/software/miniaac/).
 *
 * SPDX-License-Identifier: MIT
 */
#include "openfw_m4a.h"
#include "openfw_codec_sram.h"

/* Only decode-time code and tables may use the overlay. Probing a stream
 * (including its ASC bit reader) must work with either codec resident. */
#if OPENFW_CODEC_SRAM
#define M4A_HOT   __attribute__((section(".aac_fast.text"), noinline))
#define M4A_TABLE __attribute__((section(".aac_fast.rodata")))
#else
#define M4A_HOT
#define M4A_TABLE
#endif
#include "m4a_tables.h"

/* =========================================================================
 * Freestanding Memory & IEEE-754 Float Helpers (Zero libc / libm dependency)
 * ========================================================================= */

static void m4a_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

static void m4a_copy(void *dst, const void *src, size_t n)
{
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; i++) {
        d[i] = s[i];
    }
}

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint64_t rd_be64(const uint8_t *p)
{
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

#define M4A_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))

static inline float m4a_u32_to_f32(uint32_t u)
{
    union {
        uint32_t u;
        float    f;
    } conv;
    conv.u = u;
    return conv.f;
}

static inline uint32_t m4a_f32_to_u32(float f)
{
    union {
        uint32_t u;
        float    f;
    } conv;
    conv.f = f;
    return conv.u;
}

/* Compute 2^(x / 4.0) accurately across all signed integer exponents without UB. */
static float m4a_pow2_q4(int32_t x)
{
    static const float k_frac[4] = {
        1.000000000f, /* 2^(0/4) */
        1.189207115f, /* 2^(1/4) */
        1.414213562f, /* 2^(2/4) */
        1.681792831f, /* 2^(3/4) */
    };
    int32_t q = (x >= 0) ? (x >> 2) : -(((-x) + 3) >> 2);
    int32_t r = x - (q * 4);
    int32_t e = 127 + q;
    if (e <= 0) {
        return 0.0f;
    }
    if (e >= 255) {
        e = 254;
    }
    uint32_t bits = (uint32_t)e << 23;
    return m4a_u32_to_f32(bits) * k_frac[r & 3];
}

/* Compute |v|^(4/3) for 0 <= v <= 8191 (<= 2 ULP float32 accuracy, 1 KiB table). */
static inline float m4a_iq_pow43(uint32_t v)
{
    if (v < 256u) {
        return k_m4a_iq_small[v];
    }
    float    fv   = (float)v;
    uint32_t seed = (m4a_f32_to_u32(fv) / 3u) + 0x2A5137A0u;
    float    t    = m4a_u32_to_f32(seed);
    /* 3 Newton-Raphson iterations for v^(1/3) */
    t = 0.333333343f * (2.0f * t + fv / (t * t));
    t = 0.333333343f * (2.0f * t + fv / (t * t));
    t = 0.333333343f * (2.0f * t + fv / (t * t));
    return fv * t;
}

static float m4a_inv_sqrt(float x)
{
    if (x <= 0.0f) {
        return 0.0f;
    }
    uint32_t i = 0x5F3759DFu - (m4a_f32_to_u32(x) >> 1);
    float    y = m4a_u32_to_f32(i);
    y = y * (1.5f - 0.5f * x * y * y);
    y = y * (1.5f - 0.5f * x * y * y);
    return y;
}

static inline int16_t m4a_clamp_s16(float x)
{
#if defined(__arm__) && defined(__ARM_FEATURE_DSP) && defined(__ARM_FP)
    /* VCVT to signed integer truncates with saturation even for a
     * malformed stream outside int32 range. SSAT clips to the PCM rails.
     * Bias by copysign(0.5, x) for the same tie rule as the portable path. */
    float rounded, half = __builtin_copysignf(0.5f, x);
    __asm__("vcvt.s32.f32 %0, %1" : "=t"(rounded) : "t"(x + half));
    return (int16_t)__builtin_arm_ssat((int32_t)m4a_f32_to_u32(rounded), 16);
#else
    if (x >= 32767.0f) {
        return 32767;
    }
    if (x <= -32768.0f) {
        return -32768;
    }
    return (int16_t)((x >= 0.0f) ? (x + 0.5f) : (x - 0.5f));
#endif
}

/* =========================================================================
 * Bitstream Reader (Bounds-checked, zero-padded lookahead)
 * ========================================================================= */

typedef struct {
    const uint8_t *buf;
    uint32_t       bit_pos;
    uint32_t       total_bits;
} m4a_bs_t;

static inline void bs_init(m4a_bs_t *bs, const uint8_t *buf, uint32_t byte_len)
{
    bs->buf        = buf;
    bs->bit_pos    = 0u;
    bs->total_bits = byte_len * 8u;
}

static inline int bs_has(const m4a_bs_t *bs, uint32_t nbits)
{
    return (nbits <= bs->total_bits && bs->bit_pos <= bs->total_bits - nbits) ? 1 : 0;
}

/* A 32-bit window covers the largest field (24 bits) at any bit offset.
 * Read bytes only within the AU. Huffman lookahead pads the last 1-3 bytes
 * with zeros and the decoder checks the actual code length before consuming. */
static inline uint32_t bs_peek(const m4a_bs_t *bs, uint32_t nbits)
{
    uint32_t byte_idx = bs->bit_pos >> 3;
    uint32_t byte_end = bs->total_bits >> 3;
    uint32_t acc = 0u;
    if (byte_idx + 4u <= byte_end) {
        acc = rd_be32(bs->buf + byte_idx);
    } else {
        for (uint32_t k = 0u; byte_idx + k < byte_end; k++) {
            acc |= (uint32_t)bs->buf[byte_idx + k] << (24u - 8u * k);
        }
    }
    return (acc << (bs->bit_pos & 7u)) >> (32u - nbits);
}

/* Read 1..24 bits. Skip longer variable-length fields by advancing bit_pos. */
static inline uint32_t bs_read(m4a_bs_t *bs, uint32_t nbits)
{
    uint32_t value = bs_peek(bs, nbits);
    bs->bit_pos += nbits;
    return value;
}

static inline void bs_byte_align(m4a_bs_t *bs)
{
    uint32_t rem = bs->bit_pos & 7u;
    if (rem != 0u) {
        bs->bit_pos += (8u - rem);
        if (bs->bit_pos > bs->total_bits) {
            bs->bit_pos = bs->total_bits;
        }
    }
}

/* =========================================================================
 * Program Config Element (PCE) & AudioSpecificConfig Parser
 * ========================================================================= */

static int m4a_skip_or_parse_pce(m4a_bs_t *bs, uint8_t *out_sr_idx, uint8_t *out_channels)
{
    if (!bs_has(bs, 4u + 2u + 4u + 4u + 4u + 4u + 2u + 3u + 4u + 1u)) {
        return -1;
    }
    (void)bs_read(bs, 4u); /* element_instance_tag */
    uint32_t obj_type = bs_read(bs, 2u); /* 1 = AAC-LC in PCE (0=Main, 1=LC, 2=SSR, 3=LTP) */
    uint32_t sr_idx   = bs_read(bs, 4u);
    uint32_t n_front  = bs_read(bs, 4u);
    uint32_t n_side   = bs_read(bs, 4u);
    uint32_t n_back   = bs_read(bs, 4u);
    uint32_t n_lfe    = bs_read(bs, 2u);
    uint32_t n_assoc  = bs_read(bs, 3u);
    uint32_t n_cc     = bs_read(bs, 4u);

    if (bs_read(bs, 1u)) { /* mono_mixdown_present */
        if (!bs_has(bs, 4u)) return -1;
        (void)bs_read(bs, 4u);
    }
    if (bs_read(bs, 1u)) { /* stereo_mixdown_present */
        if (!bs_has(bs, 4u)) return -1;
        (void)bs_read(bs, 4u);
    }
    if (bs_read(bs, 1u)) { /* matrix_mixdown_idx_present */
        if (!bs_has(bs, 3u)) return -1;
        (void)bs_read(bs, 3u);
    }

    uint32_t ch_total = 0u;
    for (uint32_t i = 0u; i < n_front; i++) {
        if (!bs_has(bs, 5u)) return -1;
        uint32_t is_cpe = bs_read(bs, 1u);
        (void)bs_read(bs, 4u);
        ch_total += is_cpe ? 2u : 1u;
    }
    for (uint32_t i = 0u; i < n_side; i++) {
        if (!bs_has(bs, 5u)) return -1;
        uint32_t is_cpe = bs_read(bs, 1u);
        (void)bs_read(bs, 4u);
        ch_total += is_cpe ? 2u : 1u;
    }
    for (uint32_t i = 0u; i < n_back; i++) {
        if (!bs_has(bs, 5u)) return -1;
        uint32_t is_cpe = bs_read(bs, 1u);
        (void)bs_read(bs, 4u);
        ch_total += is_cpe ? 2u : 1u;
    }
    uint32_t skip_bits = n_lfe * 4u + n_assoc * 4u + n_cc * 5u;
    if (!bs_has(bs, skip_bits)) {
        return -1;
    }
    bs->bit_pos += skip_bits;
    bs_byte_align(bs);
    if (!bs_has(bs, 8u)) {
        return -1;
    }
    uint32_t comment_bytes = bs_read(bs, 8u);
    if (!bs_has(bs, comment_bytes * 8u)) {
        return -1;
    }
    bs->bit_pos += comment_bytes * 8u;

    if (out_sr_idx) {
        if (obj_type != 1u) {
            return -1;
        }
        *out_sr_idx = (uint8_t)sr_idx;
    }
    if (out_channels) {
        if (ch_total == 0u || ch_total > 2u) {
            return -1;
        }
        *out_channels = (uint8_t)ch_total;
    }
    return 0;
}

static int m4a_map_explicit_sr(uint32_t hz, uint8_t *out_idx)
{
    for (uint8_t i = 3u; i <= 11u; i++) {
        if (k_m4a_sample_rates[i] == hz) {
            *out_idx = i;
            return 0;
        }
    }
    return -1;
}

static uint32_t m4a_read_aot(m4a_bs_t *bs, int *ok)
{
    if (!bs_has(bs, 5u)) {
        *ok = 0;
        return 0u;
    }
    uint32_t aot = bs_read(bs, 5u);
    if (aot == 31u) {
        if (!bs_has(bs, 6u)) {
            *ok = 0;
            return 0u;
        }
        aot = 32u + bs_read(bs, 6u);
    }
    return aot;
}

static int m4a_parse_asc(const uint8_t *asc, uint32_t asc_len,
                         uint8_t *out_aot, uint8_t *out_sr_idx,
                         uint8_t *out_ch_cfg, uint16_t *out_channels,
                         uint32_t *out_sample_rate, uint32_t *out_sbr_rate)
{
    if (!asc || asc_len < 2u) {
        return -1;
    }
    m4a_bs_t bs;
    bs_init(&bs, asc, asc_len);
    int ok = 1;
    uint32_t aot = m4a_read_aot(&bs, &ok);
    if (!ok || !bs_has(&bs, 8u)) {
        return -1;
    }
    uint8_t sr_idx = (uint8_t)bs_read(&bs, 4u);
    if (sr_idx == 15u) {
        if (!bs_has(&bs, 28u)) return -1;
        uint32_t explicit_hz = bs_read(&bs, 24u);
        if (m4a_map_explicit_sr(explicit_hz, &sr_idx) != 0) {
            return -1;
        }
    }
    uint8_t  ch_cfg   = (uint8_t)bs_read(&bs, 4u);
    uint32_t sbr_rate = 0u;

    /* Explicit SBR (5) or PS (29): core AAC-LC rate/AOT follows extension rate */
    if (aot == 5u || aot == 29u) {
        uint8_t orig_aot = (uint8_t)aot;
        if (!bs_has(&bs, 4u)) return -1;
        uint8_t ext_sr = (uint8_t)bs_read(&bs, 4u);
        if (ext_sr == 15u) {
            if (!bs_has(&bs, 24u)) return -1;
            sbr_rate = bs_read(&bs, 24u);
        } else if (ext_sr < 13u) {
            sbr_rate = k_m4a_sample_rates[ext_sr];
        }
        aot = m4a_read_aot(&bs, &ok);
        if (!ok) return -1;
        if (orig_aot == 29u && ch_cfg == 1u) {
            /* Parametric Stereo wraps mono/stereo core; core decodes cleanly */
        }
        if (aot == 22u) {
            if (!bs_has(&bs, 4u)) return -1;
            (void)bs_read(&bs, 4u);
        }
    }

    if (aot != 2u) { /* Strictly MPEG-4 AAC-LC core */
        return -1;
    }
    if (sr_idx < 3u || sr_idx > 11u) { /* 8000..48000 Hz supported by DAC & BT A2DP */
        return -1;
    }

    /* GASpecificConfig */
    if (!bs_has(&bs, 3u)) {
        return -1;
    }
    uint32_t frame_len_flag = bs_read(&bs, 1u);
    uint32_t dep_core       = bs_read(&bs, 1u);
    if (frame_len_flag != 0u) { /* 960-sample frame variant unsupported */
        return -1;
    }
    if (dep_core != 0u && bs_has(&bs, 14u)) {
        (void)bs_read(&bs, 14u);
    }
    uint32_t ext_flag = bs_has(&bs, 1u) ? bs_read(&bs, 1u) : 0u;
    (void)ext_flag;

    uint16_t channels = 0u;
    if (ch_cfg == 1u || ch_cfg == 2u) {
        channels = ch_cfg;
    } else if (ch_cfg == 0u) {
        uint8_t pce_sr = 0u, pce_ch = 0u;
        if (m4a_skip_or_parse_pce(&bs, &pce_sr, &pce_ch) != 0) {
            return -1;
        }
        if (pce_sr < 3u || pce_sr > 11u) {
            return -1;
        }
        sr_idx   = pce_sr;
        channels = pce_ch;
    } else {
        return -1; /* Multi-channel > 2.0 unsupported */
    }

    /* Optional backward-compatible SBR syncExtensionType (0x2B7) after GASpecificConfig/PCE */
    if (sbr_rate == 0u && ext_flag == 0u && bs_has(&bs, 16u)) {
        uint32_t sync_ext = bs_read(&bs, 11u);
        if (sync_ext == 0x2B7u) {
            int ext_ok = 1;
            uint32_t ext_aot = m4a_read_aot(&bs, &ext_ok);
            if (ext_ok && (ext_aot == 5u || ext_aot == 29u) && bs_has(&bs, 1u)) {
                uint32_t sbr_present = bs_read(&bs, 1u);
                if (sbr_present != 0u && bs_has(&bs, 4u)) {
                    uint8_t ext_sr = (uint8_t)bs_read(&bs, 4u);
                    if (ext_sr == 15u) {
                        if (bs_has(&bs, 24u)) {
                            sbr_rate = bs_read(&bs, 24u);
                        }
                    } else if (ext_sr < 13u) {
                        sbr_rate = k_m4a_sample_rates[ext_sr];
                    }
                }
            }
        }
    }

    *out_aot         = 2u;
    *out_sr_idx      = sr_idx;
    *out_ch_cfg      = ch_cfg;
    *out_channels    = channels;
    *out_sample_rate = k_m4a_sample_rates[sr_idx];
    if (out_sbr_rate) {
        *out_sbr_rate = sbr_rate;
    }
    return 0;
}

/* =========================================================================
 * Streaming ISO-BMFF (.m4a / .m4b) Container Prober & Demuxer
 * ========================================================================= */

static int m4a_read_exact(m4a_read_fn_t read_cb, void *user, uint64_t off, uint8_t *dst, uint32_t len)
{
    uint32_t got = 0u;
    if (read_cb(user, off, dst, len, &got) != 0 || got != len) {
        return -1;
    }
    return 0;
}

static int mp4_next_box(m4a_read_fn_t read_cb, void *user, uint64_t pos, uint64_t limit,
                        uint32_t *out_type, uint64_t *out_pay_start, uint64_t *out_box_end)
{
    if (pos + 8ull > limit) {
        return -1;
    }
    uint8_t  hdr[16];
    uint32_t want = ((limit - pos) >= 16ull) ? 16u : 8u;
    uint32_t got  = 0u;
    if (read_cb(user, pos, hdr, want, &got) != 0 || got < 8u) {
        return -1;
    }
    uint32_t sz32 = rd_be32(hdr);
    uint32_t type = rd_be32(hdr + 4);
    uint64_t bsz  = 0ull;
    uint64_t hlen = 8ull;
    if (sz32 == 1u) {
        if (got < 16u) {
            return -1;
        }
        bsz  = rd_be64(hdr + 8);
        hlen = 16ull;
    } else if (sz32 == 0u) {
        bsz = limit - pos;
    } else {
        bsz = (uint64_t)sz32;
    }
    if (bsz < hlen || bsz > (limit - pos)) {
        return -1;
    }
    *out_type      = type;
    *out_pay_start = pos + hlen;
    *out_box_end   = pos + bsz;
    return 0;
}

static int m4a_is_top_level_fourcc(uint32_t t)
{
    switch (t) {
    case M4A_FOURCC('f', 't', 'y', 'p'):
    case M4A_FOURCC('s', 't', 'y', 'p'):
    case M4A_FOURCC('m', 'o', 'o', 'v'):
    case M4A_FOURCC('m', 'd', 'a', 't'):
    case M4A_FOURCC('f', 'r', 'e', 'e'):
    case M4A_FOURCC('s', 'k', 'i', 'p'):
    case M4A_FOURCC('w', 'i', 'd', 'e'):
    case M4A_FOURCC('p', 'n', 'o', 't'):
    case M4A_FOURCC('u', 'd', 't', 'a'):
    case M4A_FOURCC('m', 'e', 't', 'a'):
    case M4A_FOURCC('u', 'u', 'i', 'd'):
        return 1;
    default:
        return 0;
    }
}

static uint32_t m4a_read_descr_len(const uint8_t *buf, uint32_t end, uint32_t *io_pos)
{
    uint32_t val = 0u;
    uint32_t p   = *io_pos;
    for (unsigned i = 0u; i < 4u && p < end; i++) {
        uint8_t b = buf[p++];
        val = (val << 7) | (uint32_t)(b & 0x7Fu);
        if ((b & 0x80u) == 0u) {
            break;
        }
    }
    *io_pos = p;
    return val;
}

static int m4a_parse_esds_box(const uint8_t *buf, uint32_t len,
                              m4a_stream_info_t *out, uint32_t *out_sbr_rate)
{
    if (len < 6u) {
        return -1;
    }
    uint32_t p = 4u; /* FullBox version + flags */
    while (p < len) {
        uint8_t  tag  = buf[p++];
        uint32_t dlen = m4a_read_descr_len(buf, len, &p);
        uint32_t dend = (dlen <= len - p) ? (p + dlen) : len;
        if (tag == 0x03u) { /* ES_Descriptor */
            if (p + 3u > dend) return -1;
            uint8_t flags = buf[p + 2u];
            uint32_t q = p + 3u;
            if (flags & 0x80u) q += 2u;
            if ((flags & 0x40u) && q < dend) q += 1u + (uint32_t)buf[q];
            if (flags & 0x20u) q += 2u;
            if (q > dend) return -1;
            p = q;
            continue;
        } else if (tag == 0x04u) { /* DecoderConfigDescriptor */
            if (p + 13u > dend) return -1;
            uint8_t oti = buf[p];
            /* 0x40 = MPEG-4 Audio, 0x67 = MPEG-2 AAC-LC */
            if (oti != 0x40u && oti != 0x67u) {
                return -1;
            }
            p += 13u;
            continue;
        } else if (tag == 0x05u) { /* DecoderSpecificInfo (AudioSpecificConfig) */
            uint32_t asc_len = dend - p;
            if (asc_len < 2u) return -1;
            uint8_t  aot = 0u, sr_idx = 0u, ch_cfg = 0u;
            uint16_t channels = 0u;
            uint32_t sr = 0u, sbr_sr = 0u;
            if (m4a_parse_asc(buf + p, asc_len, &aot, &sr_idx, &ch_cfg, &channels, &sr, &sbr_sr) != 0) {
                return -1;
            }
            uint32_t copy_n = (asc_len > sizeof(out->asc)) ? (uint32_t)sizeof(out->asc) : asc_len;
            m4a_copy(out->asc, buf + p, copy_n);
            out->asc_len     = (uint8_t)copy_n;
            out->aot         = aot;
            out->sr_idx      = sr_idx;
            out->ch_cfg      = ch_cfg;
            out->channels    = channels;
            out->sample_rate = sr;
            if (out_sbr_rate) {
                *out_sbr_rate = sbr_sr;
            }
            return 0;
        }
        p = dend;
    }
    return -1;
}

static int m4a_parse_stsd(m4a_read_fn_t read_cb, void *user, uint64_t pay_start, uint64_t pay_end,
                          uint8_t *scratch, uint32_t scratch_cap,
                          uint32_t *out_entry_fourcc, m4a_stream_info_t *info_out,
                          uint32_t *out_sbr_rate)
{
    if (pay_end - pay_start < 16ull) {
        return -1;
    }
    uint8_t hdr[16];
    if (m4a_read_exact(read_cb, user, pay_start, hdr, 16u) != 0) {
        return -1;
    }
    uint32_t cnt = rd_be32(hdr + 4);
    if (cnt == 0u) {
        return -1;
    }
    uint64_t epos = pay_start + 8ull;
    for (uint32_t i = 0u; i < cnt && i < 4u && epos + 8ull <= pay_end; i++) {
        uint8_t eh[36];
        uint32_t rlen = ((pay_end - epos) >= 36ull) ? 36u : (uint32_t)(pay_end - epos);
        if (m4a_read_exact(read_cb, user, epos, eh, rlen) != 0 || rlen < 8u) {
            return -1;
        }
        uint32_t esz   = rd_be32(eh);
        uint32_t etype = rd_be32(eh + 4);
        if (esz < 8u || (uint64_t)esz > (pay_end - epos)) {
            return -1;
        }
        if (i == 0u && out_entry_fourcc) {
            *out_entry_fourcc = etype;
        }
        if (etype == M4A_FOURCC('m', 'p', '4', 'a') && info_out && rlen >= 36u) {
            uint16_t qt_ver  = rd_be16(eh + 16);
            uint32_t sub_off = (qt_ver == 0u) ? 36u : ((qt_ver == 1u) ? 52u : ((qt_ver == 2u) ? 72u : 36u));
            uint64_t end_ent = epos + (uint64_t)esz;
            uint64_t q       = epos + (uint64_t)sub_off;
            for (unsigned sb = 0u; sb < 16u && q + 8ull <= end_ent; sb++) {
                uint32_t stype = 0u;
                uint64_t spay = 0ull, send = 0ull;
                if (mp4_next_box(read_cb, user, q, end_ent, &stype, &spay, &send) != 0) {
                    break;
                }
                if (stype == M4A_FOURCC('e', 's', 'd', 's')) {
                    uint64_t plen = send - spay;
                    if (plen <= (uint64_t)scratch_cap) {
                        if (m4a_read_exact(read_cb, user, spay, scratch, (uint32_t)plen) == 0 &&
                            m4a_parse_esds_box(scratch, (uint32_t)plen, info_out, out_sbr_rate) == 0) {
                            return 0;
                        }
                    }
                } else if (stype == M4A_FOURCC('w', 'a', 'v', 'e')) {
                    uint64_t wq = spay;
                    for (unsigned wb = 0u; wb < 16u && wq + 8ull <= send; wb++) {
                        uint32_t wtype = 0u;
                        uint64_t wpay = 0ull, wend = 0ull;
                        if (mp4_next_box(read_cb, user, wq, send, &wtype, &wpay, &wend) != 0) {
                            break;
                        }
                        if (wtype == M4A_FOURCC('e', 's', 'd', 's') && (wend - wpay) <= (uint64_t)scratch_cap) {
                            uint32_t wlen = (uint32_t)(wend - wpay);
                            if (m4a_read_exact(read_cb, user, wpay, scratch, wlen) == 0 &&
                                m4a_parse_esds_box(scratch, wlen, info_out, out_sbr_rate) == 0) {
                                return 0;
                            }
                        }
                        wq = wend;
                    }
                }
                q = send;
            }
        }
        epos += (uint64_t)esz;
    }
    return info_out ? -1 : 0;
}

static int parse_hex_u64(const uint8_t *s, uint32_t len, uint32_t *io_pos, uint64_t *out_val)
{
    uint32_t p = *io_pos;
    while (p < len && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) {
        p++;
    }
    uint32_t start = p;
    uint64_t v     = 0ull;
    while (p < len) {
        uint8_t c = s[p];
        uint8_t d;
        if (c >= '0' && c <= '9') d = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint8_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint8_t)(c - 'A' + 10);
        else break;
        v = (v << 4) | (uint64_t)d;
        p++;
    }
    if (p == start) {
        return -1;
    }
    *io_pos  = p;
    *out_val = v;
    return 0;
}

static void m4a_try_parse_itunsmpb(m4a_read_fn_t read_cb, void *user,
                                   uint64_t ilst_start, uint64_t ilst_end,
                                   uint8_t *scratch, uint32_t scratch_cap,
                                   int *out_valid, uint32_t *out_delay,
                                   uint32_t *out_pad, uint64_t *out_samples)
{
    uint64_t pos = ilst_start;
    for (unsigned i = 0u; i < 64u && pos + 8ull <= ilst_end; i++) {
        uint32_t btype = 0u;
        uint64_t bpay = 0ull, bend = 0ull;
        if (mp4_next_box(read_cb, user, pos, ilst_end, &btype, &bpay, &bend) != 0) {
            break;
        }
        if (btype == M4A_FOURCC('-', '-', '-', '-')) {
            int      is_smpb   = 0;
            uint64_t data_pay  = 0ull;
            uint64_t data_end  = 0ull;
            uint64_t sub       = bpay;
            for (unsigned j = 0u; j < 8u && sub + 8ull <= bend; j++) {
                uint32_t stype = 0u;
                uint64_t spay = 0ull, send = 0ull;
                if (mp4_next_box(read_cb, user, sub, bend, &stype, &spay, &send) != 0) {
                    break;
                }
                if (stype == M4A_FOURCC('n', 'a', 'm', 'e') && (send - spay) >= 12ull && (send - spay) <= 64ull) {
                    uint32_t nlen = (uint32_t)(send - spay);
                    if (nlen <= scratch_cap && m4a_read_exact(read_cb, user, spay, scratch, nlen) == 0) {
                        if (nlen >= 12u &&
                            scratch[4] == 'i' && scratch[5] == 'T' && scratch[6] == 'u' && scratch[7] == 'n' &&
                            scratch[8] == 'S' && scratch[9] == 'M' && scratch[10] == 'P' && scratch[11] == 'B') {
                            is_smpb = 1;
                        }
                    }
                } else if (stype == M4A_FOURCC('d', 'a', 't', 'a')) {
                    data_pay = spay;
                    data_end = send;
                }
                sub = send;
            }
            if (is_smpb && data_end > data_pay + 8ull) {
                uint64_t dlen64 = data_end - (data_pay + 8ull);
                uint32_t dlen   = (dlen64 > (uint64_t)scratch_cap) ? scratch_cap : (uint32_t)dlen64;
                if (m4a_read_exact(read_cb, user, data_pay + 8ull, scratch, dlen) == 0) {
                    uint32_t p = 0u;
                    uint64_t z0 = 0ull, delay = 0ull, pad = 0ull, samps = 0ull;
                    if (parse_hex_u64(scratch, dlen, &p, &z0) == 0 &&
                        parse_hex_u64(scratch, dlen, &p, &delay) == 0 &&
                        parse_hex_u64(scratch, dlen, &p, &pad) == 0 &&
                        parse_hex_u64(scratch, dlen, &p, &samps) == 0 &&
                        samps > 0ull) {
                        *out_valid   = 1;
                        *out_delay   = (delay <= 65536ull) ? (uint32_t)delay : 0u;
                        *out_pad     = (pad <= 65536ull) ? (uint32_t)pad : 0u;
                        *out_samples = samps;
                        return;
                    }
                }
            }
        }
        pos = bend;
    }
}

typedef struct {
    uint32_t track_id;
    uint32_t timescale;
    uint32_t stts_off;
    uint32_t stts_count;
} m4a_chap_cand_t;

int m4a_probe_stream(m4a_read_fn_t read_cb, void *user, uint64_t file_size,
                     uint8_t *scratch, uint32_t scratch_cap, m4a_stream_info_t *out)
{
    if (!read_cb || !scratch || scratch_cap < 256u || !out ||
        file_size < 32ull || file_size >= 0xFFFFFFFFull) {
        return -1;
    }
    m4a_zero(out, sizeof(*out));
    out->file_size         = (uint32_t)file_size;
    out->samples_per_frame = M4A_SAMPLES_PER_FRAME;

    /* Validate first top-level ISO-BMFF / QuickTime box immediately */
    uint32_t first_type = 0u;
    uint64_t first_pay = 0ull, first_end = 0ull;
    if (mp4_next_box(read_cb, user, 0ull, file_size, &first_type, &first_pay, &first_end) != 0 ||
        !m4a_is_top_level_fourcc(first_type)) {
        return -1;
    }

    uint64_t moov_pay = 0ull, moov_end = 0ull;
    int      have_moov = 0, have_mdat = 0;
    uint64_t top_pos = 0ull;
    for (unsigned tb = 0u; tb < 512u && top_pos + 8ull <= file_size; tb++) {
        uint32_t btype = 0u;
        uint64_t bpay = 0ull, bend = 0ull;
        if (mp4_next_box(read_cb, user, top_pos, file_size, &btype, &bpay, &bend) != 0) {
            break;
        }
        if (btype == M4A_FOURCC('m', 'o', 'o', 'v') && !have_moov) {
            moov_pay  = bpay;
            moov_end  = bend;
            have_moov = 1;
        } else if (btype == M4A_FOURCC('m', 'd', 'a', 't')) {
            have_mdat = 1;
        }
        top_pos = bend;
    }
    if (!have_moov || !have_mdat) {
        return -1;
    }

    uint32_t mvhd_ts       = 0u;
    int      have_audio    = 0;
    uint32_t audio_mdhd_ts = 0u;
    uint32_t audio_sbr_sr  = 0u;
    int      elst_valid    = 0;
    uint64_t elst_mt       = 0ull;
    uint64_t elst_dur      = 0ull;
    uint32_t chap_ref_ids[4] = { 0u, 0u, 0u, 0u };
    uint32_t chap_ref_cnt  = 0u;

    int      smpb_valid    = 0;
    uint32_t smpb_delay    = 0u;
    uint32_t smpb_pad      = 0u;
    uint64_t smpb_samples  = 0ull;

    uint32_t chpl_off      = 0u;
    uint32_t chpl_len      = 0u;

    m4a_chap_cand_t chap_cands[4];
    uint32_t        chap_cand_cnt = 0u;

    uint64_t mpos = moov_pay;
    for (unsigned mb = 0u; mb < 256u && mpos + 8ull <= moov_end; mb++) {
        uint32_t btype = 0u;
        uint64_t bpay = 0ull, bend = 0ull;
        if (mp4_next_box(read_cb, user, mpos, moov_end, &btype, &bpay, &bend) != 0) {
            break;
        }
        if (btype == M4A_FOURCC('m', 'v', 'h', 'd') && (bend - bpay) >= 20ull) {
            uint8_t d[28];
            uint32_t rl = ((bend - bpay) >= 28ull) ? 28u : 20u;
            if (m4a_read_exact(read_cb, user, bpay, d, rl) == 0) {
                mvhd_ts = (d[0] == 1u && rl >= 24u) ? rd_be32(d + 20) : rd_be32(d + 12);
            }
        } else if (btype == M4A_FOURCC('u', 'd', 't', 'a')) {
            uint64_t upos = bpay;
            for (unsigned ub = 0u; ub < 64u && upos + 8ull <= bend; ub++) {
                uint32_t utype = 0u;
                uint64_t upay = 0ull, uend = 0ull;
                if (mp4_next_box(read_cb, user, upos, bend, &utype, &upay, &uend) != 0) {
                    break;
                }
                if (utype == M4A_FOURCC('c', 'h', 'p', 'l') && (uend - upay) >= 9ull) {
                    chpl_off = (uint32_t)upay;
                    chpl_len = (uint32_t)(uend - upay);
                } else if (utype == M4A_FOURCC('m', 'e', 't', 'a') && (uend - upay) >= 8ull) {
                    uint8_t pk[4] = {0};
                    (void)m4a_read_exact(read_cb, user, upay, pk, 4u);
                    uint64_t mtpos = upay + ((rd_be32(pk) == 0u) ? 4ull : 0ull);
                    for (unsigned kb = 0u; kb < 32u && mtpos + 8ull <= uend; kb++) {
                        uint32_t ktype = 0u;
                        uint64_t kpay = 0ull, kend = 0ull;
                        if (mp4_next_box(read_cb, user, mtpos, uend, &ktype, &kpay, &kend) != 0) {
                            break;
                        }
                        if (ktype == M4A_FOURCC('c', 'h', 'p', 'l') && (kend - kpay) >= 9ull && chpl_off == 0u) {
                            chpl_off = (uint32_t)kpay;
                            chpl_len = (uint32_t)(kend - kpay);
                        } else if (ktype == M4A_FOURCC('i', 'l', 's', 't')) {
                            m4a_try_parse_itunsmpb(read_cb, user, kpay, kend, scratch, scratch_cap,
                                                   &smpb_valid, &smpb_delay, &smpb_pad, &smpb_samples);
                        }
                        mtpos = kend;
                    }
                }
                upos = uend;
            }
        } else if (btype == M4A_FOURCC('t', 'r', 'a', 'k')) {
            uint32_t tk_id           = 0u;
            uint32_t tk_chap_refs[4] = { 0u, 0u, 0u, 0u };
            uint32_t tk_chap_ref_cnt = 0u;
            uint32_t tk_hdlr         = 0u;
            uint32_t tk_mdhd_ts      = 0u;
            int      tk_elst_ok      = 0;
            uint64_t tk_elst_mt      = 0ull;
            uint64_t tk_elst_dur     = 0ull;

            m4a_stream_info_t cand;
            m4a_zero(&cand, sizeof(cand));
            int      cand_esds_ok = 0;
            uint32_t cand_sbr_sr  = 0u;
            uint32_t stsd_fourcc  = 0u;

            uint64_t tpos = bpay;
            for (unsigned kb = 0u; kb < 32u && tpos + 8ull <= bend; kb++) {
                uint32_t ktype = 0u;
                uint64_t kpay = 0ull, kend = 0ull;
                if (mp4_next_box(read_cb, user, tpos, bend, &ktype, &kpay, &kend) != 0) {
                    break;
                }
                if (ktype == M4A_FOURCC('t', 'k', 'h', 'd') && (kend - kpay) >= 24ull) {
                    uint8_t d[24];
                    if (m4a_read_exact(read_cb, user, kpay, d, 24u) == 0) {
                        tk_id = (d[0] == 1u) ? rd_be32(d + 20) : rd_be32(d + 12);
                    }
                } else if (ktype == M4A_FOURCC('t', 'r', 'e', 'f')) {
                    uint64_t rpos = kpay;
                    for (unsigned rb = 0u; rb < 16u && rpos + 8ull <= kend; rb++) {
                        uint32_t rtype = 0u;
                        uint64_t rpay = 0ull, rend = 0ull;
                        if (mp4_next_box(read_cb, user, rpos, kend, &rtype, &rpay, &rend) != 0) {
                            break;
                        }
                        if (rtype == M4A_FOURCC('c', 'h', 'a', 'p') && (rend - rpay) >= 4ull) {
                            uint8_t  d[16];
                            uint32_t n_ids = (uint32_t)((rend - rpay) / 4ull);
                            if (n_ids > 4u) n_ids = 4u;
                            if (n_ids > 0u && m4a_read_exact(read_cb, user, rpay, d, n_ids * 4u) == 0) {
                                tk_chap_ref_cnt = 0u;
                                for (uint32_t ri = 0u; ri < n_ids; ri++) {
                                    uint32_t rid = rd_be32(d + ri * 4u);
                                    if (rid != 0u) {
                                        tk_chap_refs[tk_chap_ref_cnt++] = rid;
                                    }
                                }
                            }
                        }
                        rpos = rend;
                    }
                } else if (ktype == M4A_FOURCC('e', 'd', 't', 's')) {
                    uint64_t epos = kpay;
                    for (unsigned eb = 0u; eb < 8u && epos + 8ull <= kend; eb++) {
                        uint32_t etype = 0u;
                        uint64_t epay = 0ull, eend = 0ull;
                        if (mp4_next_box(read_cb, user, epos, kend, &etype, &epay, &eend) != 0) {
                            break;
                        }
                        if (etype == M4A_FOURCC('e', 'l', 's', 't') && (eend - epay) >= 8ull) {
                            uint8_t d[8 + 4 * 20];
                            uint32_t rl = ((eend - epay) > sizeof(d)) ? (uint32_t)sizeof(d) : (uint32_t)(eend - epay);
                            if (m4a_read_exact(read_cb, user, epay, d, rl) == 0) {
                                uint8_t  ver = d[0];
                                uint32_t ec  = rd_be32(d + 4);
                                uint32_t q   = 8u;
                                for (uint32_t ei = 0u; ei < ec && ei < 4u; ei++) {
                                    if (ver == 1u && q + 20u <= rl) {
                                        uint64_t sd = rd_be64(d + q);
                                        int64_t  mt = (int64_t)rd_be64(d + q + 8);
                                        q += 20u;
                                        if (mt >= 0) {
                                            tk_elst_ok  = 1;
                                            tk_elst_mt  = (uint64_t)mt;
                                            tk_elst_dur = sd;
                                            break;
                                        }
                                    } else if (ver == 0u && q + 12u <= rl) {
                                        uint32_t sd = rd_be32(d + q);
                                        int32_t  mt = (int32_t)rd_be32(d + q + 4);
                                        q += 12u;
                                        if (mt >= 0) {
                                            tk_elst_ok  = 1;
                                            tk_elst_mt  = (uint64_t)(uint32_t)mt;
                                            tk_elst_dur = (uint64_t)sd;
                                            break;
                                        }
                                    } else {
                                        break;
                                    }
                                }
                            }
                        }
                        epos = eend;
                    }
                } else if (ktype == M4A_FOURCC('m', 'd', 'i', 'a')) {
                    uint64_t dpos = kpay;
                    for (unsigned db = 0u; db < 16u && dpos + 8ull <= kend; db++) {
                        uint32_t dtype = 0u;
                        uint64_t dpay = 0ull, dend = 0ull;
                        if (mp4_next_box(read_cb, user, dpos, kend, &dtype, &dpay, &dend) != 0) {
                            break;
                        }
                        if (dtype == M4A_FOURCC('m', 'd', 'h', 'd') && (dend - dpay) >= 20ull) {
                            uint8_t d[28];
                            uint32_t rl = ((dend - dpay) >= 28ull) ? 28u : 20u;
                            if (m4a_read_exact(read_cb, user, dpay, d, rl) == 0) {
                                tk_mdhd_ts = (d[0] == 1u && rl >= 24u) ? rd_be32(d + 20) : rd_be32(d + 12);
                            }
                        } else if (dtype == M4A_FOURCC('h', 'd', 'l', 'r') && (dend - dpay) >= 12ull) {
                            uint8_t d[12];
                            if (m4a_read_exact(read_cb, user, dpay, d, 12u) == 0) {
                                tk_hdlr = rd_be32(d + 8);
                            }
                        } else if (dtype == M4A_FOURCC('m', 'i', 'n', 'f')) {
                            uint64_t fpos = dpay;
                            for (unsigned fb = 0u; fb < 16u && fpos + 8ull <= dend; fb++) {
                                uint32_t ftype = 0u;
                                uint64_t fpay = 0ull, fend = 0ull;
                                if (mp4_next_box(read_cb, user, fpos, dend, &ftype, &fpay, &fend) != 0) {
                                    break;
                                }
                                if (ftype == M4A_FOURCC('s', 't', 'b', 'l')) {
                                    uint64_t spos = fpay;
                                    for (unsigned sb = 0u; sb < 24u && spos + 8ull <= fend; sb++) {
                                        uint32_t stype = 0u;
                                        uint64_t spay = 0ull, send = 0ull;
                                        if (mp4_next_box(read_cb, user, spos, fend, &stype, &spay, &send) != 0) {
                                            break;
                                        }
                                        if (stype == M4A_FOURCC('s', 't', 's', 'd')) {
                                            if (m4a_parse_stsd(read_cb, user, spay, send, scratch, scratch_cap,
                                                               &stsd_fourcc, &cand, &cand_sbr_sr) == 0) {
                                                cand_esds_ok = 1;
                                            }
                                        } else if (stype == M4A_FOURCC('s', 't', 't', 's') && (send - spay) >= 8ull) {
                                            uint8_t d[8];
                                            if (m4a_read_exact(read_cb, user, spay, d, 8u) == 0) {
                                                uint32_t cnt = rd_be32(d + 4);
                                                if (spay + 8ull + (uint64_t)cnt * 8ull <= send) {
                                                    cand.stts_count     = cnt;
                                                    cand.stts_table_off = (uint32_t)(spay + 8ull);
                                                }
                                            }
                                        } else if (stype == M4A_FOURCC('s', 't', 's', 'c') && (send - spay) >= 8ull) {
                                            uint8_t d[8];
                                            if (m4a_read_exact(read_cb, user, spay, d, 8u) == 0) {
                                                uint32_t cnt = rd_be32(d + 4);
                                                if (spay + 8ull + (uint64_t)cnt * 12ull <= send) {
                                                    cand.stsc_count     = cnt;
                                                    cand.stsc_table_off = (uint32_t)(spay + 8ull);
                                                }
                                            }
                                        } else if (stype == M4A_FOURCC('s', 't', 's', 'z') && (send - spay) >= 12ull) {
                                            uint8_t d[12];
                                            if (m4a_read_exact(read_cb, user, spay, d, 12u) == 0) {
                                                uint32_t fsz = rd_be32(d + 4);
                                                uint32_t cnt = rd_be32(d + 8);
                                                if (fsz > 0u || (spay + 12ull + (uint64_t)cnt * 4ull <= send)) {
                                                    cand.fixed_sample_size = fsz;
                                                    cand.sample_count      = cnt;
                                                    cand.stsz_table_off    = (uint32_t)(spay + 12ull);
                                                }
                                            }
                                        } else if (stype == M4A_FOURCC('s', 't', 'c', 'o') && (send - spay) >= 8ull) {
                                            uint8_t d[8];
                                            if (m4a_read_exact(read_cb, user, spay, d, 8u) == 0) {
                                                uint32_t cnt = rd_be32(d + 4);
                                                if (spay + 8ull + (uint64_t)cnt * 4ull <= send) {
                                                    cand.chunk_count    = cnt;
                                                    cand.is_co64        = 0u;
                                                    cand.stco_table_off = (uint32_t)(spay + 8ull);
                                                }
                                            }
                                        } else if (stype == M4A_FOURCC('c', 'o', '6', '4') && (send - spay) >= 8ull) {
                                            uint8_t d[8];
                                            if (m4a_read_exact(read_cb, user, spay, d, 8u) == 0) {
                                                uint32_t cnt = rd_be32(d + 4);
                                                if (spay + 8ull + (uint64_t)cnt * 8ull <= send) {
                                                    cand.chunk_count    = cnt;
                                                    cand.is_co64        = 1u;
                                                    cand.stco_table_off = (uint32_t)(spay + 8ull);
                                                }
                                            }
                                        }
                                        spos = send;
                                    }
                                }
                                fpos = fend;
                            }
                        }
                        dpos = dend;
                    }
                }
                tpos = kend;
            }

            if (!have_audio && tk_hdlr == M4A_FOURCC('s', 'o', 'u', 'n') &&
                cand_esds_ok && cand.sample_count > 0u && cand.chunk_count > 0u &&
                cand.stsc_count > 0u && cand.stts_count > 0u &&
                cand.fixed_sample_size <= M4A_MAX_FRAME_BYTES) {
                uint32_t keep_fs       = out->file_size;
                *out                   = cand;
                out->file_size         = keep_fs;
                out->samples_per_frame = M4A_SAMPLES_PER_FRAME;
                have_audio             = 1;
                audio_mdhd_ts          = (tk_mdhd_ts > 0u) ? tk_mdhd_ts : out->sample_rate;
                audio_sbr_sr           = cand_sbr_sr;
                elst_valid             = tk_elst_ok;
                elst_mt                = tk_elst_mt;
                elst_dur               = tk_elst_dur;
                chap_ref_cnt           = tk_chap_ref_cnt;
                for (uint32_t ri = 0u; ri < tk_chap_ref_cnt; ri++) {
                    chap_ref_ids[ri] = tk_chap_refs[ri];
                }
            } else if ((tk_hdlr == M4A_FOURCC('t', 'e', 'x', 't') ||
                        tk_hdlr == M4A_FOURCC('s', 'b', 't', 'l') ||
                        tk_hdlr == M4A_FOURCC('s', 'u', 'b', 't') ||
                        stsd_fourcc == M4A_FOURCC('t', 'e', 'x', 't') ||
                        stsd_fourcc == M4A_FOURCC('t', 'x', '3', 'g')) &&
                       tk_id != 0u && tk_mdhd_ts > 0u && cand.stts_count > 0u &&
                       chap_cand_cnt < 4u) {
                chap_cands[chap_cand_cnt++] = (m4a_chap_cand_t){
                    .track_id   = tk_id,
                    .timescale  = tk_mdhd_ts,
                    .stts_off   = cand.stts_table_off,
                    .stts_count = cand.stts_count,
                };
            }
        }
        mpos = bend;
    }

    if (!have_audio || out->sample_rate == 0u || out->stts_count > 262144u) {
        return -1;
    }

    /* Stream-sum stts sample counts and deltas in bounded scratch chunks */
    uint64_t stts_ticks  = 0ull;
    uint32_t stts_rem    = out->stts_count;
    uint64_t stts_cur    = (uint64_t)out->stts_table_off;
    uint32_t batch_cap   = scratch_cap / 8u;
    while (stts_rem > 0u) {
        uint32_t n = (stts_rem > batch_cap) ? batch_cap : stts_rem;
        if (m4a_read_exact(read_cb, user, stts_cur, scratch, n * 8u) != 0) {
            return -1;
        }
        for (uint32_t i = 0u; i < n; i++) {
            uint32_t sc = rd_be32(scratch + i * 8u);
            uint32_t sd = rd_be32(scratch + i * 8u + 4u);
            stts_ticks += (uint64_t)sc * (uint64_t)sd;
        }
        stts_cur += (uint64_t)n * 8ull;
        stts_rem -= n;
    }

    uint64_t raw_samples = (audio_mdhd_ts == out->sample_rate)
                         ? stts_ticks
                         : ((stts_ticks * (uint64_t)out->sample_rate) / (uint64_t)audio_mdhd_ts);
    uint64_t max_decoded = (uint64_t)out->sample_count * (uint64_t)M4A_SAMPLES_PER_FRAME;
    if (raw_samples > max_decoded) {
        raw_samples = max_decoded;
    }
    if (raw_samples == 0ull) {
        return -1;
    }

    uint16_t lead_skip   = 0u;
    uint64_t net_samples = raw_samples;
    if (smpb_valid && smpb_samples > 0ull) {
        uint32_t eff_sbr_sr = (audio_sbr_sr > out->sample_rate)
                            ? audio_sbr_sr
                            : ((audio_mdhd_ts > out->sample_rate && (audio_mdhd_ts % out->sample_rate) == 0u)
                               ? audio_mdhd_ts
                               : 0u);
        uint64_t smpb_total = (uint64_t)smpb_delay + (uint64_t)smpb_pad + smpb_samples;
        if (eff_sbr_sr > out->sample_rate &&
            (smpb_total > max_decoded + (uint64_t)(M4A_SAMPLES_PER_FRAME / 2u) ||
             (audio_sbr_sr > out->sample_rate && audio_mdhd_ts == audio_sbr_sr))) {
            smpb_delay   = (uint32_t)(((uint64_t)smpb_delay * (uint64_t)out->sample_rate) / (uint64_t)eff_sbr_sr);
            smpb_samples = (smpb_samples * (uint64_t)out->sample_rate) / (uint64_t)eff_sbr_sr;
        }
    }
    if (smpb_valid && smpb_samples > 0ull && smpb_delay <= 32768u && (uint64_t)smpb_delay < raw_samples) {
        lead_skip   = (uint16_t)smpb_delay;
        net_samples = smpb_samples;
        if (net_samples > raw_samples - (uint64_t)lead_skip) {
            net_samples = raw_samples - (uint64_t)lead_skip;
        }
    } else if (elst_valid) {
        uint64_t mt_samp = (audio_mdhd_ts == out->sample_rate)
                         ? elst_mt
                         : ((elst_mt * (uint64_t)out->sample_rate) / (uint64_t)audio_mdhd_ts);
        if (mt_samp <= 32768ull && mt_samp < raw_samples) {
            lead_skip = (uint16_t)mt_samp;
        }
        net_samples = raw_samples - (uint64_t)lead_skip;
        if (elst_dur > 0ull && mvhd_ts > 0u) {
            uint64_t seg_samp = (elst_dur * (uint64_t)out->sample_rate + (uint64_t)(mvhd_ts / 2u)) / (uint64_t)mvhd_ts;
            uint64_t tol      = (uint64_t)(out->sample_rate / 500u) + 4ull; /* 2 ms mvhd rounding tolerance */
            if (seg_samp > 0ull && net_samples > seg_samp + tol) {
                net_samples = seg_samp;
            }
        }
    }

    if (net_samples == 0ull) {
        return -1;
    }
    if (net_samples > (uint64_t)M4A_MAX_TOTAL_SAMPLES) {
        net_samples = (uint64_t)M4A_MAX_TOTAL_SAMPLES;
    }
    out->lead_skip     = lead_skip;
    out->total_samples = (uint32_t)net_samples;
    uint64_t dur_ms    = ((uint64_t)out->total_samples * 1000ull) / (uint64_t)out->sample_rate;
    out->duration_ms   = (dur_ms > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)dur_ms;

    /* Bind embedded chapter source (QuickTime tref/chap track preferred, else Nero chpl) */
    for (uint32_t ri = 0u; ri < chap_ref_cnt && out->chap_kind == M4A_CHAP_NONE; ri++) {
        for (uint32_t i = 0u; i < chap_cand_cnt; i++) {
            if (chap_cands[i].track_id == chap_ref_ids[ri]) {
                out->chap_kind      = M4A_CHAP_QT_STTS;
                out->chap_off       = chap_cands[i].stts_off;
                out->chap_len       = chap_cands[i].stts_count;
                out->chap_timescale = chap_cands[i].timescale;
                break;
            }
        }
    }
    if (out->chap_kind == M4A_CHAP_NONE && chpl_off != 0u && chpl_len >= 9u) {
        out->chap_kind      = M4A_CHAP_NERO_CHPL;
        out->chap_off       = chpl_off;
        out->chap_len       = chpl_len;
        out->chap_timescale = 10000000u;
    }
    return 0;
}

static int m4a_load_stsc_win(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                             m4a_read_fn_t read_cb, void *user,
                             uint32_t start_entry, uint32_t start_first_sample,
                             uint8_t *scratch, uint32_t scratch_cap)
{
    if (start_entry >= info->stsc_count || scratch_cap < 48u) {
        return -1;
    }
    uint32_t avail = info->stsc_count - start_entry;
    uint32_t cnt   = (avail > M4A_STSC_CACHE_CAP) ? M4A_STSC_CACHE_CAP : avail;
    /* Also read 1 lookahead entry if present so we know where the last cached run ends */
    uint32_t rd_entries = (avail > cnt) ? (cnt + 1u) : cnt;
    uint32_t cur_sample = start_first_sample;
    uint32_t prev_fc    = 0u;
    uint32_t prev_spc   = 0u;
    uint32_t done       = 0u;
    uint32_t batch_cap  = scratch_cap / 12u;
    if (batch_cap == 0u) return -1;

    while (done < rd_entries) {
        uint32_t n = rd_entries - done;
        if (n > batch_cap) n = batch_cap;
        uint64_t off = (uint64_t)info->stsc_table_off + (uint64_t)(start_entry + done) * 12ull;
        if (m4a_read_exact(read_cb, user, off, scratch, n * 12u) != 0) {
            return -1;
        }
        for (uint32_t i = 0u; i < n; i++) {
            uint32_t fc1 = rd_be32(scratch + i * 12u);
            uint32_t spc = rd_be32(scratch + i * 12u + 4u);
            if (fc1 == 0u || spc == 0u) {
                return -1;
            }
            uint32_t fc0 = fc1 - 1u;
            if (fc0 >= info->chunk_count) {
                fc0 = info->chunk_count;
            }
            uint32_t idx = done + i;
            if (idx > 0u) {
                if (fc0 < prev_fc) {
                    return -1;
                }
                uint64_t adv = (uint64_t)(fc0 - prev_fc) * (uint64_t)prev_spc;
                if (adv > (uint64_t)(info->sample_count - cur_sample)) {
                    cur_sample = info->sample_count;
                } else {
                    cur_sample += (uint32_t)adv;
                }
            }
            if (idx < cnt) {
                demux->stsc_win[idx] = (m4a_stsc_run_t){
                    .first_chunk  = fc0,
                    .spc          = spc,
                    .first_sample = cur_sample,
                };
            } else {
                demux->stsc_next_first_sample = cur_sample;
            }
            prev_fc  = fc0;
            prev_spc = spc;
        }
        done += n;
    }

    if (avail <= cnt) {
        uint64_t rem_chunks = (info->chunk_count > prev_fc) ? (uint64_t)(info->chunk_count - prev_fc) : 0ull;
        uint64_t adv        = rem_chunks * (uint64_t)prev_spc;
        demux->stsc_next_first_sample = (adv > (uint64_t)(info->sample_count - cur_sample))
                                      ? info->sample_count
                                      : (cur_sample + (uint32_t)adv);
    }
    demux->stsc_win_base = start_entry;
    demux->stsc_win_cnt  = (uint16_t)cnt;
    return 0;
}

static int m4a_get_chunk_off(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                             m4a_read_fn_t read_cb, void *user, uint32_t chunk_idx, uint32_t *out_off)
{
    if (chunk_idx >= info->chunk_count) {
        return -1;
    }
    if (demux->stco_win_cnt == 0u || chunk_idx < demux->stco_win_base ||
        chunk_idx >= demux->stco_win_base + (uint32_t)demux->stco_win_cnt) {
        uint32_t base  = chunk_idx & ~(M4A_STCO_CACHE_CAP - 1u);
        uint32_t avail = info->chunk_count - base;
        uint32_t cnt   = (avail > M4A_STCO_CACHE_CAP) ? M4A_STCO_CACHE_CAP : avail;
        if (!info->is_co64) {
            uint8_t raw[M4A_STCO_CACHE_CAP * 4u];
            uint64_t foff = (uint64_t)info->stco_table_off + (uint64_t)base * 4ull;
            if (m4a_read_exact(read_cb, user, foff, raw, cnt * 4u) != 0) {
                return -1;
            }
            for (uint32_t i = 0u; i < cnt; i++) {
                demux->stco_win[i] = rd_be32(raw + i * 4u);
            }
        } else {
            uint8_t raw[M4A_STCO_CACHE_CAP * 8u];
            uint64_t foff = (uint64_t)info->stco_table_off + (uint64_t)base * 8ull;
            if (m4a_read_exact(read_cb, user, foff, raw, cnt * 8u) != 0) {
                return -1;
            }
            for (uint32_t i = 0u; i < cnt; i++) {
                uint64_t v64 = rd_be64(raw + i * 8u);
                if (v64 >= (uint64_t)info->file_size) {
                    return -1;
                }
                demux->stco_win[i] = (uint32_t)v64;
            }
        }
        demux->stco_win_base = base;
        demux->stco_win_cnt  = (uint16_t)cnt;
    }
    *out_off = demux->stco_win[chunk_idx - demux->stco_win_base];
    return 0;
}

static int m4a_get_sample_size(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                               m4a_read_fn_t read_cb, void *user, uint32_t fidx, uint32_t *out_sz)
{
    if (fidx >= info->sample_count) {
        return -1;
    }
    if (info->fixed_sample_size > 0u) {
        *out_sz = info->fixed_sample_size;
        return 0;
    }
    if (demux->stsz_win_cnt == 0u || fidx < demux->stsz_win_base ||
        fidx >= demux->stsz_win_base + (uint32_t)demux->stsz_win_cnt) {
        uint32_t base  = fidx & ~(M4A_STSZ_CACHE_CAP - 1u);
        uint32_t avail = info->sample_count - base;
        uint32_t cnt   = (avail > M4A_STSZ_CACHE_CAP) ? M4A_STSZ_CACHE_CAP : avail;
        uint8_t  raw[M4A_STSZ_CACHE_CAP * 4u];
        uint64_t foff  = (uint64_t)info->stsz_table_off + (uint64_t)base * 4ull;
        if (m4a_read_exact(read_cb, user, foff, raw, cnt * 4u) != 0) {
            return -1;
        }
        for (uint32_t i = 0u; i < cnt; i++) {
            demux->stsz_win[i] = rd_be32(raw + i * 4u);
        }
        demux->stsz_win_base = base;
        demux->stsz_win_cnt  = (uint16_t)cnt;
    }
    uint32_t sz = demux->stsz_win[fidx - demux->stsz_win_base];
    if (sz == 0u || sz > M4A_MAX_FRAME_BYTES) {
        return -1;
    }
    *out_sz = sz;
    return 0;
}

static void m4a_append_chapter(m4a_demux_cache_t *demux, uint32_t start_sample,
                               uint32_t total_samples, uint32_t sample_rate)
{
    if (start_sample >= total_samples || demux->chap_cnt >= M4A_MAX_CHAPTERS) {
        return;
    }
    if (demux->chap_cnt == 0u) {
        /* Snap initial chapter within < 1 s of track start to sample 0 */
        if (start_sample < sample_rate) {
            start_sample = 0u;
        }
        demux->chap_starts[demux->chap_cnt++] = start_sample;
        return;
    }
    uint32_t prev = demux->chap_starts[demux->chap_cnt - 1u];
    if (start_sample > prev) {
        demux->chap_starts[demux->chap_cnt++] = start_sample;
    }
}

static void m4a_load_chapters(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                              m4a_read_fn_t read_cb, void *user,
                              uint8_t *scratch, uint32_t scratch_cap)
{
    demux->chap_cnt = 0u;
    if (info->chap_kind == M4A_CHAP_QT_STTS && info->chap_timescale > 0u && info->chap_len > 0u) {
        uint64_t pts_ticks = 0ull;
        uint32_t rem       = (info->chap_len > 1024u) ? 1024u : info->chap_len;
        uint64_t cur_off   = (uint64_t)info->chap_off;
        uint32_t batch_cap = scratch_cap / 8u;
        if (batch_cap == 0u) return;
        while (rem > 0u && demux->chap_cnt < M4A_MAX_CHAPTERS) {
            uint32_t n = (rem > batch_cap) ? batch_cap : rem;
            if (m4a_read_exact(read_cb, user, cur_off, scratch, n * 8u) != 0) {
                break;
            }
            for (uint32_t i = 0u; i < n && demux->chap_cnt < M4A_MAX_CHAPTERS; i++) {
                uint32_t sc = rd_be32(scratch + i * 8u);
                uint32_t sd = rd_be32(scratch + i * 8u + 4u);
                if (sc > 256u) sc = 256u;
                for (uint32_t c = 0u; c < sc && demux->chap_cnt < M4A_MAX_CHAPTERS; c++) {
                    uint64_t samp = (pts_ticks * (uint64_t)info->sample_rate) / (uint64_t)info->chap_timescale;
                    if (samp < (uint64_t)info->total_samples) {
                        m4a_append_chapter(demux, (uint32_t)samp, info->total_samples, info->sample_rate);
                    }
                    pts_ticks += (uint64_t)sd;
                }
            }
            cur_off += (uint64_t)n * 8ull;
            rem     -= n;
        }
    } else if (info->chap_kind == M4A_CHAP_NERO_CHPL && info->chap_len >= 9u) {
        uint8_t hdr[9];
        if (m4a_read_exact(read_cb, user, (uint64_t)info->chap_off, hdr, 9u) != 0) {
            return;
        }
        uint8_t  ver = hdr[0];
        uint32_t cnt = (ver == 0u) ? rd_be32(hdr + 5) : (uint32_t)hdr[8];
        uint64_t pos = (uint64_t)info->chap_off + 9ull;
        uint64_t end = (uint64_t)info->chap_off + (uint64_t)info->chap_len;
        if (cnt > M4A_MAX_CHAPTERS) cnt = M4A_MAX_CHAPTERS;
        for (uint32_t i = 0u; i < cnt && pos + 9ull <= end; i++) {
            uint8_t eh[9];
            if (m4a_read_exact(read_cb, user, pos, eh, 9u) != 0) {
                break;
            }
            uint64_t t_100ns = rd_be64(eh);
            uint32_t tlen    = (uint32_t)eh[8];
            pos += 9ull + (uint64_t)tlen;
            if (pos > end) {
                break;
            }
            uint64_t samp = (t_100ns * (uint64_t)info->sample_rate) / 10000000ull;
            if (samp < (uint64_t)info->total_samples) {
                m4a_append_chapter(demux, (uint32_t)samp, info->total_samples, info->sample_rate);
            }
        }
    }
}

int m4a_demux_init(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                   m4a_read_fn_t read_cb, void *user,
                   uint8_t *scratch, uint32_t scratch_cap)
{
    if (!demux || !info || !read_cb || !scratch || scratch_cap < 256u) {
        return -1;
    }
    m4a_zero(demux, sizeof(*demux));
    if (m4a_load_stsc_win(demux, info, read_cb, user, 0u, 0u, scratch, scratch_cap) != 0) {
        return -1;
    }
    uint32_t c0_off = 0u;
    if (m4a_get_chunk_off(demux, info, read_cb, user, 0u, &c0_off) != 0) {
        return -1;
    }
    m4a_load_chapters(demux, info, read_cb, user, scratch, scratch_cap);

    if (demux->stsc_win_cnt > 0u && demux->stsc_win[0].first_chunk == 0u) {
        demux->cur_sample         = 0u;
        demux->cur_chunk          = 0u;
        demux->chunk_first_sample = 0u;
        demux->chunk_spc          = demux->stsc_win[0].spc;
        demux->cur_byte_off       = c0_off;
        demux->cur_stsc_slot      = 0u;
        demux->cursor_valid       = 1u;
    }
    return 0;
}

static int m4a_ensure_stsc_for_sample(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                                      m4a_read_fn_t read_cb, void *user, uint32_t fidx,
                                      uint16_t *out_slot)
{
    uint8_t scratch[96];
    if (demux->stsc_win_cnt == 0u || fidx < demux->stsc_win[0].first_sample) {
        if (m4a_load_stsc_win(demux, info, read_cb, user, 0u, 0u, scratch, sizeof(scratch)) != 0) {
            return -1;
        }
    }
    while (fidx >= demux->stsc_next_first_sample) {
        uint32_t next_base = demux->stsc_win_base + (uint32_t)demux->stsc_win_cnt;
        if (next_base >= info->stsc_count) {
            return -1;
        }
        if (m4a_load_stsc_win(demux, info, read_cb, user, next_base,
                              demux->stsc_next_first_sample, scratch, sizeof(scratch)) != 0) {
            return -1;
        }
    }
    /* Binary search inside stsc_win[0..stsc_win_cnt-1] */
    uint32_t lo = 0u, hi = (uint32_t)demux->stsc_win_cnt;
    while (lo + 1u < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (demux->stsc_win[mid].first_sample <= fidx) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    *out_slot = (uint16_t)lo;
    return 0;
}

int m4a_demux_locate(m4a_demux_cache_t *demux, const m4a_stream_info_t *info,
                     m4a_read_fn_t read_cb, void *user, uint32_t fidx,
                     uint32_t *out_offset, uint32_t *out_size)
{
    if (!demux || !info || !read_cb || !out_offset || !out_size || fidx >= info->sample_count) {
        return -1;
    }
    uint32_t sz = 0u;
    if (m4a_get_sample_size(demux, info, read_cb, user, fidx, &sz) != 0) {
        return -1;
    }

    /* O(1) sequential fast path within the current chunk */
    if (demux->cursor_valid && fidx == demux->cur_sample &&
        fidx - demux->chunk_first_sample < demux->chunk_spc) {
        uint32_t off = demux->cur_byte_off;
        if ((uint64_t)off + (uint64_t)sz > (uint64_t)info->file_size) {
            demux->cursor_valid = 0u;
            return -1;
        }
        *out_offset         = off;
        *out_size           = sz;
        demux->cur_sample   = fidx + 1u;
        demux->cur_byte_off = off + sz;
        return 0;
    }

    /* Locate stsc run, chunk index, and chunk start sample */
    uint16_t slot = 0u;
    if (m4a_ensure_stsc_for_sample(demux, info, read_cb, user, fidx, &slot) != 0) {
        demux->cursor_valid = 0u;
        return -1;
    }
    const m4a_stsc_run_t *run = &demux->stsc_win[slot];
    uint32_t rel              = fidx - run->first_sample;
    uint32_t chunk_delta      = rel / run->spc;
    uint32_t chunk_idx        = run->first_chunk + chunk_delta;
    uint32_t chunk_first_samp = run->first_sample + chunk_delta * run->spc;

    uint32_t chunk_off = 0u;
    if (m4a_get_chunk_off(demux, info, read_cb, user, chunk_idx, &chunk_off) != 0) {
        demux->cursor_valid = 0u;
        return -1;
    }

    uint64_t byte_off = (uint64_t)chunk_off;
    if (info->fixed_sample_size > 0u) {
        byte_off += (uint64_t)(fidx - chunk_first_samp) * (uint64_t)info->fixed_sample_size;
    } else {
        /* A pure-audio MP4 can put hours of AUs in one chunk. For a pause
         * rewind, jump, or scrub inside it, sum sizes from the nearer of
         * the known cursor and the chunk start. Never cross a chunk gap. */
        uint32_t from = chunk_first_samp;
        if (demux->cursor_valid && demux->cur_chunk == chunk_idx) {
            uint32_t cur = demux->cur_sample;
            uint32_t distance = cur > fidx ? cur - fidx : fidx - cur;
            if (distance < fidx - from) {
                from = cur;
                byte_off = demux->cur_byte_off;
            }
        }
        uint32_t lo = from < fidx ? from : fidx, hi = from < fidx ? fidx : from;
        uint64_t bytes = 0u;
        for (uint32_t s = lo; s < hi; s++) {
            uint32_t s_sz = 0u;
            if (m4a_get_sample_size(demux, info, read_cb, user, s, &s_sz) != 0) {
                demux->cursor_valid = 0u;
                return -1;
            }
            bytes += s_sz;
        }
        if (from > fidx && byte_off < (uint64_t)chunk_off + bytes) {
            demux->cursor_valid = 0u;
            return -1;
        }
        byte_off = from > fidx ? byte_off - bytes : byte_off + bytes;
    }

    if (byte_off + (uint64_t)sz > (uint64_t)info->file_size) {
        demux->cursor_valid = 0u;
        return -1;
    }

    *out_offset               = (uint32_t)byte_off;
    *out_size                 = sz;
    demux->cur_sample         = fidx + 1u;
    demux->cur_chunk          = chunk_idx;
    demux->chunk_first_sample = chunk_first_samp;
    demux->chunk_spc          = run->spc;
    demux->cur_byte_off       = (uint32_t)(byte_off + (uint64_t)sz);
    demux->cur_stsc_slot      = slot;
    demux->cursor_valid       = 1u;
    return 0;
}

uint8_t m4a_chapter_for_sample(const m4a_demux_cache_t *demux, uint32_t net_sample)
{
    if (!demux || demux->chap_cnt <= 1u) {
        return 0u;
    }
    uint32_t lo = 0u, hi = (uint32_t)demux->chap_cnt;
    while (lo + 1u < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (demux->chap_starts[mid] <= net_sample) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return (uint8_t)lo;
}

/* =========================================================================
 * MPEG-4 AAC-LC Decoder (Huffman, ICS, M/S, IS, PNS, TNS, Fast IMDCT, TDAC)
 * ========================================================================= */

#define AAC_WIN_ONLY_LONG   0u
#define AAC_WIN_LONG_START  1u
#define AAC_WIN_EIGHT_SHORT 2u
#define AAC_WIN_LONG_STOP   3u

#define AAC_ZERO_HCB        0u
#define AAC_FIRST_PAIR_HCB  5u
#define AAC_ESC_HCB         11u
#define AAC_NOISE_HCB       13u
#define AAC_INTENSITY_HCB2  14u
#define AAC_INTENSITY_HCB   15u

#define AAC_ID_SCE          0u
#define AAC_ID_CPE          1u
#define AAC_ID_CCE          2u
#define AAC_ID_LFE          3u
#define AAC_ID_DSE          4u
#define AAC_ID_PCE          5u
#define AAC_ID_FIL          6u
#define AAC_ID_END          7u

static inline uint32_t aac_band_slot(uint8_t is_short, uint8_t g, uint8_t sfb)
{
    return is_short ? ((uint32_t)g * 16u + (uint32_t)sfb) : (uint32_t)sfb;
}

void m4a_aac_dec_reset(m4a_aac_dec_t *dec)
{
    if (!dec) return;
    uint8_t sr  = dec->sr_idx;
    uint8_t nch = dec->out_channels;
    m4a_zero(dec, sizeof(*dec));
    dec->sr_idx       = sr;
    dec->out_channels = nch;
    dec->pns_rng      = 0x1F2E3D4Cu;
}

void m4a_aac_dec_init(m4a_aac_dec_t *dec, const m4a_stream_info_t *info)
{
    if (!dec || !info) return;
    m4a_zero(dec, sizeof(*dec));
    dec->sr_idx       = info->sr_idx;
    dec->out_channels = (uint8_t)((info->channels >= 2u) ? 2u : 1u);
    dec->pns_rng      = 0x1F2E3D4Cu;
}

/* O(1) 8-bit prefix + canonical fallback Huffman symbol index decoder (cb 0 = sf, 1..11 = spectral) */
static M4A_HOT int aac_huff_decode_local(m4a_bs_t *bs, uint8_t cb)
{
    uint32_t peek = bs_peek(bs, 19u);
    uint16_t f8   = k_m4a_hcb_fast8[cb][peek >> 11];
    if ((f8 & 0x8000u) == 0u) {
        uint32_t len = (uint32_t)(f8 >> 10);
        if (!bs_has(bs, len)) {
            return -1;
        }
        bs->bit_pos += len;
        return (int)(f8 & 0x3FFu);
    }
    uint32_t L       = (uint32_t)(f8 & 0x7FFFu);
    uint32_t max_len = (uint32_t)k_m4a_hcb_max_len[cb];
    while (L <= max_len) {
        uint32_t code = peek >> (19u - L);
        if (code < k_m4a_hcb_limit_code[cb][L]) {
            if (!bs_has(bs, L)) {
                return -1;
            }
            bs->bit_pos += L;
            return (int)((uint32_t)k_m4a_hcb_base_local[cb][L] + (code - k_m4a_hcb_first_code[cb][L]));
        }
        L++;
    }
    return -1;
}

static M4A_HOT int aac_decode_spectral_tuple(m4a_bs_t *bs, uint8_t cb, int16_t out[4])
{
    int local = aac_huff_decode_local(bs, cb);
    if (local < 0) {
        return -1;
    }
    const int8_t *tup = k_m4a_hcb_tuples[(uint32_t)k_m4a_hcb_sym_base[cb] + (uint32_t)local];
    uint8_t       prm = k_m4a_cb_params[cb];
    uint32_t      dim = 1u + ((prm >> 5) & 3u);
    int           uns = (prm >> 7) & 1;

#if defined(__arm__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    /* Keep this a single aligned word read from uncached flash. */
    uint32_t packed;
    __builtin_memcpy(&packed, __builtin_assume_aligned(tup, 4), sizeof(packed));
    __asm__("" : "+r"(packed));
    out[0] = (int8_t)packed;
    out[1] = (int8_t)(packed >> 8);
    out[2] = (int8_t)(packed >> 16);
    out[3] = (int8_t)(packed >> 24);
#else
    for (unsigned i = 0u; i < 4u; i++) out[i] = tup[i];
#endif

    if (uns) {
        uint32_t signs_needed = 0u;
        for (uint32_t i = 0u; i < dim; i++) {
            if (out[i] != 0) signs_needed++;
        }
        if (signs_needed > 0u) {
            if (!bs_has(bs, signs_needed)) {
                return -1;
            }
            uint32_t sbits = bs_read(bs, signs_needed);
            uint32_t mask  = 1u << (signs_needed - 1u);
            for (uint32_t i = 0u; i < dim; i++) {
                if (out[i] != 0) {
                    if (sbits & mask) {
                        out[i] = (int16_t)(-out[i]);
                    }
                    mask >>= 1;
                }
            }
        }
    }

    if (cb == AAC_ESC_HCB) {
        for (uint32_t i = 0u; i < 2u; i++) {
            if (out[i] == 16 || out[i] == -16) {
                uint32_t n = 0u;
                for (;;) {
                    if (!bs_has(bs, 1u)) {
                        return -1;
                    }
                    if (bs_read(bs, 1u) == 0u) {
                        break;
                    }
                    n++;
                    if (n > 8u) { /* ISO/IEC 14496-3 max |q| == 8191 => n <= 8 */
                        return -1;
                    }
                }
                uint32_t nbits = n + 4u;
                if (!bs_has(bs, nbits)) {
                    return -1;
                }
                int32_t mag = (int32_t)((1u << nbits) + bs_read(bs, nbits));
                out[i]      = (int16_t)((out[i] < 0) ? -mag : mag);
            }
        }
    }
    return 0;
}

static int aac_parse_ics_info(m4a_bs_t *bs, uint8_t sr_idx, m4a_ics_t *ics)
{
    if (!bs_has(bs, 4u)) {
        return -1;
    }
    if (bs_read(bs, 1u) != 0u) { /* ics_reserved_bit */
        return -1;
    }
    ics->window_sequence = (uint8_t)bs_read(bs, 2u);
    ics->window_shape    = (uint8_t)bs_read(bs, 1u);

    if (ics->window_sequence == AAC_WIN_EIGHT_SHORT) {
        if (!bs_has(bs, 11u)) {
            return -1;
        }
        uint8_t max_sfb = (uint8_t)bs_read(bs, 4u);
        uint8_t grouping = (uint8_t)bs_read(bs, 7u);
        if (max_sfb > k_m4a_num_swb_short[sr_idx]) {
            return -1;
        }
        ics->max_sfb                = max_sfb;
        ics->num_windows            = 8u;
        ics->num_window_groups      = 1u;
        ics->window_group_length[0] = 1u;
        for (uint8_t i = 0u; i < 7u; i++) {
            if ((grouping & (uint8_t)(1u << (6u - i))) != 0u) {
                ics->window_group_length[ics->num_window_groups - 1u]++;
            } else {
                ics->window_group_length[ics->num_window_groups++] = 1u;
            }
        }
    } else {
        if (!bs_has(bs, 7u)) {
            return -1;
        }
        uint8_t max_sfb  = (uint8_t)bs_read(bs, 6u);
        uint8_t pred_pre = (uint8_t)bs_read(bs, 1u);
        if (pred_pre != 0u || max_sfb > k_m4a_num_swb_long[sr_idx]) {
            return -1; /* AAC-LC forbids Main/LTP predictor_data_present */
        }
        ics->max_sfb                = max_sfb;
        ics->num_windows            = 1u;
        ics->num_window_groups      = 1u;
        ics->window_group_length[0] = 1u;
    }
    return 0;
}

static M4A_HOT int aac_decode_ics(m4a_bs_t *bs, uint8_t sr_idx, int common_window,
                          m4a_ics_t *ics, float *spec)
{
    if (!bs_has(bs, 8u)) {
        return -1;
    }
    ics->global_gain = (uint8_t)bs_read(bs, 8u);

    if (!common_window) {
        if (aac_parse_ics_info(bs, sr_idx, ics) != 0) {
            return -1;
        }
    }

    uint8_t is_short  = (ics->window_sequence == AAC_WIN_EIGHT_SHORT) ? 1u : 0u;
    uint32_t sect_bits = is_short ? 3u : 5u;
    uint32_t sect_esc  = is_short ? 7u : 31u;

    /* 1. section_data() */
    for (uint8_t g = 0u; g < ics->num_window_groups; g++) {
        uint8_t k = 0u;
        unsigned guard = 0u;
        while (k < ics->max_sfb) {
            if (++guard > 64u || !bs_has(bs, 4u + sect_bits)) {
                return -1;
            }
            uint8_t cb = (uint8_t)bs_read(bs, 4u);
            if (cb == 12u) { /* codebook 12 is reserved in ISO/IEC 14496-3 */
                return -1;
            }
            uint32_t slen = 0u;
            for (;;) {
                if (!bs_has(bs, sect_bits)) {
                    return -1;
                }
                uint32_t incr = bs_read(bs, sect_bits);
                slen += incr;
                if ((uint32_t)k + slen > (uint32_t)ics->max_sfb) {
                    return -1;
                }
                if (incr != sect_esc) {
                    break;
                }
            }
            for (uint32_t s = 0u; s < slen; s++) {
                uint32_t slot = aac_band_slot(is_short, g, (uint8_t)(k + s));
                ics->sfb_cb[slot] = cb;
            }
            k = (uint8_t)(k + slen);
        }
    }

    /* 2. scale_factor_data() */
    int32_t sf         = (int32_t)ics->global_gain;
    int32_t is_pos     = 0;
    int32_t noise_nrg  = (int32_t)ics->global_gain - 90;
    int     noise_first = 1;

    for (uint8_t g = 0u; g < ics->num_window_groups; g++) {
        for (uint8_t sfb = 0u; sfb < ics->max_sfb; sfb++) {
            uint32_t slot = aac_band_slot(is_short, g, sfb);
            uint8_t  cb   = ics->sfb_cb[slot];
            if (cb == AAC_ZERO_HCB) {
                ics->sf_idx[slot] = 0;
            } else if (cb == AAC_INTENSITY_HCB || cb == AAC_INTENSITY_HCB2) {
                int sym = aac_huff_decode_local(bs, 0u);
                if (sym < 0) return -1;
                is_pos += (int32_t)k_m4a_hcb_sf_sym[sym] - 60;
                if (is_pos < -1024) is_pos = -1024;
                if (is_pos > 1024)  is_pos = 1024;
                ics->sf_idx[slot] = (int16_t)is_pos;
            } else if (cb == AAC_NOISE_HCB) {
                int32_t dpcm;
                if (noise_first) {
                    if (!bs_has(bs, 9u)) return -1;
                    dpcm        = (int32_t)bs_read(bs, 9u) - 256;
                    noise_first = 0;
                } else {
                    int sym = aac_huff_decode_local(bs, 0u);
                    if (sym < 0) return -1;
                    dpcm = (int32_t)k_m4a_hcb_sf_sym[sym] - 60;
                }
                noise_nrg += dpcm;
                if (noise_nrg < -1024) noise_nrg = -1024;
                if (noise_nrg > 1024)  noise_nrg = 1024;
                ics->sf_idx[slot] = (int16_t)noise_nrg;
            } else {
                int sym = aac_huff_decode_local(bs, 0u);
                if (sym < 0) return -1;
                sf += (int32_t)k_m4a_hcb_sf_sym[sym] - 60;
                if (sf < 0 || sf > 255) {
                    return -1;
                }
                ics->sf_idx[slot] = (int16_t)sf;
            }
        }
    }

    /* 3. pulse_data() */
    if (!bs_has(bs, 1u)) return -1;
    ics->pulse_present = (uint8_t)bs_read(bs, 1u);
    uint16_t pulse_bin[4] = { 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
    int16_t  pulse_amp[4] = { 0, 0, 0, 0 };
    if (ics->pulse_present) {
        if (is_short || !bs_has(bs, 8u)) {
            return -1;
        }
        ics->num_pulse       = (uint8_t)(bs_read(bs, 2u) + 1u);
        ics->pulse_start_sfb = (uint8_t)bs_read(bs, 6u);
        if (ics->pulse_start_sfb >= k_m4a_num_swb_long[sr_idx]) {
            return -1;
        }
        const uint16_t *swb_long = &k_m4a_swb_long_off[k_m4a_swb_long_idx[sr_idx]];
        uint32_t ppos = swb_long[ics->pulse_start_sfb];
        for (uint8_t i = 0u; i < ics->num_pulse; i++) {
            if (!bs_has(bs, 9u)) return -1;
            ics->pulse_off[i] = (uint8_t)bs_read(bs, 5u);
            ics->pulse_amp[i] = (uint8_t)bs_read(bs, 4u);
            ppos += (uint32_t)ics->pulse_off[i];
            if (ppos >= 1024u) {
                return -1;
            }
            pulse_bin[i] = (uint16_t)ppos;
            pulse_amp[i] = (int16_t)ics->pulse_amp[i];
        }
    }

    /* 4. tns_data() */
    if (!bs_has(bs, 1u)) return -1;
    ics->tns_n_filt = 0u;
    if (bs_read(bs, 1u)) {
        uint32_t n_filt_bits = is_short ? 1u : 2u;
        uint32_t len_bits    = is_short ? 4u : 6u;
        uint32_t ord_bits    = is_short ? 3u : 5u;
        uint8_t  max_ord_lc  = is_short ? 7u : 12u;

        for (uint8_t w = 0u; w < ics->num_windows; w++) {
            if (!bs_has(bs, n_filt_bits)) return -1;
            uint32_t nf = bs_read(bs, n_filt_bits);
            uint8_t  coef_res = 0u;
            if (nf > 0u) {
                if (!bs_has(bs, 1u)) return -1;
                coef_res = (uint8_t)bs_read(bs, 1u);
            }
            for (uint32_t f = 0u; f < nf; f++) {
                if (!bs_has(bs, len_bits + ord_bits)) return -1;
                uint8_t flen = (uint8_t)bs_read(bs, len_bits);
                uint8_t ford = (uint8_t)bs_read(bs, ord_bits);
                uint8_t fdir = 0u, fcmp = 0u;
                uint8_t q_coef[16];
                m4a_zero(q_coef, sizeof(q_coef));
                if (ford > 0u) {
                    if (!bs_has(bs, 2u)) return -1;
                    fdir = (uint8_t)bs_read(bs, 1u);
                    fcmp = (uint8_t)bs_read(bs, 1u);
                    uint32_t cbits = 3u + (uint32_t)coef_res - (uint32_t)fcmp;
                    if (!bs_has(bs, (uint32_t)ford * cbits)) return -1;
                    for (uint8_t ci = 0u; ci < ford; ci++) {
                        uint8_t cv = (uint8_t)bs_read(bs, cbits);
                        if (ci < 16u) {
                            q_coef[ci] = cv;
                        }
                    }
                }
                if (ics->tns_n_filt < 8u) {
                    m4a_tns_filt_t *dst = &ics->tns_filt[ics->tns_n_filt++];
                    dst->win           = w;
                    dst->length        = flen;
                    dst->order         = (ford > max_ord_lc) ? max_ord_lc : ford;
                    dst->direction     = fdir;
                    dst->coef_compress = fcmp;
                    dst->coef_res      = coef_res;
                    m4a_copy(dst->q_coef, q_coef, sizeof(q_coef));
                }
            }
        }
    }

    /* 5. gain_control_data() */
    if (!bs_has(bs, 1u)) return -1;
    if (bs_read(bs, 1u) != 0u) { /* SSR gain control unsupported in AAC-LC */
        return -1;
    }

    /* 6. spectral_data() */
    if (spec) {
        for (uint32_t i = 0u; i < 1024u; i++) {
            spec[i] = 0.0f;
        }
    }

    const uint16_t *swb = is_short
                        ? &k_m4a_swb_short_off[k_m4a_swb_short_idx[sr_idx]]
                        : &k_m4a_swb_long_off[k_m4a_swb_long_idx[sr_idx]];

    uint32_t group_off = 0u;
    for (uint8_t g = 0u; g < ics->num_window_groups; g++) {
        uint8_t glen = ics->window_group_length[g];
        for (uint8_t sfb = 0u; sfb < ics->max_sfb; sfb++) {
            uint32_t slot = aac_band_slot(is_short, g, sfb);
            uint8_t  cb   = ics->sfb_cb[slot];
            if (cb >= 1u && cb <= 11u) {
                uint32_t step  = (cb >= AAC_FIRST_PAIR_HCB) ? 2u : 4u;
                uint16_t start = swb[sfb];
                uint16_t end   = swb[sfb + 1u];
                float    scale = m4a_pow2_q4((int32_t)ics->sf_idx[slot] - 100);

                for (uint8_t w = 0u; w < glen; w++) {
                    uint32_t w_off = group_off + (uint32_t)w * 128u;
                    for (uint32_t bin = start; bin < end; bin += step) {
                        int16_t q[4];
                        if (aac_decode_spectral_tuple(bs, cb, q) != 0) {
                            return -1;
                        }
                        if (spec) {
                            if (ics->pulse_present) {
                                for (uint8_t pi = 0u; pi < ics->num_pulse; pi++) {
                                    uint16_t pk = pulse_bin[pi];
                                    if (pk >= bin && pk < bin + step) {
                                        uint32_t ti = pk - bin;
                                        if (q[ti] > 0) q[ti] = (int16_t)(q[ti] + pulse_amp[pi]);
                                        else           q[ti] = (int16_t)(q[ti] - pulse_amp[pi]);
                                    }
                                }
                            }
                            for (uint32_t ti = 0u; ti < step && (bin + ti) < end; ti++) {
                                int32_t  qv = (int32_t)q[ti];
                                uint32_t av = (uint32_t)((qv < 0) ? -qv : qv);
                                if (av > 8191u) av = 8191u;
                                float    dq = m4a_iq_pow43(av) * scale;
                                spec[w_off + bin + ti] = (qv < 0) ? -dq : dq;
                            }
                        }
                    }
                }
            }
        }
        group_off += (uint32_t)glen * 128u;
    }
    return 0;
}

static inline uint32_t aac_pns_next(uint32_t *rng)
{
    uint32_t x = *rng;
    x = x * 1664525u + 1013904223u;
    *rng = x;
    return x;
}

static void aac_apply_pns_single(const m4a_ics_t *ics, uint8_t sr_idx, float *spec, uint32_t *rng)
{
    uint8_t is_short = (ics->window_sequence == AAC_WIN_EIGHT_SHORT) ? 1u : 0u;
    const uint16_t *swb = is_short
                        ? &k_m4a_swb_short_off[k_m4a_swb_short_idx[sr_idx]]
                        : &k_m4a_swb_long_off[k_m4a_swb_long_idx[sr_idx]];
    uint32_t group_off = 0u;
    for (uint8_t g = 0u; g < ics->num_window_groups; g++) {
        uint8_t glen = ics->window_group_length[g];
        for (uint8_t w = 0u; w < glen; w++) {
            uint32_t off = group_off + (uint32_t)w * 128u;
            for (uint8_t sfb = 0u; sfb < ics->max_sfb; sfb++) {
                uint32_t slot = aac_band_slot(is_short, g, sfb);
                if (ics->sfb_cb[slot] == AAC_NOISE_HCB) {
                    float    scale = m4a_pow2_q4((int32_t)ics->sf_idx[slot]);
                    float    nrg   = 0.0f;
                    uint16_t s0    = swb[sfb];
                    uint16_t s1    = swb[sfb + 1u];
                    for (uint16_t b = s0; b < s1; b++) {
                        float r = (float)(int32_t)aac_pns_next(rng);
                        spec[off + b] = r;
                        nrg += r * r;
                    }
                    float norm = scale * m4a_inv_sqrt(nrg);
                    for (uint16_t b = s0; b < s1; b++) {
                        spec[off + b] *= norm;
                    }
                }
            }
        }
        group_off += (uint32_t)glen * 128u;
    }
}

static M4A_HOT void aac_apply_cpe_stereo_and_pns(const m4a_aac_work_t *work, uint8_t sr_idx,
                                         float *spec_l, float *spec_r, uint32_t *rng)
{
    const m4a_ics_t *ics_l = &work->ics[0];
    const m4a_ics_t *ics_r = &work->ics[1];

    /* 1. Mid/Side stereo (common_window only, non-noise / non-intensity bands) */
    if (work->common_window && work->ms_mask_present != 0u) {
        uint8_t is_short = (ics_l->window_sequence == AAC_WIN_EIGHT_SHORT) ? 1u : 0u;
        const uint16_t *swb = is_short
                            ? &k_m4a_swb_short_off[k_m4a_swb_short_idx[sr_idx]]
                            : &k_m4a_swb_long_off[k_m4a_swb_long_idx[sr_idx]];
        uint32_t group_off = 0u;
        for (uint8_t g = 0u; g < ics_l->num_window_groups; g++) {
            uint8_t glen = ics_l->window_group_length[g];
            for (uint8_t sfb = 0u; sfb < ics_l->max_sfb; sfb++) {
                uint32_t slot = aac_band_slot(is_short, g, sfb);
                if (work->ms_used[slot]) {
                    uint8_t cb_l = ics_l->sfb_cb[slot];
                    uint8_t cb_r = ics_r->sfb_cb[slot];
                    if (cb_l < AAC_NOISE_HCB && cb_r < AAC_NOISE_HCB) {
                        uint16_t s0 = swb[sfb];
                        uint16_t s1 = swb[sfb + 1u];
                        for (uint8_t w = 0u; w < glen; w++) {
                            uint32_t off = group_off + (uint32_t)w * 128u;
                            for (uint16_t b = s0; b < s1; b++) {
                                float m = spec_l[off + b];
                                float s = spec_r[off + b];
                                spec_l[off + b] = m + s;
                                spec_r[off + b] = m - s;
                            }
                        }
                    }
                }
            }
            group_off += (uint32_t)glen * 128u;
        }
    }

    /* 2. Perceptual Noise Substitution (with correlated stereo when ms_used is set) */
    if (work->common_window) {
        uint8_t is_short = (ics_l->window_sequence == AAC_WIN_EIGHT_SHORT) ? 1u : 0u;
        const uint16_t *swb = is_short
                            ? &k_m4a_swb_short_off[k_m4a_swb_short_idx[sr_idx]]
                            : &k_m4a_swb_long_off[k_m4a_swb_long_idx[sr_idx]];
        uint32_t group_off = 0u;
        for (uint8_t g = 0u; g < ics_l->num_window_groups; g++) {
            uint8_t glen = ics_l->window_group_length[g];
            for (uint8_t w = 0u; w < glen; w++) {
                uint32_t off = group_off + (uint32_t)w * 128u;
                for (uint8_t sfb = 0u; sfb < ics_l->max_sfb; sfb++) {
                    uint32_t slot  = aac_band_slot(is_short, g, sfb);
                    uint8_t  cb_l  = ics_l->sfb_cb[slot];
                    uint8_t  cb_r  = ics_r->sfb_cb[slot];
                    uint16_t s0    = swb[sfb];
                    uint16_t s1    = swb[sfb + 1u];
                    uint32_t saved = *rng;
                    if (cb_l == AAC_NOISE_HCB) {
                        float scale = m4a_pow2_q4((int32_t)ics_l->sf_idx[slot]);
                        float nrg   = 0.0f;
                        for (uint16_t b = s0; b < s1; b++) {
                            float r = (float)(int32_t)aac_pns_next(rng);
                            spec_l[off + b] = r;
                            nrg += r * r;
                        }
                        float norm = scale * m4a_inv_sqrt(nrg);
                        for (uint16_t b = s0; b < s1; b++) {
                            spec_l[off + b] *= norm;
                        }
                    }
                    if (cb_r == AAC_NOISE_HCB) {
                        uint32_t r_rng = (cb_l == AAC_NOISE_HCB && work->ms_used[slot]) ? saved : *rng;
                        float    scale = m4a_pow2_q4((int32_t)ics_r->sf_idx[slot]);
                        float    nrg   = 0.0f;
                        for (uint16_t b = s0; b < s1; b++) {
                            float r = (float)(int32_t)aac_pns_next(&r_rng);
                            spec_r[off + b] = r;
                            nrg += r * r;
                        }
                        float norm = scale * m4a_inv_sqrt(nrg);
                        for (uint16_t b = s0; b < s1; b++) {
                            spec_r[off + b] *= norm;
                        }
                        if (!(cb_l == AAC_NOISE_HCB && work->ms_used[slot])) {
                            *rng = r_rng;
                        }
                    }
                }
            }
            group_off += (uint32_t)glen * 128u;
        }
    } else {
        aac_apply_pns_single(ics_l, sr_idx, spec_l, rng);
        aac_apply_pns_single(ics_r, sr_idx, spec_r, rng);
    }

    /* 3. Intensity Stereo (common_window: copies scaled Left into Right) */
    if (work->common_window) {
        uint8_t is_short = (ics_r->window_sequence == AAC_WIN_EIGHT_SHORT) ? 1u : 0u;
        const uint16_t *swb = is_short
                            ? &k_m4a_swb_short_off[k_m4a_swb_short_idx[sr_idx]]
                            : &k_m4a_swb_long_off[k_m4a_swb_long_idx[sr_idx]];
        uint32_t group_off = 0u;
        for (uint8_t g = 0u; g < ics_r->num_window_groups; g++) {
            uint8_t glen = ics_r->window_group_length[g];
            for (uint8_t sfb = 0u; sfb < ics_r->max_sfb; sfb++) {
                uint32_t slot = aac_band_slot(is_short, g, sfb);
                uint8_t  cb_r = ics_r->sfb_cb[slot];
                if (cb_r == AAC_INTENSITY_HCB || cb_r == AAC_INTENSITY_HCB2) {
                    float gain = m4a_pow2_q4(-(int32_t)ics_r->sf_idx[slot]);
                    int   inv  = (cb_r == AAC_INTENSITY_HCB2) ? 1 : 0;
                    if (work->ms_used[slot]) {
                        inv ^= 1;
                    }
                    if (inv) {
                        gain = -gain;
                    }
                    uint16_t s0 = swb[sfb];
                    uint16_t s1 = swb[sfb + 1u];
                    for (uint8_t w = 0u; w < glen; w++) {
                        uint32_t off = group_off + (uint32_t)w * 128u;
                        for (uint16_t b = s0; b < s1; b++) {
                            spec_r[off + b] = spec_l[off + b] * gain;
                        }
                    }
                }
            }
            group_off += (uint32_t)glen * 128u;
        }
    }
}

/* The preceding bins already contain the predictor history in processing
 * order. At a band edge the missing history is zero. Keep the subtraction
 * order intact and make the direction constant in the inner loop. */
static inline __attribute__((always_inline)) void aac_tns_filter(float *p, int32_t size, int32_t order,
                                                                const float *restrict lpc, int32_t inc)
{
    for (int32_t i = 0; i < size; i++) {
        float *cur = p + i * inc;
        float val = *cur;
        int32_t count = i < order ? i : order;
        int32_t j = 1;
        for (; j + 3 <= count; j += 4) {
            val -= lpc[j]     * cur[-j * inc];
            val -= lpc[j + 1] * cur[-(j + 1) * inc];
            val -= lpc[j + 2] * cur[-(j + 2) * inc];
            val -= lpc[j + 3] * cur[-(j + 3) * inc];
        }
        for (; j <= count; j++) val -= lpc[j] * cur[-j * inc];
        *cur = val;
    }
}

static M4A_HOT void aac_apply_tns(const m4a_ics_t *ics, uint8_t sr_idx, float *spec, float lpc[16])
{
    if (ics->tns_n_filt == 0u) {
        return;
    }
    uint8_t is_short  = (ics->window_sequence == AAC_WIN_EIGHT_SHORT) ? 1u : 0u;
    uint8_t num_swb   = is_short ? k_m4a_num_swb_short[sr_idx] : k_m4a_num_swb_long[sr_idx];
    uint8_t tns_max_b = is_short ? k_m4a_tns_max_bands_short[sr_idx] : k_m4a_tns_max_bands_long[sr_idx];
    const uint16_t *swb = is_short
                        ? &k_m4a_swb_short_off[k_m4a_swb_short_idx[sr_idx]]
                        : &k_m4a_swb_long_off[k_m4a_swb_long_idx[sr_idx]];

    uint8_t cur_win = 0xFFu;
    uint8_t bottom  = num_swb;
    for (uint8_t fi = 0u; fi < ics->tns_n_filt; fi++) {
        const m4a_tns_filt_t *flt = &ics->tns_filt[fi];
        if (flt->win != cur_win) {
            cur_win = flt->win;
            bottom  = num_swb;
        }
        uint8_t top = bottom;
        bottom = (flt->length <= top) ? (uint8_t)(top - flt->length) : 0u;
        uint8_t ord = flt->order;
        if (ord == 0u) {
            continue;
        }

        /* Reflection coefficients -> LPC predictor */
        uint32_t iq_idx = 2u * (uint32_t)flt->coef_compress + (uint32_t)flt->coef_res;
        const float *iq = k_m4a_tns_iq[iq_idx & 3u];
        float rc[12], b[13];
        for (uint8_t i = 0u; i < ord; i++) {
            rc[i] = iq[flt->q_coef[i] & 15u];
        }
        lpc[0] = 1.0f;
        for (uint8_t m = 1u; m <= ord; m++) {
            for (uint8_t i = 1u; i < m; i++) {
                b[i] = lpc[i] + rc[m - 1u] * lpc[m - i];
            }
            for (uint8_t i = 1u; i < m; i++) {
                lpc[i] = b[i];
            }
            lpc[m] = rc[m - 1u];
        }

        uint8_t b0 = bottom;
        if (b0 > tns_max_b)    b0 = tns_max_b;
        if (b0 > ics->max_sfb) b0 = ics->max_sfb;
        uint8_t b1 = top;
        if (b1 > tns_max_b)    b1 = tns_max_b;
        if (b1 > ics->max_sfb) b1 = ics->max_sfb;

        uint16_t start = swb[b0];
        uint16_t end   = swb[b1];
        if (start >= end) {
            continue;
        }
        int32_t size = (int32_t)(end - start);
        int32_t inc  = flt->direction ? -1 : 1;
        float  *p    = &spec[(uint32_t)flt->win * 128u + (flt->direction ? (end - 1u) : start)];
        if (inc > 0) aac_tns_filter(p, size, ord, lpc, 1);
        else aac_tns_filter(p, size, ord, lpc, -1);
    }
}

/* =========================================================================
 * Fast O(N log N) In-Place IMDCT (n = 2048 long / n = 256 short)
 * ========================================================================= */

static inline uint16_t aac_bitrev16(uint16_t n)
{
#if defined(__arm__) && defined(__clang__)
    return __builtin_bitreverse16(n);   /* RBIT instead of two uncached flash reads */
#else
    return (uint16_t)(((uint16_t)k_m4a_bitrev8[n & 0xFFu] << 8) | (uint16_t)k_m4a_bitrev8[n >> 8]);
#endif
}

static M4A_HOT void aac_imdct(float *buf, uint32_t n, int folded)
{
    /* Use full-width counters so the Cortex-M4 can step pointers without
     * truncating the index after each butterfly. n is 256 or 2048. */
    const float *A  = (n == 2048u) ? k_m4a_imdct_a_2048 : k_m4a_imdct_a_256;
    const float *B  = (n == 2048u) ? k_m4a_imdct_b_2048 : k_m4a_imdct_b_256;
    const float *C  = (n == 2048u) ? k_m4a_imdct_c_2048 : k_m4a_imdct_c_256;
    const uint32_t ld   = (n == 2048u) ? 11u : 8u;
    const uint32_t n2   = n >> 1;
    const uint32_t n4   = n >> 2;
    const uint32_t n8   = n >> 3;

    /* Fold the odd mirror into the pre-rotation and the first butterfly.
     * Each input meets its own negation. Defer that factor of two to the
     * final power-of-two scale. Only the odd slots hold FFT results. */
    for (uint32_t k = 0u; k < n2; k += 4u) {
        uint32_t j = n2 - k - 4u;
        uint32_t t = j / 2u;
        float x = buf[j], y = buf[j + 2u];
        float u = -buf[k + 3u], v = -buf[k + 1u];
        float a = x * A[t] - y * A[t + 1u];
        float b = x * A[t + 1u] + y * A[t];
        float c = u * A[t + n4] - v * A[t + n4 + 1u];
        float d = u * A[t + n4 + 1u] + v * A[t + n4];
        buf[n2 + k + 3u] = a + c;
        buf[n2 + k + 1u] = b + d;
        buf[k + 3u] = (a - c) * A[j] - (b - d) * A[j + 1u];
        buf[k + 1u] = (b - d) * A[j] + (a - c) * A[j + 1u];
    }

    /* Remaining DIF FFT butterfly stages. */
    for (uint32_t l = 0u; l < ld - 3u; l++) {
        uint32_t k0    = n >> (l + 2u);
        uint32_t k1    = 1u << (l + 3u);
        uint32_t r_end = n >> (l + 4u);
        uint32_t s_end = 1u << (l + 1u);
        /* At r = 0 the twiddle is always (1, 0). This is a quarter
         * of all remaining butterflies in a long window. */
        for (uint32_t s = 0u; s < s_end; s++) {
            uint32_t i = n - 1u - 2u * k0 * s;
            uint32_t j = i - k0;
            float a = buf[i], b = buf[i - 2u], c = buf[j], d = buf[j - 2u];
            buf[i] = a + c;
            buf[i - 2u] = b + d;
            buf[j] = a - c;
            buf[j - 2u] = b - d;
        }
        for (uint32_t r = 1u, r4 = 4u; r < r_end; r++, r4 += 4u) {
            float wr = A[r * k1];
            float wi = A[r * k1 + 1u];
            for (uint32_t s = 0u, s2 = 0u; s < s_end; s++, s2 += 2u) {
                uint32_t i0 = n - 1u - k0 * s2 - r4;
                uint32_t i1 = n - 3u - k0 * s2 - r4;
                uint32_t j0 = n - 1u - k0 * (s2 + 1u) - r4;
                uint32_t j1 = n - 3u - k0 * (s2 + 1u) - r4;
                float a = buf[i0], b = buf[i1], c = buf[j0], d = buf[j1];
                buf[i0] = a + c;
                buf[i1] = b + d;
                buf[j0] = (a - c) * wr - (b - d) * wi;
                buf[j1] = (b - d) * wr + (a - c) * wi;
            }
        }
    }

    /* Read the odd slots in bit-reversed order. Mirroring the group
     * index also mirrors its reversal, so both sides of the C rotation
     * can feed the B rotation directly. The four results go into the
     * unused even slots, one folded quarter in each half of the buffer. */
    const float scale = n == 2048u ? 1.0f / 1024.0f : 1.0f / 128.0f;
    for (uint32_t k = 0u; k < n8; k++) {
        uint32_t r = 8u * (aac_bitrev16((uint16_t)k) >> (16u - ld + 3u));
        float a = buf[n - 1u - r], b = buf[n - 3u - r];
        float c = buf[r + 3u], d = buf[r + 1u];
        uint32_t t = 2u * k, m = n2 - 2u - t;
        float c0 = C[t], c1 = C[t + 1u];
        float x = 0.5f * (a + c + c1 * (a - c) + c0 * (b + d));
        float u = 0.5f * (a + c - c1 * (a - c) - c0 * (b + d));
        float y = 0.5f * (b - d + c1 * (b + d) - c0 * (a - c));
        float v = 0.5f * (-b + d + c1 * (b + d) - c0 * (a - c));
        buf[t]      = (u * B[m + 1u] - v * B[m]) * scale;
        buf[m]      = (x * B[t + 1u] - y * B[t]) * scale;
        buf[n2 + m] = -(x * B[t] + y * B[t + 1u]) * scale;
        buf[n2 + t] = -(u * B[m] + v * B[m + 1u]) * scale;
    }

    if (folded) return;

    /* Unfold both quarters. The second half is symmetric, the first odd. */
    for (uint32_t k = 0u; k < n4; k++) {
        buf[k]      = buf[2u * k];
        buf[n2 + k] = buf[n2 + 2u * k];
    }
    for (uint32_t k = 0u; k < n4; k++) {
        buf[n2 - 1u - k] = -buf[k];
        buf[n - 1u - k]  = buf[n2 + k];
    }
}

static inline float aac_prev_overlap(const m4a_aac_dec_t *dec, uint8_t ch, uint32_t i)
{
    if (dec->prev_long_right[ch]) {
        const float *w_prev = dec->prev_win_shape[ch] ? k_m4a_win_kbd_1024 : k_m4a_win_sin_1024;
        float        raw    = (i < 512u) ? dec->overlap[ch][i] : dec->overlap[ch][1023u - i];
        return raw * w_prev[1023u - i];
    }
    return (i < 576u) ? dec->overlap[ch][i] : 0.0f;
}

/*
 * Run filterbank on 2048-float contiguous workspace `samples` (samples[0..1023] = spec),
 * updating dec->overlap[ch] and writing quantized PCM into pcm_out[i * pcm_stride].
 */
static M4A_HOT void aac_filterbank_to_pcm(float *samples, m4a_aac_dec_t *dec, uint8_t ch,
                                  uint8_t wseq, uint8_t wshape,
                                  int16_t *pcm_out, uint32_t pcm_stride)
{
    uint8_t wshape_prev = dec->prev_win_shape[ch];

    switch (wseq) {
    case AAC_WIN_ONLY_LONG: {
        aac_imdct(samples, 2048u, dec->prev_long_right[ch]);
        const float *w_prev = wshape_prev ? k_m4a_win_kbd_1024 : k_m4a_win_sin_1024;
        if (dec->prev_long_right[ch]) {
            /* The two mirrored samples share the previous overlap and the
             * same window pair. Retire that overlap as soon as both have
             * been emitted, with no second pass over the 1024-point window. */
            for (uint32_t i = 0u; i < 512u; i++) {
                uint32_t j = 1023u - i;
                float prev = dec->overlap[ch][i];
                float left = w_prev[i], right = w_prev[j];
                float sample = samples[2u * i];
                float x = prev * right + sample * left;
                float y = prev * left - sample * right;
                pcm_out[i * pcm_stride] = m4a_clamp_s16(x);
                pcm_out[j * pcm_stride] = m4a_clamp_s16(y);
                dec->overlap[ch][i] = samples[1024u + 2u * i];
            }
        } else {
            for (uint32_t i = 0u; i < 1024u; i++) {
                float y = aac_prev_overlap(dec, ch, i) + samples[i] * w_prev[i];
                pcm_out[i * pcm_stride] = m4a_clamp_s16(y);
            }
            for (uint32_t i = 0u; i < 512u; i++) dec->overlap[ch][i] = samples[1024u + i];
        }
        dec->prev_long_right[ch] = 1u;
        break;
    }

    case AAC_WIN_LONG_START: {
        aac_imdct(samples, 2048u, 0);
        const float *w_cur  = wshape      ? k_m4a_win_kbd_128  : k_m4a_win_sin_128;
        const float *w_prev = wshape_prev ? k_m4a_win_kbd_1024 : k_m4a_win_sin_1024;
        for (uint32_t i = 0u; i < 1024u; i++) {
            float y = aac_prev_overlap(dec, ch, i) + samples[i] * w_prev[i];
            pcm_out[i * pcm_stride] = m4a_clamp_s16(y);
        }
        for (uint32_t i = 0u; i < 448u; i++) {
            dec->overlap[ch][i] = samples[1024u + i];
        }
        for (uint32_t i = 0u; i < 128u; i++) {
            dec->overlap[ch][448u + i] = samples[1024u + 448u + i] * w_cur[127u - i];
        }
        dec->prev_long_right[ch] = 0u;
        break;
    }

    case AAC_WIN_EIGHT_SHORT: {
        for (int w = 7; w >= 1; w--) {
            __builtin_memcpy(&samples[(uint32_t)w * 256u], &samples[(uint32_t)w * 128u], 128u * sizeof(float));
        }
        for (uint32_t w = 0u; w < 8u; w++) {
            aac_imdct(&samples[w * 256u], 256u, 0);
        }
        const float *w_cur  = wshape      ? k_m4a_win_kbd_128 : k_m4a_win_sin_128;
        const float *w_prev = wshape_prev ? k_m4a_win_kbd_128 : k_m4a_win_sin_128;

        /* First 448 output samples come purely from previous overlap */
        for (uint32_t i = 0u; i < 448u; i++) {
            pcm_out[i * pcm_stride] = m4a_clamp_s16(aac_prev_overlap(dec, ch, i));
        }
        /* 448..575: prev_overlap + win0 left */
        for (uint32_t i = 0u; i < 128u; i++) {
            float y = aac_prev_overlap(dec, ch, 448u + i) + samples[0u * 256u + i] * w_prev[i];
            pcm_out[(448u + i) * pcm_stride] = m4a_clamp_s16(y);
        }
        /* 576..703: prev_overlap + win0 right + win1 left */
        for (uint32_t i = 0u; i < 128u; i++) {
            float y = aac_prev_overlap(dec, ch, 576u + i)
                    + samples[0u * 256u + 128u + i] * w_cur[127u - i]
                    + samples[1u * 256u + i]        * w_cur[i];
            pcm_out[(576u + i) * pcm_stride] = m4a_clamp_s16(y);
        }
        /* 704..831: prev_overlap + win1 right + win2 left */
        for (uint32_t i = 0u; i < 128u; i++) {
            float y = aac_prev_overlap(dec, ch, 704u + i)
                    + samples[1u * 256u + 128u + i] * w_cur[127u - i]
                    + samples[2u * 256u + i]        * w_cur[i];
            pcm_out[(704u + i) * pcm_stride] = m4a_clamp_s16(y);
        }
        /* 832..959: prev_overlap + win2 right + win3 left */
        for (uint32_t i = 0u; i < 128u; i++) {
            float y = aac_prev_overlap(dec, ch, 832u + i)
                    + samples[2u * 256u + 128u + i] * w_cur[127u - i]
                    + samples[3u * 256u + i]        * w_cur[i];
            pcm_out[(832u + i) * pcm_stride] = m4a_clamp_s16(y);
        }
        /* 960..1023 (64 samples): prev_overlap + first half of (win3 right + win4 left) */
        for (uint32_t i = 0u; i < 64u; i++) {
            float y = aac_prev_overlap(dec, ch, 960u + i)
                    + samples[3u * 256u + 128u + i] * w_cur[127u - i]
                    + samples[4u * 256u + i]        * w_cur[i];
            pcm_out[(960u + i) * pcm_stride] = m4a_clamp_s16(y);
        }

        /* New overlap[0..575] from windows 3..7 */
        for (uint32_t i = 0u; i < 64u; i++) {
            dec->overlap[ch][i] = samples[3u * 256u + 192u + i] * w_cur[63u - i]
                                + samples[4u * 256u + 64u + i]  * w_cur[64u + i];
        }
        for (uint32_t i = 0u; i < 128u; i++) {
            dec->overlap[ch][64u + i]  = samples[4u * 256u + 128u + i] * w_cur[127u - i]
                                       + samples[5u * 256u + i]        * w_cur[i];
            dec->overlap[ch][192u + i] = samples[5u * 256u + 128u + i] * w_cur[127u - i]
                                       + samples[6u * 256u + i]        * w_cur[i];
            dec->overlap[ch][320u + i] = samples[6u * 256u + 128u + i] * w_cur[127u - i]
                                       + samples[7u * 256u + i]        * w_cur[i];
            dec->overlap[ch][448u + i] = samples[7u * 256u + 128u + i] * w_cur[127u - i];
        }
        dec->prev_long_right[ch] = 0u;
        break;
    }

    case AAC_WIN_LONG_STOP:
    default: {
        aac_imdct(samples, 2048u, 0);
        const float *w_prev = wshape_prev ? k_m4a_win_kbd_128 : k_m4a_win_sin_128;
        for (uint32_t i = 0u; i < 448u; i++) {
            pcm_out[i * pcm_stride] = m4a_clamp_s16(aac_prev_overlap(dec, ch, i));
        }
        for (uint32_t i = 0u; i < 128u; i++) {
            float y = aac_prev_overlap(dec, ch, 448u + i) + samples[448u + i] * w_prev[i];
            pcm_out[(448u + i) * pcm_stride] = m4a_clamp_s16(y);
        }
        for (uint32_t i = 576u; i < 1024u; i++) {
            float y = aac_prev_overlap(dec, ch, i) + samples[i];
            pcm_out[i * pcm_stride] = m4a_clamp_s16(y);
        }
        for (uint32_t i = 0u; i < 512u; i++) {
            dec->overlap[ch][i] = samples[1024u + i];
        }
        dec->prev_long_right[ch] = 1u;
        break;
    }
    }

    dec->prev_win_shape[ch] = wshape;
}

static M4A_HOT int aac_decode_frame(openfw_m4a_scratch_t *ws, uint32_t frame_len)
{
    m4a_aac_dec_t  *dec  = &ws->dec;
    m4a_aac_work_t *work = &ws->mid.io.u.work;
    if (dec->sr_idx < 3u || dec->sr_idx > 11u || dec->out_channels == 0u || dec->out_channels > 2u) {
        return -1;
    }

    m4a_bs_t bs;
    bs_init(&bs, ws->mid.io.in_buf, frame_len);

    uint8_t ch_decoded = 0u;
    uint8_t wseq[2]    = { AAC_WIN_ONLY_LONG, AAC_WIN_ONLY_LONG };
    uint8_t wshape[2]  = { dec->prev_win_shape[0], dec->prev_win_shape[1] };

    for (unsigned elem_guard = 0u; elem_guard < 32u; elem_guard++) {
        if (!bs_has(&bs, 3u)) {
            return -1;
        }
        uint32_t id = bs_read(&bs, 3u);
        if (id == AAC_ID_END) {
            bs_byte_align(&bs);
            break;
        }

        if (id == AAC_ID_SCE || id == AAC_ID_LFE) {
            if (!bs_has(&bs, 4u)) return -1;
            (void)bs_read(&bs, 4u); /* element_instance_tag */
            float     *dst_spec = (float *)0;
            uint8_t    slot     = 0u;
            if (id == AAC_ID_SCE && ch_decoded < 2u) {
                slot     = ch_decoded;
                dst_spec = (slot == 0u) ? ws->spec0 : ws->spec1;
            }
            m4a_ics_t *ics = &work->ics[slot];
            m4a_zero(ics, sizeof(*ics));
            if (aac_decode_ics(&bs, dec->sr_idx, 0, ics, dst_spec) != 0) {
                return -1;
            }
            if (dst_spec) {
                aac_apply_pns_single(ics, dec->sr_idx, dst_spec, &dec->pns_rng);
                aac_apply_tns(ics, dec->sr_idx, dst_spec, work->lpc);
                wseq[slot]   = ics->window_sequence;
                wshape[slot] = ics->window_shape;
                ch_decoded++;
            }
        } else if (id == AAC_ID_CPE) {
            if (!bs_has(&bs, 5u)) return -1;
            (void)bs_read(&bs, 4u); /* element_instance_tag */
            work->common_window   = (uint8_t)bs_read(&bs, 1u);
            work->ms_mask_present = 0u;
            m4a_zero(work->ms_used, sizeof(work->ms_used));
            m4a_zero(&work->ics[0], sizeof(work->ics[0]));
            m4a_zero(&work->ics[1], sizeof(work->ics[1]));

            if (work->common_window) {
                if (aac_parse_ics_info(&bs, dec->sr_idx, &work->ics[0]) != 0) {
                    return -1;
                }
                work->ics[1] = work->ics[0];
                if (!bs_has(&bs, 2u)) return -1;
                work->ms_mask_present = (uint8_t)bs_read(&bs, 2u);
                if (work->ms_mask_present == 3u) {
                    return -1; /* reserved */
                }
                uint8_t is_short = (work->ics[0].window_sequence == AAC_WIN_EIGHT_SHORT) ? 1u : 0u;
                if (work->ms_mask_present == 1u) {
                    uint32_t bits = (uint32_t)work->ics[0].num_window_groups * (uint32_t)work->ics[0].max_sfb;
                    if (!bs_has(&bs, bits)) return -1;
                    for (uint8_t g = 0u; g < work->ics[0].num_window_groups; g++) {
                        for (uint8_t sfb = 0u; sfb < work->ics[0].max_sfb; sfb++) {
                            work->ms_used[aac_band_slot(is_short, g, sfb)] = (uint8_t)bs_read(&bs, 1u);
                        }
                    }
                } else if (work->ms_mask_present == 2u) {
                    for (uint32_t k = 0u; k < 128u; k++) {
                        work->ms_used[k] = 1u;
                    }
                }
            }

            int keep = (ch_decoded == 0u) ? 1 : 0;
            if (aac_decode_ics(&bs, dec->sr_idx, work->common_window, &work->ics[0],
                               keep ? ws->spec0 : (float *)0) != 0 ||
                aac_decode_ics(&bs, dec->sr_idx, work->common_window, &work->ics[1],
                               keep ? ws->spec1 : (float *)0) != 0) {
                return -1;
            }
            if (keep) {
                aac_apply_cpe_stereo_and_pns(work, dec->sr_idx, ws->spec0, ws->spec1, &dec->pns_rng);
                aac_apply_tns(&work->ics[0], dec->sr_idx, ws->spec0, work->lpc);
                aac_apply_tns(&work->ics[1], dec->sr_idx, ws->spec1, work->lpc);
                wseq[0]    = work->ics[0].window_sequence;
                wshape[0]  = work->ics[0].window_shape;
                wseq[1]    = work->ics[1].window_sequence;
                wshape[1]  = work->ics[1].window_shape;
                ch_decoded = 2u;
            }
        } else if (id == AAC_ID_FIL) {
            if (!bs_has(&bs, 4u)) return -1;
            uint32_t cnt = bs_read(&bs, 4u);
            if (cnt == 15u) {
                if (!bs_has(&bs, 8u)) return -1;
                cnt += bs_read(&bs, 8u) - 1u;
            }
            if (!bs_has(&bs, cnt * 8u)) return -1;
            bs.bit_pos += cnt * 8u;
        } else if (id == AAC_ID_DSE) {
            if (!bs_has(&bs, 13u)) return -1;
            (void)bs_read(&bs, 4u);
            uint32_t align_flag = bs_read(&bs, 1u);
            uint32_t cnt        = bs_read(&bs, 8u);
            if (cnt == 255u) {
                if (!bs_has(&bs, 8u)) return -1;
                cnt += bs_read(&bs, 8u);
            }
            if (align_flag) {
                bs_byte_align(&bs);
            }
            if (!bs_has(&bs, cnt * 8u)) return -1;
            bs.bit_pos += cnt * 8u;
        } else if (id == AAC_ID_PCE) {
            if (m4a_skip_or_parse_pce(&bs, (uint8_t *)0, (uint8_t *)0) != 0) {
                return -1;
            }
        } else {
            /* Unsupported coupling channel element (ID_CCE) */
            return -1;
        }
    }

    /*
     * Phase 2: Bitstream & work structs are finished.
     * { ws->spec0[0..1023], ws->mid.fb_hi[0..1023] } forms a 2048-float contiguous
     * IMDCT workspace!
     */
    if (ch_decoded == 0u) {
        for (uint32_t i = 0u; i < 1024u; i++) {
            ws->spec0[i] = 0.0f;
            ws->spec1[i] = 0.0f;
        }
        ch_decoded = dec->out_channels;
    }

    if (dec->out_channels == 1u) {
        aac_filterbank_to_pcm(ws->fb_work, dec, 0u, wseq[0], wshape[0], &ws->dec_pcm[0], 1u);
        if (ch_decoded >= 2u) {
            /* Downmix unexpected stereo CPE into mono output cleanly */
            __builtin_memcpy(ws->fb_work, ws->spec1, sizeof(ws->spec1));
            int16_t r_tmp;
            for (uint32_t i = 0u; i < 1024u; i++) {
                ws->fb_work[1024u + i] = 0.0f;
            }
            /* Run ch1 filterbank into dec_pcm[1024..2047] scratch tail then average */
            aac_filterbank_to_pcm(ws->fb_work, dec, 1u, wseq[1], wshape[1], &ws->dec_pcm[1024], 1u);
            for (uint32_t i = 0u; i < 1024u; i++) {
                r_tmp = ws->dec_pcm[1024u + i];
                ws->dec_pcm[i] = (int16_t)(((int32_t)ws->dec_pcm[i] + (int32_t)r_tmp) / 2);
            }
        }
    } else {
        aac_filterbank_to_pcm(ws->fb_work, dec, 0u, wseq[0], wshape[0], &ws->dec_pcm[0], 2u);
        if (ch_decoded >= 2u) {
            __builtin_memcpy(ws->fb_work, ws->spec1, sizeof(ws->spec1));
            aac_filterbank_to_pcm(ws->fb_work, dec, 1u, wseq[1], wshape[1], &ws->dec_pcm[1], 2u);
        } else {
            /* Mono SCE inside stereo track: duplicate channel 0 to Right */
            for (uint32_t i = 0u; i < 1024u; i++) {
                ws->dec_pcm[i * 2u + 1u] = ws->dec_pcm[i * 2u + 0u];
            }
        }
    }

    return (int)M4A_SAMPLES_PER_FRAME;
}

int m4a_aac_decode_frame(openfw_m4a_scratch_t *ws, uint32_t frame_len)
{
    if (!ws || frame_len == 0u || frame_len > M4A_MAX_FRAME_BYTES) {
        return -1;
    }
    openfw_codec_select(OPENFW_CODEC_AAC);
    return aac_decode_frame(ws, frame_len);
}
