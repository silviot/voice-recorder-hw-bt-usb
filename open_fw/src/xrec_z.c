/*
 * Smartlink SL6801 OpenFW Lossless XREZ Audio Block Codec (v1)
 *
 * Encode runs in zero-wait SRAM (.bt_fast.text on BT=1 ARM images) to compress
 * validated 16-bit LE PCM segments on-the-fly during +XREC:GETZ without stalling
 * flash XIP or audio DMA.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stddef.h>
#include "openfw_crypto.h"
#include "openfw_xrec_z.h"

#if defined(__arm__) && !defined(OPENFW_HOST_MMIO) && defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
#define XREC_Z_FAST __attribute__((section(".bt_fast.text")))
#else
#define XREC_Z_FAST
#endif

static inline uint16_t z_get_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void z_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void z_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline int16_t z_load_sample(const uint8_t *raw, uint32_t frame_idx, uint8_t ch_idx, uint8_t n_ch)
{
    uint32_t off = (frame_idx * (uint32_t)n_ch + (uint32_t)ch_idx) * 2u;
    uint16_t u   = z_get_le16(&raw[off]);
    return (int16_t)u;
}

static inline void z_store_sample(uint8_t *out, uint32_t frame_idx, uint8_t ch_idx, uint8_t n_ch, int16_t v)
{
    uint32_t off = (frame_idx * (uint32_t)n_ch + (uint32_t)ch_idx) * 2u;
    z_put_le16(&out[off], (uint16_t)v);
}

static inline int32_t z_predict(uint8_t order, int16_t s1, int16_t s2, int16_t s3)
{
    switch (order) {
    case 1u:
        return (int32_t)s1;
    case 2u:
        return 2 * (int32_t)s1 - (int32_t)s2;
    case 3u:
        return 3 * (int32_t)s1 - 3 * (int32_t)s2 + (int32_t)s3;
    default:
        return 0;
    }
}

static inline uint16_t z_zigzag16(uint16_t ures)
{
    uint16_t sign_mask = (ures & 0x8000u) ? 0xFFFFu : 0u;
    return (uint16_t)((ures << 1) ^ sign_mask);
}

static inline uint16_t z_unzigzag16(uint16_t zz)
{
    uint16_t mask = (uint16_t)(0u - (uint16_t)(zz & 1u));
    return (uint16_t)((zz >> 1) ^ mask);
}

static inline uint32_t z_ilog2_u32(uint32_t v)
{
#if defined(__GNUC__) || defined(__clang__)
    return (v > 1u) ? (31u - (uint32_t)__builtin_clz(v)) : 0u;
#else
    uint32_t b = 0u;
    while (v > 1u) {
        v >>= 1;
        b++;
    }
    return b;
#endif
}

typedef struct {
    uint8_t *out;
    uint32_t cap;
    uint32_t pos;
    uint32_t acc;
    uint32_t bits;
} z_bw_t;

XREC_Z_FAST static void bw_write(z_bw_t *bw, uint32_t nbits, uint32_t val)
{
    if (nbits == 0u) {
        return;
    }
    bw->acc = (bw->acc << nbits) | (val & ((1u << nbits) - 1u));
    bw->bits += nbits;
    while (bw->bits >= 8u) {
        bw->bits -= 8u;
        if (bw->pos < bw->cap) {
            bw->out[bw->pos] = (uint8_t)(bw->acc >> bw->bits);
        }
        bw->pos++;
    }
}

XREC_Z_FAST static uint32_t bw_flush(z_bw_t *bw)
{
    if (bw->bits > 0u) {
        uint8_t tail = (uint8_t)(bw->acc << (8u - bw->bits));
        if (bw->pos < bw->cap) {
            bw->out[bw->pos] = tail;
        }
        bw->pos++;
        bw->bits = 0u;
    }
    return bw->pos;
}

XREC_Z_FAST static uint32_t z_part_cost_rice(const uint16_t *zz, uint32_t n, uint8_t k)
{
    uint32_t bits = 4u;
    for (uint32_t i = 0u; i < n; i++) {
        uint16_t q = (uint16_t)(zz[i] >> k);
        if (q < 15u) {
            bits += (uint32_t)q + 1u + (uint32_t)k;
        } else {
            bits += 32u; /* 15 ones + zero + 16-bit full value */
        }
    }
    return bits;
}

XREC_Z_FAST static uint8_t z_pick_best_k(const uint16_t *zz, uint32_t n, uint32_t *out_bits)
{
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        sum += zz[i];
    }
    uint32_t mean = sum / n;
    /* Golomb-Rice optimum for geometric mean is near floor(log2(ln(2) * mean)) ~ floor(log2((mean * 11) >> 4)). */
    uint32_t est = (mean * 11u) >> 4;
    uint8_t k0 = (uint8_t)z_ilog2_u32(est > 0u ? est : 1u);
    if (k0 > 14u) {
        k0 = 14u;
    }

    uint8_t  best_k    = 15u;
    uint32_t best_bits = 4u + 16u * n; /* k=15 raw partition */

    /* Try candidate k values around k0 (plus k=0 when rare spikes raise the mean). */
    uint8_t k_lo = (k0 >= 2u) ? (uint8_t)(k0 - 2u) : 0u;
    uint8_t k_hi = (k0 + 2u <= 14u) ? (uint8_t)(k0 + 2u) : 14u;
    if (k_lo > 0u) {
        uint32_t c0 = z_part_cost_rice(zz, n, 0u);
        if (c0 < best_bits) {
            best_bits = c0;
            best_k    = 0u;
        }
    }
    for (uint8_t k = k_lo; k <= k_hi; k++) {
        uint32_t c = z_part_cost_rice(zz, n, k);
        if (c < best_bits) {
            best_bits = c;
            best_k    = k;
        }
    }
    *out_bits = best_bits;
    return best_k;
}

XREC_Z_FAST static uint8_t z_pick_best_order(const uint8_t *raw, uint32_t n_frames, uint8_t n_ch)
{
    uint32_t sum_zz[4] = { 0u, 0u, 0u, 0u };
    for (uint8_t c = 0u; c < n_ch; c++) {
        int16_t s1 = 0, s2 = 0, s3 = 0;
        for (uint32_t i = 0u; i < n_frames; i++) {
            int16_t s = z_load_sample(raw, i, c, n_ch);
            for (uint8_t ord = 0u; ord <= 3u; ord++) {
                if (i >= ord) {
                    int32_t pred = z_predict(ord, s1, s2, s3);
                    uint16_t ures = (uint16_t)((uint16_t)s - (uint16_t)(uint32_t)pred);
                    sum_zz[ord] += z_zigzag16(ures);
                }
            }
            s3 = s2;
            s2 = s1;
            s1 = s;
        }
    }

    uint8_t  best_ord  = 0u;
    uint32_t best_cost = 0xFFFFFFFFu;
    for (uint8_t ord = 0u; ord <= 3u; ord++) {
        if (n_frames <= (uint32_t)ord) {
            break;
        }
        uint32_t res_n = (n_frames - (uint32_t)ord) * (uint32_t)n_ch;
        uint32_t avg   = sum_zz[ord] / res_n;
        uint32_t est   = (uint32_t)ord * (uint32_t)n_ch * 16u +
                         res_n * (2u + z_ilog2_u32(avg + 1u));
        if (est < best_cost) {
            best_cost = est;
            best_ord  = ord;
        }
    }
    return best_ord;
}

XREC_Z_FAST uint16_t xrec_z_encode(const uint8_t *raw, uint16_t raw_len, uint8_t pcm_channels,
                                   uint8_t *out_wire, uint8_t *out_kind_hdr, uint8_t *out_param)
{
    if (!raw || !out_wire || !out_kind_hdr || !out_param || raw_len == 0u) {
        return 0u;
    }
    *out_param = 0u;

    if (pcm_channels < 1u || pcm_channels > 2u || raw_len < 2u ||
        (raw_len % (uint16_t)(2u * pcm_channels)) != 0u) {
        for (uint16_t i = 0u; i < raw_len; i++) {
            out_wire[i] = raw[i];
        }
        *out_kind_hdr = XREC_Z_KIND_RAW;
        return raw_len;
    }

    uint32_t n_s16 = raw_len / 2u;
    uint16_t c0    = z_get_le16(raw);
    int      all_const = (raw_len > 2u) ? 1 : 0;
    for (uint32_t i = 1u; all_const && i < n_s16; i++) {
        if (z_get_le16(&raw[i * 2u]) != c0) {
            all_const = 0;
        }
    }
    if (all_const) {
        z_put_le16(out_wire, c0);
        *out_kind_hdr = XREC_Z_KIND_CONST;
        return 2u;
    }

    uint32_t n_frames = raw_len / (uint32_t)(2u * pcm_channels);
    if (n_frames < 4u || n_frames > (XREC_Z_MAX_BLOCK / 2u)) {
        for (uint16_t i = 0u; i < raw_len; i++) {
            out_wire[i] = raw[i];
        }
        *out_kind_hdr = XREC_Z_KIND_RAW;
        return raw_len;
    }

    uint8_t  order = z_pick_best_order(raw, n_frames, pcm_channels);
    uint16_t zz[XREC_Z_MAX_BLOCK / 2u];
    uint8_t  k_part[2][4]; /* up to 512 / 128 = 4 partitions per channel */
    uint32_t total_bits = (uint32_t)pcm_channels * (uint32_t)order * 16u;

    z_bw_t bw = { out_wire, raw_len, 0u, 0u, 0u };
    for (uint8_t c = 0u; c < pcm_channels; c++) {
        int16_t s1 = 0, s2 = 0, s3 = 0;
        for (uint32_t i = 0u; i < n_frames; i++) {
            int16_t s = z_load_sample(raw, i, c, pcm_channels);
            if (i >= order) {
                int32_t  pred = z_predict(order, s1, s2, s3);
                uint16_t ures = (uint16_t)((uint16_t)s - (uint16_t)(uint32_t)pred);
                zz[i - order] = z_zigzag16(ures);
            }
            s3 = s2;
            s2 = s1;
            s1 = s;
        }
        uint32_t n_res = n_frames - (uint32_t)order;
        uint32_t p_idx = 0u;
        for (uint32_t off = 0u; off < n_res; off += XREC_Z_PART_SAMPLES) {
            uint32_t p_len = n_res - off;
            if (p_len > XREC_Z_PART_SAMPLES) {
                p_len = XREC_Z_PART_SAMPLES;
            }
            uint32_t p_bits = 0u;
            k_part[c][p_idx++] = z_pick_best_k(&zz[off], p_len, &p_bits);
            total_bits += p_bits;
        }
    }

    uint32_t wire_bytes = (total_bits + 7u) >> 3;
    if (wire_bytes >= raw_len) {
        for (uint16_t i = 0u; i < raw_len; i++) {
            out_wire[i] = raw[i];
        }
        *out_kind_hdr = XREC_Z_KIND_RAW;
        return raw_len;
    }

    /* Second pass: pack the chosen order & partitions cleanly now that we know it strictly shrinks. */
    for (uint8_t c = 0u; c < pcm_channels; c++) {
        int16_t s1 = 0, s2 = 0, s3 = 0;
        for (uint32_t i = 0u; i < order; i++) {
            int16_t s = z_load_sample(raw, i, c, pcm_channels);
            bw_write(&bw, 16u, (uint16_t)s);
            s3 = s2;
            s2 = s1;
            s1 = s;
        }
        for (uint32_t i = order; i < n_frames; i++) {
            int16_t  s    = z_load_sample(raw, i, c, pcm_channels);
            int32_t  pred = z_predict(order, s1, s2, s3);
            uint16_t ures = (uint16_t)((uint16_t)s - (uint16_t)(uint32_t)pred);
            zz[i - order] = z_zigzag16(ures);
            s3 = s2;
            s2 = s1;
            s1 = s;
        }
        uint32_t n_res = n_frames - (uint32_t)order;
        uint32_t p_idx = 0u;
        for (uint32_t off = 0u; off < n_res; off += XREC_Z_PART_SAMPLES) {
            uint32_t p_len = n_res - off;
            if (p_len > XREC_Z_PART_SAMPLES) {
                p_len = XREC_Z_PART_SAMPLES;
            }
            uint8_t k = k_part[c][p_idx++];
            bw_write(&bw, 4u, k);
            if (k == 15u) {
                for (uint32_t j = 0u; j < p_len; j++) {
                    bw_write(&bw, 16u, zz[off + j]);
                }
            } else {
                uint32_t mask = (k > 0u) ? ((1u << k) - 1u) : 0u;
                for (uint32_t j = 0u; j < p_len; j++) {
                    uint16_t v = zz[off + j];
                    uint16_t q = (uint16_t)(v >> k);
                    if (q < 15u) {
                        uint32_t unary = (q > 0u) ? (((1u << q) - 1u) << 1) : 0u;
                        bw_write(&bw, (uint32_t)q + 1u, unary);
                        bw_write(&bw, k, v & mask);
                    } else {
                        bw_write(&bw, 16u, 0xFFFEu);
                        bw_write(&bw, 16u, v);
                    }
                }
            }
        }
    }

    uint32_t packed = bw_flush(&bw);
    *out_kind_hdr   = XREC_Z_MAKE_RICE_HDR(pcm_channels, order);
    return (uint16_t)packed;
}

XREC_Z_FAST uint16_t xrec_z_pack_frame(uint8_t *out_frame, uint16_t req_id, uint32_t offset,
                                       uint16_t raw_len, uint16_t wire_len, uint8_t kind_hdr,
                                       uint8_t param, uint16_t pcm_crc16)
{
    out_frame[0] = XREC_Z_MAGIC_0;
    out_frame[1] = XREC_Z_MAGIC_1;
    out_frame[2] = XREC_Z_MAGIC_2;
    out_frame[3] = XREC_Z_MAGIC_3;
    z_put_le16(&out_frame[6], req_id);
    z_put_le32(&out_frame[8], offset);
    z_put_le16(&out_frame[12], raw_len);
    z_put_le16(&out_frame[14], wire_len);
    out_frame[16] = kind_hdr;
    out_frame[17] = param;
    z_put_le16(&out_frame[18], pcm_crc16);
    uint16_t wire_crc = openfw_crc16_ccitt_false(&out_frame[6], (uint32_t)(14u + wire_len));
    z_put_le16(&out_frame[4], wire_crc);
    return (uint16_t)(XREC_Z_HEADER_BYTES + wire_len);
}

typedef struct {
    const uint8_t *in;
    uint32_t       len;
    uint32_t       pos;
    uint32_t       acc;
    uint32_t       bits;
} z_br_t;

static int br_read(z_br_t *br, uint32_t nbits, uint32_t *out)
{
    if (nbits == 0u) {
        *out = 0u;
        return 0;
    }
    while (br->bits < nbits) {
        if (br->pos >= br->len) {
            return -1;
        }
        br->acc = (br->acc << 8) | br->in[br->pos++];
        br->bits += 8u;
    }
    br->bits -= nbits;
    *out = (br->acc >> br->bits) & ((1u << nbits) - 1u);
    return 0;
}

static int br_finish(const z_br_t *br)
{
    if (br->pos != br->len) {
        return -1;
    }
    if (br->bits > 0u && (br->acc & ((1u << br->bits) - 1u)) != 0u) {
        return -1;
    }
    return 0;
}

int xrec_z_decode(const uint8_t *wire, uint16_t wire_len, uint16_t raw_len,
                  uint8_t kind_hdr, uint8_t param, uint8_t *out_pcm)
{
    if (param != 0u || raw_len > XREC_Z_MAX_BLOCK) {
        return -1;
    }
    uint8_t kind = XREC_Z_HDR_KIND(kind_hdr);
    switch (kind) {
    case XREC_Z_KIND_END:
        return (kind_hdr == XREC_Z_KIND_END && raw_len == 0u && wire_len == 0u) ? 0 : -1;

    case XREC_Z_KIND_RAW:
        if (kind_hdr != XREC_Z_KIND_RAW || raw_len == 0u || wire_len != raw_len || !wire || !out_pcm) {
            return -1;
        }
        for (uint16_t i = 0u; i < raw_len; i++) {
            out_pcm[i] = wire[i];
        }
        return 0;

    case XREC_Z_KIND_CONST:
        if (kind_hdr != XREC_Z_KIND_CONST || raw_len < 2u || (raw_len & 1u) != 0u || wire_len != 2u ||
            !wire || !out_pcm) {
            return -1;
        }
        for (uint16_t i = 0u; i < raw_len; i += 2u) {
            out_pcm[i]      = wire[0];
            out_pcm[i + 1u] = wire[1];
        }
        return 0;

    case XREC_Z_KIND_RICE: {
        if ((kind_hdr & 0x90u) != 0u || !wire || !out_pcm || wire_len == 0u || wire_len >= raw_len || raw_len < 4u) {
            return -1;
        }
        uint8_t n_ch  = XREC_Z_HDR_CH(kind_hdr);
        uint8_t order = XREC_Z_HDR_ORDER(kind_hdr);
        if ((raw_len % (uint16_t)(2u * n_ch)) != 0u) {
            return -1;
        }
        uint32_t n_frames = raw_len / (uint32_t)(2u * n_ch);
        if (n_frames <= (uint32_t)order) {
            return -1;
        }
        z_br_t br = { wire, wire_len, 0u, 0u, 0u };
        for (uint8_t c = 0u; c < n_ch; c++) {
            int16_t s1 = 0, s2 = 0, s3 = 0;
            uint32_t i = 0u;
            for (; i < (uint32_t)order; i++) {
                uint32_t w = 0u;
                if (br_read(&br, 16u, &w) != 0) {
                    return -1;
                }
                int16_t s = (int16_t)(uint16_t)w;
                z_store_sample(out_pcm, i, c, n_ch, s);
                s3 = s2;
                s2 = s1;
                s1 = s;
            }
            while (i < n_frames) {
                uint32_t k = 0u;
                if (br_read(&br, 4u, &k) != 0) {
                    return -1;
                }
                uint32_t p_len = n_frames - i;
                if (p_len > XREC_Z_PART_SAMPLES) {
                    p_len = XREC_Z_PART_SAMPLES;
                }
                for (uint32_t j = 0u; j < p_len; j++) {
                    uint16_t zz = 0u;
                    if (k == 15u) {
                        uint32_t w = 0u;
                        if (br_read(&br, 16u, &w) != 0) {
                            return -1;
                        }
                        zz = (uint16_t)w;
                    } else {
                        uint32_t q = 0u;
                        while (q < 15u) {
                            uint32_t bit = 0u;
                            if (br_read(&br, 1u, &bit) != 0) {
                                return -1;
                            }
                            if (bit == 0u) {
                                break;
                            }
                            q++;
                        }
                        if (q == 15u) {
                            uint32_t stop_bit = 0u, full = 0u;
                            if (br_read(&br, 1u, &stop_bit) != 0 || stop_bit != 0u ||
                                br_read(&br, 16u, &full) != 0) {
                                return -1;
                            }
                            zz = (uint16_t)full;
                        } else {
                            uint32_t rem = 0u;
                            if (br_read(&br, k, &rem) != 0) {
                                return -1;
                            }
                            zz = (uint16_t)((q << k) | rem);
                        }
                    }
                    uint16_t ures = z_unzigzag16(zz);
                    int32_t  pred = z_predict(order, s1, s2, s3);
                    int16_t  s    = (int16_t)((uint16_t)(uint32_t)pred + ures);
                    z_store_sample(out_pcm, i, c, n_ch, s);
                    s3 = s2;
                    s2 = s1;
                    s1 = s;
                    i++;
                }
            }
        }
        return br_finish(&br);
    }

    default:
        return -1;
    }
}
