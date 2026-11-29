/*
 * Smartlink SL6801 OpenFW Lossless XREZ Audio Block Codec (v1)
 *
 * Framing and deterministic Rice-coded DPCM compressor for 16-bit LE PCM audio
 * streamed over +XREC:GETZ. Keeps SD WAV files and downloaded audio bit-exact.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_XREC_Z_H
#define OPENFW_XREC_Z_H

#include <stdint.h>

#define XREC_Z_MAGIC_0        'X'
#define XREC_Z_MAGIC_1        'R'
#define XREC_Z_MAGIC_2        'E'
#define XREC_Z_MAGIC_3        'Z'

#define XREC_Z_HEADER_BYTES   20u
#define XREC_Z_MAX_BLOCK      1024u
#define XREC_Z_PART_SAMPLES   128u

#define XREC_Z_KIND_RAW       0u
#define XREC_Z_KIND_CONST     1u
#define XREC_Z_KIND_RICE      2u
#define XREC_Z_KIND_END       3u

#define XREC_Z_HDR_KIND(kind_hdr)       ((uint8_t)((kind_hdr) & 0x07u))
#define XREC_Z_HDR_CH(kind_hdr)         ((uint8_t)((((kind_hdr) >> 3) & 0x01u) + 1u))
#define XREC_Z_HDR_ORDER(kind_hdr)      ((uint8_t)(((kind_hdr) >> 5) & 0x03u))
#define XREC_Z_MAKE_RICE_HDR(ch, order) \
    ((uint8_t)(XREC_Z_KIND_RICE | (((uint8_t)((ch) - 1u) & 0x01u) << 3) | (((uint8_t)(order) & 0x03u) << 5)))

/* Compress raw[0..raw_len) into out_wire (capacity >= raw_len).
 * pcm_channels: 0 = raw/non-PCM bytes, 1 = mono 16-bit LE PCM, 2 = stereo interleaved 16-bit LE PCM.
 * Never outputs more than raw_len bytes (falls back to XREC_Z_KIND_RAW). */
uint16_t xrec_z_encode(const uint8_t *raw, uint16_t raw_len, uint8_t pcm_channels,
                       uint8_t *out_wire, uint8_t *out_kind_hdr, uint8_t *out_param);

/* Write the 20-byte XREZ header into out_frame[0..19] assuming wire payload already sits at
 * out_frame[20..20 + wire_len). Returns total frame length (20 + wire_len). */
uint16_t xrec_z_pack_frame(uint8_t *out_frame, uint16_t req_id, uint32_t offset,
                           uint16_t raw_len, uint16_t wire_len, uint8_t kind_hdr,
                           uint8_t param, uint16_t pcm_crc16);

/* Decode wire[0..wire_len) into out_pcm (capacity >= raw_len). Returns 0 on success, -1 if malformed. */
int xrec_z_decode(const uint8_t *wire, uint16_t wire_len, uint16_t raw_len,
                  uint8_t kind_hdr, uint8_t param, uint8_t *out_pcm);

#endif /* OPENFW_XREC_Z_H */
