/*
 * Host unit tests for hardware-independent open_fw core libraries
 * (crypto.c, wav.c, exfat.c, usb_scsi.c, xrec_proto.c).
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openfw_apmem.h"
#include "openfw_bt_ui_pace.h"
#include "openfw_browse_scan.h"
#include "openfw_browse_nav.h"
#include "openfw_power_policy.h"
#include "openfw_crypto.h"
#include "openfw_cwx.h"
#include "openfw_fs.h"
#include "openfw_ui.h"
#include "openfw_usb_msc.h"
#include "openfw_wav.h"
#include "openfw_mp3.h"
#include "openfw_m4a.h"
#include "openfw_xrec.h"
#include "openfw_xrec_z.h"
#include "mp3_test_vec.h"
#include "m4a_test_vec.h"

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_le64(uint8_t *p, uint64_t v)
{
    put_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         | (uint32_t)p[3];
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void test_crypto(void)
{
    static const uint8_t key[32] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    };
    static const uint8_t nonce[16] = {
        0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
        0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
    };
    static const uint8_t expected_hmac[32] = {
        0xb1, 0x48, 0x97, 0x27, 0xb2, 0x60, 0x2a, 0x0e,
        0x04, 0x7c, 0xb2, 0x37, 0x58, 0x0a, 0x4c, 0x79,
        0x5a, 0xaf, 0x90, 0x23, 0xc5, 0xbc, 0x6b, 0x0b,
        0x86, 0x5c, 0x7f, 0xa1, 0x7e, 0x0a, 0x23, 0x67,
    };

    assert(openfw_crc16_ccitt_false((const uint8_t *)"123456789", 9u) == 0x29B1u);
    assert(openfw_crc16_ccitt_false((const uint8_t *)"", 0u) == 0xFFFFu);

    uint8_t mac[32];
    openfw_hmac_sha256(key, sizeof(key), nonce, sizeof(nonce), mac);
    assert(openfw_ct_memeq(mac, expected_hmac, 32u) == 1);

    uint8_t mac_bad[32];
    memcpy(mac_bad, mac, 32u);
    mac_bad[31] ^= 0x01u;
    assert(openfw_ct_memeq(mac, mac_bad, 32u) == 0);

    /* SHA-256 FIPS 180-4 2-block vector + multi-block direct-block fast path (aligned vs unaligned vs chunked) */
    static const char vec2[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    static const uint8_t exp_vec2[32] = {
        0x24, 0x8d, 0x6a, 0x61, 0xd2, 0x06, 0x38, 0xb8,
        0xe5, 0xc0, 0x26, 0x93, 0x0c, 0x3e, 0x60, 0x39,
        0xa3, 0x3c, 0xe4, 0x59, 0x64, 0xff, 0x21, 0x67,
        0xf6, 0xec, 0xed, 0xd4, 0x19, 0xdb, 0x06, 0xc1,
    };
    uint8_t d1[32], d2[32], d3[32];
    openfw_sha256((const uint8_t *)vec2, (uint32_t)(sizeof(vec2) - 1u), d1);
    assert(openfw_ct_memeq(d1, exp_vec2, 32u) == 1);

    uint8_t big[200] __attribute__((aligned(4)));
    for (uint32_t i = 0u; i < sizeof(big); i++) {
        big[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    }
    openfw_sha256(big + 1u, 195u, d1); /* unaligned multi-block */
    openfw_sha256_ctx_t sctx;
    openfw_sha256_init(&sctx);
    openfw_sha256_update(&sctx, big + 1u, 13u);
    openfw_sha256_update(&sctx, big + 14u, 128u);
    openfw_sha256_update(&sctx, big + 142u, 54u);
    openfw_sha256_final(&sctx, d2);
    assert(openfw_ct_memeq(d1, d2, 32u) == 1);

    uint8_t aligned_copy[196] __attribute__((aligned(4)));
    memcpy(aligned_copy, big + 1u, 195u);
    openfw_sha256(aligned_copy, 195u, d3); /* aligned multi-block */
    assert(openfw_ct_memeq(d1, d3, 32u) == 1);

    printf("  [PASS] crypto (CRC-16, SHA-256 direct-block, HMAC-SHA256 vector, ct_memeq)\n");
}

static void test_wav(void)
{
    uint8_t hdr[44];
    wav_info_t info;

    assert(wav_build_header(hdr, 16000u, 1u, 16u, 32000u) == 0);
    assert(wav_parse_header(hdr, &info) == 0);
    assert(info.sample_rate == 16000u);
    assert(info.channels == 1u);
    assert(info.bits_per_sample == 16u);
    assert(info.block_align == 2u);
    assert(info.byte_rate == 32000u);
    assert(info.data_bytes == 32000u);

    assert(wav_build_header(hdr, 16000u, 2u, 16u, 64000u) == 0);
    assert(wav_parse_header(hdr, &info) == 0);
    assert(info.block_align == 4u);
    assert(info.byte_rate == 64000u);
    printf("  [PASS] wav (mono blockAlign=2 & stereo blockAlign=4 build/parse)\n");
}

static void test_wav_stream_and_ima_adpcm(void)
{
    /* 1. PCM 16 kHz mono with an extra LIST chunk before data */
    uint8_t pcm_wav[64];
    memset(pcm_wav, 0, sizeof(pcm_wav));
    memcpy(&pcm_wav[0], "RIFF", 4u);
    put_le32(&pcm_wav[4], 56u);
    memcpy(&pcm_wav[8], "WAVEfmt ", 8u);
    put_le32(&pcm_wav[16], 16u);
    put_le16(&pcm_wav[20], WAV_FMT_PCM);
    put_le16(&pcm_wav[22], 1u);
    put_le32(&pcm_wav[24], 16000u);
    put_le32(&pcm_wav[28], 32000u);
    put_le16(&pcm_wav[32], 2u);
    put_le16(&pcm_wav[34], 16u);
    memcpy(&pcm_wav[36], "LIST", 4u);
    put_le32(&pcm_wav[40], 4u);
    memcpy(&pcm_wav[48], "data", 4u);
    put_le32(&pcm_wav[52], 32000u);

    wav_stream_info_t ws;
    assert(wav_parse_stream(pcm_wav, sizeof(pcm_wav), &ws) == 0);
    assert(ws.format_tag == WAV_FMT_PCM && ws.channels == 1u);
    assert(ws.sample_rate == 16000u && ws.data_offset == 56u && ws.data_bytes == 32000u);
    assert(ws.total_samples == 16000u && ws.duration_ms == 1000u);

    /* 2. Mono Microsoft IMA-ADPCM (16 kHz, block_align=256, 505 spb, fact chunk) */
    uint8_t ima_hdr[72];
    memset(ima_hdr, 0, sizeof(ima_hdr));
    memcpy(&ima_hdr[0], "RIFF", 4u);
    put_le32(&ima_hdr[4], 512u);
    memcpy(&ima_hdr[8], "WAVEfmt ", 8u);
    put_le32(&ima_hdr[16], 20u);
    put_le16(&ima_hdr[20], WAV_FMT_IMA_ADPCM);
    put_le16(&ima_hdr[22], 1u);
    put_le32(&ima_hdr[24], 16000u);
    put_le32(&ima_hdr[28], 8110u);
    put_le16(&ima_hdr[32], 256u);
    put_le16(&ima_hdr[34], 4u);
    put_le16(&ima_hdr[36], 2u);
    put_le16(&ima_hdr[38], 505u);
    memcpy(&ima_hdr[40], "fact", 4u);
    put_le32(&ima_hdr[44], 4u);
    put_le32(&ima_hdr[48], 32000u); /* 2000 ms */
    memcpy(&ima_hdr[52], "data", 4u);
    put_le32(&ima_hdr[56], 256u * 63u);

    assert(wav_parse_stream(ima_hdr, sizeof(ima_hdr), &ws) == 0);
    assert(ws.format_tag == WAV_FMT_IMA_ADPCM && ws.channels == 1u);
    assert(ws.block_align == 256u && ws.samples_per_block == 505u);
    assert(ws.data_offset == 60u && ws.duration_ms == 2000u);

    uint8_t mono_blk[256];
    memset(mono_blk, 0x22u, sizeof(mono_blk));
    put_le16(&mono_blk[0], (uint16_t)1000);
    mono_blk[2] = 20u;
    mono_blk[3] = 0u;
    int16_t mono_pcm[512];
    int nf = wav_decode_ima_adpcm_block(mono_blk, 256u, 1u, mono_pcm, 512u);
    assert(nf == 505 && mono_pcm[0] == 1000 && mono_pcm[1] == 1031 && mono_pcm[2] > mono_pcm[1]);

    /* 3. Stereo Microsoft IMA-ADPCM (block_align=512, 505 stereo frames) */
    put_le16(&ima_hdr[22], 2u);
    put_le16(&ima_hdr[32], 512u);
    assert(wav_parse_stream(ima_hdr, sizeof(ima_hdr), &ws) == 0);
    assert(ws.channels == 2u && ws.block_align == 512u && ws.samples_per_block == 505u);

    uint8_t st_blk[512];
    memset(st_blk, 0x11u, sizeof(st_blk));
    put_le16(&st_blk[0], (uint16_t)500);
    st_blk[2] = 15u;
    st_blk[3] = 0u;
    put_le16(&st_blk[4], (uint16_t)(uint16_t)-400);
    st_blk[6] = 15u;
    st_blk[7] = 0u;
    int16_t st_pcm[1024];
    nf = wav_decode_ima_adpcm_block(st_blk, 512u, 2u, st_pcm, 512u);
    assert(nf == 505 && st_pcm[0] == 500 && st_pcm[1] == -400);
    assert(st_pcm[2] > 500 && st_pcm[3] != st_pcm[2]);

    printf("  [PASS] wav_stream + IMA-ADPCM (PCM/LIST, mono & stereo block decode)\n");
}

typedef struct {
    const uint8_t *buf;
    uint32_t       len;
} mem_cwx_src_t;

static unsigned cwx_reads;
static int mem_cwx_read(void *user, uint32_t offset, void *dst, uint32_t len, uint32_t *out_read)
{
    cwx_reads++;
    const mem_cwx_src_t *src = (const mem_cwx_src_t *)user;
    if (offset >= src->len) {
        *out_read = 0u;
        return 0;
    }
    uint32_t avail = src->len - offset;
    uint32_t take  = (len < avail) ? len : avail;
    memcpy(dst, src->buf + offset, take);
    *out_read = take;
    return 0;
}

static void append_cwx_word(uint8_t *buf, uint32_t *pos, uint32_t start_ms, uint32_t end_ms,
                            uint8_t spk, uint8_t flags, const char *text)
{
    uint32_t tlen = (uint32_t)strlen(text);
    put_le32(&buf[*pos + 0u], start_ms);
    put_le32(&buf[*pos + 4u], end_ms);
    buf[*pos + 8u]  = spk;
    buf[*pos + 9u]  = flags;
    buf[*pos + 10u] = (uint8_t)tlen;
    memcpy(&buf[*pos + 11u], text, tlen);
    *pos += 11u + tlen;
}

static void test_cwr_scrub(void)
{
    /* Enough index entries to span multiple 512-byte reads. */
    enum { rows = 256, base = 100, index = base + rows * 19, end = index + rows * 8 };
    uint8_t bytes[end + 16] = {0};
    for (unsigned i = 0; i < rows; i++) {
        uint8_t *r = bytes + base + i * 19;
        r[2] = 1;
        put_le32(r + 4, i * 1000);
        put_le32(r + 8, i * 1000 + 500);
        r[13] = 30;
        memset(r + 14, 255, 4);
        r[18] = 128 + 87;
        put_le32(bytes + index + i * 8, i * 1000);
        put_le32(bytes + index + i * 8 + 4, i * 19);
    }
    memcpy(bytes + end, "CWR1", 4);
    put_le32(bytes + end + 4, base);
    put_le32(bytes + end + 8, rows);
    put_le32(bytes + end + 12, 1);
    mem_cwx_src_t data = {bytes, sizeof(bytes)};
    cwx_stream_t stream = {.read_fn = mem_cwx_read, .user = &data, .file_size = sizeof(bytes),
                           .word_count = 1, .speaker_count = 1};
    for (int dir = -1; dir <= 1; dir += 2) {
        cwr_pager_t p;
        cwx_tr_view_t v;
        assert(cwr_open(&p, &stream));
        unsigned target = dir < 0 ? 230000 : 10000;
        unsigned updates = 0;
        for (int poll = 0; poll < 32; poll++) {
            int result = cwr_update(&p, target + dir * poll * 3000, 0, 1, &v);
            assert(result >= 0);
            if (result > 0) {
                if (!updates) assert(v.lines[v.active_slot].line_id == (int)(target / 1000));
                updates++;
            }
        }
        assert(updates >= 4);
        for (int i = 0; i < 16; i++) cwr_update(&p, 120000, 0, 1, &v);
        assert(cwr_update(&p, 120000, 0, 0, &v) == 1 && v.lines[v.active_slot].line_id == 120);
    }
}

static void test_cwx_engine(void)
{
    uint8_t cwx_img[512];
    memset(cwx_img, 0, sizeof(cwx_img));

    uint32_t spk_off   = CWX_HEADER_SIZE;
    uint32_t seek_off  = spk_off + 2u * CWX_SPEAKER_SIZE;
    uint32_t words_off = seek_off + 3u * CWX_SEEK_SIZE;

    memcpy(&cwx_img[0], "CWX1", 4u);
    put_le16(&cwx_img[4], 1u);
    put_le16(&cwx_img[6], 2u);
    put_le32(&cwx_img[8], 2500u);
    put_le32(&cwx_img[12], 6u);
    put_le32(&cwx_img[16], spk_off);
    put_le32(&cwx_img[20], seek_off);
    put_le32(&cwx_img[24], 3u);
    put_le32(&cwx_img[28], words_off);
    memcpy(&cwx_img[32], "Cassini Test", 12u);

    put_le16(&cwx_img[spk_off + 0u], 0x07FFu);
    memcpy(&cwx_img[spk_off + 4u], "Alice", 5u);
    put_le16(&cwx_img[spk_off + CWX_SPEAKER_SIZE + 0u], 0xFFE0u);
    memcpy(&cwx_img[spk_off + CWX_SPEAKER_SIZE + 4u], "Bob", 3u);

    uint32_t wpos = words_off;
    uint32_t rel0 = wpos - words_off;
    append_cwx_word(cwx_img, &wpos, 100u, 400u, 0u, CWX_FLAG_TURN_START, "Hello");
    append_cwx_word(cwx_img, &wpos, 420u, 800u, 0u, 0u, "world");
    append_cwx_word(cwx_img, &wpos, 850u, 1150u, 0u, 0u, "here");
    uint32_t rel3 = wpos - words_off;
    append_cwx_word(cwx_img, &wpos, 1200u, 1500u, 1u, CWX_FLAG_TURN_START, "Yes");
    append_cwx_word(cwx_img, &wpos, 1550u, 1950u, 1u, 0u, "indeed");
    uint32_t rel5 = wpos - words_off;
    append_cwx_word(cwx_img, &wpos, 2000u, 2400u, 1u, 0u, "done!");

    put_le32(&cwx_img[seek_off + 0u], rel0); put_le32(&cwx_img[seek_off + 4u], 0u);
    put_le32(&cwx_img[seek_off + 8u], rel3); put_le32(&cwx_img[seek_off + 12u], 3u);
    put_le32(&cwx_img[seek_off + 16u], rel5); put_le32(&cwx_img[seek_off + 20u], 5u);

    mem_cwx_src_t src = { cwx_img, wpos };
    cwx_stream_t cwx;
    assert(cwx_open(&cwx, mem_cwx_read, &src, wpos) == 0);
    assert(cwx.speaker_count == 2u && cwx.word_count == 6u && cwx.duration_ms == 2500u);
    assert(strcmp(cwx.title, "Cassini Test") == 0);
    {
        cwr_pager_t pager;
        cwx_tr_view_t v;
        assert(!cwr_open(&pager, &cwx));
        /* Two rows, RTL spans, a literal then five zero runs. */
        uint8_t *r = cwx_img + wpos;
        for (unsigned i = 0; i < 2; i++) {
            uint8_t *row = r + i * 21;
            row[0] = i;
            row[1] = row[2] = 1;
            put_le32(row + 4, i * 1200);
            put_le32(row + 8, i * 1200 + 500);
            row[12] = i ? 0 : 90;
            row[13] = i ? 40 : 150;
            row[15] = 0xA5;
            memset(row + 16, 255, 4);
            row[20] = 128 + 86;
            put_le32(r + 42 + i * 8, i * 1200);
            put_le32(r + 46 + i * 8, i * 21);
        }
        memcpy(r + 58, "CWR1", 4);
        put_le32(r + 62, wpos);
        put_le32(r + 66, 2);
        put_le32(r + 70, 6);
        mem_cwx_src_t decorated = {cwx_img, wpos + 74};
        cwx_stream_t ext;
        assert(!cwx_open(&ext, mem_cwx_read, &decorated, decorated.len));
        assert(cwr_open(&pager, &ext));
        assert(cwr_update(&pager, 100, 0, 0, &v) == 0);
        assert(cwr_update(&pager, 100, 0, 1, &v) == 1);
        assert(v.word_start == 90 && v.word_len == 60 && v.spoken_len == 1);
        assert(cwr_page(CWR_PLAYER)[0] == 0xA5 && cwr_page(CWR_PLAYER)[599] == 0);
        assert(cwr_update(&pager, 900, 0, 1, &v) == 1 && v.word_len == 0);
        assert(cwr_update(&pager, 1250, 0, 0, &v) == 1 && v.active_slot == 2 && v.word_len == 40);
        assert(cwr_update(&pager, 100, 0, 1, &v) == 1 && v.active_slot == 1);
        r[20]++; /* RLE overflow */
        ext.cache_len = 0;
        assert(cwr_open(&pager, &ext) && cwr_update(&pager, 0, 0, 1, &v) < 0);
        put_le32(r + 66, UINT32_MAX);
        ext.cache_len = 0;
        assert(!cwr_open(&pager, &ext));
    }
    assert(strcmp(cwx_speaker_label(&cwx, 0u), "Alice") == 0);
    assert(strcmp(cwx_speaker_label(&cwx, 1u), "Bob") == 0);
    assert(cwx_speaker_color(&cwx, 0u) == 0x07FFu && cwx_speaker_color(&cwx, 1u) == 0xFFE0u);

    assert(cwx_seek_ms(&cwx, 1200u) == 0);
    cwx_word_t wd;
    assert(cwx_next_word(&cwx, &wd) == 1);
    assert(wd.word_idx == 3u && wd.speaker_idx == 1u &&
           (wd.flags & CWX_FLAG_TURN_START) != 0u && strcmp(wd.text, "Yes") == 0);

    cwx_word_t win[4];
    int active = -1;
    int n = cwx_read_window(&cwx, 1300u, win, 4u, &active);
    assert(n > 0 && active >= 0 && active < n && strcmp(win[active].text, "Yes") == 0);

    n = cwx_read_window(&cwx, 2100u, win, 4u, &active);
    assert(n > 0 && active >= 0 && active < n && strcmp(win[active].text, "done!") == 0);
    assert(win[active].speaker_idx == 1u);

    /* Test deterministic transcript line paginator (zero-reflow wrapping, turn breaks, clamping) */
    {
        static uint8_t cwx2_img[2048];
        memset(cwx2_img, 0, sizeof(cwx2_img));
        const char *wtexts[] = {
            "Systems,", "ACS", "one,", "we", "just", "had", "transition", "to",
            "high", "rate", "mode,", "and,", "uh,", "we", "are", "in", "the", "atmosphere.",
            "We", "have", "loss", "of", "signal", "at", "station.",
            "Go", "ahead.",
        };
        const uint8_t wspk[] = {
            0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
            1,1,1,1,1,1,1,
            2,2,
        };
        uint32_t nw = (uint32_t)(sizeof(wtexts) / sizeof(wtexts[0]));
        uint32_t s_off = CWX_HEADER_SIZE;
        uint32_t k_off = s_off + 3u * CWX_SPEAKER_SIZE;
        uint32_t w_off = k_off + 12u * CWX_SEEK_SIZE;
        uint32_t wp    = w_off;
        uint32_t w_rel[32], w_end[32];
        for (uint32_t i = 0u; i < nw; i++) {
            uint32_t st = 200u + i * 350u + (wspk[i] == 1u ? 1500u : (wspk[i] == 2u ? 2500u : 0u));
            uint32_t en = st + 260u;
            uint8_t flg = (i == 0u || wspk[i] != wspk[i - 1u]) ? CWX_FLAG_TURN_START : 0u;
            w_rel[i] = wp - w_off;
            w_end[i] = en;
            append_cwx_word(cwx2_img, &wp, st, en, wspk[i], flg, wtexts[i]);
        }
        memcpy(&cwx2_img[0], "CWX1", 4u);
        put_le16(&cwx2_img[4], 1u);
        put_le16(&cwx2_img[6], 3u);
        put_le32(&cwx2_img[8], 12000u);
        put_le32(&cwx2_img[12], nw);
        put_le32(&cwx2_img[16], s_off);
        put_le32(&cwx2_img[20], k_off);
        put_le32(&cwx2_img[24], 12u);
        put_le32(&cwx2_img[28], w_off);
        memcpy(&cwx2_img[32], "Pager Test", 10u);
        put_le16(&cwx2_img[s_off + 0u], 0x465Fu);  memcpy(&cwx2_img[s_off + 4u], "ACS 1", 5u);
        put_le16(&cwx2_img[s_off + 24u], 0xFD84u); memcpy(&cwx2_img[s_off + 28u], "Control", 7u);
        put_le16(&cwx2_img[s_off + 48u], 0xFBD9u); memcpy(&cwx2_img[s_off + 52u], "Earl", 4u);
        uint32_t scan = 0u;
        for (uint32_t sec = 0u; sec < 12u; sec++) {
            while (scan < nw && w_end[scan] < sec * 1000u) scan++;
            put_le32(&cwx2_img[k_off + sec * 8u + 0u], (scan < nw) ? w_rel[scan] : (wp - w_off));
            put_le32(&cwx2_img[k_off + sec * 8u + 4u], scan);
        }

        mem_cwx_src_t src2 = { cwx2_img, wp };
        cwx_stream_t cwx2;
        assert(cwx_open(&cwx2, mem_cwx_read, &src2, wp) == 0);
        cwx_tr_pager_t pager;
        cwx_tr_pager_init(&pager, &cwx2, CWX_TR_MAX_LINE_W);
        cwx_tr_view_t v;

        /* Before first word (t=50ms): clamped at top, 4 visible rows populated, no word pill */
        assert(cwx_tr_pager_update(&pager, 50u, 0, &v) == 1);
        assert(v.top_line_id == 0 && v.active_slot == 1 && v.spoken_len == 0u && v.word_len == 0u);
        assert(strcmp(v.speaker_name, "ACS 1") == 0);
        for (int s = 1; s <= 4; s++) {
            assert(v.lines[s].line_id >= 0 && v.lines[s].text[0] != '\0');
            assert(cwx_measure_md_px(v.lines[s].text, (uint32_t)strlen(v.lines[s].text)) <= CWX_TR_MAX_LINE_W);
        }

        /* First word active (t=250ms): "Systems," highlighted on line 0 */
        assert(cwx_tr_pager_update(&pager, 250u, 0, &v) == 1);
        assert(v.active_slot == 1 && v.word_start == 0u && v.word_len == 8u);
        char line0_saved[CWX_TR_LINE_CAP];
        strcpy(line0_saved, v.lines[1].text);

        /* Advance word-by-word across whole transcript: verify zero reflow & monotonic scroll */
        int32_t prev_top = v.top_line_id;
        for (uint32_t t = 250u; t <= 12000u; t += 100u) {
            assert(cwx_tr_pager_update(&pager, t, 0, &v) == 1);
            assert(v.top_line_id >= prev_top);
            assert(v.top_line_id - prev_top <= 1); /* smooth single-line increments */
            prev_top = v.top_line_id;
            for (int s = 1; s <= 4; s++) {
                if (v.lines[s].line_id == 0) {
                    assert(strcmp(v.lines[s].text, line0_saved) == 0);
                }
                if (v.lines[s].line_id >= 0) {
                    assert(cwx_measure_md_px(v.lines[s].text, (uint32_t)strlen(v.lines[s].text)) <= CWX_TR_MAX_LINE_W);
                }
            }
        }

        /* At EOF (t=12600ms, >320ms past last word end 12060ms):
         * all 4 visible rows remain filled, active_slot clamped to bottom row */
        assert(cwx_tr_pager_update(&pager, 12600u, 0, &v) == 1);
        assert(v.active_slot == 4);
        assert(strcmp(v.speaker_name, "Earl") == 0);
        assert(v.lines[4].turn_start == 1u && strcmp(v.lines[4].text, "Go ahead.") == 0);
        /* Silence >320ms after last word hides pill while playing, keeps it while paused */
        assert(v.word_len == 0u);
        assert(cwx_tr_pager_update(&pager, 12600u, 1, &v) == 1);
        assert(v.word_len > 0u);

        /* Rewind to start works cleanly */
        assert(cwx_tr_pager_update(&pager, 250u, 0, &v) == 1);
        assert(v.active_slot == 1 && strcmp(v.lines[1].text, line0_saved) == 0);
    }

    /* >12 s silence gap in a long (>320-word, >20 s) file: single reanchor only (no 33 Hz storm) */
    {
        static uint8_t gap_img[12288];
        memset(gap_img, 0, sizeof(gap_img));
        uint32_t s_off = CWX_HEADER_SIZE;
        uint32_t k_off = s_off + CWX_SPEAKER_SIZE;
        uint32_t n_pre = 330u;
        uint32_t n_sec = 50u;
        uint32_t w_off = k_off + n_sec * CWX_SEEK_SIZE;
        uint32_t wp    = w_off;
        static uint32_t rels[335];
        static uint32_t wends[335];
        for (uint32_t i = 0u; i < n_pre; i++) {
            rels[i]  = wp - w_off;
            wends[i] = (i + 1u) * 50u; /* ends at 16500 ms */
            append_cwx_word(gap_img, &wp, i * 50u, wends[i], 0u, (i == 0u) ? CWX_FLAG_TURN_START : 0u, "w");
        }
        uint32_t gap_word = n_pre;
        rels[gap_word]  = wp - w_off;
        wends[gap_word] = 45400u;
        append_cwx_word(gap_img, &wp, 45000u, 45400u, 0u, CWX_FLAG_TURN_START, "Beta");
        uint32_t nw = gap_word + 1u;

        memcpy(&gap_img[0], "CWX1", 4u);
        put_le16(&gap_img[4], 1u);
        put_le16(&gap_img[6], 1u);
        put_le32(&gap_img[8], 46000u);
        put_le32(&gap_img[12], nw);
        put_le32(&gap_img[16], s_off);
        put_le32(&gap_img[20], k_off);
        put_le32(&gap_img[24], n_sec);
        put_le32(&gap_img[28], w_off);
        put_le16(&gap_img[s_off], 0xFFFFu);
        memcpy(&gap_img[s_off + 4u], "S1", 2u);
        uint32_t scan = 0u;
        for (uint32_t sec = 0u; sec < n_sec; sec++) {
            while (scan < nw && wends[scan] < sec * 1000u) scan++;
            put_le32(&gap_img[k_off + sec * 8u + 0u], (scan < nw) ? rels[scan] : (wp - w_off));
            put_le32(&gap_img[k_off + sec * 8u + 4u], scan);
        }

        mem_cwx_src_t gsrc = { gap_img, wp };
        cwx_stream_t gcwx;
        assert(cwx_open(&gcwx, mem_cwx_read, &gsrc, wp) == 0);
        cwx_tr_pager_t gpager;
        cwx_tr_pager_init(&gpager, &gcwx, CWX_TR_MAX_LINE_W);
        cwx_tr_view_t gv;
        assert(cwx_tr_pager_update(&gpager, 35000u, 0, &gv) == 1);
        assert(gpager.lines[0].first_word_idx == gap_word);
        assert(gpager.anchor_prev_end_ms == 16500u);
        int32_t id_after_first = gpager.next_line_id;
        for (uint32_t t = 35100u; t < 45000u; t += 200u) {
            assert(cwx_tr_pager_update(&gpager, t, 0, &gv) == 1);
            assert(gpager.next_line_id == id_after_first);
        }
        assert(cwx_tr_pager_update(&gpager, 16000u, 0, &gv) == 1);
        assert(strcmp(gv.lines[gv.active_slot].text, "Beta") != 0);

        /* Bug #13a: Seek to 35 s (in >12 s silence), then backward seek to 25 s (<11 s after 16.5 s speech end):
         * must reanchor once to pull the 16.5 s speech line into view, without thrashing on forward ticks! */
        cwx_tr_pager_init(&gpager, &gcwx, CWX_TR_MAX_LINE_W);
        assert(cwx_tr_pager_update(&gpager, 35000u, 0, &gv) == 1);
        assert(gpager.lines[0].first_word_idx == gap_word);
        assert(cwx_tr_pager_update(&gpager, 25000u, 0, &gv) == 1);
        assert(gpager.lines[0].first_word_idx < gap_word);
        int32_t id_25s = gpager.next_line_id;
        for (uint32_t t = 25200u; t < 35000u; t += 500u) {
            assert(cwx_tr_pager_update(&gpager, t, 0, &gv) == 1);
            assert(gpager.next_line_id == id_25s);
        }

        /* Bug #13b: Long continuous transcript (>320 words, >20 s): seeking to 32 s then jumping backward into
         * lines[0] (lines[0].start_ms <= pos_ms < lines[1].start_ms, first_word_idx > 0) reanchors once so the
         * preceding context line is restored (active_slot == 2 instead of stuck on top row 1). */
        {
            static uint8_t cont_img[16384];
            memset(cont_img, 0, sizeof(cont_img));
            uint32_t cs_off = CWX_HEADER_SIZE;
            uint32_t ck_off = cs_off + CWX_SPEAKER_SIZE;
            uint32_t cn_w   = 400u;
            uint32_t cn_sec = 42u;
            uint32_t cw_off = ck_off + cn_sec * CWX_SEEK_SIZE;
            uint32_t cwp    = cw_off;
            static uint32_t crels[405], cwends[405];
            for (uint32_t i = 0u; i < cn_w; i++) {
                crels[i]  = cwp - cw_off;
                cwends[i] = (i + 1u) * 100u;
                append_cwx_word(cont_img, &cwp, i * 100u, cwends[i], 0u, (i == 0u) ? CWX_FLAG_TURN_START : 0u, "word");
            }
            memcpy(&cont_img[0], "CWX1", 4u);
            put_le16(&cont_img[4], 1u);
            put_le16(&cont_img[6], 1u);
            put_le32(&cont_img[8], 40000u);
            put_le32(&cont_img[12], cn_w);
            put_le32(&cont_img[16], cs_off);
            put_le32(&cont_img[20], ck_off);
            put_le32(&cont_img[24], cn_sec);
            put_le32(&cont_img[28], cw_off);
            put_le16(&cont_img[cs_off], 0xFFFFu);
            memcpy(&cont_img[cs_off + 4u], "S1", 2u);
            uint32_t cscan = 0u;
            for (uint32_t sec = 0u; sec < cn_sec; sec++) {
                while (cscan < cn_w && cwends[cscan] < sec * 1000u) cscan++;
                put_le32(&cont_img[ck_off + sec * 8u + 0u], (cscan < cn_w) ? crels[cscan] : (cwp - cw_off));
                put_le32(&cont_img[ck_off + sec * 8u + 4u], cscan);
            }
            mem_cwx_src_t csrc = { cont_img, cwp };
            cwx_stream_t ccwx;
            assert(cwx_open(&ccwx, mem_cwx_read, &csrc, cwp) == 0);
            cwx_tr_pager_t cpager;
            cwx_tr_pager_init(&cpager, &ccwx, CWX_TR_MAX_LINE_W);
            assert(cwx_tr_pager_update(&cpager, 32000u, 0, &gv) == 1);
            assert(cpager.lines[0].first_word_idx > 0u && cpager.count >= 2u);
            uint32_t target_in_line0 = cpager.lines[0].start_ms + 50u;
            assert(target_in_line0 < cpager.lines[1].start_ms);
            assert(cwx_tr_pager_update(&cpager, target_in_line0, 0, &gv) == 1);
            assert(gv.active_slot == 2);

            /* A cold seek yields between cache fills even as playback
             * advances. A tick with a low audio queue may never read. */
            cwx_tr_pager_init(&cpager, &ccwx, CWX_TR_MAX_LINE_W);
            unsigned polls = 0u;
            int rc;
            do {
                uint32_t t = 32000u + polls * 30u;
                unsigned before = cwx_reads;
                assert(cwx_tr_pager_poll(&cpager, t, 0, CWX_TR_CACHED, &gv) == CWX_TR_WAIT);
                assert(cwx_reads == before);
                rc = cwx_tr_pager_poll(&cpager, t, 0, CWX_TR_PACED, &gv);
                assert(cwx_reads <= before + 1u);
                assert(++polls < 16u);
            } while (rc == CWX_TR_WAIT);
            assert(rc == 1 && polls > 1u && gv.active_slot == 2);
            unsigned before = cwx_reads;
            assert(cwx_tr_pager_poll(&cpager, 32250u, 0, CWX_TR_CACHED, &gv) == 1);
            assert(gv.word_len == 4u && cwx_reads == before);

            /* A paused seek takes precedence over any half-loaded target. */
            assert(cwx_tr_pager_poll(&cpager, 23000u, 0, CWX_TR_PACED, &gv) == CWX_TR_WAIT);
            assert(cwx_tr_pager_update(&cpager, 50u, 1, &gv) == 1);
            assert(cpager.last_pos_ms == 50u && !cpager.anchoring);
            assert(cpager.lines[0].first_word_idx == 0u && gv.active_slot == 1);

            /* With no seek table a forward jump should keep scanning
             * from the current window, never return to word zero. */
            ccwx.seek_count = 0u;
            assert(cwx_tr_pager_update(&cpager, 15000u, 0, &gv) == 1);
            uint32_t previous = ccwx.cur_word_idx;
            do {
                assert(cwx_tr_pager_poll(&cpager, 35500u, 0, CWX_TR_PACED, &gv) == 1);
                assert(ccwx.cur_word_idx > previous);
                previous = ccwx.cur_word_idx;
            } while (previous < 356u);
            assert(gv.word_len == 4u);
        }
    }

    /* Long UTF-8 words (>= CWX_MAX_WORD_TEXT bytes) must cut cleanly on UTF-8 boundaries */
    {
        static uint8_t utf8_img[512];
        memset(utf8_img, 0, sizeof(utf8_img));
        uint32_t s_off = CWX_HEADER_SIZE;
        uint32_t k_off = s_off + CWX_SPEAKER_SIZE;
        uint32_t w_off = k_off + 2u * CWX_SEEK_SIZE;
        uint32_t wp    = w_off;

        /* 23 x 2-byte 'А' (46 B) + 1 x 2-byte 'Б' (bytes 46..47 = 48 B total) -> must cut at 46 */
        char long2[52];
        for (int i = 0; i < 23; i++) {
            long2[i * 2]     = '\xD0';
            long2[i * 2 + 1] = '\x90';
        }
        long2[46] = '\xD0';
        long2[47] = '\x91';
        long2[48] = '\0';
        uint32_t rel0 = wp - w_off;
        append_cwx_word(utf8_img, &wp, 0u, 400u, 0u, CWX_FLAG_TURN_START, long2);

        /* 15 x 3-byte '中' (45 B) + 1 x 3-byte '文' (bytes 45..47 = 48 B total) -> must cut at 45 */
        char long3[52];
        for (int i = 0; i < 15; i++) {
            long3[i * 3]     = '\xE4';
            long3[i * 3 + 1] = '\xB8';
            long3[i * 3 + 2] = '\xAD';
        }
        long3[45] = '\xE6';
        long3[46] = '\x96';
        long3[47] = '\x87';
        long3[48] = '\0';
        append_cwx_word(utf8_img, &wp, 450u, 800u, 0u, 0u, long3);
        append_cwx_word(utf8_img, &wp, 850u, 1100u, 0u, 0u, "end");

        memcpy(&utf8_img[0], "CWX1", 4u);
        put_le16(&utf8_img[4], 1u);
        put_le16(&utf8_img[6], 1u);
        put_le32(&utf8_img[8], 1200u);
        put_le32(&utf8_img[12], 3u);
        put_le32(&utf8_img[16], s_off);
        put_le32(&utf8_img[20], k_off);
        put_le32(&utf8_img[24], 2u);
        put_le32(&utf8_img[28], w_off);
        memcpy(&utf8_img[32], "UTF8 Cut", 8u);
        put_le16(&utf8_img[s_off], 0x07FFu);
        memcpy(&utf8_img[s_off + 4u], "A", 1u);
        put_le32(&utf8_img[k_off], rel0);
        put_le32(&utf8_img[k_off + 4u], 0u);
        put_le32(&utf8_img[k_off + 8u], rel0);
        put_le32(&utf8_img[k_off + 12u], 0u);

        mem_cwx_src_t usrc = { utf8_img, wp };
        cwx_stream_t ucwx;
        cwx_word_t uw;
        assert(cwx_open(&ucwx, mem_cwx_read, &usrc, wp) == 0);
        assert(cwx_seek_ms(&ucwx, 0u) == 0);
        assert(cwx_next_word(&ucwx, &uw) == 1);
        assert(uw.text_len == 46u && strlen(uw.text) == 46u);
        assert(cwx_next_word(&ucwx, &uw) == 1);
        assert(uw.text_len == 45u && strlen(uw.text) == 45u);
        assert(cwx_next_word(&ucwx, &uw) == 1);
        assert(strcmp(uw.text, "end") == 0);

        /* A single unbreakable word can be wider than a line. Only that
         * line should request the compact font, also after a backward seek. */
        cwx_tr_pager_t pager;
        cwx_tr_view_t v;
        cwx_tr_pager_init(&pager, &ucwx, 100u);
        assert(cwx_tr_pager_update(&pager, 100u, 0, &v) == 1);
        assert(v.lines[v.active_slot].overwide);
        assert(cwx_tr_pager_update(&pager, 900u, 0, &v) == 1);
        assert(!v.lines[v.active_slot].overwide);
        assert(cwx_tr_pager_update(&pager, 100u, 1, &v) == 1);
        assert(v.lines[v.active_slot].overwide);
    }

    printf("  [PASS] cwx_engine (header, speakers, seek table, next_word, read_window, tr_pager)\n");
}

#define MEM_DISK_SECTORS 128u
static uint8_t g_disk[MEM_DISK_SECTORS * 512u];

static int mem_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    (void)ctx;
    if (lba + count > MEM_DISK_SECTORS) {
        return -1;
    }
    memcpy(buf, &g_disk[lba * 512u], count * 512u);
    return 0;
}

static int mem_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    (void)ctx;
    if (lba + count > MEM_DISK_SECTORS) {
        return -1;
    }
    memcpy(&g_disk[lba * 512u], buf, count * 512u);
    return 0;
}

/* Review STEP10 C1 residual: cluster-heap reads (directory sectors; LBA >= 22 past the FAT at 16..19 and the bitmap
 * at 21) fail once the first cluster-heap write went through (the entry-set clear in exfat_delete_file; the boot
 * sector write that sets VolumeDirty before it does not count), so the following "does another entry share these
 * clusters" scan hits an I/O error while FAT / bitmap I/O still works. */
static int g_rd_fail_after_write, g_rd_fail_armed;
static int armed_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    if (g_rd_fail_armed && lba >= 22u) {
        return -1;
    }
    return mem_read_sectors(ctx, lba, count, buf);
}
static int armed_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    int r = mem_write_sectors(ctx, lba, count, buf);
    if (g_rd_fail_after_write && lba >= 22u) {
        g_rd_fail_armed = 1;
    }
    return r;
}

static void write_exfat_entry_set(uint8_t *slot_base, const char *name,
                                  uint16_t attr, uint8_t no_fat_chain,
                                  uint32_t first_cluster, uint64_t size)
{
    size_t nlen = strlen(name);
    assert(nlen <= 15u);

    uint8_t *f = slot_base;
    f[0] = 0x85u;
    f[1] = 2u;
    put_le16(f + 4u, attr);

    uint8_t *s = slot_base + 32u;
    s[0] = 0xC0u;
    s[1] = (uint8_t)(0x01u | (no_fat_chain ? 0x02u : 0x00u));
    s[3] = (uint8_t)nlen;
    put_le32(s + 20u, first_cluster);
    put_le64(s + 8u, size);
    put_le64(s + 24u, size);

    uint8_t *fn = slot_base + 64u;
    fn[0] = 0xC1u;
    for (size_t i = 0u; i < nlen; i++) {
        put_le16(fn + 2u + i * 2u, (uint8_t)name[i]);
    }
}

typedef struct {
    int  count;
    char first_name[64];
} list_ctx_t;

static int test_list_cb(const exfat_entry_t *e, void *user)
{
    list_ctx_t *lc = (list_ctx_t *)user;
    if (lc->count == 0) {
        snprintf(lc->first_name, sizeof(lc->first_name), "%s", e->name);
        lc->first_name[sizeof(lc->first_name) - 1u] = '\0';
    }
    lc->count++;
    return 0;
}

static void init_mem_exfat(void)
{
    memset(g_disk, 0, sizeof(g_disk));

    g_disk[510] = 0x55u;
    g_disk[511] = 0xAAu;
    g_disk[0x1BEu + 4u] = 0x07u;
    put_le32(&g_disk[0x1BEu + 8u], 4u);
    put_le32(&g_disk[0x1BEu + 12u], MEM_DISK_SECTORS - 4u);

    uint8_t *vbr = &g_disk[4u * 512u];
    memcpy(&vbr[3], "EXFAT   ", 8u);
    put_le64(&vbr[0x40], 4u);
    put_le64(&vbr[0x48], MEM_DISK_SECTORS - 4u);
    put_le32(&vbr[0x50], 12u); /* FatOffset -> LBA 16 */
    put_le32(&vbr[0x54], 4u);  /* FatLength */
    put_le32(&vbr[0x58], 16u); /* ClusterHeapOffset -> LBA 20 */
    put_le32(&vbr[0x5C], 44u); /* ClusterCount */
    put_le32(&vbr[0x60], 2u);  /* RootDirCluster */
    vbr[0x6C] = 9u;            /* 512 B/sector */
    vbr[0x6D] = 0u;            /* 1 sector/cluster */
    vbr[510]  = 0x55u;
    vbr[511]  = 0xAAu;

    uint8_t *fat = &g_disk[16u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    put_le32(fat + 1u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 2u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 3u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 4u * 4u, 5u);
    put_le32(fat + 5u * 4u, 0xFFFFFFFFu);
}

static void test_exfat(void)
{
    init_mem_exfat();
    write_exfat_entry_set(&g_disk[20u * 512u], "record", EXFAT_ATTR_DIR, 1u, 3u, 512u);
    write_exfat_entry_set(&g_disk[21u * 512u], "test.wav", 0x0020u, 0u, 4u, 700u);

    uint8_t expected_wav[700];
    assert(wav_build_header(expected_wav, 16000u, 1u, 16u, 700u - 44u) == 0);
    for (uint32_t i = 44u; i < sizeof(expected_wav); i++) {
        expected_wav[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    }
    memcpy(&g_disk[22u * 512u], expected_wav, sizeof(expected_wav));

    blkdev_t dev = { mem_read_sectors, NULL, MEM_DISK_SECTORS, NULL };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    exfat_entry_t dir_ent;
    assert(exfat_find_path(&vol, "/RECORD", &dir_ent) == 0);
    assert(dir_ent.is_dir == 1u);

    list_ctx_t lc = { 0, "" };
    assert(exfat_list_dir(&vol, dir_ent.first_cluster, dir_ent.no_fat_chain, test_list_cb, &lc) == 0);
    assert(lc.count == 1);
    assert(strcmp(lc.first_name, "test.wav") == 0);

    exfat_entry_t wav_ent;
    assert(exfat_find_path(&vol, "/record/test.wav", &wav_ent) == 0);
    assert(wav_ent.size == 700u);

    uint8_t read_buf[700];
    uint32_t nread = 0u;
    assert(exfat_read_file(&vol, &wav_ent, 0u, read_buf, sizeof(read_buf), &nread) == 0);
    assert(nread == 700u);
    assert(memcmp(read_buf, expected_wav, sizeof(expected_wav)) == 0);

    uint8_t slice_buf[200];
    assert(exfat_read_file(&vol, &wav_ent, 400u, slice_buf, sizeof(slice_buf), &nread) == 0);
    assert(nread == 200u);
    assert(memcmp(slice_buf, &expected_wav[400], sizeof(slice_buf)) == 0);

    wav_info_t winfo;
    assert(wav_parse_header(read_buf, &winfo) == 0);
    assert(winfo.block_align == 2u && winfo.data_bytes == 700u - 44u);
    printf("  [PASS] exfat (MBR + VBR mount, path lookup, FAT-chained cross-cluster read)\n");
}

typedef struct { int calls, fail; } cover_disk_t;

static int cover_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    cover_disk_t *disk = ctx;
    if (++disk->calls == disk->fail) return -1;
    return mem_read_sectors(ctx, lba, count, buf);
}

static int finish_cover(openfw_cover_t *c, exfat_vol_t *vol, ui_model_t *m)
{
    int published = 0;
    for (unsigned i = 0; c->phase; i++) {
        assert(i < 48 && m->cover_page == UI_COVER_NOTE);
        published += openfw_cover_step(c, vol, m, c->deadline + i);
    }
    return published;
}

static void test_album_cover(void)
{
    init_mem_exfat();
    cover_disk_t disk = {0};
    blkdev_t dev = { cover_read, NULL, MEM_DISK_SECTORS, &disk };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    ui_file_entry_t rows[] = {
        { .mark = UI_MARK_SHUFFLE }, { .filename = "Artist", .is_header = 1 },
        { .filename = "Album", .is_dir = 1, .parent_hdr_idx = 1 },
        { .filename = "Absent", .is_dir = 1, .parent_hdr_idx = 1 },
        { .filename = "Flat", .is_dir = 1, .parent_hdr_idx = 0xFF },
        { .is_dir = 1, .loose_root = 1 }
    };
    ui_model_t m = { .files = rows, .file_count = 6, .files_is_grouped = 1,
                     .files_lib = OPENFW_LIB_MUSIC, .file_sel = 2 };
    openfw_cover_t c;
    openfw_cover_reset(&c, &vol, m.files_lib);
    assert(!openfw_cover_focus(&c, &m, 1, 0) && !m.cover_page); /* No art tree */
    write_exfat_entry_set(g_disk + 20*512, "art", EXFAT_ATTR_DIR, 1, 3, 512);
    write_exfat_entry_set(g_disk + 21*512, "Artist", EXFAT_ATTR_DIR, 1, 4, 512);
    write_exfat_entry_set(g_disk + 21*512 + 96, "Flat", EXFAT_ATTR_DIR, 1, 5, 1024);
    write_exfat_entry_set(g_disk + 22*512, "Album", EXFAT_ATTR_DIR, 1, 5, 1024);
    /* A whole sector of deleted entries forces a resumable lookup. */
    for (int i = 0; i < 16; i++) g_disk[23*512 + i*32] = 0x05;
    uint8_t *file = g_disk + 24*512;
    write_exfat_entry_set(file, "COVER.RGB", 0x20, 1, 7, 12800);
    uint8_t *raw = g_disk + 25*512;
    for (unsigned i = 0; i < 6400; i++) put_le16(raw + 2*i, (uint16_t)(i*2311u + 123u));
    openfw_cover_reset(&c, &vol, m.files_lib);
    disk.calls = 0;
    assert(openfw_cover_focus(&c, &m, 1, UINT32_MAX - 100));
    assert(c.deadline < 100 && !openfw_cover_step(&c, &vol, &m, c.deadline - 1));
    assert(!disk.calls && m.cover_page == UI_COVER_NOTE);
    for (unsigned p = CWR_SLOT0; p <= CWR_DISPLAY; p++) memset(cwr_page(p), 0xD5, CWR_PAGE_BYTES);
    assert(finish_cover(&c, &vol, &m) == 1 && m.cover_page == CWR_PLAYER + 1);
    for (unsigned y = 0; y < 40; y++) {
        for (unsigned x = 0; x < 40; x++) {
            unsigned sum[3] = {0};
            for (unsigned j = 0; j < 2; j++) for (unsigned i = 0; i < 2; i++) {
                uint16_t p = (uint16_t)(((2*y + j)*80 + 2*x + i)*2311u + 123u);
                sum[0] += p >> 11;
                sum[1] += (p >> 5) & 63;
                sum[2] += p & 31;
            }
            unsigned ref = ((sum[0]+2)/4)*2048 + ((sum[1]+2)/4)*32 + (sum[2]+2)/4;
            const uint8_t *out = cwr_page(CWR_PLAYER) + 2*(40*y+x);
            assert((unsigned)(out[0] + 256*out[1]) == ref);
        }
    }
    for (unsigned p = CWR_SLOT0; p <= CWR_DISPLAY; p++)
        for (unsigned i = 0; i < CWR_PAGE_BYTES; i++) assert(cwr_page(p)[i] == 0xD5);
    int reads = disk.calls;
    assert(!openfw_cover_focus(&c, &m, 1, 500) && !openfw_cover_step(&c, &vol, &m, 500));
    assert(reads == disk.calls);
    uint8_t expected[UI_COVER_BYTES];
    memcpy(expected, cwr_page(CWR_PLAYER), sizeof(expected));

    /* A new selection drops a completed frame immediately. Abandon a partial
     * frame for a missing album, then return to the flat album. */
    m.file_sel = 4;
    assert(openfw_cover_focus(&c, &m, 1, 500) && m.cover_page == UI_COVER_NOTE);
    for (int i = 0; i < 6; i++) assert(!openfw_cover_step(&c, &vol, &m, 700));
    assert(c.offset > 0 && c.offset < 12800);
    m.file_sel = 3;
    assert(openfw_cover_focus(&c, &m, 1, 800));
    assert(!finish_cover(&c, &vol, &m) && m.cover_page == UI_COVER_NOTE);
    assert(!openfw_cover_focus(&c, &m, 1, 1800) && !c.phase);
    m.file_sel = 4;
    assert(openfw_cover_focus(&c, &m, 1, 1900) && finish_cover(&c, &vol, &m) == 1);
    for (int i = 0; i < 6; i++) {
        if (i == 2 || i == 3 || i == 4) continue;
        m.file_sel = i;
        openfw_cover_focus(&c, &m, 1, 2000);
        assert(!m.cover_page && !c.phase);
    }
    m.file_sel = 2;
    m.files_lib = OPENFW_LIB_BOOKS;
    assert(!openfw_cover_focus(&c, &m, 1, 0));
    openfw_cover_reset(&c, &vol, m.files_lib);
    assert(!openfw_cover_focus(&c, &m, 1, 0)); /* /art alone doesn't enable Books */
    write_exfat_entry_set(g_disk + 20*512 + 96, "book-art", EXFAT_ATTR_DIR, 1, 3, 512);
    assert(!exfat_mount(&vol, &dev));
    openfw_cover_reset(&c, &vol, m.files_lib);
    for (int i = 2; i <= 4; i += 2) {
        m.file_sel = i;
        assert(openfw_cover_focus(&c, &m, 1, 0) && finish_cover(&c, &vol, &m) == 1);
        assert(!memcmp(expected, cwr_page(CWR_PLAYER), sizeof(expected)));
    }
    assert(openfw_cover_focus(&c, &m, 0, 0) && !m.cover_page);
    m.file_sel = 2;
    m.files_lib = OPENFW_LIB_MUSIC;
    openfw_cover_reset(&c, &vol, m.files_lib);
    m.files_is_grouped = 0;
    assert(!openfw_cover_focus(&c, &m, 1, 0));
    m.files_is_grouped = 1;
    for (int i = 1; i <= reads; i++) {
        disk.calls = 0;
        disk.fail = i;
        assert(openfw_cover_focus(&c, &m, 1, 0));
        assert(!finish_cover(&c, &vol, &m) && m.cover_page == UI_COVER_NOTE);
        assert(openfw_cover_focus(&c, &m, 0, 0) && !m.cover_page);
    }
    disk.fail = 0;
    for (unsigned i = 0; i < 4; i++) {
        write_exfat_entry_set(file, "cover.rgb", i == 3 ? EXFAT_ATTR_DIR : 0x20, 1, 7,
                              i == 0 ? 12799 : i == 1 ? 12801 : 12800);
        if (i == 2) put_le64(file + 32 + 8, 12799); /* short ValidDataLength */
        assert(openfw_cover_focus(&c, &m, 1, 0));
        assert(!finish_cover(&c, &vol, &m) && m.cover_page == UI_COVER_NOTE);
        openfw_cover_focus(&c, &m, 0, 0);
    }

    /* A cover copied onto a used card can span a FAT chain. Reverse all
     * 25 one-sector clusters so no two consecutive reads are contiguous. */
    write_exfat_entry_set(file, "cover.rgb", 0x20, 0, 31, 12800);
    for (unsigned i = 0; i < 25; i++) {
        unsigned cluster = 31 - i;
        put_le32(g_disk + 16*512 + 4*cluster, i == 24 ? UINT32_MAX : cluster - 1);
        for (unsigned j = 0; j < 256; j++)
            put_le16(raw + (24-i)*512 + 2*j, (uint16_t)((256*i+j)*2311u + 123u));
    }
    assert(!exfat_mount(&vol, &dev));
    openfw_cover_reset(&c, &vol, m.files_lib);
    memset(cwr_page(CWR_PLAYER), 0, UI_COVER_BYTES);
    assert(openfw_cover_focus(&c, &m, 1, 0) && finish_cover(&c, &vol, &m) == 1);
    assert(!memcmp(expected, cwr_page(CWR_PLAYER), sizeof(expected)));
    printf("  [PASS] Book and album cover debounce, cancellation, RGB565, page ownership and failure paths\n");
}

static void test_exfat_write(void)
{
    memset(g_disk, 0, sizeof(g_disk));

    g_disk[510] = 0x55u;
    g_disk[511] = 0xAAu;
    g_disk[0x1BEu + 4u] = 0x07u;
    put_le32(&g_disk[0x1BEu + 8u], 4u);
    put_le32(&g_disk[0x1BEu + 12u], MEM_DISK_SECTORS - 4u);

    uint8_t *vbr = &g_disk[4u * 512u];
    memcpy(&vbr[3], "EXFAT   ", 8u);
    put_le64(&vbr[0x40], 4u);
    put_le64(&vbr[0x48], MEM_DISK_SECTORS - 4u);
    put_le32(&vbr[0x50], 12u); /* FatOffset -> LBA 16 */
    put_le32(&vbr[0x54], 4u);  /* FatLength */
    put_le32(&vbr[0x58], 16u); /* Heap -> LBA 20 */
    put_le32(&vbr[0x5C], 64u); /* 64 clusters x 512 B = 32 KiB */
    put_le32(&vbr[0x60], 2u);  /* Root dir at cluster 2 */
    vbr[0x6C] = 9u;
    vbr[0x6D] = 0u;            /* 512 B clusters to stress multi-cluster FAT & sector wrap */
    vbr[510]  = 0x55u;
    vbr[511]  = 0xAAu;

    uint8_t *fat = &g_disk[16u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    put_le32(fat + 1u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 2u * 4u, 0xFFFFFFFFu); /* root */
    put_le32(fat + 3u * 4u, 0xFFFFFFFFu); /* bitmap */

    /* Root Dir @ cluster 2 (LBA 20): Allocation Bitmap (0x81) at cluster 3 */
    uint8_t *bmp_ent = &g_disk[20u * 512u];
    bmp_ent[0] = 0x81u;
    bmp_ent[1] = 0x00u;
    put_le32(bmp_ent + 20u, 3u);
    put_le64(bmp_ent + 24u, 8u);

    /* Cluster 3 (LBA 21): Allocation Bitmap marking clusters 2 & 3 used (bits 0..1) */
    g_disk[21u * 512u] = 0x03u;

    blkdev_t dev = { mem_read_sectors, mem_write_sectors, MEM_DISK_SECTORS, NULL };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(vol.bitmap_cluster == 3u && vol.bitmap_bytes == 8u);

    assert(exfat_mkdir(&vol, "record") == 0);
    assert(exfat_mkdir(&vol, "record") == 0); /* Idempotent when already present */

    exfat_set_timestamp(&vol, 0x5D738420u); /* 2026-11-19 16:33:00 */
    exfat_writer_t w;
    assert(exfat_create_file(&vol, "/record", "REC_0001.wav", &w) == 0);

    uint8_t hdr[44];
    assert(wav_build_header(hdr, 16000u, 1u, 16u, 0u) == 0);
    assert(exfat_write(&w, hdr, 44u) == 0);

    uint8_t pcm[4096];
    for (uint32_t i = 0u; i < sizeof(pcm); i++) {
        pcm[i] = (uint8_t)((i * 73u + 19u) & 0xFFu);
    }
    assert(exfat_write(&w, pcm, sizeof(pcm)) == 0);

    assert(wav_build_header(hdr, 16000u, 1u, 16u, sizeof(pcm)) == 0);
    assert(exfat_patch_header(&w, hdr, 44u) == 0);
    assert(exfat_close_file(&w) == 0);

    exfat_set_timestamp(&vol, 0x5D748420u); /* Next day */
    /* Also create 6 more files to force 0x05 sector-boundary wrapping and cluster expansion */
    for (int fidx = 2; fidx <= 7; fidx++) {
        char fname[16];
        snprintf(fname, sizeof(fname), "REC_%04d.wav", fidx);
        assert(exfat_create_file(&vol, "/record", fname, &w) == 0);
        uint8_t small_msg[12];
        snprintf((char *)small_msg, sizeof(small_msg), "FILE_%04d!!", fidx);
        assert(exfat_write(&w, small_msg, 10u) == 0);
        assert(exfat_close_file(&w) == 0);
    }

    uint32_t free_mb = 99u, total_mb = 99u;
    assert(exfat_stat_fs(&vol, &free_mb, &total_mb) == 0);
    assert(free_mb <= total_mb);

    /* Delete safety: reject directories/missing files, delete multi-cluster file & reuse slot/clusters */
    assert(exfat_delete_file(&vol, "/", "record") != 0);
    assert(exfat_delete_file(&vol, "/record", "NOPE.wav") != 0);
    assert(exfat_create_file(&vol, "/record", "REC_TEMP.wav", &w) == 0);
    assert(exfat_write(&w, pcm, 1024u) == 0);
    assert(exfat_close_file(&w) == 0);
    exfat_entry_t tmp_ent;
    assert(exfat_find_path(&vol, "/record/REC_TEMP.wav", &tmp_ent) == 0);
    assert(exfat_delete_file(&vol, "/record", "REC_TEMP.wav") == 0);
    assert(exfat_find_path(&vol, "/record/REC_TEMP.wav", &tmp_ent) != 0);
    assert(exfat_create_file(&vol, "/record", "REC_REUSE.wav", &w) == 0);
    assert(exfat_write(&w, "OK", 2u) == 0);
    assert(exfat_close_file(&w) == 0);

    /* C1 residual: the cluster-share scan fails with an I/O error -> the clusters stay allocated (leaked, not freed
     * under a possibly live entry) and the delete reports the error. */
    {
        assert(exfat_create_file(&vol, "/record", "REC_IOE.wav", &w) == 0);
        assert(exfat_write(&w, pcm, 1024u) == 0);
        assert(exfat_close_file(&w) == 0);
        exfat_entry_t ioe;
        assert(exfat_find_path(&vol, "/record/REC_IOE.wav", &ioe) == 0 && ioe.first_cluster >= 2u);
        uint32_t bit = ioe.first_cluster - 2u;
        const uint8_t *bmp = &g_disk[21u * 512u];
        assert((bmp[bit >> 3] >> (bit & 7u)) & 1u);
        blkdev_t dev_ioe = { armed_read_sectors, armed_write_sectors, MEM_DISK_SECTORS, NULL };
        exfat_vol_t vol_ioe = vol;
        vol_ioe.dev = &dev_ioe;
        g_rd_fail_after_write = 1;
        int rc = exfat_delete_file(&vol_ioe, "/record", "REC_IOE.wav");
        g_rd_fail_after_write = 0;
        g_rd_fail_armed = 0;
        assert(rc != 0);
        assert((bmp[bit >> 3] >> (bit & 7u)) & 1u);   /* still allocated */
        assert(exfat_find_path(&vol, "/record/REC_IOE.wav", &ioe) != 0);
        printf("  [PASS] exfat_delete_file keeps clusters when the share scan fails (STEP10 C1)\n");
    }

    exfat_vol_t vol2;
    assert(exfat_mount(&vol2, &dev) == 0);

    exfat_entry_t wav_ent;
    assert(exfat_find_path(&vol2, "/record/REC_0001.wav", &wav_ent) == 0);
    assert(wav_ent.size == 44u + sizeof(pcm));

    uint8_t read_back[44 + 4096];
    uint32_t nread = 0u;
    assert(exfat_read_file(&vol2, &wav_ent, 0u, read_back, sizeof(read_back), &nread) == 0);
    assert(nread == sizeof(read_back));

    wav_info_t winfo;
    assert(wav_parse_header(read_back, &winfo) == 0);
    assert(winfo.sample_rate == 16000u && winfo.data_bytes == sizeof(pcm));
    assert(memcmp(read_back + 44u, pcm, sizeof(pcm)) == 0);

    exfat_entry_t seventh;
    assert(exfat_find_path(&vol2, "/record/REC_0007.wav", &seventh) == 0);
    assert(wav_ent.created_timestamp == 0x5D738420u);
    assert(seventh.created_timestamp == 0x5D748420u);
    assert(seventh.modified_timestamp == 0x5D748420u);
    uint8_t buf7[16];
    assert(exfat_read_file(&vol2, &seventh, 0u, buf7, 10u, &nread) == 0);
    assert(nread == 10u && memcmp(buf7, "FILE_0007!", 10u) == 0);

    exfat_entry_t rec_dir;
    assert(exfat_find_path(&vol2, "/record", &rec_dir) == 0);
    uint8_t dir_sec[512];
    assert(mem_read_sectors(NULL, vol2.heap_lba + (rec_dir.first_cluster - 2u), 1u, dir_sec) == 0);
    assert(dir_sec[0] == 0x85u);
    assert(get_le32(&dir_sec[0x08]) == 0x5D738420u);
    assert(get_le32(&dir_sec[0x0C]) == 0x5D738420u);

    printf("  [PASS] exfat write (mkdir, multi-cluster write, header patch, timestamp, sector wrap)\n");
}

typedef struct {
    uint8_t *buf;
    uint32_t sectors;
    int      fail_write_at; /* <0 = never fail; >=0 = fail when write_count == fail_write_at */
    int      write_count;
} fault_disk_t;

static int fault_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    fault_disk_t *d = (fault_disk_t *)ctx;
    if (lba + count > d->sectors) return -1;
    memcpy(buf, &d->buf[lba * 512u], count * 512u);
    return 0;
}

static int fault_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    fault_disk_t *d = (fault_disk_t *)ctx;
    if (lba + count > d->sectors) return -1;
    if (d->fail_write_at >= 0 && d->write_count >= d->fail_write_at) {
        return -1;
    }
    d->write_count++;
    memcpy(&d->buf[lba * 512u], buf, count * 512u);
    return 0;
}

static void init_tiny_exfat(uint8_t *disk, uint32_t sectors)
{
    memset(disk, 0, sectors * 512u);
    uint8_t *vbr = &disk[0];
    memcpy(vbr + 3, "EXFAT   ", 8u);
    put_le64(vbr + 0x48, sectors);
    put_le32(vbr + 0x50, 16u); /* fat_offset */
    put_le32(vbr + 0x54, 4u);  /* fat_length */
    put_le32(vbr + 0x58, 20u); /* cluster_heap_offset */
    put_le32(vbr + 0x5C, sectors - 20u); /* cluster_count */
    put_le32(vbr + 0x60, 2u);  /* root_cluster */
    vbr[0x6C] = 9u;            /* 512 B sectors */
    vbr[0x6D] = 0u;            /* 512 B clusters */
    vbr[510]  = 0x55u;
    vbr[511]  = 0xAAu;

    uint8_t *fat = &disk[16u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    put_le32(fat + 1u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 2u * 4u, 0xFFFFFFFFu); /* root */
    put_le32(fat + 3u * 4u, 0xFFFFFFFFu); /* bitmap */

    uint8_t *bmp_ent = &disk[20u * 512u];
    bmp_ent[0] = 0x81u;
    bmp_ent[1] = 0x00u;
    put_le32(bmp_ent + 20u, 3u);
    put_le64(bmp_ent + 24u, 8u);
    disk[21u * 512u] = 0x03u;
}

static void test_exfat_eod_sector_boundary(void)
{
    enum { SECS = 64u };
    uint8_t disk[SECS * 512u];
    init_tiny_exfat(disk, SECS);
    /* Inject non-zero deleted-looking garbage into an unused sector that later becomes dir cluster 4 */
    memset(&disk[22u * 512u], 0x05u, 512u);

    fault_disk_t fd = { disk, SECS, -1, 0 };
    blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    /* Root starts with 1 slot used (bitmap at slot 0); create 4 files * 3 slots = 13 -> slots 13..15 (3 left),
     * create 5th 4-slot file ("LONGFILE12345678.txt" = 20 chars -> 4 slots) crossing 0x00 EOD at slot 13. */
    exfat_writer_t w;
    for (int i = 0; i < 4; i++) {
        char n[16];
        snprintf(n, sizeof(n), "F%d.bin", i);
        assert(exfat_create_file(&vol, "/", n, &w) == 0);
        assert(exfat_write(&w, "x", 1u) == 0);
        assert(exfat_close_file(&w) == 0);
    }
    assert(exfat_create_file(&vol, "/", "LONGFILE12345678.txt", &w) == 0);
    assert(exfat_write(&w, "ok", 2u) == 0);
    assert(exfat_close_file(&w) == 0);

    exfat_vol_t vol2;
    assert(exfat_mount(&vol2, &dev) == 0);
    exfat_entry_t ent;
    assert(exfat_find_path(&vol2, "/LONGFILE12345678.txt", &ent) == 0 && ent.size == 2u);
    /* Slots 13..15 of sector 20 must be padded with 0x05, never left 0x00 before the next cluster */
    assert(disk[20u * 512u + 13u * 32u] == 0x05u);
    assert(disk[20u * 512u + 14u * 32u] == 0x05u);
    assert(disk[20u * 512u + 15u * 32u] == 0x05u);
    printf("  [PASS] exFAT EOD sector-boundary allocation & 0x05 padding\n");
}

static void test_exfat_remount_cache_invalidation(void)
{
    enum { SECS = 64u };
    uint8_t disk_a[SECS * 512u];
    uint8_t disk_b[SECS * 512u];
    init_tiny_exfat(disk_a, SECS);
    init_tiny_exfat(disk_b, SECS);

    fault_disk_t fa = { disk_a, SECS, -1, 0 };
    fault_disk_t fb = { disk_b, SECS, -1, 0 };
    blkdev_t deva = { fault_read_sectors, fault_write_sectors, SECS, &fa };
    blkdev_t devb = { fault_read_sectors, fault_write_sectors, SECS, &fb };

    exfat_vol_t vol;
    /* Disk A: /FILE.bin uses clusters 4 -> 5 (bytes 0x11, 0x22) */
    assert(exfat_mount(&vol, &deva) == 0);
    exfat_writer_t w;
    uint8_t blk[512];
    assert(exfat_create_file(&vol, "/", "FILE.bin", &w) == 0);
    memset(blk, 0x11, sizeof(blk));
    assert(exfat_write(&w, blk, sizeof(blk)) == 0);
    memset(blk, 0x22, sizeof(blk));
    assert(exfat_write(&w, blk, sizeof(blk)) == 0);
    assert(exfat_close_file(&w) == 0);

    /* Disk B: /FILE.bin starts at cluster 4, then skips cluster 5 (held by /OTHER.bin) to cluster 6 */
    assert(exfat_mount(&vol, &devb) == 0);
    exfat_writer_t wb, wo;
    assert(exfat_create_file(&vol, "/", "FILE.bin", &wb) == 0);
    memset(blk, 0x33, sizeof(blk));
    assert(exfat_write(&wb, blk, sizeof(blk)) == 0); /* allocates cluster 4 */
    assert(exfat_create_file(&vol, "/", "OTHER.bin", &wo) == 0);
    memset(blk, 0xEE, sizeof(blk));
    assert(exfat_write(&wo, blk, sizeof(blk)) == 0); /* allocates cluster 5 */
    assert(exfat_close_file(&wo) == 0);
    memset(blk, 0x66, sizeof(blk));
    assert(exfat_write(&wb, blk, sizeof(blk)) == 0); /* allocates cluster 6 */
    assert(exfat_close_file(&wb) == 0);

    /* Mount disk A into `vol` and read offset 512 to populate vol.rd_cache (first=4, idx=1 -> cluster 5) */
    assert(exfat_mount(&vol, &deva) == 0);
    exfat_entry_t ea;
    assert(exfat_find_path(&vol, "/FILE.bin", &ea) == 0);
    assert(ea.first_cluster == 4u);
    uint8_t byte_a = 0u;
    uint32_t nr = 0u;
    assert(exfat_read_file(&vol, &ea, 512u, &byte_a, 1u, &nr) == 0 && nr == 1u && byte_a == 0x22u);

    /* Remount disk B into the SAME `vol` struct: cache MUST be cleared so offset 512 reads cluster 6 (0x66), not cluster 5 (0xEE) */
    assert(exfat_mount(&vol, &devb) == 0);
    exfat_entry_t eb;
    assert(exfat_find_path(&vol, "/FILE.bin", &eb) == 0);
    assert(eb.first_cluster == 4u);
    uint8_t byte_b = 0u;
    assert(exfat_read_file(&vol, &eb, 512u, &byte_b, 1u, &nr) == 0 && nr == 1u);
    assert(byte_b == 0x66u);

    printf("  [PASS] exfat remount cache invalidation (same first_cluster across two volumes)\n");
}

/* ---- Autoplay-folder memory (.autoplay.state) ---- */

static void test_apmem_format(void)
{
    /* Hash: case-insensitive, never 0, distinct for neighbouring chapter names */
    assert(apmem_name_hash("JH_01a_Cap1.wav") == apmem_name_hash("jh_01A_CAP1.WAV"));
    assert(apmem_name_hash("JH_01a_Cap1.wav") != apmem_name_hash("JH_01b_Cap1.wav"));
    assert(apmem_name_hash("") != 0u);
    for (uint32_t h = 0u; h < 1000u; h++) {
        uint32_t l = apmem_slot_lsec(h * 2654435761u);
        assert(l >= 1u && l <= APMEM_SLOT_LSECS);
    }

    /* Seal / validate: magic, lsec, version and CRC all checked */
    uint8_t sec[512];
    apmem_sec_empty(sec, 3u);
    uint32_t seq = 0u;
    assert(!apmem_sec_valid(sec, 3u, &seq)); /* zero-filled fresh file = empty */
    apmem_sec_seal(sec, 3u, 7u);
    assert(apmem_sec_valid(sec, 3u, &seq) && seq == 7u);
    assert(!apmem_sec_valid(sec, 4u, NULL));
    sec[300] ^= 0x40u;
    assert(!apmem_sec_valid(sec, 3u, NULL));

    /* A/B pick: newest valid copy, wrap-safe, falls back to the survivor of a torn write */
    uint8_t pair[1024];
    apmem_sec_empty(pair, 5u);
    apmem_sec_empty(pair + 512, 5u);
    assert(apmem_pick_copy(pair, 5u, &seq) == -1);
    apmem_sec_seal(pair, 5u, 10u);
    apmem_sec_seal(pair + 512, 5u, 11u);
    assert(apmem_pick_copy(pair, 5u, &seq) == 1 && seq == 11u);
    apmem_sec_seal(pair, 5u, 0xFFFFFFFFu);
    apmem_sec_seal(pair + 512, 5u, 0u); /* 0 follows 0xFFFFFFFF */
    assert(apmem_pick_copy(pair, 5u, &seq) == 1 && seq == 0u);
    memset(pair + 512 + 100, 0xFF, 200); /* torn newest copy */
    assert(apmem_pick_copy(pair, 5u, &seq) == 0 && seq == 0xFFFFFFFFu);

    /* Slots: set/get/update/clear, unchanged writes reported as no change */
    apmem_sec_empty(sec, 1u);
    uint32_t pos = 0u;
    assert(!apmem_slot_get(sec, 0x1234u, 1000u, &pos));
    assert(apmem_slot_set(sec, 0x1234u, 1000u, 0u, 1u) == 0); /* clearing absent = no-op */
    assert(apmem_slot_set(sec, 0x1234u, 1000u, 95u, 1u) == 1);
    assert(apmem_slot_get(sec, 0x1234u, 1000u, &pos) && pos == 95u);
    assert(apmem_slot_set(sec, 0x1234u, 1000u, 95u, 2u) == 0);
    assert(apmem_slot_set(sec, 0x1234u, 1000u, 130u, 3u) == 1);
    assert(apmem_slot_get(sec, 0x1234u, 1000u, &pos) && pos == 130u);
    /* Hash collision: same hash, different size tag => independent slots */
    assert(apmem_slot_set(sec, 0x1234u, 2000u, 7u, 4u) == 1);
    assert(apmem_slot_get(sec, 0x1234u, 1000u, &pos) && pos == 130u);
    assert(apmem_slot_get(sec, 0x1234u, 2000u, &pos) && pos == 7u);
    /* Stale entry: the file was replaced (new size) => not found */
    assert(!apmem_slot_get(sec, 0x1234u, 1001u, &pos));
    assert(apmem_slot_set(sec, 0x1234u, 1000u, 0u, 5u) == 1);
    assert(!apmem_slot_get(sec, 0x1234u, 1000u, &pos));
    assert(apmem_slot_get(sec, 0x1234u, 2000u, &pos) && pos == 7u);

    /* Full sector: the least recently written slot is evicted */
    apmem_sec_empty(sec, 1u);
    for (uint32_t i = 0u; i < APMEM_SLOTS_PER_SEC; i++) {
        assert(apmem_slot_set(sec, 100u + i, 1u, 10u + i, 100u + i) == 1);
    }
    assert(apmem_slot_set(sec, 100u, 1u, 99u, 500u) == 1); /* refresh the first one */
    assert(apmem_slot_set(sec, 999u, 1u, 42u, 501u) == 1);
    assert(apmem_slot_get(sec, 999u, 1u, &pos) && pos == 42u);
    assert(apmem_slot_get(sec, 100u, 1u, &pos) && pos == 99u);
    assert(!apmem_slot_get(sec, 101u, 1u, &pos)); /* oldest stamp went */
    for (uint32_t i = 2u; i < APMEM_SLOTS_PER_SEC; i++) {
        assert(apmem_slot_get(sec, 100u + i, 1u, &pos) && pos == 10u + i);
    }

    /* Header focus name + 6-byte book summary at payload +64..+69 */
    char name[APMEM_FOCUS_CAP];
    apmem_book_summary_t sum, sum_out;
    apmem_sec_empty(sec, 0u);
    apmem_hdr_get_focus(sec, name, sizeof(name));
    assert(name[0] == '\0');
    apmem_hdr_get_book_summary(sec, &sum_out);
    assert(sum_out.total_chapters == 0u && sum_out.done_chapters == 0u && sum_out.cur_chapter_1based == 0u);

    assert(apmem_hdr_set_focus(sec, "JH_05a_Cap5.wav") == 1);
    assert(apmem_hdr_set_focus(sec, "JH_05a_Cap5.wav") == 0);
    sum.total_chapters     = 10u;
    sum.done_chapters      = 3u;
    sum.cur_chapter_1based = 4u;
    assert(apmem_hdr_set_book_summary(sec, &sum) == 1);
    assert(apmem_hdr_set_book_summary(sec, &sum) == 0);

    /* Book summary and focus_name never clobber each other */
    apmem_hdr_get_focus(sec, name, sizeof(name));
    assert(strcmp(name, "JH_05a_Cap5.wav") == 0);
    apmem_hdr_get_book_summary(sec, &sum_out);
    assert(sum_out.total_chapters == 10u && sum_out.done_chapters == 3u && sum_out.cur_chapter_1based == 4u);

    assert(apmem_hdr_set_focus(sec, "JH_06.wav") == 1);
    apmem_hdr_get_focus(sec, name, sizeof(name));
    assert(strcmp(name, "JH_06.wav") == 0); /* shorter name fully replaces the longer one */
    apmem_hdr_get_book_summary(sec, &sum_out);
    assert(sum_out.total_chapters == 10u && sum_out.done_chapters == 3u && sum_out.cur_chapter_1based == 4u);

    printf("  [PASS] apmem format (hash, CRC, A/B pick + wrap, slots, collisions, eviction, focus, book summary)\n");
}

static void test_apmem_policy(void)
{
    /* Resume: saved position honoured unless in the last min(10, dur/10) or APMEM_POS_DONE or unknown length */
    assert(apmem_resume_pos(0u, 600u) == 0u);
    assert(apmem_resume_pos(120u, 600u) == 120u);
    assert(apmem_resume_pos(589u, 600u) == 589u);
    assert(apmem_resume_pos(590u, 600u) == 0u);
    assert(apmem_resume_pos(700u, 600u) == 0u);
    assert(apmem_resume_pos(APMEM_POS_DONE, 600u) == 0u);
    assert(apmem_resume_pos(120u, 0u) == 0u);
    assert(apmem_resume_pos(5u, 12u) == 5u);   /* 12 s clip: tail = min(10, 12/10) = 1 s */
    assert(apmem_resume_pos(11u, 12u) == 0u);
    assert(apmem_store_pos(120u, 600u, 0) == 120u);
    assert(apmem_store_pos(120u, 600u, 1) == APMEM_POS_DONE); /* finished track stores APMEM_POS_DONE */
    assert(apmem_store_pos(595u, 600u, 0) == APMEM_POS_DONE);
    assert(apmem_store_pos(3u, 12u, 0) == 3u);
    assert(apmem_store_pos(11u, 12u, 0) == APMEM_POS_DONE);
    assert(apmem_store_pos(0u, 0u, 0) == 0u);
    assert(apmem_store_pos(0u, 0u, 1) == APMEM_POS_DONE);

    printf("  [PASS] apmem resume/tail rule and finished restart\n");
}

static unsigned count_diff_sectors(const uint8_t *a, const uint8_t *b, uint32_t secs, uint32_t *last)
{
    unsigned n = 0u;
    for (uint32_t i = 0u; i < secs; i++) {
        if (memcmp(a + i * 512u, b + i * 512u, 512u) != 0) {
            n++;
            if (last) *last = i;
        }
    }
    return n;
}

static void apmem_make_file(exfat_vol_t *vol, const char *dir, const char *name, uint32_t len)
{
    exfat_writer_t w;
    uint8_t blk[64];
    memset(blk, 0x5A, sizeof(blk));
    assert(exfat_create_file(vol, dir, name, &w) == 0);
    for (uint32_t off = 0u; off < len; off += (uint32_t)sizeof(blk)) {
        uint32_t n = (len - off < sizeof(blk)) ? (len - off) : (uint32_t)sizeof(blk);
        assert(exfat_write(&w, blk, n) == 0);
    }
    assert(exfat_close_file(&w) == 0);
}

static unsigned apmem_rd_sectors;
static int apmem_fail_read_countdown = -1;
static int apmem_read_wrap(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    if (apmem_fail_read_countdown == 0) {
        apmem_fail_read_countdown = -1;
        return -1;
    }
    if (apmem_fail_read_countdown > 0) {
        apmem_fail_read_countdown--;
    }
    apmem_rd_sectors += count;
    return fault_read_sectors(ctx, lba, count, buf);
}

static void test_apmem_storage(void)
{
    enum { SECS = 148u }; /* 128 x 512 B clusters: each 16 KiB state file spans a 32-cluster FAT chain */
    static uint8_t disk[SECS * 512u];
    static uint8_t snap[SECS * 512u];
    init_tiny_exfat(disk, SECS);
    put_le64(&disk[20u * 512u] + 24u, 16u); /* allocation bitmap covers 128 clusters */
    apmem_rd_sectors = 0u;
    apmem_invalidate_cache();
    fault_disk_t fd = { disk, SECS, -1, 0 };
    blkdev_t dev = { apmem_read_wrap, fault_write_sectors, SECS, &fd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(exfat_mkdir(&vol, "book") == 0);
    apmem_make_file(&vol, "/book", "CH_01.wav", 300u);
    apmem_make_file(&vol, "/book", "CH_02.wav", 400u);
    apmem_make_file(&vol, "/book", ".autoplay", 0u);

    uint32_t tag1 = 0u, tag2 = 0u, pos = 0u;
    assert(apmem_file_tag(&vol, "/book", "CH_01.wav", &tag1) == 0 && tag1 == 300u);
    assert(apmem_file_tag(&vol, "/book", "CH_02.wav", &tag2) == 0 && tag2 == 400u);
    assert(apmem_file_tag(&vol, "/book", "NOPE.wav", &tag2) == -1);

    /* Nothing stored yet: loads fail, clearing never creates the state file */
    char name[APMEM_FOCUS_CAP];
    assert(apmem_load_pos(&vol, "/book", "CH_01.wav", tag1, &pos) == -1);
    assert(apmem_load_focus(&vol, "/book", name, sizeof(name)) == -1);
    fd.write_count = 0;
    assert(apmem_save_pos(&vol, "/book", "CH_01.wav", tag1, 0u) == 0);
    assert(fd.write_count == 0);
    exfat_entry_t st;
    assert(exfat_find_path(&vol, "/book/" APMEM_STATE_NAME, &st) != 0);

    /* First real save creates the 16 KiB file once */
    assert(apmem_save_pos(&vol, "/book", "CH_01.wav", tag1, 125u) == 0);
    assert(exfat_find_path(&vol, "/book/.AUTOPLAY.STATE", &st) == 0 && st.size == APMEM_FILE_BYTES);
    assert(apmem_load_pos(&vol, "/book", "ch_01.WAV", tag1, &pos) == 0 && pos == 125u);
    assert(exfat_find_path(&vol, "/book/.autoplay", &st) == 0 && st.size == 0u); /* marker untouched */

    /* Every later save is exactly ONE 512 B sector write and nothing else changes */
    memcpy(snap, disk, sizeof(snap));
    fd.write_count = 0;
    assert(apmem_save_pos(&vol, "/book", "CH_01.wav", tag1, 186u) == 0);
    assert(fd.write_count == 1);
    uint32_t changed = 0u;
    assert(count_diff_sectors(snap, disk, SECS, &changed) == 1u);
    assert(apmem_load_pos(&vol, "/book", "CH_01.wav", tag1, &pos) == 0 && pos == 186u);
    /* An unchanged value writes nothing */
    fd.write_count = 0;
    assert(apmem_save_pos(&vol, "/book", "CH_01.wav", tag1, 186u) == 0);
    assert(fd.write_count == 0);
    /* Focus: one sector too */
    memcpy(snap, disk, sizeof(snap));
    fd.write_count = 0;
    assert(apmem_save_focus(&vol, "/book", "CH_02.wav") == 0);
    assert(fd.write_count == 1 && count_diff_sectors(snap, disk, SECS, NULL) == 1u);
    assert(apmem_load_focus(&vol, "/book", name, sizeof(name)) == 0 && strcmp(name, "CH_02.wav") == 0);
    fd.write_count = 0;
    assert(apmem_save_focus(&vol, "/book", "CH_02.wav") == 0 && fd.write_count == 0);

    /* Torn write: the sector being written is garbage => previous value survives */
    assert(apmem_save_pos(&vol, "/book", "CH_02.wav", tag2, 40u) == 0);
    memcpy(snap, disk, sizeof(snap));
    assert(apmem_save_pos(&vol, "/book", "CH_02.wav", tag2, 77u) == 0);
    assert(count_diff_sectors(snap, disk, SECS, &changed) == 1u);
    memset(&disk[changed * 512u + 37u], 0xA5, 300u);
    assert(apmem_load_pos(&vol, "/book", "CH_02.wav", tag2, &pos) == 0 && pos == 40u);
    assert(apmem_load_pos(&vol, "/book", "CH_01.wav", tag1, &pos) == 0 && pos == 186u);
    /* ...and the next save repairs it by writing over the damaged copy */
    assert(apmem_save_pos(&vol, "/book", "CH_02.wav", tag2, 80u) == 0);
    assert(apmem_load_pos(&vol, "/book", "CH_02.wav", tag2, &pos) == 0 && pos == 80u);
    /* Many alternating saves keep working (A/B ping-pong) */
    for (uint32_t i = 1u; i <= 50u; i++) {
        assert(apmem_save_pos(&vol, "/book", "CH_02.wav", tag2, 100u + i) == 0);
        assert(apmem_load_pos(&vol, "/book", "CH_02.wav", tag2, &pos) == 0 && pos == 100u + i);
    }
    unsigned r0 = apmem_rd_sectors;
    assert(apmem_save_pos(&vol, "/book", "CH_02.wav", tag2, 151u) == 0);
    unsigned hit_reads = apmem_rd_sectors - r0;
    assert(hit_reads == 2u);
    apmem_invalidate_cache();
    r0 = apmem_rd_sectors;
    assert(apmem_save_pos(&vol, "/book", "CH_02.wav", tag2, 150u) == 0);
    assert((apmem_rd_sectors - r0) > hit_reads);

    /* Stale entries: renamed (other name) or replaced (other size) files are not matched */
    assert(apmem_load_pos(&vol, "/book", "CH_01_renamed.wav", tag1, &pos) == -1);
    assert(apmem_load_pos(&vol, "/book", "CH_01.wav", tag1 + 1u, &pos) == -1);

    /* Finished track: APMEM_POS_DONE persists across remount, while 0u clears the slot */
    assert(apmem_save_pos(&vol, "/book", "CH_01.wav", tag1, APMEM_POS_DONE) == 0);
    assert(apmem_load_pos(&vol, "/book", "CH_01.wav", tag1, &pos) == 0 && pos == APMEM_POS_DONE);
    assert(apmem_save_pos(&vol, "/book", "CH_01.wav", tag1, 0u) == 0);
    assert(apmem_load_pos(&vol, "/book", "CH_01.wav", tag1, &pos) == -1);
    assert(apmem_save_pos(&vol, "/book", "CH_01.wav", tag1, APMEM_POS_DONE) == 0);

    /* Book summary + focus interleaved A/B ping-pong + torn write + remount */
    apmem_book_summary_t bsum = { 12u, 4u, 5u }, bsum_out;
    assert(apmem_load_book_summary(&vol, "/book", &bsum_out) == 0);
    assert(bsum_out.total_chapters == 0u && bsum_out.done_chapters == 0u && bsum_out.cur_chapter_1based == 0u);
    memcpy(snap, disk, sizeof(snap));
    fd.write_count = 0;
    assert(apmem_save_book_summary(&vol, "/book", &bsum) == 0);
    assert(fd.write_count == 1 && count_diff_sectors(snap, disk, SECS, &changed) == 1u);
    assert(apmem_load_book_summary(&vol, "/book", &bsum_out) == 0);
    assert(bsum_out.total_chapters == 12u && bsum_out.done_chapters == 4u && bsum_out.cur_chapter_1based == 5u);
    assert(apmem_load_focus(&vol, "/book", name, sizeof(name)) == 0 && strcmp(name, "CH_02.wav") == 0);
    fd.write_count = 0;
    assert(apmem_save_book_summary(&vol, "/book", &bsum) == 0 && fd.write_count == 0);
    /* Torn write on summary update preserves previous summary & focus */
    bsum.done_chapters = 5u;
    bsum.cur_chapter_1based = 6u;
    memcpy(snap, disk, sizeof(snap));
    assert(apmem_save_book_summary(&vol, "/book", &bsum) == 0);
    assert(count_diff_sectors(snap, disk, SECS, &changed) == 1u);
    memset(&disk[changed * 512u + 40u], 0x5Au, 200u);
    assert(apmem_load_book_summary(&vol, "/book", &bsum_out) == 0);
    assert(bsum_out.total_chapters == 12u && bsum_out.done_chapters == 4u && bsum_out.cur_chapter_1based == 5u);
    assert(apmem_load_focus(&vol, "/book", name, sizeof(name)) == 0 && strcmp(name, "CH_02.wav") == 0);
    assert(apmem_save_book_summary(&vol, "/book", &bsum) == 0);

    /* Hundreds of files: all positions retrievable (eviction only beyond a sector's 31 slots) */
    for (uint32_t i = 0u; i < 200u; i++) {
        char fn[24];
        snprintf(fn, sizeof(fn), "CHAP_%03u.wav", (unsigned)i);
        assert(apmem_save_pos(&vol, "/book", fn, 1000u + i, 10u + i) == 0);
    }
    unsigned found = 0u;
    for (uint32_t i = 0u; i < 200u; i++) {
        char fn[24];
        snprintf(fn, sizeof(fn), "CHAP_%03u.wav", (unsigned)i);
        if (apmem_load_pos(&vol, "/book", fn, 1000u + i, &pos) == 0) {
            assert(pos == 10u + i);
            found++;
        }
    }
    assert(found == 200u);
    assert(apmem_load_focus(&vol, "/book", name, sizeof(name)) == 0 && strcmp(name, "CH_02.wav") == 0);

    /* Read-only / failing card: saves fail quietly, nothing is half-created */
    assert(exfat_mkdir(&vol, "book2") == 0);
    apmem_make_file(&vol, "/book2", "A.wav", 100u);
    fd.fail_write_at = fd.write_count; /* every further write fails */
    assert(apmem_save_pos(&vol, "/book2", "A.wav", 100u, 50u) == -1);
    assert(apmem_save_focus(&vol, "/book", "CH_01.wav") == -1);
    assert(apmem_load_focus(&vol, "/book", name, sizeof(name)) == 0 && strcmp(name, "CH_02.wav") == 0);
    fd.fail_write_at = -1;

    /* Truncated state file (power cut during the one-time creation) is ignored, then rebuilt */
    {
        exfat_writer_t w;
        uint8_t z[512];
        memset(z, 0, sizeof(z));
        (void)exfat_delete_file(&vol, "/book2", APMEM_STATE_NAME);
        assert(exfat_create_file(&vol, "/book2", APMEM_STATE_NAME, &w) == 0);
        assert(exfat_write(&w, z, sizeof(z)) == 0);
        assert(exfat_close_file(&w) == 0);
    }
    assert(apmem_has_state(&vol, "/book2") == 0);
    assert(apmem_has_state(&vol, "/no_such_book") == 0);
    assert(apmem_load_pos(&vol, "/book2", "A.wav", 100u, &pos) == -1);
    assert(apmem_save_pos(&vol, "/book2", "A.wav", 100u, 50u) == 0);
    assert(apmem_has_state(&vol, "/book2") == 1);
    assert(exfat_find_path(&vol, "/book2/" APMEM_STATE_NAME, &st) == 0 && st.size == APMEM_FILE_BYTES);
    assert(apmem_load_pos(&vol, "/book2", "A.wav", 100u, &pos) == 0 && pos == 50u);

    /* Remount (power cycle) keeps everything and invalidates/bypasses prior cache */
    exfat_vol_t vol2;
    assert(exfat_mount(&vol2, &dev) == 0);
    assert(apmem_load_pos(&vol2, "/book", "CH_01.wav", tag1, &pos) == 0 && pos == APMEM_POS_DONE);
    assert(apmem_load_pos(&vol2, "/book", "CH_02.wav", tag2, &pos) == 0 && pos == 150u);
    assert(apmem_load_focus(&vol2, "/book", name, sizeof(name)) == 0 && strcmp(name, "CH_02.wav") == 0);
    assert(apmem_load_book_summary(&vol2, "/book", &bsum_out) == 0);
    assert(bsum_out.total_chapters == 12u && bsum_out.done_chapters == 5u && bsum_out.cur_chapter_1based == 6u);
    apmem_invalidate_cache();
    assert(apmem_load_pos(&vol2, "/book", "CH_02.wav", tag2, &pos) == 0 && pos == 150u);

    /* WAV -> MP3 exact-identity per-chapter migration, obsolete-tag rejection, and torn-migration retry safety */
    assert(exfat_mkdir(&vol2, "migbook") == 0);
    apmem_make_file(&vol2, "/migbook", "01_Ch1.wav", 400u);
    apmem_make_file(&vol2, "/migbook", "02_Ch2.wav", 500u);
    apmem_make_file(&vol2, "/migbook", "03_Ch3.wav", 600u);
    uint32_t m_w1 = 0u, m_w2 = 0u, m_w3 = 0u;
    assert(apmem_file_tag(&vol2, "/migbook", "01_Ch1.wav", &m_w1) == 0);
    assert(apmem_file_tag(&vol2, "/migbook", "02_Ch2.wav", &m_w2) == 0);
    assert(apmem_file_tag(&vol2, "/migbook", "03_Ch3.wav", &m_w3) == 0);
    assert(apmem_save_pos(&vol2, "/migbook", "01_Ch1.wav", m_w1, APMEM_POS_DONE) == 0);
    assert(apmem_save_pos(&vol2, "/migbook", "02_Ch2.wav", m_w2, 321u) == 0);
    assert(apmem_save_pos(&vol2, "/migbook", "03_Ch3.wav", m_w3, 95u) == 0);
    assert(apmem_save_focus(&vol2, "/migbook", "03_Ch3.wav") == 0);

    apmem_make_file(&vol2, "/migbook", "01_Ch1.mp3", 120u);
    apmem_make_file(&vol2, "/migbook", "02_Ch2.mp3", 140u);
    apmem_make_file(&vol2, "/migbook", "03_Ch3.mp3", 160u);
    uint32_t m_p1 = 0u, m_p2 = 0u, m_p3 = 0u;
    assert(apmem_file_tag(&vol2, "/migbook", "01_Ch1.mp3", &m_p1) == 0);
    assert(apmem_file_tag(&vol2, "/migbook", "02_Ch2.mp3", &m_p2) == 0);
    assert(apmem_file_tag(&vol2, "/migbook", "03_Ch3.mp3", &m_p3) == 0);
    assert(apmem_load_pos(&vol2, "/migbook", "03_Ch3.mp3", m_p3, &pos) == -1);

    /* Migrate exact {old_name, old_size_tag} -> {new_name, new_size_tag} before removing originals */
    assert(apmem_migrate_file(&vol2, "/migbook", "01_Ch1.wav", m_w1, "01_Ch1.mp3", m_p1) == 0);
    assert(apmem_migrate_file(&vol2, "/migbook", "02_Ch2.wav", m_w2, "02_Ch2.mp3", m_p2) == 0);
    assert(apmem_migrate_file(&vol2, "/migbook", "03_Ch3.wav", m_w3, "03_Ch3.mp3", m_p3) == 0);
    assert(exfat_delete_file(&vol2, "/migbook", "01_Ch1.wav") == 0);
    assert(exfat_delete_file(&vol2, "/migbook", "02_Ch2.wav") == 0);
    assert(exfat_delete_file(&vol2, "/migbook", "03_Ch3.wav") == 0);

    const char *m_names[3] = { "01_Ch1.mp3", "02_Ch2.mp3", "03_Ch3.mp3" };
    uint32_t    m_tags[3]  = { m_p1, m_p2, m_p3 };
    uint32_t    m_out[3]   = { 0u, 0u, 0u };
    assert(apmem_load_book_batch(&vol2, "/migbook", m_names, m_tags, 3u, m_out) == 0);
    assert(m_out[0] == APMEM_POS_DONE && m_out[1] == 321u && m_out[2] == 95u);
    assert(apmem_load_pos(&vol2, "/migbook", "01_Ch1.mp3", m_p1, &pos) == 0 && pos == APMEM_POS_DONE);
    assert(apmem_load_pos(&vol2, "/migbook", "02_Ch2.mp3", m_p2, &pos) == 0 && pos == 321u);
    assert(apmem_load_pos(&vol2, "/migbook", "03_Ch3.mp3", m_p3, &pos) == 0 && pos == 95u);
    assert(apmem_load_focus(&vol2, "/migbook", name, sizeof(name)) == 0 && strcmp(name, "03_Ch3.mp3") == 0);
    assert(apmem_load_pos(&vol2, "/migbook", "01_Ch1.wav", m_w1, &pos) == -1);
    assert(apmem_load_pos(&vol2, "/migbook", "02_Ch2.wav", m_w2, &pos) == -1);
    assert(apmem_load_pos(&vol2, "/migbook", "03_Ch3.wav", m_w3, &pos) == -1);

    /* Subsequent edit to 02_Ch2.mp3 invalidates cleanly */
    assert(exfat_delete_file(&vol2, "/migbook", "02_Ch2.mp3") == 0);
    apmem_make_file(&vol2, "/migbook", "02_Ch2.mp3", 288u);
    assert(apmem_file_tag(&vol2, "/migbook", "02_Ch2.mp3", &m_tags[1]) == 0 && m_tags[1] == 288u);
    assert(apmem_load_pos(&vol2, "/migbook", "02_Ch2.mp3", m_tags[1], &pos) == -1);
    assert(apmem_load_book_batch(&vol2, "/migbook", m_names, m_tags, 3u, m_out) == 0);
    assert(m_out[0] == APMEM_POS_DONE && m_out[1] == 0u && m_out[2] == 95u);

    /* Obsolete WAV record (Obsolete.wav v1=400B DONE -> replaced by unplayed v2=760B -> converted to Obsolete.mp3=180B)
     * MUST NOT assign v1's obsolete DONE state to v2's MP3 */
    assert(apmem_save_pos(&vol2, "/migbook", "Obsolete.wav", 400u, APMEM_POS_DONE) == 0);
    assert(apmem_save_focus(&vol2, "/migbook", "Obsolete.wav") == 0);
    assert(apmem_migrate_file(&vol2, "/migbook", "Obsolete.wav", 760u, "Obsolete.mp3", 180u) == 0);
    assert(apmem_load_pos(&vol2, "/migbook", "Obsolete.mp3", 180u, &pos) == -1);
    assert(apmem_load_focus(&vol2, "/migbook", name, sizeof(name)) == 0 && strcmp(name, "Obsolete.wav") == 0);

    /* Interrupted migration across EVERY write boundary k = 0..4 (Write 0: MIG_PHASE_COPY journal + focus;
     * Write 1: destination MP3 slot; Write 2: MIG_PHASE_CLEAN journal; Write 3: source WAV slot clear;
     * Write 4: MIG_PHASE_IDLE journal clear), verifying BOTH:
     *   (a) interleaved migration of another file recovers the interrupted transaction to completion, and
     *   (b) for every post-journal boundary k = 1..4 (specifically including k = 2 right after MP3 slot write!),
     *       clearing the MP3 position to 0 and then retrying/interleaving cleans up the legacy WAV slot WITHOUT
     *       resurrecting the cleared bookmark! */
    static uint8_t pre_torn_snap[SECS * 512u];
    memcpy(pre_torn_snap, disk, sizeof(pre_torn_snap));
    for (int mode_clear = 0; mode_clear <= 1; mode_clear++) {
        for (int k = mode_clear; k < 5; k++) {
            memcpy(disk, pre_torn_snap, sizeof(pre_torn_snap));
            exfat_vol_t vt;
            assert(exfat_mount(&vt, &dev) == 0);
            apmem_invalidate_cache();
            assert(apmem_save_pos(&vt, "/migbook", "Torn.wav", 512u, 222u) == 0);
            assert(apmem_save_pos(&vt, "/migbook", "Other.wav", 640u, 777u) == 0);
            assert(apmem_save_focus(&vt, "/migbook", "Torn.wav") == 0);

            fd.fail_write_at = fd.write_count + k;
            assert(apmem_migrate_file(&vt, "/migbook", "Torn.wav", 512u, "Torn.mp3", 192u) == -1);
            fd.fail_write_at = -1;

            if (mode_clear) {
                assert(apmem_save_pos(&vt, "/migbook", "Torn.mp3", 192u, 0u) == 0);
                assert(apmem_load_pos(&vt, "/migbook", "Torn.mp3", 192u, &pos) == -1);
                /* Retry on k = 1,3 or interleaved Other.wav migration on k = 2,4 */
                if ((k & 1) != 0) {
                    assert(apmem_migrate_file(&vt, "/migbook", "Torn.wav", 512u, "Torn.mp3", 192u) == 0);
                } else {
                    assert(apmem_migrate_file(&vt, "/migbook", "Other.wav", 640u, "Other.mp3", 256u) == 0);
                    assert(apmem_load_pos(&vt, "/migbook", "Other.mp3", 256u, &pos) == 0 && pos == 777u);
                    assert(apmem_load_pos(&vt, "/migbook", "Other.wav", 640u, &pos) == -1);
                }
                assert(apmem_load_pos(&vt, "/migbook", "Torn.wav", 512u, &pos) == -1);
                assert(apmem_load_pos(&vt, "/migbook", "Torn.mp3", 192u, &pos) == -1);
            } else {
                /* Interleaved Other.wav migration recovers Torn.wav -> Torn.mp3 (for k >= 1) and migrates Other */
                assert(apmem_migrate_file(&vt, "/migbook", "Other.wav", 640u, "Other.mp3", 256u) == 0);
                assert(apmem_load_pos(&vt, "/migbook", "Other.mp3", 256u, &pos) == 0 && pos == 777u);
                assert(apmem_load_pos(&vt, "/migbook", "Other.wav", 640u, &pos) == -1);
                if (k == 0) {
                    /* Write 0 failed before journal commit: Torn.wav untouched, retry completes it */
                    assert(apmem_load_pos(&vt, "/migbook", "Torn.wav", 512u, &pos) == 0 && pos == 222u);
                    assert(apmem_migrate_file(&vt, "/migbook", "Torn.wav", 512u, "Torn.mp3", 192u) == 0);
                }
                assert(apmem_load_pos(&vt, "/migbook", "Torn.mp3", 192u, &pos) == 0 && pos == 222u);
                assert(apmem_load_pos(&vt, "/migbook", "Torn.wav", 512u, &pos) == -1);
                assert(apmem_load_focus(&vt, "/migbook", name, sizeof(name)) == 0 && strcmp(name, "Torn.mp3") == 0);
            }
        }
    }

    /* Transient read I/O failure while locating .autoplay.state MUST fail closed (-1), never 0 ("absent") */
    apmem_invalidate_cache();
    vol2.fat_cache_valid = 0u;
    apmem_fail_read_countdown = 0;
    assert(apmem_migrate_file(&vol2, "/migbook", "Torn.wav", 512u, "Torn.mp3", 192u) == -1);
    apmem_fail_read_countdown = -1;
    /* Confirmed absence of .autoplay.state returns 0 */
    assert(exfat_mkdir(&vol2, "nostate_dir") == 0);
    assert(apmem_migrate_file(&vol2, "/nostate_dir", "A.wav", 100u, "A.mp3", 50u) == 0);

    /* Two-stage source-retaining replacement (apmem_migrate_prepare -> unlink -> apmem_migrate_finalize):
     *   1) Source WAV bookmark & focus remain intact while WAV still exists (failed delete or power cut pre-unlink).
     *   2) Finalize after a failed delete rolls back the prepared MP3 slot; if user advances the surviving WAV to
     *      a newer position and retries deletion, the newer WAV position (not the stale earlier one) migrates!
     *   3) Power cut pre-unlink followed by apmem_save_pos on surviving WAV also rolls back the prepared MP3 slot.
     *   4) Power cut post-unlink before finalize still serves MP3 bookmark AND forwards focus to MP3 on read. */
    {
        apmem_make_file(&vol2, "/migbook", "Surv.wav", 1200u);
        apmem_make_file(&vol2, "/migbook", "Surv.mp3", 420u);
        assert(apmem_save_pos(&vol2, "/migbook", "Surv.wav", 1200u, 120u) == 0);
        assert(apmem_save_focus(&vol2, "/migbook", "Surv.wav") == 0);

        /* Prepare runs before unlink: both slots temporarily hold 120, focus stays Surv.wav */
        assert(apmem_migrate_prepare(&vol2, "/migbook", "Surv.wav", 1200u, "Surv.mp3", 420u) == 0);
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.wav", 1200u, &pos) == 0 && pos == 120u);
        assert(apmem_load_focus(&vol2, "/migbook", name, sizeof(name)) == 0 && strcmp(name, "Surv.wav") == 0);

        /* Simulate failed deletion (Surv.wav still exists) -> finalize rolls back Surv.mp3 slot to empty */
        assert(apmem_migrate_finalize(&vol2, "/migbook") == 0);
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.wav", 1200u, &pos) == 0 && pos == 120u);
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.mp3", 420u, &pos) == -1);
        assert(apmem_load_focus(&vol2, "/migbook", name, sizeof(name)) == 0 && strcmp(name, "Surv.wav") == 0);

        /* Simulate power cut right after prepare (Surv.wav still exists, finalize never ran), then user listens
         * further on surviving Surv.wav (120 -> 450): save_pos rolls back Surv.mp3 and updates Surv.wav to 450 */
        assert(apmem_migrate_prepare(&vol2, "/migbook", "Surv.wav", 1200u, "Surv.mp3", 420u) == 0);
        apmem_invalidate_cache();
        assert(apmem_save_pos(&vol2, "/migbook", "Surv.wav", 1200u, 450u) == 0);
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.wav", 1200u, &pos) == 0 && pos == 450u);
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.mp3", 420u, &pos) == -1);

        /* Retry replacement: prepare copies NEWER 450s, unlink removes Surv.wav; even BEFORE finalize runs
         * (simulating power cut post-unlink), MP3 has 450s AND apmem_load_focus forwards focus to Surv.mp3 */
        assert(apmem_migrate_prepare(&vol2, "/migbook", "Surv.wav", 1200u, "Surv.mp3", 420u) == 0);
        assert(exfat_delete_file(&vol2, "/migbook", "Surv.wav") == 0);
        apmem_invalidate_cache();
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.mp3", 420u, &pos) == 0 && pos == 450u);
        assert(apmem_load_focus(&vol2, "/migbook", name, sizeof(name)) == 0 && strcmp(name, "Surv.mp3") == 0);

        /* Finalize commits source-slot cleanup and durable focus update */
        assert(apmem_migrate_finalize(&vol2, "/migbook") == 0);
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.wav", 1200u, &pos) == -1);
        assert(apmem_load_pos(&vol2, "/migbook", "Surv.mp3", 420u, &pos) == 0 && pos == 450u);
        assert(apmem_load_focus(&vol2, "/migbook", name, sizeof(name)) == 0 && strcmp(name, "Surv.mp3") == 0);

        /* Full shared logical sector (old_lsec == new_lsec, all 31 slots occupied, source WAV has the OLDEST stamp):
         * prepare MUST NOT evict the source WAV slot, failed-delete rollback MUST keep the source WAV slot intact,
         * and confirmed deletion MUST migrate cleanly. */
        enum { FS_SECS = 96u };
        static uint8_t fs_disk[FS_SECS * 512u];
        init_tiny_exfat(fs_disk, FS_SECS);
        put_le64(&fs_disk[20u * 512u] + 24u, 10u);
        fault_disk_t fs_fd = { fs_disk, FS_SECS, -1, 0 };
        blkdev_t fs_dev = { fault_read_sectors, fault_write_sectors, FS_SECS, &fs_fd };
        exfat_vol_t vfs;
        assert(exfat_mount(&vfs, &fs_dev) == 0);
        apmem_invalidate_cache();
        assert(exfat_mkdir(&vfs, "fullsec") == 0);
        char shared_wav[32], shared_mp3[32];
        uint32_t target_lsec = 0u;
        for (unsigned cand = 0u; cand < 500u; cand++) {
            snprintf(shared_wav, sizeof(shared_wav), "Col_%u.wav", cand);
            snprintf(shared_mp3, sizeof(shared_mp3), "Col_%u.mp3", cand);
            uint32_t lw = apmem_slot_lsec(apmem_name_hash(shared_wav));
            uint32_t lm = apmem_slot_lsec(apmem_name_hash(shared_mp3));
            if (lw == lm) {
                target_lsec = lw;
                break;
            }
        }
        assert(target_lsec >= 1u && target_lsec <= APMEM_SLOT_LSECS);
        apmem_make_file(&vfs, "/fullsec", shared_wav, 1400u);
        apmem_make_file(&vfs, "/fullsec", shared_mp3, 520u);
        /* Insert source WAV FIRST so it holds the oldest stamp in target_lsec */
        assert(apmem_save_pos(&vfs, "/fullsec", shared_wav, 1400u, 333u) == 0);
        unsigned filled = 1u;
        for (unsigned filler = 0u; filled < APMEM_SLOTS_PER_SEC; filler++) {
            char fn[32];
            snprintf(fn, sizeof(fn), "Fill_%u.wav", filler);
            if (apmem_slot_lsec(apmem_name_hash(fn)) == target_lsec) {
                assert(apmem_save_pos(&vfs, "/fullsec", fn, 800u + filler, 10u + filled) == 0);
                filled++;
            }
        }
        assert(filled == APMEM_SLOTS_PER_SEC);
        assert(apmem_load_pos(&vfs, "/fullsec", shared_wav, 1400u, &pos) == 0 && pos == 333u);

        /* Prepare into full shared sector: source WAV (oldest stamp!) MUST NOT be evicted */
        assert(apmem_migrate_prepare(&vfs, "/fullsec", shared_wav, 1400u, shared_mp3, 520u) == 0);
        assert(apmem_load_pos(&vfs, "/fullsec", shared_wav, 1400u, &pos) == 0 && pos == 333u);
        assert(apmem_load_pos(&vfs, "/fullsec", shared_mp3, 520u, &pos) == 0 && pos == 333u);

        /* Failed deletion (shared_wav still on disk) -> finalize rolls back shared_mp3 and preserves shared_wav */
        assert(apmem_migrate_finalize(&vfs, "/fullsec") == 0);
        assert(apmem_load_pos(&vfs, "/fullsec", shared_wav, 1400u, &pos) == 0 && pos == 333u);
        assert(apmem_load_pos(&vfs, "/fullsec", shared_mp3, 520u, &pos) == -1);

        /* Successful deletion -> prepare + delete + finalize migrates shared_wav -> shared_mp3 */
        assert(apmem_migrate_prepare(&vfs, "/fullsec", shared_wav, 1400u, shared_mp3, 520u) == 0);
        assert(exfat_delete_file(&vfs, "/fullsec", shared_wav) == 0);
        assert(apmem_migrate_finalize(&vfs, "/fullsec") == 0);
        assert(apmem_load_pos(&vfs, "/fullsec", shared_wav, 1400u, &pos) == -1);
        assert(apmem_load_pos(&vfs, "/fullsec", shared_mp3, 520u, &pos) == 0 && pos == 333u);
    }

    printf("  [PASS] apmem storage (lazy create, 1 sector/save, torn write, stale, 200 files, RO card, truncated file)\n");
}

static void test_exfat_checkpoint_fault_injection(void)
{
    enum { SECS = 96u };
    uint8_t base_disk[SECS * 512u];
    uint8_t work_disk[SECS * 512u];
    init_tiny_exfat(base_disk, SECS);

    fault_disk_t fd = { base_disk, SECS, -1, 0 };
    blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(exfat_mkdir(&vol, "record") == 0);

    exfat_writer_t w;
    assert(exfat_create_file(&vol, "/record", "REC_0001.wav", &w) == 0);

    uint8_t hdr[44];
    assert(wav_build_header(hdr, 16000u, 1u, 16u, 0u) == 0);
    assert(exfat_write(&w, hdr, 44u) == 0);

    uint8_t pcm[8148];
    for (uint32_t i = 0u; i < sizeof(pcm); i++) {
        pcm[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    }
    /* First 4052 bytes -> total 4096 bytes, checkpoint #1 succeeds */
    assert(exfat_write(&w, pcm, 4052u) == 0);
    assert(wav_build_header(hdr, 16000u, 1u, 16u, 4052u) == 0);
    assert(exfat_checkpoint_file(&w, hdr, 44u) == 0);

    /* Next 4096 bytes -> total 8192 bytes (data_bytes = 8148) */
    assert(exfat_write(&w, pcm + 4052u, 4096u) == 0);
    uint8_t hdr2[44];
    assert(wav_build_header(hdr2, 16000u, 1u, 16u, 8148u) == 0);

    /* Interrupt checkpoint #2 at every write index 0..3 */
    for (int fail_at = 0; fail_at <= 3; fail_at++) {
        memcpy(work_disk, base_disk, sizeof(work_disk));
        fault_disk_t fwork = { work_disk, SECS, fail_at, 0 };
        blkdev_t dwork = { fault_read_sectors, fault_write_sectors, SECS, &fwork };
        exfat_vol_t vwork = vol;
        vwork.dev = &dwork;
        exfat_writer_t wcopy = w;
        wcopy.vol = &vwork;

        (void)exfat_checkpoint_file(&wcopy, hdr2, 44u);

        /* Remount fresh and verify WAV header NEVER exceeds exFAT file size */
        fault_disk_t fchk = { work_disk, SECS, -1, 0 };
        blkdev_t dchk = { fault_read_sectors, fault_write_sectors, SECS, &fchk };
        exfat_vol_t vchk;
        assert(exfat_mount(&vchk, &dchk) == 0);
        /* the recording was cut while its file was open: VolumeDirty is set on the card, and the next mount (ours
         * or a computer's) finds it */
        assert((work_disk[0x6A] & 0x02u) != 0u && exfat_dirty_at_mount(&vchk) == 1 && exfat_sync(&vchk) == 1);
        exfat_entry_t ent;
        assert(exfat_find_path(&vchk, "/record/REC_0001.wav", &ent) == 0);
        assert(ent.size >= 4096u);

        uint8_t rb[8192];
        uint32_t nr = 0u;
        assert(exfat_read_file(&vchk, &ent, 0u, rb, (uint32_t)ent.size, &nr) == 0);
        assert(nr == (uint32_t)ent.size);

        wav_info_t wi;
        assert(wav_parse_header(rb, &wi) == 0);
        assert(wi.data_bytes + 44u <= ent.size);
        assert(wi.data_bytes == 4052u || wi.data_bytes == 8148u);
        assert(memcmp(rb + 44u, pcm, wi.data_bytes) == 0);
    }

    printf("  [PASS] exfat checkpoint fault injection (WAV header never exceeds file size)\n");
}

static void test_exfat_replace_fault_injection(void)
{
    enum { SECS = 96u };
    uint8_t base_disk[SECS * 512u];
    uint8_t work_disk[SECS * 512u];
    init_tiny_exfat(base_disk, SECS);

    fault_disk_t fd = { base_disk, SECS, -1, 0 };
    blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(exfat_mkdir(&vol, "cassini") == 0);

    uint8_t old_data[1024];
    uint8_t new_data[1024];
    memset(old_data, 0x33, sizeof(old_data));
    memset(new_data, 0x77, sizeof(new_data));

    exfat_writer_t w;
    assert(exfat_create_file(&vol, "/cassini", "DEST.bin", &w) == 0);
    assert(exfat_write(&w, old_data, sizeof(old_data)) == 0);
    assert(exfat_close_file(&w) == 0);

    assert(exfat_create_file(&vol, "/cassini", ".tmp.bin", &w) == 0);
    assert(exfat_write(&w, new_data, sizeof(new_data)) == 0);
    assert(exfat_close_file(&w) == 0);

    /* Write index 0 is the boot sector write that sets VolumeDirty, the last one is the write that clears it; the
     * replace itself is the indexes between them (0..6 before the flag was kept). */
    assert((base_disk[0x6A] & 0x02u) == 0u);
    int saw_old = 0, saw_new = 0, saw_done = 0, saw_clear_fail = 0;
    for (int fail_at = 0; fail_at <= 9; fail_at++) {
        memcpy(work_disk, base_disk, sizeof(work_disk));
        fault_disk_t fwork = { work_disk, SECS, fail_at, 0 };
        blkdev_t dwork = { fault_read_sectors, fault_write_sectors, SECS, &fwork };
        exfat_vol_t vwork;
        assert(exfat_mount(&vwork, &dwork) == 0);
        int rrc = exfat_replace_file(&vwork, "/cassini", ".tmp.bin", "DEST.bin");
        int dirty_on_disk = (work_disk[0x6A] & 0x02u) != 0u;
        if (fail_at == 0) {
            assert(rrc != 0 && !dirty_on_disk);         /* the flag could not be set: nothing was changed */
            assert(memcmp(work_disk, base_disk, sizeof(work_disk)) == 0);
        } else if (rrc != 0) {
            assert(dirty_on_disk && exfat_sync(&vwork) == 1);   /* stopped half-way: the flag stays set */
        } else if (!dirty_on_disk) {
            assert(fwork.write_count <= fail_at && exfat_sync(&vwork) == 0);    /* ran to the end, flag cleared */
            saw_done = 1;
        } else {
            /* the replace is done, but the write that clears the flag was the one that failed */
            assert(fwork.write_count == fail_at && exfat_sync(&vwork) == -1 && !saw_done);
            fwork.fail_write_at = -1;
            assert(exfat_sync(&vwork) == 0 && (work_disk[0x6A] & 0x02u) == 0u);     /* the retry clears it */
            saw_clear_fail = 1;
        }

        fault_disk_t fchk = { work_disk, SECS, -1, 0 };
        blkdev_t dchk = { fault_read_sectors, fault_write_sectors, SECS, &fchk };
        exfat_vol_t vchk;
        assert(exfat_mount(&vchk, &dchk) == 0);

        exfat_entry_t ent;
        assert(exfat_find_path(&vchk, "/cassini/DEST.bin", &ent) == 0);
        assert(ent.size == sizeof(old_data));
        uint8_t rb[1024];
        uint32_t nr = 0u;
        assert(exfat_read_file(&vchk, &ent, 0u, rb, sizeof(rb), &nr) == 0 && nr == sizeof(rb));
        if (memcmp(rb, old_data, sizeof(old_data)) == 0) {
            saw_old = 1;
        } else if (memcmp(rb, new_data, sizeof(new_data)) == 0) {
            saw_new = 1;
            /* If .tmp.bin is still present sharing DEST.bin's clusters, deleting .tmp.bin
             * MUST unlink it without freeing DEST.bin's live clusters. */
            exfat_entry_t tmp_e;
            if (exfat_find_path(&vchk, "/cassini/.tmp.bin", &tmp_e) == 0) {
                assert(exfat_delete_file(&vchk, "/cassini", ".tmp.bin") == 0);
                assert(exfat_find_path(&vchk, "/cassini/DEST.bin", &ent) == 0);
                assert(exfat_read_file(&vchk, &ent, 0u, rb, sizeof(rb), &nr) == 0 && nr == sizeof(rb));
                assert(memcmp(rb, new_data, sizeof(new_data)) == 0);
            }
        } else {
            assert(0 && "DEST.bin corrupted during replace fault injection");
        }
    }
    assert(saw_old && saw_new && saw_done && saw_clear_fail);

    /* Corrupted FAT cycle on root directory must fail cleanly without infinite loop */
    uint8_t loop_disk[SECS * 512u];
    init_tiny_exfat(loop_disk, SECS);
    put_le32(&loop_disk[16u * 512u + 2u * 4u], 2u); /* FAT[2] -> 2 self-loop */
    for (uint32_t i = 0u; i < 16u; i++) {
        loop_disk[20u * 512u + i * 32u] = 0x05u;    /* Fill cluster 2 with deleted entries so scan follows FAT[2] */
    }
    fault_disk_t floop = { loop_disk, SECS, -1, 0 };
    blkdev_t dloop = { fault_read_sectors, fault_write_sectors, SECS, &floop };
    exfat_vol_t vloop;
    exfat_entry_t lent;
    assert(exfat_mount(&vloop, &dloop) == 0);
    assert(exfat_find_path(&vloop, "/NOPE", &lent) != 0);

    printf("  [PASS] exfat replace fault injection (shared-cluster delete guard + FAT-cycle bound)\n");
}

typedef struct {
    uint8_t *buf;
    uint32_t sectors;
    uint32_t read_calls;
    uint32_t write_calls;
    uint32_t max_read_cnt;
    uint32_t max_write_cnt;
    uint32_t fail_lba; /* 0xFFFFFFFF = disabled */
    int      fail_active;
} stats_disk_t;

static int stats_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    stats_disk_t *d = (stats_disk_t *)ctx;
    if ((uint64_t)lba + (uint64_t)count > (uint64_t)d->sectors) return -1;
    d->read_calls++;
    if (count > d->max_read_cnt) d->max_read_cnt = count;
    memcpy(buf, &d->buf[lba * 512u], count * 512u);
    return 0;
}

static int stats_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    stats_disk_t *d = (stats_disk_t *)ctx;
    if ((uint64_t)lba + (uint64_t)count > (uint64_t)d->sectors) return -1;
    if (d->fail_active && d->fail_lba >= lba && d->fail_lba < lba + count) {
        return -1;
    }
    d->write_calls++;
    if (count > d->max_write_cnt) d->max_write_cnt = count;
    memcpy(&d->buf[lba * 512u], buf, count * 512u);
    return 0;
}

static uint16_t test_entry_checksum(const uint8_t *ent, uint32_t total_ents)
{
    uint16_t sum = 0u;
    for (uint32_t i = 0u; i < total_ents * 32u; i++) {
        if (i == 2u || i == 3u) continue;
        sum = (uint16_t)(((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + ent[i]);
    }
    return sum;
}

static void test_exfat_interleaved_readers(void)
{
    /* Two listeners far apart on one fragmented file. After warm-up
     * each read needs only its data sector and at most one FAT sector. */
    enum { SECS = 4096u, HEAP = 33u, CLUSTERS = 1800u };
    uint8_t *disk = calloc(SECS, 512u);
    assert(disk);
    stats_disk_t sd = { .buf = disk, .sectors = SECS };
    blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
    exfat_vol_t vol = { .dev = &dev, .fat_lba = 1u, .fat_sectors = HEAP - 1u,
                        .heap_lba = HEAP, .cluster_count = SECS - HEAP,
                        .sectors_per_cluster = 1u, .cluster_size = 512u };
    exfat_entry_t file = { .first_cluster = 4u, .size = 512u * CLUSTERS, .valid_data_len = 512u * CLUSTERS };
    for (unsigned i = 0; i < CLUSTERS; i++) {
        unsigned cluster = 4u + i * 2u;
        put_le32(disk + 512u + cluster * 4u, i + 1u == CLUSTERS ? UINT32_MAX : cluster + 2u);
        put_le32(disk + 512u * (HEAP + cluster - 2u), i);
    }
    for (unsigned i = 0; i <= 32; i++) {
        if (i == 1) sd.read_calls = 0;
        for (unsigned j = 0; j < 2; j++) {
            unsigned index = (j ? 1280u : 1600u) + i;
            uint8_t sample[4];
            uint32_t got;
            assert(!exfat_read_file(&vol, &file, index * 512u, sample, sizeof(sample), &got));
            assert(got == sizeof(sample) && get_le32(sample) == index);
        }
    }
    printf("  interleaved file positions, 64 reads took %u sector requests\n", sd.read_calls);
    assert(sd.read_calls <= 128u);
    free(disk);
}

static void test_exfat_hardening_and_batching(void)
{
    /* 1. MBR multi-partition scan: partition 0 is 0x07 non-exFAT, partition 1 is 0x07 exFAT */
    enum { SECS = 1024u };
    uint8_t *disk = (uint8_t *)calloc(SECS, 512u);
    assert(disk != NULL);
    disk[510] = 0x55u;
    disk[511] = 0xAAu;
    /* Partition 0: NTFS type 0x07 at LBA 4 (not exFAT) */
    disk[0x1BEu + 4u] = 0x07u;
    put_le32(&disk[0x1BEu + 8u], 4u);
    put_le32(&disk[0x1BEu + 12u], 8u);
    memcpy(&disk[4u * 512u + 3u], "NTFS    ", 8u);
    disk[4u * 512u + 510u] = 0x55u;
    disk[4u * 512u + 511u] = 0xAAu;
    /* Partition 1: exFAT type 0x07 at LBA 16, 4 KiB clusters (spc_shift = 3, 8 sectors/cluster) */
    disk[0x1CEu + 4u] = 0x07u;
    put_le32(&disk[0x1CEu + 8u], 16u);
    put_le32(&disk[0x1CEu + 12u], SECS - 16u);
    uint8_t *vbr = &disk[16u * 512u];
    memcpy(vbr + 3u, "EXFAT   ", 8u);
    put_le64(vbr + 0x40u, 16u);
    put_le64(vbr + 0x48u, SECS - 16u);
    put_le32(vbr + 0x50u, 16u); /* FAT @ LBA 32 */
    put_le32(vbr + 0x54u, 8u);  /* FatLength = 8 sectors */
    put_le32(vbr + 0x58u, 24u); /* Heap @ LBA 40 */
    put_le32(vbr + 0x5Cu, 120u); /* 120 clusters x 4 KiB = 480 KiB */
    put_le32(vbr + 0x60u, 2u);  /* Root dir cluster 2 */
    vbr[0x6Cu] = 9u;
    vbr[0x6Du] = 3u;            /* 8 sectors/cluster = 4 KiB */
    vbr[0x6Eu] = 1u;            /* NumberOfFats = 1 */
    vbr[510]   = 0x55u;
    vbr[511]   = 0xAAu;

    uint8_t *fat = &disk[32u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    put_le32(fat + 1u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 2u * 4u, 0xFFFFFFFFu); /* root */
    put_le32(fat + 3u * 4u, 0xFFFFFFFFu); /* bitmap */
    /* Cluster 4: PC-created NoFatChain=1 directory at slot 15 of root sector 0! */
    /* Cluster 5: ValidDataLength test file (1024 B size, 300 B valid_data_len) */
    put_le32(fat + 5u * 4u, 0xFFFFFFFFu);

    uint8_t *root0 = &disk[40u * 512u];
    root0[0] = 0x81u; /* Allocation Bitmap at cluster 3 */
    put_le32(root0 + 20u, 3u);
    put_le64(root0 + 24u, 16u);

    /* Fill slots 1..14 with deleted markers (0x05) so PCDIR starts at slot 15 (spanning sectors 0 & 1) */
    for (uint32_t sl = 1u; sl < 15u; sl++) {
        root0[sl * 32u] = 0x05u;
    }
    uint8_t pcdir_raw[96];
    memset(pcdir_raw, 0, sizeof(pcdir_raw));
    write_exfat_entry_set(pcdir_raw, "PCDIR", EXFAT_ATTR_DIR, 1u, 4u, 4096u);
    put_le16(pcdir_raw + 2u, test_entry_checksum(pcdir_raw, 3u));
    memcpy(&root0[15u * 32u], pcdir_raw, 32u);        /* 0x85 at sector 0 slot 15 */
    memcpy(&disk[41u * 512u], pcdir_raw + 32u, 64u);  /* 0xC0 + 0xC1 at sector 1 slots 0..1 */

    /* ValidDataLength file at sector 1 slots 2..4 */
    uint8_t vdl_raw[96];
    memset(vdl_raw, 0, sizeof(vdl_raw));
    write_exfat_entry_set(vdl_raw, "VDL.BIN", 0x0020u, 0u, 5u, 1024u);
    put_le64(vdl_raw + 32u + 8u, 300u); /* ValidDataLength = 300 < DataLength = 1024 */
    put_le16(vdl_raw + 2u, test_entry_checksum(vdl_raw, 3u));
    memcpy(&disk[41u * 512u + 2u * 32u], vdl_raw, 96u);

    /* Fill cluster 5 (LBA 40 + 3*8 = 64) with 0x5A for [0..300) and 0xAA for [300..1024) */
    memset(&disk[64u * 512u], 0x5Au, 300u);
    memset(&disk[64u * 512u + 300u], 0xAAu, 724u);

    /* Bitmap at cluster 3 (LBA 48): clusters 2, 3, 4, 5 used -> bits 0..3 = 0x0F */
    disk[48u * 512u] = 0x0Fu;

    stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
    blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(vol.part_lba == 16u && vol.sectors_per_cluster == 8u);

    /* 2. ValidDataLength zero-fill verification */
    exfat_entry_t vdl_ent;
    assert(exfat_find_path(&vol, "/VDL.BIN", &vdl_ent) == 0);
    assert(vdl_ent.size == 1024u && vdl_ent.valid_data_len == 300u);
    uint8_t vdl_buf[1024];
    memset(vdl_buf, 0xFFu, sizeof(vdl_buf));
    uint32_t nr = 0u;
    assert(exfat_read_file(&vol, &vdl_ent, 0u, vdl_buf, sizeof(vdl_buf), &nr) == 0 && nr == 1024u);
    for (uint32_t i = 0u; i < 300u; i++) assert(vdl_buf[i] == 0x5Au);
    for (uint32_t i = 300u; i < 1024u; i++) assert(vdl_buf[i] == 0x00u);
    memset(vdl_buf, 0xFFu, 200u);
    assert(exfat_read_file(&vol, &vdl_ent, 400u, vdl_buf, 200u, &nr) == 0 && nr == 200u);
    for (uint32_t i = 0u; i < 200u; i++) assert(vdl_buf[i] == 0x00u);

    /* 3. Illegal exFAT filename rejection */
    exfat_writer_t w;
    assert(exfat_mkdir(&vol, ".") != 0);
    assert(exfat_mkdir(&vol, "..") != 0);
    assert(exfat_create_file(&vol, "/", "bad:name.wav", &w) != 0);
    assert(exfat_create_file(&vol, "/", "a*b.wav", &w) != 0);
    assert(exfat_create_file(&vol, "/", "\x01ctrl.wav", &w) != 0);

    /* 4. Multi-sector batching in exfat_write() & exfat_read_file() + cached free_file_clusters() */
    uint8_t big_wr[32u * 4096u]; /* 32 clusters = 128 KiB */
    for (uint32_t i = 0u; i < sizeof(big_wr); i++) {
        big_wr[i] = (uint8_t)((i * 19u + 3u) & 0xFFu);
    }
    assert(exfat_create_file(&vol, "/", "BATCH.BIN", &w) == 0);
    sd.max_write_cnt = 0u;
    assert(exfat_write(&w, big_wr, sizeof(big_wr)) == 0);
    assert(exfat_close_file(&w) == 0);
    assert(sd.max_write_cnt == 8u); /* Full 8-sector cluster written in ONE call! */

    exfat_entry_t batch_ent;
    assert(exfat_find_path(&vol, "/BATCH.BIN", &batch_ent) == 0 && batch_ent.size == sizeof(big_wr));
    uint8_t big_rd[32u * 4096u];
    sd.max_read_cnt = 0u;
    assert(exfat_read_file(&vol, &batch_ent, 0u, big_rd, sizeof(big_rd), &nr) == 0 && nr == sizeof(big_rd));
    assert(sd.max_read_cnt == 8u); /* Full 8-sector cluster read in ONE call! */
    assert(memcmp(big_rd, big_wr, sizeof(big_wr)) == 0);

    sd.write_calls = 0u;
    assert(exfat_delete_file(&vol, "/", "BATCH.BIN") == 0);
    /* Deleting 32 clusters should write dir sector + 1 bitmap sector + 1 FAT sector (3 writes total vs 65 uncached) */
    assert(sd.write_calls <= 6u);

    /* 5. Zero-byte write-error cleanup & mid-file cluster-boundary write-error rollback */
    uint8_t bmp_before = disk[48u * 512u];
    assert(exfat_create_file(&vol, "/", "ZEROERR.BIN", &w) == 0);
    /* Next free cluster is 6 -> LBA 40 + (6-2)*8 = 72 */
    sd.fail_lba    = 72u;
    sd.fail_active = 1;
    uint8_t sec_pat[512];
    memset(sec_pat, 0xCCu, sizeof(sec_pat));
    assert(exfat_write(&w, sec_pat, 512u) != 0);
    assert(w.bytes_written == 0u && w.first_cluster == 0u && w.sec_buf_used == 0u);
    sd.fail_active = 0;
    assert(exfat_close_file(&w) == 0);
    exfat_entry_t zent;
    assert(exfat_find_path(&vol, "/ZEROERR.BIN", &zent) == 0);
    assert(zent.size == 0u && zent.first_cluster == 0u);
    assert(disk[48u * 512u] == bmp_before); /* No leaked cluster bit */
    assert(get_le32(fat + 6u * 4u) == 0u);  /* FAT[6] cleaned up */

    /* Mid-file cluster-boundary failure + partial flush error */
    assert(exfat_create_file(&vol, "/", "MIDERR.BIN", &w) == 0);
    uint8_t clus_buf[4096];
    memset(clus_buf, 0x77u, sizeof(clus_buf));
    assert(exfat_write(&w, clus_buf, 4096u) == 0); /* Writes cluster 6 cleanly */
    assert(exfat_write(&w, clus_buf, 100u) == 0);  /* Buffers 100 B in sec_buf */
    /* Fail sector 0 of cluster 7 (LBA 40 + (7-2)*8 = 80) when partial flush completes 512 B */
    sd.fail_lba    = 80u;
    sd.fail_active = 1;
    assert(exfat_write(&w, clus_buf, 412u) != 0);
    assert(w.sec_buf_used == 100u && w.bytes_written == 4196u);
    assert(get_le32(fat + 6u * 4u) == 0xFFFFFFFFu); /* Cluster 6 EOF restored! */
    assert(get_le32(fat + 7u * 4u) == 0u);          /* Cluster 7 freed! */
    assert((disk[48u * 512u] & (1u << (7u - 2u))) == 0u);
    /* Close while cluster 7 still fails -> drops 100 B tail, commits 4096 B cleanly */
    assert(exfat_close_file(&w) != 0);
    sd.fail_active = 0;
    exfat_entry_t ment;
    assert(exfat_find_path(&vol, "/MIDERR.BIN", &ment) == 0);
    assert(ment.size == 4096u && ment.first_cluster == 6u);
    assert(get_le32(fat + 6u * 4u) == 0xFFFFFFFFu && get_le32(fat + 7u * 4u) == 0u);

    /* 6. Grow PC-created NoFatChain=1 directory whose parent entry starts at slot 15! */
    for (int i = 0; i < 45; i++) {
        char fn[20];
        snprintf(fn, sizeof(fn), "F_%03d.TXT", i);
        assert(exfat_create_file(&vol, "/PCDIR", fn, &w) == 0);
        assert(exfat_write(&w, fn, (uint32_t)strlen(fn)) == 0);
        assert(exfat_close_file(&w) == 0);
    }
    exfat_vol_t vol2;
    assert(exfat_mount(&vol2, &dev) == 0);
    exfat_entry_t pcdir_after;
    assert(exfat_find_path(&vol2, "/PCDIR", &pcdir_after) == 0);
    assert(pcdir_after.is_dir == 1u && pcdir_after.no_fat_chain == 0u && pcdir_after.size == 8192u);
    exfat_entry_t f44;
    assert(exfat_find_path(&vol2, "/PCDIR/F_044.TXT", &f44) == 0);
    char fb[16] = { 0 };
    assert(exfat_read_file(&vol2, &f44, 0u, fb, 16u, &nr) == 0 && nr == 9u);
    assert(memcmp(fb, "F_044.TXT", 9u) == 0);

    /* 7. BMP UTF-16LE characters (>= 0x80) decode to UTF-8 in exFAT directory listing */
    assert(exfat_create_file(&vol2, "/", "cafe.wav", &w) == 0);
    assert(exfat_close_file(&w) == 0);
    {
        uint32_t root_lba = vol2.heap_lba + ((vol2.root_dir_cluster - 2u) << vol2.spc_shift);
        uint8_t rsec[512];
        int patched_u16 = 0;
        for (uint32_t s = 0u; s < vol2.sectors_per_cluster && !patched_u16; s++) {
            assert(stats_read_sectors(&sd, root_lba + s, 1u, rsec) == 0);
            for (uint32_t sl = 0u; sl + 2u < 16u; sl++) {
                uint8_t *e = &rsec[sl * 32u];
                if (e[0] == 0x85u && e[32u] == 0xC0u && e[64u] == 0xC1u &&
                    e[64u + 2u] == 'c' && e[64u + 4u] == 'a' && e[64u + 6u] == 'f' && e[64u + 8u] == 'e') {
                    e[64u + 8u] = 0xE9u; /* U+00E9 LATIN SMALL LETTER E WITH ACUTE */
                    e[64u + 9u] = 0x00u;
                    put_le16(e + 2u, test_entry_checksum(e, 3u));
                    assert(stats_write_sectors(&sd, root_lba + s, 1u, rsec) == 0);
                    patched_u16 = 1;
                    break;
                }
            }
        }
        assert(patched_u16 == 1);
        exfat_entry_t uent;
        assert(exfat_find_path(&vol2, "/caf_.wav", &uent) != 0);
        assert(exfat_find_path(&vol2, "/caf\xC3\xA9.wav", &uent) == 0);
        assert(strcmp(uent.name, "caf\xC3\xA9.wav") == 0);
        assert(exfat_delete_file(&vol2, "/", "caf\xC3\xA9.wav") == 0);
        assert(exfat_find_path(&vol2, "/caf\xC3\xA9.wav", &uent) != 0);
    }

    free(disk);
    printf("  [PASS] exfat hardening (MBR multi-part, ValidDataLength, batching, write-err rollback, slot-15 NoFatChain grow, cached delete)\n");
}

static void write_u16le_entry_in_dir(exfat_vol_t *vol, const exfat_entry_t *dir,
                                     const uint16_t *u16_name, uint32_t u16_len,
                                     uint8_t is_dir, uint32_t first_cluster, uint64_t data_size)
{
    uint32_t ext_cnt = (u16_len + 14u) / 15u;
    if (ext_cnt == 0u) ext_cnt = 1u;
    uint32_t total_ents = 2u + ext_cnt;
    uint8_t ents[19u * 32u];
    memset(ents, 0, sizeof(ents));

    ents[0] = 0x85u;
    ents[1] = (uint8_t)(total_ents - 1u);
    put_le16(ents + 4u, is_dir ? EXFAT_ATTR_DIR : 0x0020u);

    ents[32u + 0u] = 0xC0u;
    ents[32u + 1u] = 0x03u; /* AllocationPossible=1, NoFatChain=1 */
    ents[32u + 3u] = (uint8_t)u16_len;
    put_le64(ents + 32u + 8u, data_size);
    put_le32(ents + 32u + 20u, first_cluster);
    put_le64(ents + 32u + 24u, data_size);

    for (uint32_t s = 0u; s < ext_cnt; s++) {
        uint8_t *ne = &ents[(2u + s) * 32u];
        ne[0] = 0xC1u;
        for (uint32_t k = 0u; k < 15u; k++) {
            uint32_t idx = s * 15u + k;
            uint16_t ch  = (idx < u16_len) ? u16_name[idx] : 0u;
            put_le16(ne + 2u + k * 2u, ch);
        }
    }
    put_le16(ents + 2u, test_entry_checksum(ents, total_ents));

    uint32_t lba_base = vol->heap_lba + ((dir->first_cluster - 2u) << vol->spc_shift);
    uint8_t sec[512];
    uint32_t placed = 0u;
    for (uint32_t s = 0u; s < vol->sectors_per_cluster && !placed; s++) {
        assert(vol->dev->read_sectors(vol->dev->ctx, lba_base + s, 1u, sec) == 0);
        for (uint32_t sl = 0u; sl + total_ents <= 16u; sl++) {
            int free_run = 1;
            for (uint32_t j = 0u; j < total_ents; j++) {
                uint8_t t = sec[(sl + j) * 32u];
                if (t != 0x00u && (t & 0x80u) != 0u) {
                    free_run = 0;
                    break;
                }
            }
            if (free_run) {
                memcpy(&sec[sl * 32u], ents, total_ents * 32u);
                assert(vol->dev->write_sectors(vol->dev->ctx, lba_base + s, 1u, sec) == 0);
                placed = 1u;
                break;
            }
        }
    }
    assert(placed == 1u);
}

static void test_exfat_utf8(void)
{
    enum { SECS = 128u };
    uint8_t disk[SECS * 512u];
    init_tiny_exfat(disk, SECS);
    put_le64(&disk[20u * 512u] + 24u, 16u);
    fault_disk_t fd = { disk, SECS, -1, 0 };
    blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    /* Root directory entry for helper */
    exfat_entry_t root_dir;
    assert(exfat_find_path(&vol, "/", &root_dir) == 0);

    /* 1. 2-byte Latin Ext-A subdir "Čapek" (cluster 10) + multi-slot UTF-8 file inside it */
    static const uint16_t u16_capek[] = { 0x010Cu, 'a', 'p', 'e', 'k' }; /* Čapek */
    /* Reserve cluster 10 in bitmap (cluster 2 is bit 0, so cluster 10 is bit 8 = byte 1 bit 0) and zero its sector */
    disk[21u * 512u + 1u] |= 0x01u;
    memset(&disk[(20u + (10u - 2u)) * 512u], 0, 512u);
    write_u16le_entry_in_dir(&vol, &root_dir, u16_capek, 5u, 1u, 10u, 512u);

    exfat_entry_t capek_dir;
    assert(exfat_find_path(&vol, "/\xC4\x8C" "apek", &capek_dir) == 0 && capek_dir.is_dir);

    /* Multi-slot 0xC1 (>15 UTF-16LE chars) with Cyrillic + CJK + ASCII: "Привет_中_Test_123.wav" (21 chars) */
    static const uint16_t u16_multi[] = {
        0x041Fu, 0x0440u, 0x0438u, 0x0432u, 0x0435u, 0x0442u, '_', 0x4E2Du, '_',
        'T', 'e', 's', 't', '_', '1', '2', '3', '.', 'w', 'a', 'v'
    };
    write_u16le_entry_in_dir(&vol, &capek_dir, u16_multi, 21u, 0u, 0u, 0u);

    /* ASCII case folding + exact >=0x80 matching */
    exfat_entry_t ent;
    const char *multi_utf8 = "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82_\xE4\xB8\xAD_Test_123.wav";
    assert(exfat_find_path(&vol, "/\xC4\x8C" "apek/\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82_\xE4\xB8\xAD_test_123.WAV", &ent) == 0);
    assert(strcmp(ent.name, multi_utf8) == 0);
    /* Non-ASCII case differs (lowercase 'č' U+010D vs 'Č' U+010C) -> must NOT match */
    assert(exfat_find_path(&vol, "/\xC4\x8D" "apek/\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82_\xE4\xB8\xAD_Test_123.wav", &ent) != 0);

    /* exfat_find_in_dir_resume with UTF-8 + invalid UTF-8 lookup */
    exfat_dir_pos_t pos = { 0 };
    assert(exfat_find_in_dir_resume(&vol, &capek_dir, "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82_\xE4\xB8\xAD_TEST_123.wav",
                                    &pos, NULL, NULL, &ent) == 0);
    assert(strcmp(ent.name, multi_utf8) == 0);
    memset(&pos, 0, sizeof(pos));
    assert(exfat_find_in_dir_resume(&vol, &capek_dir, "\xFF\xFE\xC0\xAF", &pos, NULL, NULL, &ent) == 1);
    memset(&pos, 0, sizeof(pos));
    assert(exfat_find_in_dir_resume(&vol, &capek_dir, "\xE4\xB8", &pos, NULL, NULL, &ent) == 1); /* truncated 3-byte */

    /* Delete UTF-8 file works, while write/mkdir/replace still reject non-ASCII */
    exfat_writer_t wr;
    assert(exfat_create_file(&vol, "/", "caf\xC3\xA9.wav", &wr) != 0);
    assert(exfat_mkdir(&vol, "\xC4\x8C" "apek") != 0);
    assert(exfat_replace_file(&vol, "/\xC4\x8C" "apek", "a.wav", "caf\xC3\xA9.wav") != 0);
    assert(exfat_delete_file(&vol, "/\xC4\x8C" "apek", multi_utf8) == 0);
    assert(exfat_find_path(&vol, "/\xC4\x8C" "apek/\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82_\xE4\xB8\xAD_Test_123.wav", &ent) != 0);

    /* 2. Boundary: 62 ASCII 'a' + 3-byte U+4E2D + trailing 'z' -> stops cleanly at 62 bytes without splitting or appending 'z' */
    uint16_t u16_bound[64];
    for (uint32_t i = 0u; i < 62u; i++) u16_bound[i] = 'a';
    u16_bound[62] = 0x4E2Du;
    u16_bound[63] = 'z';
    write_u16le_entry_in_dir(&vol, &capek_dir, u16_bound, 64u, 0u, 0u, 0u);
    char expected_62[64];
    memset(expected_62, 'a', 62u);
    expected_62[62] = '\0';
    memset(&pos, 0, sizeof(pos));
    assert(exfat_find_in_dir_resume(&vol, &capek_dir, expected_62, &pos, NULL, NULL, &ent) == 0);
    assert(strlen(ent.name) == 62u && strcmp(ent.name, expected_62) == 0);

    /* 3. Surrogate pair (0xD83D 0xDE00) -> "__.wav", embedded NUL stops cleanly */
    static const uint16_t u16_surr[] = { 0xD83Du, 0xDE00u, '.', 'w', 'a', 'v' };
    write_u16le_entry_in_dir(&vol, &capek_dir, u16_surr, 6u, 0u, 0u, 0u);
    memset(&pos, 0, sizeof(pos));
    assert(exfat_find_in_dir_resume(&vol, &capek_dir, "__.WAV", &pos, NULL, NULL, &ent) == 0);
    assert(strcmp(ent.name, "__.wav") == 0);

    static const uint16_t u16_nul[] = { 'n', 'u', 'l', 0x0000u, 'x', '.', 'w', 'a', 'v' };
    write_u16le_entry_in_dir(&vol, &capek_dir, u16_nul, 9u, 0u, 0u, 0u);
    memset(&pos, 0, sizeof(pos));
    assert(exfat_find_in_dir_resume(&vol, &capek_dir, "nul", &pos, NULL, NULL, &ent) == 0);
    assert(strcmp(ent.name, "nul") == 0);

    printf("  [PASS] exfat UTF-8 (BMP decode, CI match, 64B no-split cap, surrogates, NUL, delete vs ASCII write guards)\n");
}

typedef struct {
    uint8_t *buf;
    uint32_t sectors;
    uint32_t cassini_dir_lba;
    int      fail_close_dir_once;
    int      injected;
} close_dir_fault_disk_t;

static int close_dir_fault_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    close_dir_fault_disk_t *d = (close_dir_fault_disk_t *)ctx;
    if (lba + count > d->sectors) return -1;
    memcpy(buf, &d->buf[lba * 512u], count * 512u);
    return 0;
}

static int close_dir_fault_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    close_dir_fault_disk_t *d = (close_dir_fault_disk_t *)ctx;
    if (lba + count > d->sectors) return -1;
    if (d->fail_close_dir_once && lba == d->cassini_dir_lba && count == 1u) {
        const uint8_t *sec = (const uint8_t *)buf;
        for (uint32_t sl = 0u; sl < 16u; sl++) {
            const uint8_t *e = &sec[sl * 32u];
            if (e[0] == 0xC0u && get_le32(e + 20u) != 0u && get_le32(e + 24u) == 720u) {
                d->fail_close_dir_once = 0;
                d->injected            = 1;
                return -1;
            }
        }
    }
    memcpy(&d->buf[lba * 512u], buf, count * 512u);
    return 0;
}

static void test_persist_loc_v2(void)
{
    assert(sizeof(openfw_lib_cursor_t) == 236u);
    assert(sizeof(openfw_persist_loc_v2_t) == 720u);

    enum { SECS = 128u };
    uint8_t disk[SECS * 512u];
    init_tiny_exfat(disk, SECS);
    put_le64(&disk[20u * 512u] + 24u, 16u);
    fault_disk_t fd = { disk, SECS, -1, 0 };
    blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    /* 1. Missing /cassini -> load returns -1 and leaves out untouched */
    openfw_persist_loc_v2_t out;
    memset(&out, 0xA5, sizeof(out));
    openfw_persist_loc_v2_t sentinel = out;
    assert(ui_persist_load_loc_v2(&vol, &out) == -1);
    assert(memcmp(&out, &sentinel, sizeof(out)) == 0);

    /* 2. Save 3-library OFL2 auto-creates /cassini & writes 720 B last_loc.bin; preserve Music position */
    openfw_persist_loc_v2_t save;
    memset(&save, 0, sizeof(save));
    save.active_lib = OPENFW_LIB_BOOKS;
    snprintf(save.lib[OPENFW_LIB_FILES].dir, sizeof(save.lib[0].dir), "/record-ns");
    snprintf(save.lib[OPENFW_LIB_FILES].filename, sizeof(save.lib[0].filename), "Ext_Meeting.wav");
    save.lib[OPENFW_LIB_FILES].resume_sec = 42u;
    save.lib[OPENFW_LIB_FILES].item_idx   = 2u;
    save.lib[OPENFW_LIB_FILES].item_total = 5u;
    save.lib[OPENFW_LIB_FILES].valid      = 1u;
    save.lib[OPENFW_LIB_FILES].shuffle    = 1u; /* must be cleared for non-Music */

    snprintf(save.lib[OPENFW_LIB_BOOKS].dir, sizeof(save.lib[1].dir),
             "/audiobooks/Robert_Louis_Stevenson/Strange_Case_of_Dr_Jekyll_and_Mr_Hyde_Unabridged_Edition_With_Very_Long_Author_And_Book_Path_Over_120_Chars");
    snprintf(save.lib[OPENFW_LIB_BOOKS].filename, sizeof(save.lib[1].filename), "03_Dr_Jekyll_Was_Quite_at_Ease.wav");
    save.lib[OPENFW_LIB_BOOKS].resume_sec = 928u;
    save.lib[OPENFW_LIB_BOOKS].item_idx   = 3u;
    save.lib[OPENFW_LIB_BOOKS].item_total = 10u;
    save.lib[OPENFW_LIB_BOOKS].valid      = 1u;

    snprintf(save.lib[OPENFW_LIB_MUSIC].dir, sizeof(save.lib[2].dir), "/music/Demo_Artist/Sample_Album");
    snprintf(save.lib[OPENFW_LIB_MUSIC].filename, sizeof(save.lib[2].filename), "04_Track_One.wav");
    save.lib[OPENFW_LIB_MUSIC].resume_sec = 777u;
    save.lib[OPENFW_LIB_MUSIC].item_idx   = 4u;
    save.lib[OPENFW_LIB_MUSIC].item_total = 9u;
    save.lib[OPENFW_LIB_MUSIC].valid      = 1u;
    save.lib[OPENFW_LIB_MUSIC].shuffle    = 1u;

    assert(ui_persist_save_loc_v2(&vol, &save) == 0);
    exfat_entry_t ent;
    assert(exfat_find_path(&vol, "/cassini/last_loc.bin", &ent) == 0 && ent.size == 720u);

    exfat_vol_t vol2;
    assert(exfat_mount(&vol2, &dev) == 0);
    memset(&out, 0, sizeof(out));
    assert(ui_persist_load_loc_v2(&vol2, &out) == 0);
    assert(out.magic == OPENFW_PERSIST_LOC_MAGIC && out.version == OPENFW_PERSIST_LOC_VERSION);
    assert(out.active_lib == OPENFW_LIB_BOOKS);
    assert(out.lib[0].valid == 1u && out.lib[0].resume_sec == 42u && out.lib[0].shuffle == 0u);
    assert(strcmp(out.lib[0].dir, "/record-ns") == 0);
    assert(out.lib[1].valid == 1u && out.lib[1].resume_sec == 928u && out.lib[1].item_idx == 3u && out.lib[1].item_total == 10u);
    assert(strlen(out.lib[1].dir) > 120u);
    assert(out.lib[2].valid == 1u && out.lib[2].resume_sec == 777u && out.lib[2].shuffle == 1u);

    /* 3. Write fault mid-save (and exfat_close_file dir-sector write) leaves
     * previous valid last_loc.bin and free cluster count both intact */
    {
        exfat_writer_t tw;
        assert(exfat_create_file(&vol2, "/cassini", "last_loc.tmp", &tw) == 0);
        assert(exfat_write(&tw, "stale", 5u) == 0);
        assert(exfat_close_file(&tw) == 0);
        fd.fail_write_at = fd.write_count + 1;
        openfw_persist_loc_v2_t save_fail = save;
        save_fail.active_lib = OPENFW_LIB_FILES;
        assert(ui_persist_save_loc_v2(&vol2, &save_fail) == -1);
        fd.fail_write_at = -1;
        (void)exfat_delete_file(&vol2, "/cassini", "last_loc.tmp");
        assert(ui_persist_load_loc_v2(&vol2, &out) == 0 && out.active_lib == OPENFW_LIB_BOOKS);
    }
    {
        exfat_entry_t cas_dir;
        assert(exfat_find_path(&vol2, "/cassini", &cas_dir) == 0 && cas_dir.is_dir);
        uint32_t free_before = 0u;
        assert(exfat_count_free_scan(&vol2, &free_before) == 0);

        close_dir_fault_disk_t cfd = {
            .buf                 = disk,
            .sectors             = SECS,
            .cassini_dir_lba     = 20u + (cas_dir.first_cluster - 2u),
            .fail_close_dir_once = 1,
            .injected            = 0,
        };
        blkdev_t cdev = { close_dir_fault_read_sectors, close_dir_fault_write_sectors, SECS, &cfd };
        exfat_vol_t vol_os;
        assert(exfat_mount(&vol_os, &cdev) == 0);
        openfw_persist_loc_v2_t save_fail = save;
        save_fail.active_lib = OPENFW_LIB_FILES;
        assert(ui_persist_save_loc_v2(&vol_os, &save_fail) == -1);
        assert(cfd.injected == 1);

        exfat_vol_t vol_chk;
        assert(exfat_mount(&vol_chk, &dev) == 0);
        uint32_t free_after = 0u;
        assert(exfat_count_free_scan(&vol_chk, &free_after) == 0);
        assert(free_after == free_before);
        assert(ui_persist_load_loc_v2(&vol_chk, &out) == 0 && out.active_lib == OPENFW_LIB_BOOKS);
    }
    assert(ui_persist_load_loc_v2(&vol2, &out) == 0 && out.active_lib == OPENFW_LIB_BOOKS);

    /* 4. OFL1 (128 B) v1 fallback across /audiobooks, /music, /record, /audiobooks_other, and has_last==0 */
    static const struct {
        const char *dir;
        const char *file;
        uint32_t    resume;
        uint8_t     has_last;
        uint8_t     want_lib;
        uint32_t    want_resume;
    } v1_cases[] = {
        { "/audiobooks/Author/Book", "ch01.wav", 333u, 1u, OPENFW_LIB_BOOKS, 333u },
        { "/music/Artist/Album",     "tr02.wav", 444u, 1u, OPENFW_LIB_MUSIC, 444u },
        { "/record",                 "REC_1.wav", 55u, 1u, OPENFW_LIB_FILES, 55u  },
        { "/audiobooks_other",       "clip.wav",  77u, 1u, OPENFW_LIB_FILES, 77u  },
        { "/audiobooks/Author/Book", "",           0u, 0u, OPENFW_LIB_BOOKS, 0u   },
    };
    for (size_t i = 0u; i < sizeof(v1_cases) / sizeof(v1_cases[0]); i++) {
        openfw_persist_loc_t v1;
        memset(&v1, 0, sizeof(v1));
        v1.magic           = OPENFW_PERSIST_LOC_MAGIC_V1;
        v1.version         = OPENFW_PERSIST_LOC_VERSION_V1;
        v1.has_last        = v1_cases[i].has_last;
        v1.last_resume_sec = v1_cases[i].resume;
        snprintf(v1.last_filename, sizeof(v1.last_filename), "%s", v1_cases[i].file);
        snprintf(v1.last_dir, sizeof(v1.last_dir), "%s", v1_cases[i].dir);
        v1.crc16 = openfw_crc16_ccitt_false((const uint8_t *)&v1,
                                            (uint32_t)offsetof(openfw_persist_loc_t, crc16));
        assert(exfat_delete_file(&vol2, "/cassini", "last_loc.bin") == 0);
        exfat_writer_t vw;
        assert(exfat_create_file(&vol2, "/cassini", "last_loc.bin", &vw) == 0);
        assert(exfat_write(&vw, &v1, (uint32_t)sizeof(v1)) == 0);
        assert(exfat_close_file(&vw) == 0);

        memset(&out, 0, sizeof(out));
        assert(ui_persist_load_loc_v2(&vol2, &out) == 0);
        assert(out.active_lib == v1_cases[i].want_lib);
        assert(out.lib[v1_cases[i].want_lib].valid == v1_cases[i].has_last);
        assert(out.lib[v1_cases[i].want_lib].resume_sec == v1_cases[i].want_resume);
    }

    /* Saving via legacy wrapper migrates OFL1 -> OFL2 */
    assert(ui_persist_save_loc(&vol2, "REC_2.wav", "/record", 88u, 1) == 0);
    assert(exfat_find_path(&vol2, "/cassini/last_loc.bin", &ent) == 0 && ent.size == 720u);

    /* 5. Corruption & bad sizes/versions/magics rejected without touching *out */
    uint8_t raw[721];
    uint32_t got = 0u;
    assert(exfat_read_file(&vol2, &ent, 0u, raw, 720u, &got) == 0 && got == 720u);
    raw[20] ^= 0x01u; /* bad CRC */
    assert(exfat_delete_file(&vol2, "/cassini", "last_loc.bin") == 0);
    exfat_writer_t cw;
    assert(exfat_create_file(&vol2, "/cassini", "last_loc.bin", &cw) == 0);
    assert(exfat_write(&cw, raw, 720u) == 0);
    assert(exfat_close_file(&cw) == 0);
    out = sentinel;
    assert(ui_persist_load_loc_v2(&vol2, &out) == -1);
    assert(memcmp(&out, &sentinel, sizeof(out)) == 0);

    /* Bad sizes (127, 512, 719, 721) rejected */
    static const uint32_t bad_sizes[] = { 127u, 512u, 719u, 721u };
    memset(raw, 0, sizeof(raw));
    for (size_t i = 0u; i < sizeof(bad_sizes) / sizeof(bad_sizes[0]); i++) {
        assert(exfat_delete_file(&vol2, "/cassini", "last_loc.bin") == 0);
        assert(exfat_create_file(&vol2, "/cassini", "last_loc.bin", &cw) == 0);
        assert(exfat_write(&cw, raw, bad_sizes[i]) == 0);
        assert(exfat_close_file(&cw) == 0);
        assert(ui_persist_load_loc_v2(&vol2, &out) == -1);
    }

    printf("  [PASS] persist last_loc v2 (OFL2 3-lib, OFL1 fallback & upgrade, atomic fault, CRC/size guards)\n");
}

static void build_cbw(uint8_t cbw[31], uint32_t tag, uint32_t data_len,
                      uint8_t flags, const uint8_t *cdb, uint8_t cdb_len)
{
    memset(cbw, 0, 31u);
    put_le32(&cbw[0], 0x43425355u);
    put_le32(&cbw[4], tag);
    put_le32(&cbw[8], data_len);
    cbw[12] = flags;
    cbw[13] = 0u;
    cbw[14] = cdb_len;
    memcpy(&cbw[15], cdb, cdb_len);
}

static void scsi_xfer(usb_msc_state_t *st, uint32_t tag, uint8_t flags,
                      const uint8_t *cdb, uint8_t cdb_len,
                      const uint8_t *out_data, uint8_t *in_data, uint32_t data_len,
                      uint8_t *out_status, uint32_t *out_residue, uint32_t *out_in_bytes)
{
    uint8_t cbw[31];
    build_cbw(cbw, tag, data_len, flags, cdb, cdb_len);
    usb_msc_on_rx_packet(st, cbw, 31u);

    if ((flags & 0x80u) == 0u && data_len > 0u) {
        uint16_t mps  = (st->max_pkt >= 64u && st->max_pkt <= 512u) ? st->max_pkt : 64u;
        uint32_t sent = 0u;
        while (sent < data_len) {
            uint16_t chunk = ((data_len - sent) > mps) ? mps : (uint16_t)(data_len - sent);
            usb_msc_on_rx_packet(st, out_data + sent, chunk);
            sent += chunk;
        }
    }

    uint32_t got = 0u;
    uint8_t csw[64];
    int got_csw = 0;
    while (usb_msc_need_tx(st)) {
        uint8_t pkt[512];
        uint16_t n = usb_msc_get_tx_packet(st, pkt);
        if (!usb_msc_need_tx(st)) {
            /* Last packet emitted was CSW */
            assert(n == 13u);
            memcpy(csw, pkt, 13u);
            got_csw = 1;
            break;
        }
        if (in_data && n > 0u && got + n <= data_len) {
            memcpy(in_data + got, pkt, n);
        }
        got += n;
    }

    assert(got_csw == 1);
    assert(get_le32(&csw[0]) == 0x53425355u);
    assert(get_le32(&csw[4]) == tag);
    *out_residue = get_le32(&csw[8]);
    *out_status  = csw[12];
    if (out_in_bytes) {
        *out_in_bytes = got;
    }
}

static void test_usb_msc(void)
{
    memset(g_disk, 0, sizeof(g_disk));
    blkdev_t dev = { mem_read_sectors, mem_write_sectors, MEM_DISK_SECTORS, NULL };
    usb_msc_state_t st;
    usb_msc_init_state(&st, &dev);

    uint8_t  status = 0u;
    uint32_t res = 0u, got = 0u;
    uint8_t  buf[1024];

    /* 1. INQUIRY */
    uint8_t inq_cdb[6] = { 0x12u, 0u, 0u, 0u, 36u, 0u };
    scsi_xfer(&st, 1u, 0x80u, inq_cdb, 6u, NULL, buf, 36u, &status, &res, &got);
    assert(status == 0u && res == 0u && got == 36u);
    assert(memcmp(&buf[8], "Zirmeto OpenFW Recorder 1.0 ", 28u) == 0);

    /* 2. TEST UNIT READY */
    uint8_t tur_cdb[6] = { 0x00u, 0u, 0u, 0u, 0u, 0u };
    scsi_xfer(&st, 2u, 0x00u, tur_cdb, 6u, NULL, NULL, 0u, &status, &res, NULL);
    assert(status == 0u && res == 0u);

    /* 3. READ CAPACITY (10) */
    uint8_t rcap_cdb[10] = { 0x25u, 0u };
    scsi_xfer(&st, 3u, 0x80u, rcap_cdb, 10u, NULL, buf, 8u, &status, &res, &got);
    assert(status == 0u && got == 8u);
    assert(get_be32(&buf[0]) == MEM_DISK_SECTORS - 1u);
    assert(get_be32(&buf[4]) == 512u);

    /* 4. READ FORMAT CAPACITIES */
    uint8_t rfc_cdb[10] = { 0x23u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 12u, 0u };
    scsi_xfer(&st, 4u, 0x80u, rfc_cdb, 10u, NULL, buf, 12u, &status, &res, &got);
    assert(status == 0u && got == 12u);
    assert(get_be32(&buf[4]) == MEM_DISK_SECTORS);

    /* 5. MODE SENSE (6) */
    uint8_t ms_cdb[6] = { 0x1Au, 0u, 0x3Fu, 0u, 4u, 0u };
    scsi_xfer(&st, 5u, 0x80u, ms_cdb, 6u, NULL, buf, 4u, &status, &res, &got);
    assert(status == 0u && got == 4u && buf[2] == 0x00u);

    /* 6. WRITE (10) 2 sectors at LBA 10 */
    uint8_t wpat[1024];
    for (uint32_t i = 0u; i < sizeof(wpat); i++) {
        wpat[i] = (uint8_t)((i * 53u + 7u) & 0xFFu);
    }
    uint8_t wr_cdb[10] = { 0x2Au, 0u };
    put_be32(&wr_cdb[2], 10u);
    put_be16(&wr_cdb[7], 2u);
    scsi_xfer(&st, 6u, 0x00u, wr_cdb, 10u, wpat, NULL, sizeof(wpat), &status, &res, NULL);
    assert(status == 0u && res == 0u);
    assert(memcmp(&g_disk[10u * 512u], wpat, sizeof(wpat)) == 0);

    /* 7. READ (10) 2 sectors at LBA 10 */
    uint8_t rd_cdb[10] = { 0x28u, 0u };
    put_be32(&rd_cdb[2], 10u);
    put_be16(&rd_cdb[7], 2u);
    scsi_xfer(&st, 7u, 0x80u, rd_cdb, 10u, NULL, buf, sizeof(wpat), &status, &res, &got);
    assert(status == 0u && res == 0u && got == sizeof(wpat));
    assert(memcmp(buf, wpat, sizeof(wpat)) == 0);

    /* 8. Unsupported command -> ZLP + CSW status 1 + REQUEST SENSE 0x05/0x20 */
    uint8_t bad_cdb[6] = { 0xFFu, 0u };
    scsi_xfer(&st, 8u, 0x80u, bad_cdb, 6u, NULL, buf, 8u, &status, &res, &got);
    assert(status == 1u && res == 8u && got == 0u);

    uint8_t req_cdb[6] = { 0x03u, 0u, 0u, 0u, 18u, 0u };
    scsi_xfer(&st, 9u, 0x80u, req_cdb, 6u, NULL, buf, 18u, &status, &res, &got);
    assert(status == 0u && got == 18u && buf[2] == 0x05u && buf[12] == 0x20u);

    /* 9. READ(10) short 64B-multiple IN (blocks=1 -> 512 B, CBW data_len=1024 B): MUST emit trailing ZLP */
    {
        uint8_t cbw[31];
        uint8_t rd1_cdb[10] = { 0x28u, 0u };
        put_be32(&rd1_cdb[2], 10u);
        put_be16(&rd1_cdb[7], 1u);
        build_cbw(cbw, 10u, 1024u, 0x80u, rd1_cdb, 10u);
        usb_msc_on_rx_packet(&st, cbw, 31u);
        uint32_t data_bytes = 0u;
        int saw_zlp = 0;
        uint8_t pkt[512];
        while (usb_msc_need_tx(&st)) {
            uint16_t n = usb_msc_get_tx_packet(&st, pkt);
            if (!usb_msc_need_tx(&st)) {
                assert(n == 13u && pkt[12] == 0u && get_le32(&pkt[8]) == 512u);
                break;
            }
            if (n == 0u) {
                assert(data_bytes == 512u);
                saw_zlp++;
            } else {
                data_bytes += n;
            }
        }
        assert(data_bytes == 512u && saw_zlp == 1);
    }

    /* 9b. High-Speed (512 B max_pkt) READ(10) + WRITE(10) + 512 B short-transfer ZLP */
    {
        usb_msc_set_max_packet(&st, 512u);
        uint8_t hs_w[1024], hs_r[1024];
        for (uint32_t i = 0u; i < sizeof(hs_w); i++) hs_w[i] = (uint8_t)(0x5Au ^ i);
        uint8_t wr_cdb_hs[10] = { 0x2Au, 0u };
        put_be32(&wr_cdb_hs[2], 12u);
        put_be16(&wr_cdb_hs[7], 2u);
        scsi_xfer(&st, 101u, 0x00u, wr_cdb_hs, 10u, hs_w, NULL, sizeof(hs_w), &status, &res, NULL);
        assert(status == 0u && res == 0u);
        uint8_t rd_cdb_hs[10] = { 0x28u, 0u };
        put_be32(&rd_cdb_hs[2], 12u);
        put_be16(&rd_cdb_hs[7], 2u);
        scsi_xfer(&st, 102u, 0x80u, rd_cdb_hs, 10u, NULL, hs_r, sizeof(hs_r), &status, &res, &got);
        assert(status == 0u && res == 0u && got == sizeof(hs_r));
        assert(memcmp(hs_r, hs_w, sizeof(hs_w)) == 0);
        /* Short 512 B IN on 1024 B CBW must emit a single 512 B packet + ZLP + CSW */
        uint8_t cbw[31], p[512];
        put_be16(&rd_cdb_hs[7], 1u);
        build_cbw(cbw, 103u, 1024u, 0x80u, rd_cdb_hs, 10u);
        usb_msc_on_rx_packet(&st, cbw, 31u);
        assert(usb_msc_get_tx_packet(&st, p) == 512u && usb_msc_need_tx(&st) == 1);
        assert(usb_msc_get_tx_packet(&st, p) == 0u && usb_msc_need_tx(&st) == 1); /* ZLP */
        assert(usb_msc_get_tx_packet(&st, p) == 13u && p[12] == 0u && get_le32(&p[8]) == 512u);
        usb_msc_set_max_packet(&st, 64u);
    }

    /* 10. WRITE(10) Ho > Do (blocks=1 -> 512 B, CBW data_len=1024 B): drains excess 512 B without deadlock */
    {
        uint8_t wr1_cdb[10] = { 0x2Au, 0u };
        put_be32(&wr1_cdb[2], 14u);
        put_be16(&wr1_cdb[7], 1u);
        memset(&g_disk[15u * 512u], 0xEEu, 512u);
        scsi_xfer(&st, 11u, 0x00u, wr1_cdb, 10u, wpat, NULL, 1024u, &status, &res, NULL);
        assert(status == 0u && res == 512u);
        assert(memcmp(&g_disk[14u * 512u], wpat, 512u) == 0);
        assert(g_disk[15u * 512u] == 0xEEu); /* Second sector untouched */
    }

    /* 11. Zero-block READ(10)/WRITE(10) and TUR with data_len > 0 */
    {
        uint8_t rd0_cdb[10] = { 0x28u, 0u };
        scsi_xfer(&st, 12u, 0x80u, rd0_cdb, 10u, NULL, buf, 64u, &status, &res, &got);
        assert(status == 0u && res == 64u && got == 0u);
        uint8_t wr0_cdb[10] = { 0x2Au, 0u };
        scsi_xfer(&st, 13u, 0x00u, wr0_cdb, 10u, wpat, NULL, 64u, &status, &res, NULL);
        assert(status == 0u && res == 64u);
        scsi_xfer(&st, 14u, 0x80u, tur_cdb, 6u, NULL, buf, 8u, &status, &res, &got);
        assert(status == 0u && res == 8u && got == 0u);
    }

    /* 12. Direction mismatch -> CSW Phase Error (2), short cb_len -> status 1 */
    scsi_xfer(&st, 15u, 0x00u, rd_cdb, 10u, wpat, NULL, 512u, &status, &res, NULL);
    assert(status == 2u);
    scsi_xfer(&st, 16u, 0x80u, wr_cdb, 10u, NULL, buf, 512u, &status, &res, &got);
    assert(status == 2u);
    scsi_xfer(&st, 17u, 0x80u, rd_cdb, 6u, NULL, buf, 512u, &status, &res, &got);
    assert(status == 1u && res == 512u);

    printf("  [PASS] usb_msc (SCSI INQUIRY, TUR, READCAP, WRITE10, READ10, ZLP, Ho>Do, PhaseErr, SENSE)\n");
}

static int msc_host_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    usb_msc_state_t *st = (usb_msc_state_t *)ctx;
    uint8_t *out = (uint8_t *)buf;
    uint32_t rem = count;
    uint32_t cur_lba = lba;
    while (rem > 0u) {
        uint32_t chunk = (rem > 8u) ? 8u : rem;
        uint8_t rd_cdb[10] = { 0x28u, 0u };
        put_be32(&rd_cdb[2], cur_lba);
        put_be16(&rd_cdb[7], (uint16_t)chunk);
        uint8_t status = 0xFFu;
        uint32_t res = 0u, got = 0u;
        scsi_xfer(st, 500u + cur_lba, 0x80u, rd_cdb, 10u, NULL, out, chunk * 512u, &status, &res, &got);
        if (status != 0u || res != 0u || got != chunk * 512u) {
            return -1;
        }
        cur_lba += chunk;
        out += chunk * 512u;
        rem -= chunk;
    }
    return 0;
}

static void test_exfat_usb_msc_sha256_parity(void)
{
    /* Write a multi-sector file via local exFAT, then read the entire filesystem
     * back through USB MSC READ(10) and verify exact SHA-256 parity (Betaflight #5838 guard). */
    memset(g_disk, 0, sizeof(g_disk));
    g_disk[510] = 0x55u;
    g_disk[511] = 0xAAu;
    g_disk[0x1BEu + 4u] = 0x07u;
    put_le32(&g_disk[0x1BEu + 8u], 4u);
    put_le32(&g_disk[0x1BEu + 12u], MEM_DISK_SECTORS - 4u);

    uint8_t *vbr = &g_disk[4u * 512u];
    memcpy(&vbr[3], "EXFAT   ", 8u);
    put_le64(&vbr[0x40], 4u);
    put_le64(&vbr[0x48], MEM_DISK_SECTORS - 4u);
    put_le32(&vbr[0x50], 12u);
    put_le32(&vbr[0x54], 4u);
    put_le32(&vbr[0x58], 16u);
    put_le32(&vbr[0x5C], 64u);
    put_le32(&vbr[0x60], 2u);
    vbr[0x6C] = 9u;
    vbr[0x6D] = 0u;
    vbr[510]  = 0x55u;
    vbr[511]  = 0xAAu;

    uint8_t *fat = &g_disk[16u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    put_le32(fat + 1u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 2u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 3u * 4u, 0xFFFFFFFFu);

    uint8_t *bmp_ent = &g_disk[20u * 512u];
    bmp_ent[0] = 0x81u;
    bmp_ent[1] = 0x00u;
    put_le32(bmp_ent + 20u, 3u);
    put_le64(bmp_ent + 24u, 8u);
    g_disk[21u * 512u] = 0x03u;

    blkdev_t local_dev = { mem_read_sectors, mem_write_sectors, MEM_DISK_SECTORS, NULL };
    exfat_vol_t local_vol;
    assert(exfat_mount(&local_vol, &local_dev) == 0);
    assert(exfat_mkdir(&local_vol, "record") == 0);

    static uint8_t payload[10000];
    for (uint32_t i = 0u; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)((i * 73u + 19u) ^ (i >> 5));
    }
    uint8_t sha_written[32];
    openfw_sha256(payload, (uint32_t)sizeof(payload), sha_written);

    /* VolumeDirty (VolumeFlags bit 1 at offset 106 of the boot sector, here LBA 4): set on the card while the local
     * file is open, clear before the host gets the card (the clean unmount of the MSC boundary, AGENTS.md). */
    const uint8_t *local_vbr = &g_disk[4u * 512u];
    assert((local_vbr[0x6A] & 0x02u) == 0u);
    exfat_writer_t wr;
    assert(exfat_create_file(&local_vol, "/record", "REC_PARITY.WAV", &wr) == 0);
    assert((local_vbr[0x6A] & 0x02u) != 0u && exfat_sync(&local_vol) == 1);
    assert(exfat_write(&wr, payload, (uint32_t)sizeof(payload)) == 0);
    assert(exfat_checkpoint_file(&wr, payload, 44u) == 0);
    assert((local_vbr[0x6A] & 0x02u) != 0u);
    assert(exfat_close_file(&wr) == 0);
    assert(exfat_sync(&local_vol) == 0);            /* main.c run_usb_msc_mode(), before usb_msc_start() */
    assert((local_vbr[0x6A] & 0x02u) == 0u);

    /* Expose the same backing store over USB MSC (High-Speed 512 B MPS) */
    usb_msc_state_t msc;
    usb_msc_init_state(&msc, &local_dev);
    usb_msc_set_max_packet(&msc, 512u);

    blkdev_t msc_dev = { msc_host_read_sectors, NULL, MEM_DISK_SECTORS, &msc };
    uint8_t host_vbr[512];
    assert(msc_host_read_sectors(&msc, 4u, 1u, host_vbr) == 0);
    assert((host_vbr[0x6A] & 0x02u) == 0u);         /* the host's READ(10) of the boot sector: properly unmounted */
    exfat_vol_t host_vol;
    assert(exfat_mount(&host_vol, &msc_dev) == 0);
    assert(exfat_dirty_at_mount(&host_vol) == 0);

    exfat_entry_t ent;
    assert(exfat_find_path(&host_vol, "/record/REC_PARITY.WAV", &ent) == 0);
    assert(ent.size == sizeof(payload));

    static uint8_t readback[10000];
    uint32_t nread = 0u;
    assert(exfat_read_file(&host_vol, &ent, 0u, readback, (uint32_t)sizeof(readback), &nread) == 0);
    assert(nread == sizeof(payload));

    uint8_t sha_msc[32];
    openfw_sha256(readback, nread, sha_msc);
    assert(memcmp(sha_written, sha_msc, 32u) == 0);

    printf("  [PASS] exfat_usb_msc_sha256_parity (10000 B exFAT write == USB MSC READ10 SHA-256)\n");
}

typedef struct {
    blkdev_t *dev;
    int       start_calls;
    int       wait_calls;
    int       abort_calls;
    int       fail_wait_on_call;
    int       active;
    uint32_t  lba;
    uint32_t  count;
    void     *buf;
} mock_async_rd_t;

static int mock_async_start(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    mock_async_rd_t *m = (mock_async_rd_t *)ctx;
    m->start_calls++;
    m->active = 1;
    m->lba    = lba;
    m->count  = count;
    m->buf    = buf;
    return 0;
}

static int mock_async_wait(void *ctx)
{
    mock_async_rd_t *m = (mock_async_rd_t *)ctx;
    m->wait_calls++;
    assert(m->active);
    m->active = 0;
    if (m->fail_wait_on_call > 0 && m->wait_calls == m->fail_wait_on_call) {
        return -1;
    }
    return m->dev->read_sectors(m->dev->ctx, m->lba, m->count, m->buf);
}

static void mock_async_abort(void *ctx)
{
    mock_async_rd_t *m = (mock_async_rd_t *)ctx;
    m->abort_calls++;
    m->active = 0;
}

static void test_usb_msc_async_pingpong(void)
{
    blkdev_t dev = { mem_read_sectors, mem_write_sectors, MEM_DISK_SECTORS, NULL };
    /* Fill 40 sectors starting at LBA 20 with known pattern */
    static uint8_t expected[40u * 512u];
    static uint8_t actual[40u * 512u];
    for (uint32_t i = 0u; i < sizeof(expected); i++) {
        expected[i] = (uint8_t)((i * 53u + 17u) & 0xFFu);
    }
    memcpy(&g_disk[20u * 512u], expected, sizeof(expected));

    usb_msc_state_t st;
    usb_msc_init_state(&st, &dev);
    mock_async_rd_t m = { &dev, 0, 0, 0, 0, 0, 0u, 0u, NULL };
    usb_msc_async_read_t ops = { mock_async_start, mock_async_wait, mock_async_abort, &m };
    usb_msc_set_async_read(&st, &ops);

    /* 1. Normal 40-sector READ(10) -> chunk0(16) sync + prefetch(16) + prefetch(8) */
    uint8_t rd_cdb[10] = { 0x28u, 0u };
    put_be32(&rd_cdb[2], 20u);
    put_be16(&rd_cdb[7], 40u);
    uint8_t status = 99u;
    uint32_t res = 99u, got = 0u;
    scsi_xfer(&st, 100u, 0x80u, rd_cdb, 10u, NULL, actual, sizeof(actual), &status, &res, &got);
    assert(status == 0u && res == 0u && got == sizeof(actual));
    assert(memcmp(actual, expected, sizeof(expected)) == 0);
    assert(m.start_calls == 2 && m.wait_calls == 2 && m.abort_calls == 0);

    /* 2. Inject async IDMAC error on 1st prefetch -> must fall back to sync PIO cleanly */
    memset(actual, 0, sizeof(actual));
    m.start_calls = 0; m.wait_calls = 0; m.abort_calls = 0; m.fail_wait_on_call = 1;
    scsi_xfer(&st, 101u, 0x80u, rd_cdb, 10u, NULL, actual, sizeof(actual), &status, &res, &got);
    assert(status == 0u && res == 0u && got == sizeof(actual));
    assert(memcmp(actual, expected, sizeof(expected)) == 0);
    assert(m.start_calls == 2 && m.wait_calls == 2);

    /* 3. Mid-transfer usb_msc_reset() must abort in-flight prefetch */
    m.fail_wait_on_call = 0;
    uint8_t cbw[31];
    build_cbw(cbw, 102u, sizeof(actual), 0x80u, rd_cdb, 10u);
    usb_msc_on_rx_packet(&st, cbw, 31u);
    uint8_t pkt[64];
    assert(usb_msc_get_tx_packet(&st, pkt) == 64u);
    assert(m.active == 1);
    usb_msc_reset(&st);
    assert(m.abort_calls == 1 && m.active == 0);

    /* 4. Short CBW data_len <= buf_len (8192 B) must NOT launch wasted async prefetch */
    m.start_calls = 0; m.wait_calls = 0; m.abort_calls = 0;
    scsi_xfer(&st, 103u, 0x80u, rd_cdb, 10u, NULL, actual, 8192u, &status, &res, &got);
    assert(status == 0u && res == 0u && got == 8192u);
    assert(m.start_calls == 0);

    printf("  [PASS] usb_msc async ping-pong (40-sector overlap, PIO fallback, reset abort, no wasted prefetch)\n");
}

typedef struct {
    int      calls;
    int      fail_next;
    int      last_is_out;
    uint16_t resp_len;
    uint16_t last_io_len;
    uint8_t  last_cdb[16];
    uint8_t  last_out[64];
} test_vendor_ctx_t;

static int test_vendor_cb(void *user, const uint8_t cdb[16],
                          uint8_t *io_buf, uint16_t *io_len, int is_out)
{
    test_vendor_ctx_t *ctx = (test_vendor_ctx_t *)user;
    ctx->calls++;
    ctx->last_is_out = is_out;
    ctx->last_io_len = *io_len;
    memcpy(ctx->last_cdb, cdb, 16u);
    if (ctx->fail_next) {
        ctx->fail_next = 0;
        return -1;
    }
    if (is_out) {
        if (*io_len > 0u) {
            memcpy(ctx->last_out, io_buf, *io_len);
        }
        return 0;
    }
    uint16_t n = (ctx->resp_len < *io_len) ? ctx->resp_len : *io_len;
    for (uint16_t i = 0u; i < n; i++) {
        io_buf[i] = (uint8_t)((cdb[1] * 17u + i) & 0xFFu);
    }
    *io_len = n;
    return 0;
}

static void test_usb_msc_vendor_e0(void)
{
    memset(g_disk, 0, sizeof(g_disk));
    blkdev_t dev = { mem_read_sectors, mem_write_sectors, MEM_DISK_SECTORS, NULL };
    usb_msc_state_t st;
    usb_msc_init_state(&st, &dev);

    uint8_t  status = 0u;
    uint32_t res = 0u, got = 0u;
    uint8_t  buf[128];
    uint8_t  req_cdb[6] = { 0x03u, 0u, 0u, 0u, 18u, 0u };

    /* 1. Unregistered 0xE0 -> Illegal Request 0x05/0x20/0x00 */
    uint8_t v_in_cdb[16] = { 0xE0u, 0x01u, 0x11u, 0x22u };
    scsi_xfer(&st, 100u, 0x80u, v_in_cdb, 16u, NULL, buf, 8u, &status, &res, &got);
    assert(status == 1u && res == 8u && got == 0u);
    scsi_xfer(&st, 101u, 0x80u, req_cdb, 6u, NULL, buf, 18u, &status, &res, &got);
    assert(status == 0u && buf[2] == 0x05u && buf[12] == 0x20u && buf[13] == 0x00u);

    /* 2. Register callback -> IN exact (32 B) & short (20/64 B) & zero-len */
    test_vendor_ctx_t vctx;
    memset(&vctx, 0, sizeof(vctx));
    usb_msc_set_vendor_cb(&st, test_vendor_cb, &vctx);

    vctx.resp_len = 32u;
    scsi_xfer(&st, 102u, 0x80u, v_in_cdb, 16u, NULL, buf, 32u, &status, &res, &got);
    assert(status == 0u && res == 0u && got == 32u && vctx.calls == 1 && vctx.last_is_out == 0);
    for (uint32_t i = 0u; i < 32u; i++) {
        assert(buf[i] == (uint8_t)((0x01u * 17u + i) & 0xFFu));
    }

    vctx.resp_len = 20u;
    scsi_xfer(&st, 103u, 0x80u, v_in_cdb, 16u, NULL, buf, 64u, &status, &res, &got);
    assert(status == 0u && res == 44u && got == 20u);

    /* Inline 64 B-multiple short IN (resp_len=64, cbw_data_len=128) MUST emit trailing ZLP */
    vctx.resp_len = 64u;
    {
        uint8_t zcbw[31];
        build_cbw(zcbw, 1035u, 128u, 0x80u, v_in_cdb, 16u);
        usb_msc_on_rx_packet(&st, zcbw, 31u);
        uint8_t p[64];
        assert(usb_msc_get_tx_packet(&st, p) == 64u && usb_msc_need_tx(&st) == 1);
        assert(usb_msc_get_tx_packet(&st, p) == 0u && usb_msc_need_tx(&st) == 1); /* ZLP */
        assert(usb_msc_get_tx_packet(&st, p) == 13u && p[12] == 0u && get_le32(&p[8]) == 64u);
        assert(usb_msc_need_tx(&st) == 0);
    }

    uint8_t v_zero_cdb[16] = { 0xE0u, 0x05u };
    scsi_xfer(&st, 104u, 0x00u, v_zero_cdb, 16u, NULL, NULL, 0u, &status, &res, NULL);
    assert(status == 0u && res == 0u && vctx.last_is_out == 0 && vctx.last_io_len == 0u);

    /* 3. OUT single-packet (8 B) and multi-chunk (24 + 24 = 48 B) */
    uint8_t v_out_cdb[16] = { 0xE0u, 0x04u, 0xAAu, 0xBBu };
    uint8_t out8[8] = { 0xEAu, 0x07u, 11u, 15u, 10u, 20u, 30u, 4u };
    scsi_xfer(&st, 105u, 0x00u, v_out_cdb, 16u, out8, NULL, 8u, &status, &res, NULL);
    assert(status == 0u && res == 0u && vctx.last_is_out == 1 && vctx.last_io_len == 8u);
    assert(memcmp(vctx.last_out, out8, 8u) == 0);
    assert(memcmp(vctx.last_cdb, v_out_cdb, 16u) == 0);

    uint8_t out48[48];
    for (uint32_t i = 0u; i < sizeof(out48); i++) {
        out48[i] = (uint8_t)(0xC0u ^ i);
    }
    uint8_t cbw[31];
    build_cbw(cbw, 106u, 48u, 0x00u, v_out_cdb, 16u);
    usb_msc_on_rx_packet(&st, cbw, 31u);
    int calls_before = vctx.calls;
    usb_msc_on_rx_packet(&st, out48, 24u);
    assert(vctx.calls == calls_before);
    usb_msc_on_rx_packet(&st, out48 + 24u, 24u);
    assert(vctx.calls == calls_before + 1 && vctx.last_io_len == 48u);
    assert(memcmp(vctx.last_out, out48, 48u) == 0);
    uint8_t csw_pkt[64];
    assert(usb_msc_need_tx(&st) == 1);
    assert(usb_msc_get_tx_packet(&st, csw_pkt) == 13u && csw_pkt[12] == 0u && get_le32(&csw_pkt[8]) == 0u);
    assert(usb_msc_need_tx(&st) == 0);

    /* 4. Failure sense 0x05/0x24/0x00 on IN, OUT callback fail, and OUT > 64 B */
    vctx.fail_next = 1;
    scsi_xfer(&st, 107u, 0x80u, v_in_cdb, 16u, NULL, buf, 32u, &status, &res, &got);
    assert(status == 1u && res == 32u && got == 0u);
    scsi_xfer(&st, 108u, 0x80u, req_cdb, 6u, NULL, buf, 18u, &status, &res, &got);
    assert(status == 0u && buf[2] == 0x05u && buf[12] == 0x24u && buf[13] == 0x00u);

    vctx.fail_next = 1;
    scsi_xfer(&st, 109u, 0x00u, v_out_cdb, 16u, out8, NULL, 8u, &status, &res, NULL);
    assert(status == 1u && res == 0u);
    scsi_xfer(&st, 110u, 0x80u, req_cdb, 6u, NULL, buf, 18u, &status, &res, &got);
    assert(status == 0u && buf[2] == 0x05u && buf[12] == 0x24u && buf[13] == 0x00u);

    uint8_t out65[65];
    memset(out65, 0x5Au, sizeof(out65));
    calls_before = vctx.calls;
    scsi_xfer(&st, 111u, 0x00u, v_out_cdb, 16u, out65, NULL, 65u, &status, &res, NULL);
    assert(vctx.calls == calls_before && status == 1u && res == 65u);
    scsi_xfer(&st, 112u, 0x80u, req_cdb, 6u, NULL, buf, 18u, &status, &res, &got);
    assert(status == 0u && buf[2] == 0x05u && buf[12] == 0x24u && buf[13] == 0x00u);

    /* 5. Callback & user pointer preserved across usb_msc_reset() */
    usb_msc_reset(&st);
    assert(st.vendor_cb == test_vendor_cb && st.vendor_user == &vctx);
    vctx.resp_len = 16u;
    v_in_cdb[1] = 0x02u;
    scsi_xfer(&st, 113u, 0x80u, v_in_cdb, 16u, NULL, buf, 16u, &status, &res, &got);
    assert(status == 0u && res == 0u && got == 16u);
    for (uint32_t i = 0u; i < 16u; i++) {
        assert(buf[i] == (uint8_t)((0x02u * 17u + i) & 0xFFu));
    }
    scsi_xfer(&st, 114u, 0x00u, v_out_cdb, 16u, out8, NULL, 8u, &status, &res, NULL);
    assert(status == 0u && res == 0u && memcmp(vctx.last_out, out8, 8u) == 0);

    printf("  [PASS] usb_msc vendor 0xE0 (IN, OUT, multi-pkt, fail sense, reset preserve)\n");
}

static int file_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    FILE *fp = (FILE *)ctx;
    if (fseek(fp, (long)lba * 512L, SEEK_SET) != 0) {
        return -1;
    }
    return (fread(buf, 512u, count, fp) == count) ? 0 : -1;
}

static int file_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    FILE *fp = (FILE *)ctx;
    if (fseek(fp, (long)lba * 512L, SEEK_SET) != 0) {
        return -1;
    }
    if (fwrite(buf, 512u, count, fp) != count) {
        return -1;
    }
    return fflush(fp) == 0 ? 0 : -1;
}

/* ---- F4 free-cluster cache (docs/BT_SYNC_SPEED_AND_RECORDING.md): counting / fault-injecting block device ---- */
typedef struct {
    FILE    *fp;
    uint32_t reads;
    int      fail_writes;   /* > 0: this many more writes succeed, then every write fails; < 0: never fail */
} fc_dev_t;

static int fc_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    fc_dev_t *d = (fc_dev_t *)ctx;
    d->reads += count;
    return file_read_sectors(d->fp, lba, count, buf);
}

static int fc_write(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    fc_dev_t *d = (fc_dev_t *)ctx;
    if (d->fail_writes == 0) {
        return -1;
    }
    if (d->fail_writes > 0) {
        d->fail_writes--;
    }
    return file_write_sectors(d->fp, lba, count, buf);
}

/* The cache (as exfat_stat_fs reports it) equals a fresh bitmap scan. */
static void fc_expect_consistent(exfat_vol_t *v, const char *what)
{
    uint32_t cached = 0u, scanned = 0u;
    assert(exfat_free_clusters(v, &cached) == 0);
    assert(exfat_count_free_scan(v, &scanned) == 0);
    if (cached != scanned) {
        fprintf(stderr, "free-cluster cache after %s: cached %u, bitmap %u\n", what, (unsigned)cached,
                (unsigned)scanned);
        assert(0);
    }
}

static void fc_write_file(exfat_vol_t *v, const char *dir, const char *name, uint32_t bytes, uint32_t step)
{
    static uint8_t blk[8192];
    for (uint32_t i = 0u; i < sizeof(blk); i++) {
        blk[i] = (uint8_t)(i * 7u + bytes);
    }
    exfat_writer_t w;
    assert(exfat_create_file(v, dir, name, &w) == 0);
    for (uint32_t done = 0u; done < bytes; ) {
        uint32_t n = bytes - done;
        if (n > step) {
            n = step;
        }
        assert(exfat_write(&w, blk, n) == 0);
        done += n;
    }
    assert(exfat_close_file(&w) == 0);
}

static void test_exfat_free_cache_img(FILE *fp, uint32_t sectors)
{
    fc_dev_t d = { fp, 0u, -1 };
    blkdev_t dev = { fc_read, fc_write, sectors, &d };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(vol.free_valid == 0u);                       /* computed lazily by the first stat after a mount */

    uint32_t free_mb = 0u, total_mb = 0u, f0 = 0u;
    d.reads = 0u;
    assert(exfat_stat_fs(&vol, &free_mb, &total_mb) == 0);
    assert(d.reads > 0u && vol.free_valid == 1u);       /* the one bitmap scan */
    assert(exfat_free_clusters(&vol, &f0) == 0);
    d.reads = 0u;
    for (int i = 0; i < 20; i++) {
        uint32_t again = 0u;
        assert(exfat_stat_fs(&vol, &again, NULL) == 0 && again == free_mb);
    }
    assert(d.reads == 0u);                              /* STAT no longer scans the bitmap (the XREC stall) */
    fc_expect_consistent(&vol, "mount");

    /* allocate: contiguous growth, a fragmented chain (two files written interleaved), a directory, deletes */
    assert(exfat_mkdir(&vol, "fcache") == 0);
    fc_expect_consistent(&vol, "mkdir");
    fc_write_file(&vol, "/fcache", "A.BIN", 3u * vol.cluster_size + 100u, 4096u);
    fc_expect_consistent(&vol, "contiguous file");
    {
        exfat_writer_t w1, w2;
        static uint8_t blk[4096];
        memset(blk, 0x5A, sizeof(blk));
        assert(exfat_create_file(&vol, "/fcache", "B.BIN", &w1) == 0);
        assert(exfat_create_file(&vol, "/fcache", "C.BIN", &w2) == 0);
        for (int k = 0; k < 4; k++) {                   /* interleaved: both chains fragment (FAT chains) */
            assert(exfat_write(&w1, blk, vol.cluster_size) == 0);
            assert(exfat_write(&w2, blk, vol.cluster_size) == 0);
        }
        assert(exfat_close_file(&w1) == 0 && exfat_close_file(&w2) == 0);
    }
    fc_expect_consistent(&vol, "fragmented files");
    uint32_t f1 = 0u;
    assert(exfat_free_clusters(&vol, &f1) == 0 && f1 < f0);
    /* a directory growing past one cluster (dir_alloc_slots: alloc + free_cluster_bit paths) */
    for (int i = 0; i < 50; i++) {
        char fn[16];
        snprintf(fn, sizeof(fn), "F%02d.TXT", i);
        fc_write_file(&vol, "/fcache", fn, 1u, 1u);
    }
    fc_expect_consistent(&vol, "directory growth");
    assert(exfat_delete_file(&vol, "/fcache", "B.BIN") == 0);
    fc_expect_consistent(&vol, "delete (FAT chain)");
    assert(exfat_delete_file(&vol, "/fcache", "A.BIN") == 0);
    fc_expect_consistent(&vol, "delete (NoFatChain)");
    fc_write_file(&vol, "/fcache", "T.TMP", 2u * vol.cluster_size, 512u);
    assert(exfat_replace_file(&vol, "/fcache", "T.TMP", "C.BIN") == 0);   /* frees the old C.BIN */
    fc_expect_consistent(&vol, "replace");
    {
        exfat_writer_t cw;                              /* checkpoint publishes the chain without closing */
        assert(exfat_create_file(&vol, "/fcache", "CK.BIN", &cw) == 0);
        static uint8_t blk[4096];
        memset(blk, 0x11, sizeof(blk));
        assert(exfat_write(&cw, blk, sizeof(blk)) == 0);
        assert(exfat_write(&cw, blk, sizeof(blk)) == 0);
        assert(exfat_checkpoint_file(&cw, 0, 0u) == 0);
        fc_expect_consistent(&vol, "checkpoint");
        assert(exfat_close_file(&cw) == 0);
    }
    for (int i = 0; i < 50; i++) {
        char fn[16];
        snprintf(fn, sizeof(fn), "F%02d.TXT", i);
        assert(exfat_delete_file(&vol, "/fcache", fn) == 0);
    }
    fc_expect_consistent(&vol, "deletes");

    /* a write failure mid-allocation: the cache is dropped (or still exact), never wrong */
    {
        exfat_writer_t fw;
        static uint8_t blk[4096];
        memset(blk, 0x22, sizeof(blk));
        assert(exfat_create_file(&vol, "/fcache", "FAIL.BIN", &fw) == 0);
        for (int budget = 0; budget < 6; budget++) {
            d.fail_writes = budget;
            (void)exfat_write(&fw, blk, sizeof(blk));
            d.fail_writes = -1;
            fc_expect_consistent(&vol, "write fault");
        }
        (void)exfat_close_file(&fw);
        fc_expect_consistent(&vol, "close after write fault");
    }

    /* USB MSC: another writer (the PC) changes the bitmap behind this volume. The cache cannot see it; the remount
     * that ends every MSC session (AGENTS.md MSC boundary, main.c run_usb_msc_mode) recomputes it. */
    uint32_t before_pc = 0u;
    assert(exfat_free_clusters(&vol, &before_pc) == 0);
    {
        exfat_vol_t pc;
        assert(exfat_mount(&pc, &dev) == 0);
        fc_write_file(&pc, "/fcache", "PC.BIN", 5u * pc.cluster_size, 4096u);
    }
    uint32_t stale = 0u, truth = 0u;
    assert(exfat_free_clusters(&vol, &stale) == 0 && stale == before_pc);
    assert(exfat_count_free_scan(&vol, &truth) == 0 && truth + 5u <= stale);   /* stale until the remount */
    assert(exfat_mount(&vol, &dev) == 0);
    assert(vol.free_valid == 0u);
    fc_expect_consistent(&vol, "remount after a foreign writer");
    exfat_invalidate_free_cache(&vol);                  /* explicit drop: the next stat rescans */
    assert(vol.free_valid == 0u);
    fc_expect_consistent(&vol, "explicit invalidate");
    /* a failed remount (bad device) drops the cache too: the old volume's count must not survive */
    {
        fc_dev_t bad = { fp, 0u, -1 };
        blkdev_t baddev = { fc_read, fc_write, 1u, &bad };   /* 1 sector: the VBR's geometry does not fit */
        uint32_t tmp = 0u;
        assert(exfat_free_clusters(&vol, &tmp) == 0 && vol.free_valid == 1u);
        assert(exfat_mount(&vol, &baddev) != 0);
        assert(vol.free_valid == 0u);
        assert(exfat_mount(&vol, &dev) == 0);
    }

    assert(exfat_delete_file(&vol, "/fcache", "PC.BIN") == 0);
    assert(exfat_delete_file(&vol, "/fcache", "C.BIN") == 0);
    assert(exfat_delete_file(&vol, "/fcache", "CK.BIN") == 0);
    (void)exfat_delete_file(&vol, "/fcache", "FAIL.BIN");
    fc_expect_consistent(&vol, "cleanup");
    uint32_t f_end = 0u;
    assert(exfat_free_clusters(&vol, &f_end) == 0);
    /* only /fcache's own clusters stay allocated (it grew for 50 entries) */
    assert(f_end <= f0 && f0 - f_end <= 4u);
    printf("  [PASS] exfat free-cluster cache (F4): == bitmap scan after alloc/free/replace/checkpoint/faults/remount\n");
}

static void run_exfat_img_test(const char *path)
{
    FILE *fp = fopen(path, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, 0L, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz >= 512L);

    blkdev_t dev = { file_read_sectors, file_write_sectors, (uint32_t)(sz / 512L), fp };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(vol.bitmap_cluster >= 2u);

    assert(exfat_mkdir(&vol, "record") == 0);
    exfat_set_timestamp(&vol, 0x5D738420u); /* 2026-11-19 16:33:00 */

    uint32_t free_before = 0u, free_mid = 0u, free_after = 0u, total_mb = 0u;
    assert(exfat_stat_fs(&vol, &free_before, &total_mb) == 0);
    assert(total_mb >= 1u);

    exfat_writer_t w;
    assert(exfat_create_file(&vol, "/record", "REC_0001.wav", &w) == 0);

    uint8_t hdr[44];
    assert(wav_build_header(hdr, 16000u, 1u, 16u, 0u) == 0);
    assert(exfat_write(&w, hdr, 44u) == 0);

    static uint8_t pcm[16384];
    for (uint32_t i = 0u; i < sizeof(pcm); i++) {
        pcm[i] = (uint8_t)((i * 29u + 5u) & 0xFFu);
    }
    assert(exfat_write(&w, pcm, sizeof(pcm)) == 0);

    assert(wav_build_header(hdr, 16000u, 1u, 16u, sizeof(pcm)) == 0);
    assert(exfat_patch_header(&w, hdr, 44u) == 0);
    assert(exfat_close_file(&w) == 0);

    /* Create & delete a 2-cluster temp file so fsck.exfat verifies deleted slots + freed bitmap/FAT */
    exfat_writer_t wt;
    assert(exfat_create_file(&vol, "/record", "REC_TEMP.wav", &wt) == 0);
    assert(exfat_write(&wt, pcm, 8192u) == 0);
    assert(exfat_close_file(&wt) == 0);
    assert(exfat_stat_fs(&vol, &free_mid, NULL) == 0);
    assert(free_mid <= free_before);
    assert(exfat_delete_file(&vol, "/record", "REC_TEMP.wav") == 0);
    exfat_entry_t deleted_ent;
    assert(exfat_find_path(&vol, "/record/REC_TEMP.wav", &deleted_ent) != 0);
    assert(exfat_stat_fs(&vol, &free_after, NULL) == 0);
    assert(free_after >= free_mid);

    exfat_vol_t vol2;
    assert(exfat_mount(&vol2, &dev) == 0);

    exfat_entry_t wav_ent;
    assert(exfat_find_path(&vol2, "/record/REC_0001.wav", &wav_ent) == 0);
    assert(wav_ent.size == 44u + sizeof(pcm));

    static uint8_t verify_buf[44u + 16384u];
    uint32_t nread = 0u;
    assert(exfat_read_file(&vol2, &wav_ent, 0u, verify_buf, sizeof(verify_buf), &nread) == 0);
    assert(nread == sizeof(verify_buf));

    wav_info_t winfo;
    assert(wav_parse_header(verify_buf, &winfo) == 0);
    assert(winfo.sample_rate == 16000u && winfo.data_bytes == sizeof(pcm));
    assert(memcmp(verify_buf + 44u, pcm, sizeof(pcm)) == 0);

    /* Persistent settings (/cassini/settings.bin) round-trip, clamping, and CRC-16 rejection */
    ui_settings_t cfg_def = {
        .lang = UI_LANG_EN, .mic_gain = 20u, .sound_mode = 0u, .channels = 2u,
        .vor_enabled = 0u, .brightness_idx = 3u, .screen_off_idx = UI_SCR_OFF_30S,
        .skip_mode = UI_SKIP_JUMP, .hp_vol = 18u, .spk_vol = 18u
    };
    ui_settings_t cfg_load = cfg_def;
    char     last_name[32] = "UNCHANGED";
    uint32_t last_resume   = 999u;
    int      has_last      = 0;

    /* Missing file -> -1, leaving defaults intact */
    assert(ui_persist_load(&vol2, &cfg_load, last_name, &last_resume, &has_last) == -1);
    assert(memcmp(&cfg_load, &cfg_def, sizeof(cfg_def)) == 0);
    assert(strcmp(last_name, "UNCHANGED") == 0 && last_resume == 999u);

    /* Save custom settings & last-played state, remount, and verify round-trip */
    ui_settings_t cfg_save = {
        .lang = UI_LANG_IT, .mic_gain = 27u, .sound_mode = AUDIO_DSP_ASR_RAW, .channels = 1u,
        .vor_enabled = 1u, .brightness_idx = 4u, .screen_off_idx = UI_SCR_OFF_5M,
        .skip_mode = UI_SKIP_TRACK, .hp_vol = 22u, .spk_vol = 14u
    };
    assert(ui_persist_save(&vol2, &cfg_save, "REC_0001.wav", 42u, 1) == 0);

    exfat_vol_t vol3;
    assert(exfat_mount(&vol3, &dev) == 0);
    assert(ui_persist_load(&vol3, &cfg_load, last_name, &last_resume, &has_last) == 0);
    assert(memcmp(&cfg_load, &cfg_save, sizeof(cfg_save)) == 0);
    assert(has_last == 1 && last_resume == 42u && strcmp(last_name, "REC_0001.wav") == 0);

    /* Overwrite with out-of-range values -> verify clamping on save/load */
    ui_settings_t cfg_oob = {
        .lang = 99u, .mic_gain = 99u, .sound_mode = 7u, .channels = 9u,
        .vor_enabled = 3u, .brightness_idx = 9u, .screen_off_idx = 9u,
        .skip_mode = 9u, .hp_vol = 99u, .spk_vol = 99u
    };
    assert(ui_persist_save(&vol3, &cfg_oob, "", 123u, 0) == 0);
    assert(ui_persist_load(&vol3, &cfg_load, last_name, &last_resume, &has_last) == 0);
    assert(cfg_load.lang == UI_LANG_EN && cfg_load.mic_gain == 31u && cfg_load.sound_mode == AUDIO_DSP_VOICE_CLARITY);
    assert(cfg_load.channels == 2u && cfg_load.vor_enabled == 1u && cfg_load.brightness_idx == 3u);
    assert(cfg_load.screen_off_idx == UI_SCR_OFF_30S && cfg_load.skip_mode == UI_SKIP_JUMP);
    assert(cfg_load.hp_vol == 31u && cfg_load.spk_vol == 31u);
    assert(has_last == 0 && last_resume == 0u && last_name[0] == '\0');

    /* Corrupt a byte inside /cassini/settings.bin -> CRC-16 must reject & keep defaults */
    exfat_entry_t set_ent;
    assert(exfat_find_path(&vol3, "/cassini/settings.bin", &set_ent) == 0);
    assert(set_ent.size == sizeof(openfw_persist_t));
    uint8_t raw_set[sizeof(openfw_persist_t)];
    uint32_t raw_got = 0u;
    assert(exfat_read_file(&vol3, &set_ent, 0u, raw_set, (uint32_t)sizeof(raw_set), &raw_got) == 0);
    assert(raw_got == sizeof(raw_set));
    raw_set[10] ^= 0xFFu;
    assert(exfat_delete_file(&vol3, "/cassini", "settings.bin") == 0);
    exfat_writer_t sw;
    assert(exfat_create_file(&vol3, "/cassini", "settings.bin", &sw) == 0);
    assert(exfat_write(&sw, raw_set, (uint32_t)sizeof(raw_set)) == 0);
    assert(exfat_close_file(&sw) == 0);

    cfg_load = cfg_def;
    assert(ui_persist_load(&vol3, &cfg_load, last_name, &last_resume, &has_last) == -1);
    assert(memcmp(&cfg_load, &cfg_def, sizeof(cfg_def)) == 0);

    /* Restore a valid settings.bin and test long filename + dir companion record (last_loc.bin v2 + v1 wrapper) */
    assert(ui_persist_save(&vol3, &cfg_save, "REC_0001.wav", 42u, 1) == 0);
    const char *long_wav = "0123456789_0123456789_0123456789_0123456789_0123456789_long.wav";
    const char *book_dir = "/audiobooks/Jekyll_Hyde";
    assert(ui_persist_save_loc(&vol3, long_wav, book_dir, 915u, 1) == 0);
    char loc_file[64], loc_dir[48];
    uint32_t loc_resume = 0u;
    int loc_has = 0;
    assert(ui_persist_load_loc(&vol3, loc_file, (uint32_t)sizeof(loc_file),
                               loc_dir, (uint32_t)sizeof(loc_dir), &loc_resume, &loc_has) == 0);
    assert(loc_has == 1 && loc_resume == 915u);
    assert(strcmp(loc_file, long_wav) == 0 && strcmp(loc_dir, book_dir) == 0);
    assert(sizeof(openfw_persist_loc_t) == 128u);
    assert(sizeof(openfw_lib_cursor_t) == 236u);
    assert(sizeof(openfw_persist_loc_v2_t) == 720u);

    openfw_persist_loc_v2_t v2_img, v2_rb;
    assert(ui_persist_load_loc_v2(&vol3, &v2_img) == 0);
    assert(v2_img.active_lib == OPENFW_LIB_BOOKS && v2_img.lib[OPENFW_LIB_BOOKS].resume_sec == 915u);
    v2_img.lib[OPENFW_LIB_MUSIC].valid      = 1u;
    v2_img.lib[OPENFW_LIB_MUSIC].shuffle    = 1u;
    v2_img.lib[OPENFW_LIB_MUSIC].item_idx   = 2u;
    v2_img.lib[OPENFW_LIB_MUSIC].item_total = 8u;
    snprintf(v2_img.lib[OPENFW_LIB_MUSIC].dir, sizeof(v2_img.lib[OPENFW_LIB_MUSIC].dir), "/music/Artist/Album");
    snprintf(v2_img.lib[OPENFW_LIB_MUSIC].filename, sizeof(v2_img.lib[OPENFW_LIB_MUSIC].filename), "02_Track.wav");
    assert(ui_persist_save_loc_v2(&vol3, &v2_img) == 0);
    assert(ui_persist_load_loc_v2(&vol3, &v2_rb) == 0);
    assert(v2_rb.lib[OPENFW_LIB_MUSIC].valid == 1u && v2_rb.lib[OPENFW_LIB_MUSIC].shuffle == 1u &&
           v2_rb.lib[OPENFW_LIB_MUSIC].resume_sec == 0u);
    assert(ui_persist_save_loc(&vol3, long_wav, book_dir, 915u, 1) == 0);

    /* Crash-safe checkpoint test: stream 16 KiB, checkpoint WITHOUT closing, remount & verify */
    exfat_writer_t cw;
    assert(exfat_create_file(&vol3, "/record", "CKPT_TEST.wav", &cw) == 0);
    uint8_t ckpt_hdr[44];
    assert(wav_build_header(ckpt_hdr, 16000u, 1u, 16u, 0u) == 0);
    assert(exfat_write(&cw, ckpt_hdr, 44u) == 0);
    assert(exfat_write(&cw, pcm, (uint32_t)sizeof(pcm)) == 0);
    uint64_t flushed = cw.bytes_written - (uint64_t)cw.sec_buf_used;
    assert(flushed > 44u);
    assert(wav_build_header(ckpt_hdr, 16000u, 1u, 16u, (uint32_t)(flushed - 44u)) == 0);
    assert(exfat_checkpoint_file(&cw, ckpt_hdr, 44u) == 0);
    /* Simulate power loss: do NOT call exfat_close_file(&cw); remount fresh volume */
    exfat_vol_t vol4;
    assert(exfat_mount(&vol4, &dev) == 0);
    exfat_entry_t ck_ent;
    assert(exfat_find_path(&vol4, "/record/CKPT_TEST.wav", &ck_ent) == 0);
    assert(ck_ent.first_cluster >= 2u && ck_ent.size == flushed);
    uint8_t ck_hdr_rb[44];
    uint32_t ck_got = 0u;
    assert(exfat_read_file(&vol4, &ck_ent, 0u, ck_hdr_rb, 44u, &ck_got) == 0 && ck_got == 44u);
    wav_info_t ck_wi;
    assert(wav_parse_header(ck_hdr_rb, &ck_wi) == 0 && ck_wi.data_bytes == (uint32_t)(flushed - 44u));

    /* Atomic replace test: stage temp file and replace CKPT_TEST.wav */
    exfat_writer_t tw;
    assert(exfat_create_file(&vol4, "/record", "STAGED.tmp", &tw) == 0);
    const char *staged_msg = "ATOMIC_REPLACE_OK";
    assert(exfat_write(&tw, staged_msg, 17u) == 0);
    assert(exfat_close_file(&tw) == 0);
    assert(exfat_replace_file(&vol4, "/record", "STAGED.tmp", "CKPT_TEST.wav") == 0);
    exfat_entry_t rep_ent;
    assert(exfat_find_path(&vol4, "/record/STAGED.tmp", &rep_ent) != 0);
    assert(exfat_find_path(&vol4, "/record/CKPT_TEST.wav", &rep_ent) == 0);
    assert(rep_ent.size == 17u);
    char rep_buf[20] = { 0 };
    assert(exfat_read_file(&vol4, &rep_ent, 0u, rep_buf, 17u, &ck_got) == 0 && ck_got == 17u);
    assert(memcmp(rep_buf, staged_msg, 17u) == 0);
    assert(exfat_delete_file(&vol4, "/record", "CKPT_TEST.wav") == 0);

    /* Exercise cached multi-cluster deletion (16 clusters = 64 KiB) for fsck.exfat verification */
    {
        exfat_writer_t bw;
        assert(exfat_create_file(&vol4, "/record", "BIGDEL.BIN", &bw) == 0);
        for (int k = 0; k < 4; k++) {
            assert(exfat_write(&bw, pcm, (uint32_t)sizeof(pcm)) == 0);
        }
        assert(exfat_close_file(&bw) == 0);
        assert(exfat_delete_file(&vol4, "/record", "BIGDEL.BIN") == 0);
    }

    /* Simulate PC-created NoFatChain=1 directory (/pcdir) growing past 1 cluster -> fsck.exfat verified! */
    {
        assert(exfat_mkdir(&vol4, "pcdir") == 0);
        exfat_entry_t pcdir_ent;
        assert(exfat_find_path(&vol4, "/pcdir", &pcdir_ent) == 0 && pcdir_ent.is_dir);
        /* Flip pcdir's root directory entry to NoFatChain=1 and clear its FAT entry (like Windows/macOS) */
        uint8_t rsec[512];
        uint32_t root_lba = vol4.heap_lba + ((vol4.root_dir_cluster - 2u) << vol4.spc_shift);
        int patched = 0;
        for (uint32_t s = 0u; s < vol4.sectors_per_cluster && !patched; s++) {
            assert(file_read_sectors(fp, root_lba + s, 1u, rsec) == 0);
            for (uint32_t sl = 0u; sl + 2u < 16u; sl++) {
                uint8_t *e = &rsec[sl * 32u];
                if (e[0] == 0x85u && e[32u] == 0xC0u && get_le32(e + 32u + 20u) == pcdir_ent.first_cluster) {
                    e[32u + 1u] = 0x03u; /* AllocationPossible=1, NoFatChain=1 */
                    put_le16(e + 2u, test_entry_checksum(e, 1u + (uint32_t)e[1]));
                    assert(file_write_sectors(fp, root_lba + s, 1u, rsec) == 0);
                    patched = 1;
                    break;
                }
            }
        }
        assert(patched == 1);
        uint32_t fsec_lba = vol4.fat_lba + (pcdir_ent.first_cluster >> 7);
        assert(file_read_sectors(fp, fsec_lba, 1u, rsec) == 0);
        put_le32(rsec + ((pcdir_ent.first_cluster & 127u) << 2), 0u);
        assert(file_write_sectors(fp, fsec_lba, 1u, rsec) == 0);

        /* Create 45 files inside /pcdir (> 42-file 1-cluster ceiling) */
        for (int i = 0; i < 45; i++) {
            char fn[20];
            snprintf(fn, sizeof(fn), "PC_%03d.TXT", i);
            exfat_writer_t pw;
            assert(exfat_create_file(&vol4, "/pcdir", fn, &pw) == 0);
            assert(exfat_write(&pw, fn, (uint32_t)strlen(fn)) == 0);
            assert(exfat_close_file(&pw) == 0);
        }
        /* Clean up the 45 files to keep directory/file count tidy while leaving expanded /pcdir for fsck */
        for (int i = 0; i < 45; i++) {
            char fn[20];
            snprintf(fn, sizeof(fn), "PC_%03d.TXT", i);
            assert(exfat_delete_file(&vol4, "/pcdir", fn) == 0);
        }
        /* Also test zero-byte file close (FirstCluster == 0, DataLength == 0) */
        exfat_writer_t zw;
        assert(exfat_create_file(&vol4, "/pcdir", "EMPTY.TXT", &zw) == 0);
        assert(exfat_close_file(&zw) == 0);
        assert(exfat_delete_file(&vol4, "/pcdir", "EMPTY.TXT") == 0);
    }

    /* Autoplay-folder memory on a real mkfs.exfat image (fsck.exfat runs afterwards) */
    {
        exfat_vol_t va;
        assert(exfat_mount(&va, &dev) == 0);
        assert(exfat_mkdir(&va, "Jekyll_Hyde") == 0); /* exfat_mkdir creates root-level dirs */
        exfat_writer_t aw;
        assert(exfat_create_file(&va, "/Jekyll_Hyde", ".autoplay", &aw) == 0);
        assert(exfat_close_file(&aw) == 0);
        assert(exfat_create_file(&va, "/Jekyll_Hyde", "JH_01a_Cap1.wav", &aw) == 0);
        assert(exfat_write(&aw, pcm, 4000u) == 0);
        assert(exfat_close_file(&aw) == 0);
        uint32_t tag = 0u, p = 0u;
        assert(apmem_file_tag(&va, "/Jekyll_Hyde", "JH_01a_Cap1.wav", &tag) == 0 && tag == 4000u);
        assert(apmem_save_focus(&va, "/Jekyll_Hyde", "JH_01a_Cap1.wav") == 0);
        for (uint32_t i = 1u; i <= 20u; i++) {
            assert(apmem_save_pos(&va, "/Jekyll_Hyde", "JH_01a_Cap1.wav", tag, 60u * i) == 0);
        }
        exfat_vol_t vb;
        assert(exfat_mount(&vb, &dev) == 0);
        assert(apmem_load_pos(&vb, "/Jekyll_Hyde", "JH_01a_Cap1.wav", tag, &p) == 0 && p == 1200u);
        char fn[APMEM_FOCUS_CAP];
        assert(apmem_load_focus(&vb, "/Jekyll_Hyde", fn, sizeof(fn)) == 0 &&
               strcmp(fn, "JH_01a_Cap1.wav") == 0);
        exfat_entry_t se;
        assert(exfat_find_path(&vb, "/Jekyll_Hyde/.autoplay.state", &se) == 0 &&
               se.size == APMEM_FILE_BYTES && !se.is_dir);
        assert(apmem_save_pos(&vb, "/Jekyll_Hyde", "JH_01a_Cap1.wav", tag, APMEM_POS_DONE) == 0);
        apmem_book_summary_t bsum = { 10u, 3u, 4u }, bsum_rb;
        assert(apmem_save_book_summary(&vb, "/Jekyll_Hyde", &bsum) == 0);
        exfat_vol_t vc;
        assert(exfat_mount(&vc, &dev) == 0);
        assert(apmem_load_pos(&vc, "/Jekyll_Hyde", "JH_01a_Cap1.wav", tag, &p) == 0 && p == APMEM_POS_DONE);
        assert(apmem_load_book_summary(&vc, "/Jekyll_Hyde", &bsum_rb) == 0);
        assert(bsum_rb.total_chapters == 10u && bsum_rb.done_chapters == 3u && bsum_rb.cur_chapter_1based == 4u);

        /* Persistent /cassini/crash.log multi-append + <= 16 KiB cap on real mkfs.exfat image */
        openfw_log_t cring;
        memset(&cring, 0, sizeof(cring));
        cring.magic = OPENFW_LOG_MAGIC;
        cring.size  = OPENFW_LOG_SIZE;
        for (uint32_t i = 0u; i < OPENFW_LOG_SIZE + 500u; i++) {
            cring.buf[i & (OPENFW_LOG_SIZE - 1u)] = (i % 64u == 63u) ? '\n' : (char)('A' + (i % 26u));
            cring.write_idx++;
        }
        for (uint32_t k = 1u; k <= 5u; k++) {
            openfw_crash_report_t crep;
            memset(&crep, 0, sizeof(crep));
            crep.dt.year   = 2026u;
            crep.dt.month  = 12u;
            crep.dt.day    = 1u;
            crep.dt.hour   = 18u;
            crep.dt.minute = (uint8_t)k;
            crep.dt.second = 30u;
            crep.fw_ver     = "v0.7-test";
            crep.fault_code = (k == 5u) ? OPENFW_FAULT_WDT_TIMEOUT : (OPENFW_FAULT_MAGIC_BASE | 3u);
            crep.pc         = 0x00C10000u + k;
            crep.lr         = 0x00C20000u + k;
            crep.cfsr       = 0x00008200u;
            crep.bfar       = 0xDEADBEEFu;
            crep.strike     = 1u;
            crep.vbat_mv    = 3890u;
            crep.has_bc     = 1u;
            crep.bc.magic      = OPENFW_CRASH_BC_MAGIC;
            crep.bc.guard      = OPENFW_CRASH_BC_GUARD;
            crep.bc.uptime_ms  = 10000u * k;
            crep.bc.screen     = (uint8_t)UI_SCR_PLAYER;
            crep.bc.active_lib = OPENFW_LIB_BOOKS;
            crep.bc.flags      = OPENFW_CRASH_FLG_PLAY;
            crep.bc.vbat_mv    = 3890u;
            snprintf(crep.bc.tag, sizeof(crep.bc.tag), "ch%02u.wav", k);
            assert(openfw_crash_log_append(&vc, &crep, &cring) == 0);
        }
        exfat_entry_t cent;
        assert(exfat_find_path(&vc, "/cassini/crash.log", &cent) == 0 && !cent.is_dir);
        assert(cent.size > 4096u && cent.size <= OPENFW_CRASH_LOG_MAX_BYTES);
        exfat_entry_t ctmp;
        assert(exfat_find_path(&vc, "/cassini/crash.tmp", &ctmp) != 0);
    }

    test_exfat_free_cache_img(fp, (uint32_t)(sz / 512L));
    fclose(fp);
    printf("  [PASS] exfat-img (%s: 16,428 B multi-cluster WAV + checkpoint + atomic replace + NoFatChain grow + settings.bin verified)\n", path);
}

/* ---- VolumeDirty on a real mkfs.exfat image (the flag behind the Linux message "exFAT-fs: Volume was not properly
 * unmounted"). VolumeFlags is the 16-bit field at offset 106 of the main boot sector, VolumeDirty its bit 1. ---- */
typedef struct {
    FILE    *fp;
    uint32_t vbr_lba;
    uint32_t vbr_writes;        /* writes of the main boot sector */
    uint32_t other_writes;      /* every other write */
    int      fail_vbr;          /* != 0: boot sector writes fail */
    int      fail_other_after;  /* >= 0: this many more other writes succeed, then they fail; < 0: never */
} vd_dev_t;

static int vd_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    return file_read_sectors(((vd_dev_t *)ctx)->fp, lba, count, buf);
}

static int vd_write(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    vd_dev_t *d = (vd_dev_t *)ctx;
    if (lba == d->vbr_lba && count == 1u) {
        if (d->fail_vbr) {
            return -1;
        }
        d->vbr_writes++;
    } else {
        if (d->fail_other_after == 0) {
            return -1;
        }
        if (d->fail_other_after > 0) {
            d->fail_other_after--;
        }
        d->other_writes++;
    }
    return file_write_sectors(d->fp, lba, count, buf);
}

static int vd_flag_on_disk(vd_dev_t *d)
{
    uint8_t sec[512];
    assert(file_read_sectors(d->fp, d->vbr_lba, 1u, sec) == 0);
    return (sec[0x6A] & 0x02u) != 0u;
}

/* The boot checksum of a boot region (sectors 0..10): VolumeFlags (bytes 106, 107) and PercentInUse (byte 112) of the
 * boot sector are left out, so a VolumeDirty change needs no checksum update. Sector 11 repeats the 32-bit sum. */
static void vd_expect_boot_checksum(vd_dev_t *d, uint32_t region_lba)
{
    static uint8_t reg[12u * 512u];
    assert(file_read_sectors(d->fp, region_lba, 12u, reg) == 0);
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < 11u * 512u; i++) {
        if (i == 106u || i == 107u || i == 112u) {
            continue;
        }
        sum = ((sum & 1u) ? 0x80000000u : 0u) + (sum >> 1) + reg[i];
    }
    for (uint32_t i = 0u; i < 512u; i += 4u) {
        assert(get_le32(&reg[11u * 512u + i]) == sum);
    }
}

static void vd_copy_image(FILE *fp, const char *dst_path)
{
    assert(fflush(fp) == 0 && fseek(fp, 0L, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz > 0);
    uint8_t *img = (uint8_t *)malloc((size_t)sz);
    assert(img != NULL);
    assert(fseek(fp, 0L, SEEK_SET) == 0 && fread(img, 1u, (size_t)sz, fp) == (size_t)sz);
    FILE *out = fopen(dst_path, "wb");
    assert(out != NULL);
    assert(fwrite(img, 1u, (size_t)sz, out) == (size_t)sz);
    assert(fclose(out) == 0);
    free(img);
}

static void run_exfat_dirty_img_test(const char *path)
{
    FILE *fp = fopen(path, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, 0L, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz >= 24L * 512L);
    uint32_t sectors = (uint32_t)(sz / 512L);

    vd_dev_t d = { fp, 0u, 0u, 0u, 0, -1 };
    blkdev_t dev = { vd_read, vd_write, sectors, &d };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    d.vbr_lba = vol.part_lba;

    /* A fresh volume: flag clear, nothing to do, nothing written */
    static uint8_t boot0[24u * 512u], boot1[24u * 512u];
    assert(file_read_sectors(fp, vol.part_lba, 24u, boot0) == 0);   /* main (0..11) + backup (12..23) boot region */
    assert(!vd_flag_on_disk(&d) && exfat_dirty_at_mount(&vol) == 0 && exfat_sync(&vol) == 0);
    vd_expect_boot_checksum(&d, vol.part_lba);
    vd_expect_boot_checksum(&d, vol.part_lba + 12u);
    assert(d.vbr_writes == 0u && d.other_writes == 0u);

    /* Operations that change nothing write nothing (no boot sector write for a failed lookup) */
    assert(exfat_delete_file(&vol, "/", "NOPE.BIN") != 0);
    assert(exfat_replace_file(&vol, "/", "NOPE.TMP", "NOPE.BIN") != 0);
    assert(d.vbr_writes == 0u && d.other_writes == 0u);

    /* One directory operation: set before the first change, cleared at its end */
    assert(exfat_mkdir(&vol, "record") == 0);
    assert(d.vbr_writes == 2u && d.other_writes > 0u && !vd_flag_on_disk(&d));
    uint32_t ow = d.other_writes;
    assert(exfat_mkdir(&vol, "record") == 0);                       /* exists already: no write at all */
    assert(d.vbr_writes == 2u && d.other_writes == ow);

    /* A recording session the way recorder.c runs one: create, header, blocks with a checkpoint every 8 blocks.
     * The flag goes to the card once, before the first change, and no block or checkpoint writes the boot sector. */
    exfat_writer_t w;
    uint8_t hdr[44];
    static uint8_t blk[4096];
    for (uint32_t i = 0u; i < sizeof(blk); i++) {
        blk[i] = (uint8_t)(i * 13u + 7u);
    }
    assert(exfat_create_file(&vol, "/record", "REC_0001.wav", &w) == 0);
    assert(d.vbr_writes == 3u && vd_flag_on_disk(&d));
    assert(wav_build_header(hdr, 16000u, 1u, 16u, 0u) == 0);
    assert(exfat_write(&w, hdr, 44u) == 0);
    char cut_path[512];
    snprintf(cut_path, sizeof(cut_path), "%s.cut", path);
    for (uint32_t b = 1u; b <= 48u; b++) {
        assert(exfat_write(&w, blk, sizeof(blk)) == 0);
        if ((b % 8u) == 0u) {
            /* the 44 B header moved the sector grid: the last 44 B stay buffered, b * 4096 B are on the card */
            assert(wav_build_header(hdr, 16000u, 1u, 16u, b * 4096u - 44u) == 0);
            assert(exfat_checkpoint_file(&w, hdr, 44u) == 0);
        }
        assert(vd_flag_on_disk(&d) && exfat_sync(&vol) == 1);
        if (b == 44u) {
            vd_copy_image(fp, cut_path);  /* power cut here: 4 blocks after the checkpoint of block 40 */
        }
    }
    assert(d.vbr_writes == 3u);
    /* while it is set: the boot sector differs from the fresh one in VolumeFlags only, checksum and backup intact */
    assert(file_read_sectors(fp, vol.part_lba, 24u, boot1) == 0);
    assert(boot1[106] == (boot0[106] | 0x02u) && boot1[107] == boot0[107]);
    boot1[106] = boot0[106];
    assert(memcmp(boot0, boot1, sizeof(boot0)) == 0);
    vd_expect_boot_checksum(&d, vol.part_lba);
    vd_expect_boot_checksum(&d, vol.part_lba + 12u);

    /* The clean stop: final header, close. The flag is cleared, with one boot sector write. */
    assert(wav_build_header(hdr, 16000u, 1u, 16u, 48u * 4096u) == 0);
    assert(exfat_patch_header(&w, hdr, 44u) == 0);
    assert(exfat_close_file(&w) == 0);
    assert(d.vbr_writes == 4u && !vd_flag_on_disk(&d));
    /* Before USB mass storage and before power-off (main.c): nothing left to do, and the boot region is byte for
     * byte the one mkfs wrote, so the host mounts a volume that reads "properly unmounted". */
    assert(exfat_sync(&vol) == 0 && d.vbr_writes == 4u);
    assert(file_read_sectors(fp, vol.part_lba, 24u, boot1) == 0);
    assert(memcmp(boot0, boot1, sizeof(boot0)) == 0);

    /* File data written in place changes no metadata: the boot sector is not touched */
    exfat_entry_t rec;
    assert(exfat_find_path(&vol, "/record/REC_0001.wav", &rec) == 0 && rec.size == 44u + 48u * 4096u);
    static uint8_t sec0[512];
    uint32_t got = 0u;
    assert(exfat_read_file(&vol, &rec, 0u, sec0, 512u, &got) == 0 && got == 512u);
    assert(exfat_overwrite_sector(&vol, &rec, 0u, sec0) == 0);
    assert(exfat_patch_header(&w, hdr, 44u) == 0);                  /* recorder.c patches the header after the close */
    assert(d.vbr_writes == 4u && !vd_flag_on_disk(&d));

    /* Two writers at once (a recording and an upload): the flag stays until the last one is closed */
    {
        exfat_writer_t w1, w2;
        assert(exfat_create_file(&vol, "/record", "A.BIN", &w1) == 0);
        assert(exfat_create_file(&vol, "/record", "B.BIN", &w2) == 0);
        assert(exfat_write(&w1, blk, 100u) == 0 && exfat_write(&w2, blk, 100u) == 0);
        assert(exfat_close_file(&w1) == 0);
        assert(vd_flag_on_disk(&d) && exfat_sync(&vol) == 1);
        assert(exfat_delete_file(&vol, "/record", "A.BIN") == 0);   /* a directory operation in between */
        assert(vd_flag_on_disk(&d));
        assert(exfat_abort_writer(&w2) == 0);                       /* nothing published: aborted, clusters freed */
        assert(!vd_flag_on_disk(&d) && exfat_sync(&vol) == 0);
        assert(exfat_delete_file(&vol, "/record", "B.BIN") == 0);
        assert(d.vbr_writes == 8u && !vd_flag_on_disk(&d));
    }

    /* A clear that does not reach the card is repeated by exfat_sync() */
    {
        exfat_writer_t wf;
        assert(exfat_create_file(&vol, "/record", "C.BIN", &wf) == 0);
        assert(exfat_write(&wf, blk, 100u) == 0);
        d.fail_vbr = 1;
        assert(exfat_close_file(&wf) == 0);                         /* the file is safe, the flag is still set */
        assert(vd_flag_on_disk(&d) && exfat_sync(&vol) == -1);
        d.fail_vbr = 0;
        assert(exfat_sync(&vol) == 0 && !vd_flag_on_disk(&d));
        assert(exfat_delete_file(&vol, "/record", "C.BIN") == 0);
    }

    /* A computer that was unplugged without eject leaves the flag set. This driver repairs nothing, so it must not
     * clear what it did not set: a whole session writes the boot sector zero times and the flag is still there. */
    {
        uint8_t sec[512];
        assert(file_read_sectors(fp, vol.part_lba, 1u, sec) == 0);
        sec[0x6A] |= 0x02u;
        assert(file_write_sectors(fp, vol.part_lba, 1u, sec) == 0);
        vd_dev_t hd = { fp, vol.part_lba, 0u, 0u, 0, -1 };
        blkdev_t hdev = { vd_read, vd_write, sectors, &hd };
        exfat_vol_t hvol;
        assert(exfat_mount(&hvol, &hdev) == 0);
        assert(exfat_dirty_at_mount(&hvol) == 1 && exfat_sync(&hvol) == 1);
        exfat_writer_t hw;
        assert(exfat_create_file(&hvol, "/record", "H.BIN", &hw) == 0);
        assert(exfat_write(&hw, blk, sizeof(blk)) == 0);
        assert(exfat_close_file(&hw) == 0);
        assert(exfat_delete_file(&hvol, "/record", "H.BIN") == 0);
        assert(exfat_sync(&hvol) == 1);
        assert(hd.vbr_writes == 0u && hd.other_writes > 0u && vd_flag_on_disk(&hd));
        /* a card check on the computer (fsck.exfat -p / -y, chkdsk) clears it; from the next mount on it is ours */
        sec[0x6A] &= (uint8_t)~0x02u;
        assert(file_write_sectors(fp, vol.part_lba, 1u, sec) == 0);
        assert(exfat_mount(&hvol, &hdev) == 0);
        assert(exfat_dirty_at_mount(&hvol) == 0 && exfat_sync(&hvol) == 0);
        assert(exfat_mount(&vol, &dev) == 0);
    }

    /* The power cut: block 44 of the recording, 4 blocks after the last checkpoint. The image has the flag set (the
     * truth: clusters are allocated past the published length), the next mount finds it and leaves it alone, and the
     * recording is there up to its last checkpoint (durability is unchanged). */
    {
        FILE *cf = fopen(cut_path, "r+b");
        assert(cf != NULL);
        vd_dev_t cd = { cf, vol.part_lba, 0u, 0u, 0, -1 };
        blkdev_t cdev = { vd_read, vd_write, sectors, &cd };
        exfat_vol_t cvol;
        assert(vd_flag_on_disk(&cd));
        assert(exfat_mount(&cvol, &cdev) == 0);
        assert(exfat_dirty_at_mount(&cvol) == 1 && exfat_sync(&cvol) == 1);
        exfat_entry_t ce;
        assert(exfat_find_path(&cvol, "/record/REC_0001.wav", &ce) == 0);
        assert(ce.size == 40u * 4096u);                                 /* the checkpoint of block 40 */
        static uint8_t rb[4096];
        assert(exfat_read_file(&cvol, &ce, 0u, rb, sizeof(rb), &got) == 0 && got == sizeof(rb));
        wav_info_t wi;
        assert(wav_parse_header(rb, &wi) == 0 && wi.data_bytes == 40u * 4096u - 44u);
        assert(memcmp(rb + 44u, blk, sizeof(blk) - 44u) == 0);
        exfat_writer_t cw;                                              /* the recorder goes on recording on it */
        assert(exfat_create_file(&cvol, "/record", "REC_0002.wav", &cw) == 0);
        assert(exfat_write(&cw, blk, sizeof(blk)) == 0);
        assert(exfat_close_file(&cw) == 0);
        assert(exfat_sync(&cvol) == 1 && cd.vbr_writes == 0u && vd_flag_on_disk(&cd));
        assert(fclose(cf) == 0);
    }

    /* A metadata change that fails part-way (the directory entry is gone, the free of its clusters hits a write
     * error) keeps the flag for the rest of the mount, also after later operations succeed. On a copy: the leak is
     * real, and fsck.exfat -n must stay clean on the main image. */
    {
        char fault_path[512];
        snprintf(fault_path, sizeof(fault_path), "%s.fault", path);
        exfat_writer_t pw;
        assert(exfat_create_file(&vol, "/record", "LEAK.BIN", &pw) == 0);
        for (int k = 0; k < 3; k++) {
            assert(exfat_write(&pw, blk, sizeof(blk)) == 0);
        }
        assert(exfat_close_file(&pw) == 0);
        assert(!vd_flag_on_disk(&d));
        vd_copy_image(fp, fault_path);
        assert(exfat_delete_file(&vol, "/record", "LEAK.BIN") == 0);

        FILE *ff = fopen(fault_path, "r+b");
        assert(ff != NULL);
        vd_dev_t fd = { ff, vol.part_lba, 0u, 0u, 0, -1 };
        blkdev_t fdev = { vd_read, vd_write, sectors, &fd };
        exfat_vol_t fvol;
        assert(exfat_mount(&fvol, &fdev) == 0 && exfat_dirty_at_mount(&fvol) == 0);
        fd.fail_other_after = 1;                        /* the entry-set clear passes, the next write fails */
        assert(exfat_delete_file(&fvol, "/record", "LEAK.BIN") != 0);
        fd.fail_other_after = -1;
        assert(fd.vbr_writes == 1u && vd_flag_on_disk(&fd) && exfat_sync(&fvol) == 1);
        uint32_t free_ok = 0u, free_leak = 0u;          /* the flag tells the truth: clusters without an owner */
        assert(exfat_count_free_scan(&vol, &free_ok) == 0);
        assert(exfat_count_free_scan(&fvol, &free_leak) == 0 && free_leak < free_ok);
        assert(exfat_mkdir(&fvol, "later") == 0);       /* later successes do not clear it */
        assert(fd.vbr_writes == 1u && vd_flag_on_disk(&fd) && exfat_sync(&fvol) == 1);
        assert(exfat_mount(&fvol, &fdev) == 0 && exfat_dirty_at_mount(&fvol) == 1);
        assert(fclose(ff) == 0);
    }

    /* End state of the main image: flag clear, boot region untouched; the Makefile runs fsck.exfat -n on it */
    assert(exfat_sync(&vol) == 0 && !vd_flag_on_disk(&d));
    assert(file_read_sectors(fp, vol.part_lba, 24u, boot1) == 0);
    assert(memcmp(boot0, boot1, sizeof(boot0)) == 0);
    fclose(fp);
    printf("  [PASS] exfat VolumeDirty (%s: clear after a clean session and before USB MSC, set during a recording "
           "and after a power cut, 2 boot sector writes per session, a flag found at mount is kept)\n", path);
}

/* XREC protocol session (src/xrec_proto.c) over a simulated phone link. On the device the transport is the Bluedroid
 * SPP session (bt_port/bt_xrec_bluedroid.c, tests: test-bt-xrec, test-bt-host); here each phone write is one
 * xrec_on_rx() call and each device send is appended to the phone's byte stream. The link keeps the RFCOMM credit rule
 * the protocol's back-pressure paths depend on: a send of len bytes takes ceil(len / mtu) credits and fails (-1, the
 * session retries from xrec_poll) when the phone has not granted that many. */
typedef struct {
    xrec_ctx_t *xrec;
    int         open;            /* link up: sends fail while 0 */
    uint16_t    mtu;             /* what ops.get_mtu reports */
    uint32_t    credits;         /* frames the phone still accepts */
    xrec_rtc_t  rtc;
    uint8_t     bound_key[32];
    int         bound_called;
    int         bound_fail;      /* on_bound_key reports the key write failed */
    const char *busy_name;       /* file_busy: the file being recorded */
    int         ota_called;
    int         dfu_called;
    uint8_t     exp_buf[1024];
    uint32_t    exp_len;
    int         exp_runs;
    uint32_t    last_exp_arg;
    char        log_buf[256];
    uint32_t    log_widx;
    int         log_cleared;
    uint8_t     rx_stream[4096];
    uint32_t    rx_len;
    uint32_t    rx_frames;       /* link frames the phone received */
    uint8_t     dsp_profile;
    uint8_t     mic_gain;
    uint8_t     channels;
    uint8_t     vor_enabled;
    uint32_t    fs_changes;
} sim_phone_t;

#define SIM_LINK_CREDITS 7u      /* initial credits of the RFCOMM channel (PN k = 7) */

static void phone_write(sim_phone_t *sp, const void *data, uint16_t len)
{
    (void)xrec_on_rx(sp->xrec, (const uint8_t *)data, len);
}

static void phone_cmd(sim_phone_t *sp, const char *cmd)
{
    phone_write(sp, cmd, (uint16_t)strlen(cmd));
}

/* the phone's received stream as a C string (from the last rx_len = 0) */
static const char *phone_text(sim_phone_t *sp)
{
    sp->rx_stream[sp->rx_len] = '\0';
    return (const char *)sp->rx_stream;
}

static void phone_link_up(sim_phone_t *sp, uint16_t mtu)
{
    sp->open    = 1;
    sp->mtu     = mtu;
    sp->credits = SIM_LINK_CREDITS;
}

static void phone_link_down(sim_phone_t *sp)
{
    sp->open = 0;
    xrec_on_disconnect(sp->xrec);
}

static void send_xrec_put_target(sim_phone_t *sp, uint32_t offset, const char *target,
                                 const uint8_t *chunk, uint16_t chunk_len, uint16_t crc)
{
    uint8_t pkt[96u + XREC_MAX_CHUNK];
    int hlen = snprintf((char *)pkt, sizeof(pkt), "+XREC:PUT,%u,%u,%u,%s:",
                        (unsigned)offset, (unsigned)chunk_len, (unsigned)crc, target);
    assert(hlen > 0 && hlen + chunk_len <= (int)sizeof(pkt));
    memcpy(&pkt[hlen], chunk, chunk_len);
    phone_write(sp, pkt, (uint16_t)(hlen + chunk_len));
}

static void send_xrec_put_chunk(sim_phone_t *sp, uint32_t offset, const uint8_t *chunk,
                                uint16_t chunk_len, uint16_t crc)
{
    send_xrec_put_target(sp, offset, "OTA", chunk, chunk_len, crc);
}

static int mock_xrec_send(void *user, const uint8_t *data, uint16_t len)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    if (!sp->open || (!data && len > 0u) || sp->mtu == 0u) {
        return -1;
    }
    if (len == 0u) {
        return 0;
    }
    uint32_t frames = ((uint32_t)len + sp->mtu - 1u) / sp->mtu;
    if (frames > sp->credits) {
        return -1;
    }
    sp->credits -= frames;
    sp->rx_frames += frames;
    assert(sp->rx_len + len < sizeof(sp->rx_stream));
    memcpy(&sp->rx_stream[sp->rx_len], data, len);
    sp->rx_len += len;
    return 0;
}

static uint16_t mock_xrec_get_mtu(void *user)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    return sp->mtu;
}

static void mock_xrec_get_stat(void *user, xrec_stat_t *out)
{
    (void)user;
    out->bat_pct       = 87u;
    out->voltage_mv    = 4095u;
    out->charge_status = 1u;
    out->vbus          = 1u;
    out->media_status  = 0x10u;
    out->rec_sec       = 0u;
    out->free_mb       = 30100u;
    out->total_mb      = 30500u;
}

static void mock_xrec_get_rtc(void *user, xrec_rtc_t *out)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    *out = sp->rtc;
}

static int mock_xrec_set_rtc(void *user, const xrec_rtc_t *dt)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    sp->rtc = *dt;
    return 0;
}

static void mock_xrec_entropy(void *user, uint8_t out[16])
{
    (void)user;
    for (uint32_t i = 0u; i < 16u; i++) {
        out[i] = (uint8_t)(0xA0u + i);
    }
}

static int mock_xrec_bound(void *user, const uint8_t key[32])
{
    sim_phone_t *sp = (sim_phone_t *)user;
    if (sp->bound_fail) {
        return -1;
    }
    memcpy(sp->bound_key, key, 32u);
    sp->bound_called = 1;
    return 0;
}

static int mock_xrec_file_busy(void *user, const char *name)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    return sp->busy_name != NULL && strcmp(sp->busy_name, name) == 0;
}

static void mock_xrec_on_ota(void *user)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    sp->ota_called++;
}

static int mock_xrec_exp_write(void *user, uint32_t off, const uint8_t *data, uint16_t len)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    if (off + len > sizeof(sp->exp_buf)) {
        return -1;
    }
    memcpy(&sp->exp_buf[off], data, len);
    if (off + len > sp->exp_len) {
        sp->exp_len = off + len;
    }
    return 0;
}

static int mock_xrec_exp_run(void *user, uint32_t entry_off, uint32_t arg,
                             uint32_t *rc, uint32_t *elapsed_ms,
                             uint32_t *out_len, uint32_t *log_widx)
{
    (void)entry_off;
    sim_phone_t *sp = (sim_phone_t *)user;
    sp->exp_runs++;
    sp->last_exp_arg = arg;
    const char *msg = "EXP_OK_LOG\n";
    uint32_t mlen = (uint32_t)strlen(msg);
    memcpy(sp->log_buf, msg, mlen);
    sp->log_widx = mlen;
    *rc         = arg ^ 0x55u;
    *elapsed_ms = 12u;
    *out_len    = 4u;
    *log_widx   = sp->log_widx;
    return 0;
}

static uint32_t mock_xrec_read_log(void *user, uint32_t off, uint8_t *dst,
                                   uint32_t max_len, uint32_t *out_widx)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    *out_widx = sp->log_widx;
    if (off >= sp->log_widx) {
        return 0u;
    }
    uint32_t take = sp->log_widx - off;
    if (take > max_len) {
        take = max_len;
    }
    memcpy(dst, &sp->log_buf[off], take);
    return take;
}

static void mock_xrec_reset_log(void *user)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    sp->log_widx = 0u;
    sp->log_cleared++;
}

static void mock_xrec_on_dfu(void *user)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    sp->dfu_called++;
}

static void mock_xrec_on_fs_change(void *user)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    sp->fs_changes++;
}

static int mock_xrec_audio_cfg(void *user, int set, uint8_t *dsp_profile,
                               uint8_t *gain, uint8_t *channels, uint8_t *vor)
{
    sim_phone_t *sp = (sim_phone_t *)user;
    if (set) {
        if (dsp_profile) sp->dsp_profile = *dsp_profile;
        if (gain)        sp->mic_gain    = *gain;
        if (channels)    sp->channels    = *channels;
        if (vor)         sp->vor_enabled = *vor;
    }
    if (dsp_profile) *dsp_profile = sp->dsp_profile;
    if (gain)        *gain        = sp->mic_gain;
    if (channels)    *channels    = sp->channels;
    if (vor)         *vor         = sp->vor_enabled;
    return 0;
}

typedef struct {
    uint32_t read_calls;
    int      fail_writes;
} xrec_disk_stats_t;

static int xrec_count_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    xrec_disk_stats_t *st = (xrec_disk_stats_t *)ctx;
    st->read_calls++;
    return mem_read_sectors(NULL, lba, count, buf);
}

static int xrec_count_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    xrec_disk_stats_t *st = (xrec_disk_stats_t *)ctx;
    if (st->fail_writes) {
        return -1;
    }
    return mem_write_sectors(NULL, lba, count, buf);
}

/* Review STEP10 A5: with ops.tx_free, xrec_on_rx() holds back any byte that would produce a reply (line end, PUT header
 * ':', last PUT payload byte) while less than XREC_REPLY_MAX is free, and reports how much it consumed. */
static uint32_t g_fc_room;
static char     g_fc_out[256];
static uint32_t g_fc_len;
static int      g_fc_sends;
static int fc_send(void *user, const uint8_t *data, uint16_t len)
{
    (void)user;
    if (len > g_fc_room || g_fc_len + len > sizeof(g_fc_out)) {
        return -1;
    }
    memcpy(&g_fc_out[g_fc_len], data, len);
    g_fc_len += len;
    g_fc_sends++;
    return 0;
}
static uint32_t fc_tx_free(void *user)
{
    (void)user;
    return g_fc_room;
}
static void test_xrec_flow_control(void)
{
    xrec_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.send    = fc_send;
    ops.tx_free = fc_tx_free;
    static xrec_ctx_t x;
    xrec_init(&x, NULL, &ops, NULL);

    /* two pipelined PINGs, TX full: the parser stops at the first '\r' and nothing is lost */
    const char *two = "+XREC:PING\r\n+XREC:PING\r\n";
    uint16_t n2 = (uint16_t)strlen(two);
    g_fc_room = XREC_REPLY_MAX - 1u;
    uint16_t used = xrec_on_rx(&x, (const uint8_t *)two, n2);
    assert(used == 10u && g_fc_sends == 0);
    assert(xrec_on_rx(&x, (const uint8_t *)two + used, (uint16_t)(n2 - used)) == 0u);
    g_fc_room = 4096u;
    used = (uint16_t)(used + xrec_on_rx(&x, (const uint8_t *)two + used, (uint16_t)(n2 - used)));
    assert(used == n2 && g_fc_sends == 2);
    assert(strstr(g_fc_out, "+XREC:PONG") != NULL && strstr(strstr(g_fc_out, "+XREC:PONG") + 1, "+XREC:PONG") != NULL);

    /* PUT: held at the header ':' and at the byte that completes the chunk (both send a reply) */
    g_fc_len = 0u;
    g_fc_sends = 0;
    const char *put = "+XREC:PUT,0,4,0,EXP:abcd";
    uint16_t np = (uint16_t)strlen(put);
    g_fc_room = 0u;
    used = xrec_on_rx(&x, (const uint8_t *)put, np);
    assert(used == np - 5u && put[used] == ':' && g_fc_sends == 0);
    g_fc_room = 4096u;
    used = (uint16_t)(used + xrec_on_rx(&x, (const uint8_t *)put + used, 4u));   /* ':' + "abc" */
    assert(used == np - 1u && g_fc_sends == 0);
    g_fc_room = 10u;
    assert(xrec_on_rx(&x, (const uint8_t *)put + used, 1u) == 0u && g_fc_sends == 0);
    g_fc_room = 4096u;
    assert(xrec_on_rx(&x, (const uint8_t *)put + used, 1u) == 1u && g_fc_sends == 1);
    assert(strncmp(g_fc_out, "+XREC:ERR,", 10) == 0);   /* unauthenticated PUT: LOCKED, but it was answered */

    /* no tx_free op: everything is consumed as before */
    ops.tx_free = NULL;
    xrec_init(&x, NULL, &ops, NULL);
    g_fc_room = 4096u;
    assert(xrec_on_rx(&x, (const uint8_t *)two, n2) == n2);
    printf("xrec flow control (A5): OK\n");
}

static void test_xrec_session(void)
{
    /* Prepare clean exFAT volume in g_disk with /record/REC_0001.wav + EXACT960.wav + 8 extra files */
    memset(g_disk, 0, sizeof(g_disk));
    g_disk[510] = 0x55u;
    g_disk[511] = 0xAAu;
    g_disk[0x1BEu + 4u] = 0x07u;
    put_le32(&g_disk[0x1BEu + 8u], 4u);
    put_le32(&g_disk[0x1BEu + 12u], MEM_DISK_SECTORS - 4u);

    uint8_t *vbr = &g_disk[4u * 512u];
    memcpy(&vbr[3], "EXFAT   ", 8u);
    put_le64(&vbr[0x40], 4u);
    put_le64(&vbr[0x48], MEM_DISK_SECTORS - 4u);
    put_le32(&vbr[0x50], 12u);
    put_le32(&vbr[0x54], 4u);
    put_le32(&vbr[0x58], 16u);
    put_le32(&vbr[0x5C], 64u);
    put_le32(&vbr[0x60], 2u);
    vbr[0x6C] = 9u;
    vbr[0x6D] = 0u;
    vbr[510]  = 0x55u;
    vbr[511]  = 0xAAu;

    uint8_t *fat = &g_disk[16u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    put_le32(fat + 1u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 2u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 3u * 4u, 0xFFFFFFFFu);
    uint8_t *bmp_ent = &g_disk[20u * 512u];
    bmp_ent[0] = 0x81u;
    put_le32(bmp_ent + 20u, 3u);
    put_le64(bmp_ent + 24u, 8u);
    g_disk[21u * 512u] = 0x03u;

    xrec_disk_stats_t dstats = { 0u, 0 };
    blkdev_t dev = { xrec_count_read_sectors, xrec_count_write_sectors, MEM_DISK_SECTORS, &dstats };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(exfat_mkdir(&vol, "record") == 0);

    uint8_t wav_file[1024];
    assert(wav_build_header(wav_file, 16000u, 1u, 16u, sizeof(wav_file) - 44u) == 0);
    for (uint32_t i = 44u; i < sizeof(wav_file); i++) {
        wav_file[i] = (uint8_t)((i * 41u + 3u) & 0xFFu);
    }
    exfat_writer_t w;
    assert(exfat_create_file(&vol, "/record", "REC_0001.wav", &w) == 0);
    assert(exfat_write(&w, wav_file, sizeof(wav_file)) == 0);
    assert(exfat_close_file(&w) == 0);

    uint8_t exact960[960];
    assert(wav_build_header(exact960, 16000u, 1u, 16u, sizeof(exact960) - 44u) == 0);
    for (uint32_t i = 44u; i < sizeof(exact960); i++) {
        exact960[i] = (uint8_t)((i * 59u + 13u) & 0xFFu);
    }
    exfat_set_timestamp(&vol, 0x5D738420u); /* 2026-11-19 16:33:00 */
    assert(exfat_create_file(&vol, "/record", "EXACT960.wav", &w) == 0);
    assert(exfat_write(&w, exact960, sizeof(exact960)) == 0);
    assert(exfat_close_file(&w) == 0);

    exfat_set_timestamp(&vol, 0x28210000u); /* 2000-01-01 00:00:00 (un-synced RTC) */
    for (int idx = 2; idx <= 9; idx++) {
        char fname[20];
        snprintf(fname, sizeof(fname), "REC_%04d.wav", idx);
        assert(exfat_create_file(&vol, "/record", fname, &w) == 0);
        assert(exfat_write(&w, wav_file, 64u) == 0);
        assert(exfat_close_file(&w) == 0);
    }
    /* Empty per-folder autoplay marker: hidden from LS, found case-insensitively */
    assert(exfat_create_file(&vol, "/record", ".autoplay", &w) == 0);
    assert(exfat_close_file(&w) == 0);
    /* Autoplay memory file next to it: hidden from LS as well */
    assert(apmem_save_focus(&vol, "/record", "REC_0002.wav") == 0);
    {
        exfat_entry_t ap;
        assert(exfat_find_path(&vol, "/record/.AUTOPLAY", &ap) == 0 && !ap.is_dir && ap.size == 0u);
    }

    sim_phone_t sp;
    xrec_ctx_t  xrec;
    memset(&sp, 0, sizeof(sp));
    sp.xrec        = &xrec;
    sp.rtc.year    = 2026u;
    sp.rtc.month   = 11u;
    sp.rtc.day     = 19u;
    sp.dsp_profile = 0u;
    sp.mic_gain    = 20u;
    sp.channels    = 1u;
    sp.vor_enabled = 0u;

    xrec_ops_t ops = {
        .send         = mock_xrec_send,
        .get_stat     = mock_xrec_get_stat,
        .get_rtc      = mock_xrec_get_rtc,
        .set_rtc      = mock_xrec_set_rtc,
        .get_entropy  = mock_xrec_entropy,
        .on_bound_key = mock_xrec_bound,
        .on_ota       = mock_xrec_on_ota,
        .exp_write    = mock_xrec_exp_write,
        .exp_run      = mock_xrec_exp_run,
        .read_log     = mock_xrec_read_log,
        .reset_log    = mock_xrec_reset_log,
        .on_dfu       = mock_xrec_on_dfu,
        .audio_cfg    = mock_xrec_audio_cfg,
        .get_mtu      = mock_xrec_get_mtu,
        .file_busy    = mock_xrec_file_busy,
        .on_fs_change = mock_xrec_on_fs_change,
    };
    xrec_init(&xrec, &vol, &ops, &sp);

    /* 1. Link up (RFCOMM MTU 660, as negotiated by an Android phone) */
    phone_link_up(&sp, 660u);

    /* 2. +XREC:PING, +XREC:STAT (locked), +XREC:PAIR, +XREC:CHAL -> +XREC:AUTH */
    const char *c_ping = "+XREC:PING\r";
    phone_cmd(&sp, c_ping);
    const char *c_lock = "+XREC:STAT\r";
    phone_cmd(&sp, c_lock);
    assert(strstr(phone_text(&sp), "+XREC:PONG,openfw_v5,v5,bound=0,auth=0,pair=0") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:ERR,LOCKED") != NULL);

    sp.rx_len = 0u;
    xrec_open_pairing(&xrec, "482910");
    const char *c_pair = "+XREC:PAIR,482910,000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\r";
    /* STEP10 C9: the key write fails -> ERR,SAVE, nothing installed, the window stays open for a retry */
    sp.bound_fail = 1;
    phone_cmd(&sp, c_pair);
    assert(strstr(phone_text(&sp), "+XREC:ERR,SAVE") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,PAIR") == NULL);
    assert(sp.bound_called == 0 && xrec.bound == 0u && xrec.auth == 0u);
    sp.bound_fail = 0;
    sp.rx_len = 0u;
    phone_cmd(&sp, c_pair);
    assert(sp.bound_called == 1 && strstr(phone_text(&sp), "+XREC:OK,PAIR") != NULL);

    /* A disconnect drops auth; the link comes back with fresh credits */
    phone_link_down(&sp);
    assert(xrec.auth == 0u);
    phone_link_up(&sp, 660u);

    sp.rx_len = 0u;
    phone_cmd(&sp, c_lock);
    const uint8_t unauth_bin[16] = {
        '\r', '\n', ':', 0x00u, 'X', 0xFFu, 0x01u, '\r',
        '\n', '+', 'X', 'R', 'E', 'C', ':', 0x00u
    };
    send_xrec_put_chunk(&sp, 0u, unauth_bin, 16u,
                        openfw_crc16_ccitt_false(unauth_bin, 16u));
    phone_cmd(&sp, c_ping);
    assert(strstr(phone_text(&sp), "+XREC:ERR,LOCKED") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:PONG,openfw_v5") != NULL);
    sp.credits += 2u;

    /* Authenticate using docs/XREC_PROTOCOL.md §5 HMAC vector */
    sp.rx_len = 0u;
    const char *c_chal = "+XREC:CHAL\r";
    phone_cmd(&sp, c_chal);
    assert(strstr(phone_text(&sp), "+XREC:CHAL,a0a1a2a3a4a5a6a7a8a9aaabacadaeaf") != NULL);

    sp.rx_len = 0u;
    const char *c_auth = "+XREC:AUTH,b1489727b2602a0e047cb237580a4c795aaf9023c5bc6b0b865c7fa17e0a2367\r";
    phone_cmd(&sp, c_auth);
    phone_cmd(&sp, "+XREC:RTC,2026,13,19,17,05,30,3\r");
    phone_cmd(&sp, "+XREC:RTC,2026,11,19,17,05,30,3\r+XREC:RTC\r+XREC:STAT\r");
    assert(strstr(phone_text(&sp), "+XREC:OK,AUTH") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:ERR,RTCRNG") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,RTC") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:RTC,2026-11-19 17:05:30,3") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:STAT,87,4095,1,1,16,0,30100,30500,0,0,0\r\n") != NULL); /* + rec_idx, pace_ms, rec_bytes */

    /* Replenish credits & test coalesced 10-file +XREC:LS + +XREC:DEL + path traversal block */
    sp.credits += 10u;
    sp.rx_len    = 0u;
    sp.rx_frames = 0u;
    const char *c_ls = "+XREC:LS\r";
    phone_cmd(&sp, c_ls);
    assert(sp.rx_frames <= 2u);
    assert(strstr(phone_text(&sp), "+XREC:F,1024,REC_0001.wav") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:F,960,EXACT960.wav") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:F,64,REC_0009.wav") != NULL);
    assert(strstr(phone_text(&sp), ".autoplay") == NULL);
    assert(strstr(phone_text(&sp), "+XREC:END") != NULL);

    /* +XREC:LS,T emits ISO local timestamps (and '-' for un-synced/fallback); +XREC:LS,BAD -> ERR,ARGS */
    sp.credits += 4u;
    sp.rx_len   = 0u;
    phone_cmd(&sp, "+XREC:LS,T\r");
    assert(strstr(phone_text(&sp), "+XREC:FT,1024,-,REC_0001.wav") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:FT,960,2026-11-19T16:33:00,EXACT960.wav") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:FT,64,-,REC_0002.wav") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:END") != NULL);
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:LS,BAD\r");
    assert(strstr(phone_text(&sp), "+XREC:ERR,ARGS") != NULL);

    /* +XREC:LS,T suppresses 0x5C210000 cold-boot fallback timestamp (2026-01-01 00:00:00) */
    exfat_set_timestamp(&vol, 0x5C210000u);
    assert(exfat_create_file(&vol, "/record", "COLD_BOOT.wav", &w) == 0);
    assert(exfat_write(&w, wav_file, 64u) == 0);
    assert(exfat_close_file(&w) == 0);
    sp.credits += 4u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:LS,T\r");
    assert(strstr(phone_text(&sp), "+XREC:FT,64,-,COLD_BOOT.wav") != NULL);
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:DEL,COLD_BOOT.wav\r");
    assert(strstr(phone_text(&sp), "+XREC:OK,DEL") != NULL);

    /* +XREC:DEL refuses dot-files (.autoplay) and cancels an active stalled GETS cleanly */
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:DEL,.autoplay\r");
    assert(strstr(phone_text(&sp), "+XREC:ERR,NAME") != NULL);
    {
        exfat_entry_t ap_keep;
        assert(exfat_find_path(&vol, "/record/.AUTOPLAY", &ap_keep) == 0);
    }
    assert(exfat_create_file(&vol, "/record", "DELGETS.wav", &w) == 0);
    assert(exfat_write(&w, wav_file, 256u) == 0);
    assert(exfat_close_file(&w) == 0);
    sp.credits = 1u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:GETS,0,256,64,DELGETS.wav\r");
    assert(xrec.gets_active == 1u);
    sp.credits += 4u;
    sp.rx_len = 0u;
    uint32_t fsc_before = sp.fs_changes;
    phone_cmd(&sp, "+XREC:DEL,DELGETS.wav\r");
    assert(strstr(phone_text(&sp), "+XREC:OK,DEL") != NULL);
    assert(xrec.gets_active == 0u && sp.fs_changes == fsc_before + 1u);

    /* STEP10 A1: DEL of the file being recorded is refused and the file stays */
    sp.rx_len = 0u;
    sp.busy_name = "REC_0009.wav";
    phone_cmd(&sp, "+XREC:DEL,REC_0009.wav\r");
    assert(strstr(phone_text(&sp), "+XREC:ERR,BUSY") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,DEL") == NULL);
    {
        exfat_entry_t busy_ent;
        assert(exfat_find_path(&vol, "/record/REC_0009.wav", &busy_ent) == 0 && busy_ent.size == 64u);
    }
    sp.busy_name = NULL;
    sp.credits += 2u;

    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:DEL,../evil.wav\r+XREC:GETS,0,16,16,../evil.wav\r+XREC:DEL,REC_0009.wav\r+XREC:LS\r");
    assert(strstr(phone_text(&sp), "+XREC:ERR,NAME") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,DEL") != NULL);
    assert(strstr(phone_text(&sp), "REC_0009.wav") == NULL);

    /* +XREC:LS,T preserves commas in filenames alongside timestamps */
    exfat_set_timestamp(&vol, 0x5D738420u);
    assert(exfat_create_file(&vol, "/record", "a,b.wav", &w) == 0);
    assert(exfat_write(&w, wav_file, 64u) == 0);
    assert(exfat_close_file(&w) == 0);
    sp.credits += 4u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:LS,T\r");
    assert(strstr(phone_text(&sp), "+XREC:FT,64,2026-11-19T16:33:00,a,b.wav") != NULL);
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:DEL,a,b.wav\r");
    assert(strstr(phone_text(&sp), "+XREC:OK,DEL") != NULL);

    /* 3. Single-frame +XREC:GET */
    sp.credits += 6u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:GET,0,300,REC_0001.wav\r");
    assert(sp.rx_len == 12u + 300u && memcmp(sp.rx_stream, "XREC", 4u) == 0);
    assert(memcmp(sp.rx_stream + 12u, wav_file, 300u) == 0);

    /* 4. +XREC:GETS exact-multiple EOF (0-byte XREC frame) + credit stall + xrec_poll resume */
    sp.credits = 1u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:GETS,0,1920,480,EXACT960.wav\r");
    assert(sp.rx_len == 12u + 480u); /* Stalled cleanly after 1st frame because the credits ran out */
    assert(xrec.gets_active == 1u);

    sp.credits += 4u;
    xrec_poll(&xrec);
    assert(xrec.gets_active == 0u);

    uint8_t downloaded[1024];
    uint32_t dpos = 0u, ppos = 0u, frames_seen = 0u;
    int saw_eof_zero_frame = 0;
    while (ppos + 12u <= sp.rx_len) {
        assert(memcmp(&sp.rx_stream[ppos], "XREC", 4u) == 0);
        uint32_t foff = get_le32(&sp.rx_stream[ppos + 4u]);
        uint16_t flen = (uint16_t)sp.rx_stream[ppos + 8u] | ((uint16_t)sp.rx_stream[ppos + 9u] << 8);
        uint16_t fcrc = (uint16_t)sp.rx_stream[ppos + 10u] | ((uint16_t)sp.rx_stream[ppos + 11u] << 8);
        assert(foff == dpos);
        assert(ppos + 12u + flen <= sp.rx_len);
        assert(openfw_crc16_ccitt_false(&sp.rx_stream[ppos + 12u], flen) == fcrc);
        if (flen > 0u) {
            memcpy(&downloaded[dpos], &sp.rx_stream[ppos + 12u], flen);
            dpos += flen;
        } else {
            saw_eof_zero_frame = 1;
            assert(fcrc == 0xFFFFu);
        }
        frames_seen++;
        ppos += 12u + flen;
    }
    assert(ppos == sp.rx_len && frames_seen == 3u && saw_eof_zero_frame == 1);
    assert(dpos == sizeof(exact960) && memcmp(downloaded, exact960, sizeof(exact960)) == 0);

    /* 5. +XREC:PUT (chunks 560+560+80 with bad CRC + idempotent retry) -> +XREC:OTA */
    uint8_t ota_img[1200];
    for (uint32_t i = 0u; i < (uint32_t)sizeof(ota_img); i++) {
        ota_img[i] = (uint8_t)((i * 37u) ^ 0x5Au);
    }
    ota_img[0]   = '\r';
    ota_img[1]   = '\n';
    ota_img[2]   = '\0';
    ota_img[3]   = ':';
    ota_img[560] = '\r';
    ota_img[561] = ':';

    sp.credits += 10u;
    sp.rx_len = 0u;
    uint16_t crc0 = openfw_crc16_ccitt_false(&ota_img[0], 560u);
    send_xrec_put_chunk(&sp, 0u, &ota_img[0], 560u, crc0);
    assert(strcmp(phone_text(&sp), "+XREC:OK,PUT,0,560\r\n") == 0);

    /* Bad CRC at offset 560 -> +XREC:ERR,CRC, leaving file offset at 560 */
    sp.rx_len = 0u;
    uint16_t crc1 = openfw_crc16_ccitt_false(&ota_img[560], 560u);
    send_xrec_put_chunk(&sp, 560u, &ota_img[560], 560u, (uint16_t)(crc1 ^ 0x0001u));
    assert(strcmp(phone_text(&sp), "+XREC:ERR,CRC\r\n") == 0);

    /* Retry offset 560 with good CRC, then idempotent duplicate resend of offset 560 */
    sp.rx_len = 0u;
    send_xrec_put_chunk(&sp, 560u, &ota_img[560], 560u, crc1);
    assert(strcmp(phone_text(&sp), "+XREC:OK,PUT,560,560\r\n") == 0);

    sp.rx_len = 0u;
    send_xrec_put_chunk(&sp, 560u, &ota_img[560], 560u, crc1);
    assert(strcmp(phone_text(&sp), "+XREC:OK,PUT,560,560\r\n") == 0);

    /* Final 80-byte chunk at offset 1120 + +XREC:OTA trigger */
    sp.rx_len = 0u;
    uint16_t crc2 = openfw_crc16_ccitt_false(&ota_img[1120], 80u);
    send_xrec_put_chunk(&sp, 1120u, &ota_img[1120], 80u, crc2);
    phone_cmd(&sp, "+XREC:OTA\r");
    assert(strcmp(phone_text(&sp), "+XREC:OK,PUT,1120,80\r\n+XREC:OK,OTA\r\n") == 0);
    assert(sp.ota_called == 1);

    exfat_entry_t ota_ent;
    assert(exfat_find_path(&vol, "/update.up", &ota_ent) == 0 && ota_ent.size == sizeof(ota_img));
    uint8_t ota_readback[1200];
    uint32_t ota_nread = 0u;
    assert(exfat_read_file(&vol, &ota_ent, 0u, ota_readback, sizeof(ota_readback), &ota_nread) == 0);
    assert(ota_nread == sizeof(ota_img) && memcmp(ota_readback, ota_img, sizeof(ota_img)) == 0);

    /* 6. +XREC EXP upload/run/log/clear, CAS,<filename>+PUTEND, and DFU */
    sp.credits += 10u;
    uint8_t exp_code[32];
    for (uint32_t i = 0u; i < sizeof(exp_code); i++) {
        exp_code[i] = (uint8_t)(0xE0u + i);
    }
    uint16_t exp_crc = openfw_crc16_ccitt_false(exp_code, sizeof(exp_code));
    sp.rx_len = 0u;
    send_xrec_put_target(&sp, 0u, "EXP", exp_code, sizeof(exp_code), (uint16_t)(exp_crc ^ 1u));
    assert(strcmp(phone_text(&sp), "+XREC:ERR,CRC\r\n") == 0);

    sp.rx_len = 0u;
    send_xrec_put_target(&sp, 0u, "EXP", exp_code, sizeof(exp_code), exp_crc);
    phone_cmd(&sp, "+XREC:RUN,0,123\r+XREC:LOG,0,64\r+XREC:LOG,CLEAR\r");
    assert(sp.exp_len == 32u && memcmp(sp.exp_buf, exp_code, 32u) == 0);
    assert(sp.exp_runs == 1 && sp.last_exp_arg == 123u && sp.log_cleared == 1);
    assert(strstr(phone_text(&sp), "+XREC:OK,PUT,0,32") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,RUN,46,12,4,11") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:LOG,0,11,11:EXP_OK_LOG\n") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,LOG,CLEAR") != NULL);

    uint8_t cas_data[48];
    for (uint32_t i = 0u; i < sizeof(cas_data); i++) {
        cas_data[i] = (uint8_t)(i * 7u + 1u);
    }
    uint16_t cas_crc = openfw_crc16_ccitt_false(cas_data, sizeof(cas_data));
    sp.rx_len = 0u;
    send_xrec_put_target(&sp, 0u, "CAS,demo.cwx", cas_data, sizeof(cas_data), cas_crc);
    const char *c_put_end = "+XREC:PUTEND\r";
    uint32_t fsc_cas = sp.fs_changes;
    phone_cmd(&sp, c_put_end);
    assert(strstr(phone_text(&sp), "+XREC:OK,PUT,0,48") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,PUTEND,48") != NULL);
    assert(sp.fs_changes == fsc_cas + 1u);

    sp.credits += 10u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:DSP\r+XREC:DSP=1\r+XREC:GAIN=25\r+XREC:CH=2\r+XREC:VOR=1\r+XREC:DSP=9\r+XREC:DFU\r");
    assert(strstr(phone_text(&sp), "+XREC:OK,DSP,0") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,DSP,1") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,GAIN,25") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,CH,2") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:OK,VOR,1") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:ERR,ARGS") != NULL);
    assert(sp.dsp_profile == 1u && sp.mic_gain == 25u && sp.channels == 2u && sp.vor_enabled == 1u);
    assert(strstr(phone_text(&sp), "+XREC:OK,DFU") != NULL);
    assert(sp.dfu_called == 1);

    exfat_entry_t cas_ent;
    assert(exfat_find_path(&vol, "/cassini/demo.cwx", &cas_ent) == 0 && cas_ent.size == 48u);
    uint8_t cas_rb[48];
    uint32_t cas_nread = 0u;
    assert(exfat_read_file(&vol, &cas_ent, 0u, cas_rb, sizeof(cas_rb), &cas_nread) == 0);
    assert(cas_nread == 48u && memcmp(cas_rb, cas_data, 48u) == 0);

    /* 7. Edge-case hardening tests: overflow, short/odd pair/hex, calendar RTC, bad names, overlong line */
    sp.credits += 20u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:GETS,4294967296,16,16,REC_0001.wav\r"
                   "+XREC:RTC,2026,2,29,12,0,0,0\r"
                   "+XREC:RTC,2026,4,31,12,0,0,0\r"
                   "+XREC:RTC,2024,2,29,12,0,0,3\r"
                   "+XREC:DEL,bad:name.wav\r"
                   "+XREC:DEL,trail.\r"
                   "+XREC:DEL,trail \r");
    assert(strstr(phone_text(&sp), "+XREC:ERR,ARGS\r\n") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:ERR,RTCRNG\r\n+XREC:ERR,RTCRNG\r\n+XREC:OK,RTC\r\n") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:ERR,NAME\r\n+XREC:ERR,NAME\r\n+XREC:ERR,NAME\r\n") != NULL);

    /* Short/odd PAIR & AUTH inputs (ASan checks no OOB reads past NUL) + PIN zeroed on close */
    sp.credits += 20u;
    sp.rx_len = 0u;
    xrec_open_pairing(&xrec, "123456");
    phone_cmd(&sp, "+XREC:PAIR,12\r+XREC:PAIR,123456,\r+XREC:PAIR,123456,abc\r");
    assert(strstr(phone_text(&sp), "+XREC:ERR,PIN\r\n+XREC:ERR,BADKEY\r\n+XREC:ERR,BADKEY\r\n") != NULL);
    xrec_close_pairing(&xrec);
    assert(xrec.pair_active == 0u && xrec.pair_pin[0] == '\0');

    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:CHAL\r+XREC:AUTH,abc\r+XREC:CHAL\r+XREC:AUTH,\r");
    assert(strstr(phone_text(&sp), "+XREC:ERR,AUTH\r\n") != NULL);

    /* Overlong rx_line (>= 192 chars) rejects with +XREC:ERR,LINE and recovers cleanly */
    sp.credits += 10u;
    sp.rx_len = 0u;
    char long_line[256];
    memcpy(long_line, "+XREC:PING,", 11u);
    memset(long_line + 11u, 'A', 200u);
    memcpy(long_line + 211u, ":+XREC:PUT,0,1,0,OTA:\r+XREC:PING\r", 33u);
    phone_write(&sp, long_line, 244u);
    assert(strstr(phone_text(&sp), "+XREC:ERR,LINE\r\n") != NULL);
    assert(strstr(phone_text(&sp), "+XREC:PONG,openfw_v5") != NULL);
    assert(xrec.put_active == 0u);

    /* 8. GETS busy-retry caches frame (zero extra SD reads), concurrent LS cancels GETS, PUT SDIO fail aborts */
    sp.credits = 1u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:GETS,0,1024,256,REC_0001.wav\r");
    assert(sp.rx_len == 12u + 256u && xrec.gets_active == 1u && xrec.gets_staged == 1u);

    /* Calling xrec_poll() 5 times while stalled at 0 credits must perform ZERO extra SD reads */
    uint32_t reads_while_stalled = dstats.read_calls;
    for (int retry = 0; retry < 5; retry++) {
        xrec_poll(&xrec);
    }
    assert(dstats.read_calls == reads_while_stalled);

    /* Grant 1 credit -> sends the cached 2nd frame without re-reading SD first */
    sp.credits += 1u;
    xrec_poll(&xrec);
    assert(sp.rx_len == 2u * (12u + 256u) && xrec.gets_active == 1u);
    assert(memcmp(&sp.rx_stream[12u + 256u + 12u], &wav_file[256], 256u) == 0);

    /* Concurrent LS while GETS is still active stops GETS cleanly without interleaving */
    sp.credits += 10u;
    sp.rx_len = 0u;
    phone_cmd(&sp, c_ls);
    assert(xrec.gets_active == 0u && xrec.gets_staged == 0u && xrec.ls_active == 0u);
    assert(strstr(phone_text(&sp), "+XREC:END\r\n") != NULL);
    assert(memcmp(sp.rx_stream, "+XREC:F,", 8u) == 0);

    /* PUT exfat_write() failure aborts staged upload so subsequent PUTEND fails with NOPUT */
    sp.credits += 10u;
    sp.rx_len = 0u;
    uint8_t big_chunk[600];
    memset(big_chunk, 0xABu, sizeof(big_chunk));
    uint16_t big_crc = openfw_crc16_ccitt_false(big_chunk, sizeof(big_chunk));
    send_xrec_put_target(&sp, 0u, "CAS,fail.cwx", big_chunk, sizeof(big_chunk), big_crc);
    assert(strstr(phone_text(&sp), "+XREC:OK,PUT,0,600") != NULL);
    assert(xrec.put_stream_mode == XREC_PUT_CAS);

    sp.rx_len = 0u;
    dstats.fail_writes = 1;
    send_xrec_put_target(&sp, 600u, "CAS,fail.cwx", big_chunk, sizeof(big_chunk), big_crc);
    dstats.fail_writes = 0;
    phone_cmd(&sp, c_put_end);
    assert(xrec.put_stream_mode == XREC_PUT_NONE);
    assert(strstr(phone_text(&sp), "+XREC:ERR,SDIO\r\n+XREC:ERR,NOPUT\r\n") != NULL);

    /* 9. Small MTU (48 B) after a reconnect: GETS clamps the payload to 36 B per frame without deadlock */
    phone_link_down(&sp);
    assert(xrec.auth == 0u); /* the reconnect drops auth */
    phone_link_up(&sp, 48u);

    /* Re-authenticate & stream 120 B of REC_0001.wav requesting 480 B chunks over 48 B MTU */
    sp.rx_len = 0u;
    phone_cmd(&sp, c_chal);
    phone_cmd(&sp, c_auth);
    assert(xrec.auth == 1u);

    sp.credits += 10u;
    sp.rx_len = 0u;
    phone_cmd(&sp, "+XREC:GETS,0,120,480,REC_0001.wav\r");
    assert(xrec.gets_active == 0u);
    assert(xrec.gets_chunk_max == 36u); /* 48 - 12 = 36 B payload per frame */
    uint8_t sm_dl[120];
    uint32_t sm_dpos = 0u, sm_ppos = 0u, sm_frames = 0u;
    while (sm_ppos + 12u <= sp.rx_len) {
        assert(memcmp(&sp.rx_stream[sm_ppos], "XREC", 4u) == 0);
        uint16_t flen = (uint16_t)sp.rx_stream[sm_ppos + 8u] | ((uint16_t)sp.rx_stream[sm_ppos + 9u] << 8);
        uint16_t fcrc = (uint16_t)sp.rx_stream[sm_ppos + 10u] | ((uint16_t)sp.rx_stream[sm_ppos + 11u] << 8);
        assert(flen <= 36u);
        assert(openfw_crc16_ccitt_false(&sp.rx_stream[sm_ppos + 12u], flen) == fcrc);
        memcpy(&sm_dl[sm_dpos], &sp.rx_stream[sm_ppos + 12u], flen);
        sm_dpos += flen;
        sm_ppos += 12u + flen;
        sm_frames++;
    }
    assert(sm_ppos == sp.rx_len && sm_dpos == 120u && sm_frames == 4u);
    assert(memcmp(sm_dl, wav_file, 120u) == 0);

    printf("  [PASS] xrec session (auth/LS/DEL/GET/GETS credit stall + cache/small-MTU/PUT/OTA/EXP/LOG/CAS/DFU/RTC/STAT/DSP)\n");
}

/* BT phone-mode screen pacing (src/main.c run_bt_xrec_mode, openfw_bt_ui_pace.h) */
static void test_bt_ui_pace(void)
{
    printf("Testing BT screen pacing...\n");
    /* forced: first pass / key press / prompt answer, whatever the state and clock */
    assert(bt_ui_due(1000u, 0u, 0u) && bt_ui_due(1000u, 0u, 2u) && bt_ui_due(0u, 0u, 2u));
    /* idle / connected: every 150 ms */
    assert(!bt_ui_due(1149u, 1000u, 0u) && bt_ui_due(1150u, 1000u, 0u));
    assert(!bt_ui_due(1149u, 1000u, 1u) && bt_ui_due(1150u, 1000u, 1u));
    /* transfer shown: every 500 ms, so the progress still moves twice a second */
    assert(!bt_ui_due(1150u, 1000u, 2u) && !bt_ui_due(1499u, 1000u, 2u) && bt_ui_due(1500u, 1000u, 2u));
    /* millis() wrap */
    assert(!bt_ui_due(0xF3u, 0xFFFFFF00u, 2u) && bt_ui_due(0xF4u, 0xFFFFFF00u, 2u));   /* 499 / 500 ms elapsed */
    assert(!bt_ui_due(0x55u, 0xFFFFFFC0u, 1u) && bt_ui_due(0x56u, 0xFFFFFFC0u, 1u));   /* 149 / 150 ms elapsed */
    /* render only when shown, on, and not fading out */
    assert(bt_ui_render_ok(1, 0, 0));
    assert(!bt_ui_render_ok(0, 0, 0) && !bt_ui_render_ok(1, 1, 0) && !bt_ui_render_ok(1, 0, 1));
    assert(!bt_ui_render_ok(0, 1, 1));
}

/* Regression test: SysTick key edge stamped after loop-top timestamp (key_ms > now_ms) must never underflow. */
static void test_completed_sync_idle(void)
{
    openfw_sync_idle_t idle = {0};
    uint32_t start = UINT32_MAX - 2000u;
    for (uint32_t t = 0u; t < 4000u; t += 10u) {
        assert(!openfw_sync_idle_due(&idle, start + t, 1));
    }
    assert(openfw_sync_idle_due(&idle, start + 4000u, 1));
    assert(!openfw_sync_idle_due(&idle, start + 4001u, 0));
    assert(!openfw_sync_idle_due(&idle, start + 5000u, 1));
    assert(!openfw_sync_idle_due(&idle, start + 8999u, 0));  /* transfer resumes */
    assert(!openfw_sync_idle_due(&idle, start + 9010u, 1));
    assert(!openfw_sync_idle_due(&idle, start + 13009u, 1));
    assert(openfw_sync_idle_due(&idle, start + 13010u, 1));

    /* +XREC:SYNC-capable session whose sync_seen was cleared across REC must not hit the 20 s legacy cutoff */
    assert(!openfw_bt_bg_legacy_idle_due(0, 0u, 1u, 60000u, 10000u, 20000u));
    /* Silent legacy peer (sync_seq == 0) hits the 20 s idle cutoff once !rec_active, including millis() wrap */
    assert(!openfw_bt_bg_legacy_idle_due(1, 0u, 0u, 40000u, 10000u, 20000u));
    assert(!openfw_bt_bg_legacy_idle_due(0, 1u, 0u, 40000u, 10000u, 20000u));
    assert(!openfw_bt_bg_legacy_idle_due(0, 0u, 0u, 0x00000FFFu, 0xFFFFC1E0u, 20000u)); /* 19999 ms elapsed */
    assert(openfw_bt_bg_legacy_idle_due(0, 0u, 0u, 0x00001000u, 0xFFFFC1E0u, 20000u));  /* 20000 ms elapsed */

    /* Open SPP across REC stop re-arms poke on disconnect iff no post-stop +XREC:SYNC arrived */
    assert(openfw_bt_bg_rearm_poke_on_disc(1u, 0u) == 1);
    assert(openfw_bt_bg_rearm_poke_on_disc(1u, 1u) == 0);
    assert(openfw_bt_bg_rearm_poke_on_disc(0u, 0u) == 0);

    /* Incomplete mid-file transfer detection and legacy cutoff guard */
    assert(openfw_bt_bg_xfer_incomplete(1u, 0u, 1024u, 8192u) == 1);
    assert(openfw_bt_bg_xfer_incomplete(1u, 0u, 8192u, 8192u) == 0);
    assert(openfw_bt_bg_xfer_incomplete(1u, 1u, 128u, 0u) == 1);
    assert(openfw_bt_bg_xfer_incomplete(0u, 0u, 1024u, 8192u) == 0);

    /* Interrupted GETS transfer must never hit the 20 s legacy cutoff, even across millis() wrap */
    assert(!openfw_bt_bg_legacy_idle_due_ex(0, 0u, 0u, 1u, 0x00001000u, 0xFFFFC1E0u, 20000u));
    /* Silent legacy session with no incomplete transfer stops at 20 s */
    assert(!openfw_bt_bg_legacy_idle_due_ex(0, 0u, 0u, 0u, 0x00000FFFu, 0xFFFFC1E0u, 20000u));
    assert(openfw_bt_bg_legacy_idle_due_ex(0, 0u, 0u, 0u, 0x00001000u, 0xFFFFC1E0u, 20000u));

    /* Post-disconnect poke re-arm: capped at 2 re-arms, never on bare cfg_sync_pending or after SYNC,0 */
    assert(openfw_bt_bg_should_poke_after_disc(0, 1u, 0u, 0u, 0u, 0u) == 1);
    assert(openfw_bt_bg_should_poke_after_disc(0, 0u, 1u, 0u, 0u, 0u) == 1);
    assert(openfw_bt_bg_should_poke_after_disc(0, 0u, 0u, 1u, 2u, 1u) == 1);
    assert(openfw_bt_bg_should_poke_after_disc(0, 1u, 1u, 1u, 2u, 2u) == 0);
    assert(openfw_bt_bg_should_poke_after_disc(1, 1u, 1u, 1u, 2u, 0u) == 0);
    assert(openfw_bt_bg_should_poke_after_disc(0, 0u, 0u, 0u, 0u, 0u) == 0);

    /* 3-shot poke schedule (+0.2 s, +15 s, +38 s) and one-shot timer deadlines across millis() wrap */
    assert(!openfw_bt_bg_poke_due(0u, 0u, 5000u, 1000u, 0u));
    assert(!openfw_bt_bg_poke_due(1u, 0u, 0xFFFFFFFEu, 0x00000010u, 0u));
    assert(openfw_bt_bg_poke_due(1u, 0u, 0x00000010u, 0x00000010u, 0u));
    assert(!openfw_bt_bg_poke_due(1u, 1u, 15999u, 1000u, 1000u));
    assert(openfw_bt_bg_poke_due(1u, 1u, 16000u, 1000u, 1000u));
    assert(!openfw_bt_bg_poke_due(1u, 2u, 38999u, 1000u, 16000u));
    assert(openfw_bt_bg_poke_due(1u, 2u, 39000u, 1000u, 16000u));
    assert(!openfw_bt_bg_poke_due(1u, 3u, 90000u, 1000u, 39000u));
    assert(!openfw_bt_bg_timer_due(0u, 5000u));
    assert(!openfw_bt_bg_timer_due(0x00000010u, 0xFFFFFFFEu));
    assert(openfw_bt_bg_timer_due(0x00000010u, 0x00000010u));

    /* A connected, idle headset yields to a queued phone sync after 60 s (owner test 2026-12-02: a recording played
     * on the headset was never synced while the headset stayed on). Quiet clock: (since, connected, streaming, rec,
     * has_key, key_ms, now). */
    assert(openfw_bt_hp_quiet_since(0u, 1, 0, 0, 0, 0u, 5000u) == 5000u);       /* starts at the first quiet pass */
    assert(openfw_bt_hp_quiet_since(5000u, 1, 0, 0, 0, 0u, 9000u) == 5000u);    /* and keeps running */
    assert(openfw_bt_hp_quiet_since(0u, 1, 0, 0, 0, 0u, 0u) == 1u);             /* 0 means "not running" */
    assert(openfw_bt_hp_quiet_since(5000u, 0, 0, 0, 0, 0u, 9000u) == 0u);       /* no headset: the 3 min rule's case */
    assert(openfw_bt_hp_quiet_since(5000u, 1, 1, 0, 0, 0u, 9000u) == 0u);       /* audio (or the closed player's tail) */
    assert(openfw_bt_hp_quiet_since(5000u, 1, 0, 1, 0, 0u, 9000u) == 0u);       /* recording / REC switch */
    assert(openfw_bt_hp_quiet_since(5000u, 1, 0, 0, 1, 4000u, 9000u) == 5000u); /* an older key changes nothing */
    assert(openfw_bt_hp_quiet_since(5000u, 1, 0, 0, 1, 8000u, 9000u) == 8000u); /* BACK out of the player, browsing */
    assert(openfw_bt_hp_quiet_since(0xFFFFFF00u, 1, 0, 0, 1, 0x00000010u, 0x20u) == 0x10u);   /* across the wrap */
    assert(!openfw_bt_hp_yield_due(1, 0u, 500000u));                            /* clock not running */
    assert(!openfw_bt_hp_yield_due(0, 5000u, 500000u));                         /* nothing queued: the headset stays */
    assert(!openfw_bt_hp_yield_due(1, 5000u, 5000u + OPENFW_BT_HP_YIELD_QUIET_MS - 1u));
    assert(openfw_bt_hp_yield_due(1, 5000u, 5000u + OPENFW_BT_HP_YIELD_QUIET_MS));
    assert(!openfw_bt_hp_yield_due(1, 0xFFFFFF00u, 0x00000010u));               /* wrap: 272 ms, not 4e9 */
    assert(openfw_bt_hp_yield_due(1, 0xFFFFFF00u, 0xFFFFFF00u + OPENFW_BT_HP_YIELD_QUIET_MS));
    /* ...and with a memory of the outcome: the phone answered last time (0) -> released after the quiet minute; the
     * last round did not reach it -> not again until the failed-sync interval (slow retry: 5 / 20 min) has passed */
    assert(openfw_bt_hp_yield_allowed(0u, 1200000u, 5000u));                    /* phone reached / new recording */
    assert(!openfw_bt_hp_yield_allowed(100000u, 1200000u, 160000u));            /* a listening break 1 min later */
    assert(!openfw_bt_hp_yield_allowed(100000u, 1200000u, 100000u + 1199999u));
    assert(openfw_bt_hp_yield_allowed(100000u, 1200000u, 100000u + 1200000u));  /* one release per interval */
    assert(openfw_bt_hp_yield_allowed(100000u, 300000u, 400000u));              /* on external power: 5 min */
    assert(!openfw_bt_hp_yield_allowed(0xFFFFFF00u, 300000u, 0x00000100u));    /* wrap: 512 ms, not 4e9 */
    assert(openfw_bt_hp_yield_allowed(0xFFFFFF00u, 300000u, 0xFFFFFF00u + 300000u));

    /* Slow retry: armed only when the sync is idle with nothing armed and a saved recording still waits */
    assert(openfw_bt_bg_slow_retry_due(0u, 0, 0, 1u, 0u, 0u) == 1);
    assert(openfw_bt_bg_slow_retry_due(0u, 0, 0, 0u, 0u, 0u) == 0);   /* the phone acknowledged everything */
    assert(openfw_bt_bg_slow_retry_due(1u, 0, 0, 1u, 0u, 0u) == 0);   /* a start is already requested */
    assert(openfw_bt_bg_slow_retry_due(0u, 1, 0, 1u, 0u, 0u) == 0);   /* a retry is already armed */
    assert(openfw_bt_bg_slow_retry_due(0u, 0, 1, 1u, 0u, 0u) == 0);   /* recording: its own range probes */
    assert(openfw_bt_bg_slow_retry_due(0u, 0, 0, 1u, 1u, 0u) == 0);   /* no paired phone / the peer left by itself */
    assert(openfw_bt_bg_slow_retry_due(0u, 0, 0, 1u, 0u, 1u) == 0);   /* power-off waits for the sync to end */
}

static void test_auto_poweroff_policy(void)
{
    printf("Testing auto power-off wrap-safe idle policy...\n");

    /* 1. key_ms newer than now_ms (SysTick preempted loop before auto_poweroff_poll): clamps to 0, never shuts off */
    assert(openfw_idle_elapsed_ms(10000u, 9000u, 1, 10001u) == 0u);
    assert(openfw_idle_elapsed_ms(10000u, 9000u, 1, 10025u) == 0u);
    assert(openfw_idle_elapsed_ms(10000u, 9000u, 1, 15000u) == 0u);
    assert(openfw_auto_poweroff_due(300000u, 10000u, 9000u, 1, 10001u) == 0);
    assert(openfw_auto_poweroff_due(120000u, 10000u, 9000u, 1, 10500u) == 0);

    /* 2. last_activity_ms newer than now_ms (e.g. RTOS/wake update): clamps to 0 */
    assert(openfw_idle_elapsed_ms(10000u, 10005u, 0, 0u) == 0u);
    assert(openfw_auto_poweroff_due(300000u, 10000u, 10005u, 0, 0u) == 0);

    /* 3. Genuine timeout without newer key edge */
    assert(openfw_idle_elapsed_ms(309999u, 10000u, 1, 5000u) == 299999u);
    assert(openfw_auto_poweroff_due(300000u, 309999u, 10000u, 1, 5000u) == 0);
    assert(openfw_idle_elapsed_ms(310000u, 10000u, 1, 5000u) == 300000u);
    assert(openfw_auto_poweroff_due(300000u, 310000u, 10000u, 1, 5000u) == 1);

    /* 4. 32-bit millis() wraparound (0xFFFFFFFF -> 0x00000000) */
    assert(openfw_idle_elapsed_ms(0xFFFFFFFEu, 0xFFFFF000u, 1, 0x00000003u) == 0u);
    assert(openfw_auto_poweroff_due(300000u, 0xFFFFFFFEu, 0xFFFFF000u, 1, 0x00000003u) == 0);
    assert(openfw_auto_poweroff_due(300000u, 0xFFFFFF00u + 299999u, 0xFFFFFF00u, 0, 0u) == 0);
    assert(openfw_auto_poweroff_due(300000u, 0xFFFFFF00u + 300000u, 0xFFFFFF00u, 0, 0u) == 1);

    /* 5. limit_ms == 0 ("Off") never fires regardless of idle elapsed time */
    assert(openfw_auto_poweroff_due(0u, 9000000u, 0u, 0, 0u) == 0);
}

static void test_xrec_z(void)
{
    printf("Testing XREZ v1 lossless compression & framing...\n");
    uint8_t raw[XREC_Z_MAX_BLOCK];
    uint8_t wire[XREC_Z_MAX_BLOCK];
    uint8_t dec[XREC_Z_MAX_BLOCK];
    uint8_t kh = 0u, param = 99u;

    /* 1. Mono & stereo constant blocks -> KIND_CONST (2 bytes) */
    for (uint32_t i = 0u; i < XREC_Z_MAX_BLOCK; i += 2u) {
        put_le16(&raw[i], 0xF321u);
    }
    uint16_t wl = xrec_z_encode(raw, XREC_Z_MAX_BLOCK, 1u, wire, &kh, &param);
    assert(wl == 2u && kh == XREC_Z_KIND_CONST && param == 0u);
    assert(xrec_z_decode(wire, wl, XREC_Z_MAX_BLOCK, kh, param, dec) == 0);
    assert(memcmp(raw, dec, XREC_Z_MAX_BLOCK) == 0);

    memset(raw, 0, sizeof(raw));
    wl = xrec_z_encode(raw, XREC_Z_MAX_BLOCK, 2u, wire, &kh, &param);
    assert(wl == 2u && kh == XREC_Z_KIND_CONST && param == 0u);
    assert(xrec_z_decode(wire, wl, XREC_Z_MAX_BLOCK, kh, param, dec) == 0);
    assert(memcmp(raw, dec, XREC_Z_MAX_BLOCK) == 0);

    /* 2. Smooth mono PCM (512 samples) + stereo PCM (256 frames) -> KIND_RICE strict shrink & exact bit recovery */
    for (uint32_t i = 0u; i < 512u; i++) {
        int32_t v = 12000 * (int32_t)((i % 64u) < 32u ? (int32_t)(i % 32u) - 16 : 16 - (int32_t)(i % 32u)) / 16;
        put_le16(&raw[i * 2u], (uint16_t)(int16_t)v);
    }
    wl = xrec_z_encode(raw, 1024u, 1u, wire, &kh, &param);
    assert(wl < 512u && XREC_Z_HDR_KIND(kh) == XREC_Z_KIND_RICE && XREC_Z_HDR_CH(kh) == 1u && param == 0u);
    assert(xrec_z_decode(wire, wl, 1024u, kh, param, dec) == 0);
    assert(memcmp(raw, dec, 1024u) == 0);

    for (uint32_t i = 0u; i < 256u; i++) {
        int16_t l = (int16_t)(500 + (int32_t)i * 7);
        int16_t r = (int16_t)(-300 - (int32_t)i * 5);
        put_le16(&raw[i * 4u], (uint16_t)l);
        put_le16(&raw[i * 4u + 2u], (uint16_t)r);
    }
    wl = xrec_z_encode(raw, 1024u, 2u, wire, &kh, &param);
    assert(wl < 512u && XREC_Z_HDR_KIND(kh) == XREC_Z_KIND_RICE && XREC_Z_HDR_CH(kh) == 2u);
    assert(xrec_z_decode(wire, wl, 1024u, kh, param, dec) == 0);
    assert(memcmp(raw, dec, 1024u) == 0);

    /* 3. Extreme rail-to-rail spikes triggering ZigZag16 wrap + q>=15 escapes + k=15 raw partition */
    for (uint32_t i = 0u; i < 512u; i++) {
        int16_t v = (i == 200u) ? (int16_t)-32768 : (i == 201u) ? (int16_t)32767 : (int16_t)(i & 15u);
        put_le16(&raw[i * 2u], (uint16_t)v);
    }
    wl = xrec_z_encode(raw, 1024u, 1u, wire, &kh, &param);
    assert(wl < 1024u);
    assert(xrec_z_decode(wire, wl, 1024u, kh, param, dec) == 0);
    assert(memcmp(raw, dec, 1024u) == 0);

    /* 4. Incompressible random PCM + raw non-PCM never expand (fall back to KIND_RAW) */
    uint32_t rng = 0x12345678u;
    for (uint32_t i = 0u; i < 1024u; i++) {
        rng = rng * 1664525u + 1013904223u;
        raw[i] = (uint8_t)(rng >> 24);
    }
    wl = xrec_z_encode(raw, 1024u, 1u, wire, &kh, &param);
    assert(wl == 1024u && kh == XREC_Z_KIND_RAW && param == 0u);
    assert(xrec_z_decode(wire, wl, 1024u, kh, param, dec) == 0 && memcmp(raw, dec, 1024u) == 0);

    wl = xrec_z_encode(raw, 15u, 1u, wire, &kh, &param); /* odd byte length */
    assert(wl == 15u && kh == XREC_Z_KIND_RAW);
    wl = xrec_z_encode(raw, 512u, 0u, wire, &kh, &param); /* pcm_channels = 0 */
    assert(wl == 512u && kh == XREC_Z_KIND_RAW);

    /* 5. Decode rejects bad param, reserved kind_hdr bits, truncation, trailing bytes, non-zero pad bits */
    for (uint32_t i = 0u; i < 512u; i++) {
        put_le16(&raw[i * 2u], (uint16_t)(int16_t)(i * 3u));
    }
    wl = xrec_z_encode(raw, 1024u, 1u, wire, &kh, &param);
    assert(XREC_Z_HDR_KIND(kh) == XREC_Z_KIND_RICE);
    assert(xrec_z_decode(wire, wl, 1024u, kh, 1u, dec) == -1);
    assert(xrec_z_decode(wire, wl, 1024u, (uint8_t)(kh | 0x80u), 0u, dec) == -1);
    assert(xrec_z_decode(wire, wl, 1024u, (uint8_t)(kh | 0x10u), 0u, dec) == -1);
    assert(xrec_z_decode(wire, (uint16_t)(wl - 1u), 1024u, kh, 0u, dec) == -1);
    assert(xrec_z_decode(wire, (uint16_t)(wl + 1u), 1024u, kh, 0u, dec) == -1);
    assert(xrec_z_decode(NULL, 0u, 0u, XREC_Z_KIND_END, 0u, NULL) == 0);

    /* 6. XREZ frame pack verifies wire_crc16 across [6..20+wire_len) */
    uint8_t frame[XREC_Z_HEADER_BYTES + XREC_Z_MAX_BLOCK];
    memcpy(&frame[XREC_Z_HEADER_BYTES], wire, wl);
    uint16_t flen = xrec_z_pack_frame(frame, 42u, 0x12345678u, 1024u, wl, kh, 0u,
                                      openfw_crc16_ccitt_false(raw, 1024u));
    assert(flen == XREC_Z_HEADER_BYTES + wl);
    assert(memcmp(frame, "XREZ", 4u) == 0);
    uint16_t wcrc = (uint16_t)frame[4] | ((uint16_t)frame[5] << 8);
    assert(wcrc == openfw_crc16_ccitt_false(&frame[6], 14u + wl));
}

static void test_browse_filter(void)
{
    assert(openfw_browse_eq_ci("DBROOT", "dbroot") == 1);
    assert(openfw_browse_eq_ci("audiobooks", "AUDIOBOOKS") == 1);
    assert(openfw_browse_eq_ci("book", "books") == 0);
    assert(openfw_browse_starts_with_ci("/audiobooks/Book1", "/audiobooks") == 1);
    assert(openfw_browse_starts_with_ci("/AUDIOBOOKS", "/audiobooks") == 1);
    assert(openfw_browse_starts_with_ci("/audiobooks2", "/audiobooks") == 0);
    assert(openfw_browse_ends_with_ci("CH01.WAV", ".wav") == 1);
    assert(openfw_browse_ends_with_ci("notes.txt", ".wav") == 0);

    char joined[16];
    assert(openfw_browse_join_path(joined, (int)sizeof(joined), "/", "audiobooks") == 1);
    assert(strcmp(joined, "/audiobooks") == 0);
    assert(openfw_browse_join_path(joined, (int)sizeof(joined), "/audiobooks", "long_book_name") == 0);

    assert(openfw_is_ignored_dir_name("DBROOT") == 1);
    assert(openfw_is_ignored_dir_name("dbroot") == 1);
    assert(openfw_is_ignored_dir_name("LOST.DIR") == 1);
    assert(openfw_is_ignored_dir_name("System Volume Information") == 1);
    assert(openfw_is_ignored_dir_name("$RECYCLE.BIN") == 1);
    assert(openfw_is_ignored_dir_name(".Trash-1000") == 1);
    assert(openfw_is_ignored_dir_name("Jekyll_Hyde") == 0);

    exfat_entry_t wav_ok = { .is_dir = 0u };
    snprintf(wav_ok.name, sizeof(wav_ok.name), "%s", "JH_01.wav");
    assert(openfw_is_listable_wav_entry(&wav_ok) == 1);
    exfat_entry_t wav_dot = { .is_dir = 0u };
    snprintf(wav_dot.name, sizeof(wav_dot.name), "%s", "._JH_01.wav");
    assert(openfw_is_listable_wav_entry(&wav_dot) == 0);

    /* Synthetic exFAT image: LBA 4 = VBR, LBA 16..19 = FAT, LBA 20.. = Cluster 2.. */
    memset(g_disk, 0, sizeof(g_disk));
    g_disk[510] = 0x55u;
    g_disk[511] = 0xAAu;
    g_disk[0x1BEu + 4u] = 0x07u;
    put_le32(&g_disk[0x1BEu + 8u], 4u);
    put_le32(&g_disk[0x1BEu + 12u], MEM_DISK_SECTORS - 4u);

    uint8_t *vbr = &g_disk[4u * 512u];
    memcpy(&vbr[3], "EXFAT   ", 8u);
    put_le64(&vbr[0x40], 4u);
    put_le64(&vbr[0x48], MEM_DISK_SECTORS - 4u);
    put_le32(&vbr[0x50], 12u); /* FatOffset -> LBA 16 */
    put_le32(&vbr[0x54], 4u);  /* FatLength */
    put_le32(&vbr[0x58], 16u); /* ClusterHeapOffset -> LBA 20 */
    put_le32(&vbr[0x5C], 64u); /* ClusterCount */
    put_le32(&vbr[0x60], 2u);  /* RootDirCluster = Cluster 2 */
    vbr[0x6C] = 9u;            /* 512 B/sector */
    vbr[0x6D] = 0u;            /* 1 sector/cluster */
    vbr[510]  = 0x55u;
    vbr[511]  = 0xAAu;

    uint8_t *fat = &g_disk[16u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    for (uint32_t c = 1u; c < 32u; c++) {
        put_le32(fat + c * 4u, 0xFFFFFFFFu);
    }

    /* Cluster 2 (LBA 20): root directory */
    write_exfat_entry_set(&g_disk[(20u + 0u) * 512u + 0u * 96u], "DBROOT",     EXFAT_ATTR_DIR, 1u, 3u, 512u);
    write_exfat_entry_set(&g_disk[(20u + 0u) * 512u + 1u * 96u], "audiobooks", EXFAT_ATTR_DIR, 1u, 5u, 512u);
    write_exfat_entry_set(&g_disk[(20u + 0u) * 512u + 2u * 96u], "LOST.DIR",   EXFAT_ATTR_DIR, 1u, 12u, 512u);

    /* Cluster 3 (LBA 21): /DBROOT -> db_wave.db + empty /DBROOT/ebook/ (Cluster 4 zeroed) */
    write_exfat_entry_set(&g_disk[(20u + 1u) * 512u + 0u * 96u], "db_wave.db", 0x0020u,        1u, 30u, 128u);
    write_exfat_entry_set(&g_disk[(20u + 1u) * 512u + 1u * 96u], "ebook",      EXFAT_ATTR_DIR, 1u, 4u, 512u);

    /* Cluster 5 (LBA 23): /audiobooks */
    write_exfat_entry_set(&g_disk[(20u + 3u) * 512u + 0u * 96u], "Notes_Only",  EXFAT_ATTR_DIR, 1u, 6u, 512u);
    write_exfat_entry_set(&g_disk[(20u + 3u) * 512u + 1u * 96u], "Jekyll_Hyde", EXFAT_ATTR_DIR, 1u, 8u, 512u);
    write_exfat_entry_set(&g_disk[(20u + 3u) * 512u + 2u * 96u], "Series",      EXFAT_ATTR_DIR, 1u, 9u, 512u);
    write_exfat_entry_set(&g_disk[(20u + 3u) * 512u + 3u * 96u], "LOST.DIR",    EXFAT_ATTR_DIR, 1u, 12u, 512u);
    write_exfat_entry_set(&g_disk[(20u + 3u) * 512u + 4u * 96u], ".hidden_dir", EXFAT_ATTR_DIR, 1u, 11u, 512u);

    /* Cluster 6 (LBA 24): /audiobooks/Notes_Only -> readme.txt + empty_sub (Cluster 7 zeroed) */
    write_exfat_entry_set(&g_disk[(20u + 4u) * 512u + 0u * 96u], "readme.txt", 0x0020u,        1u, 30u, 64u);
    write_exfat_entry_set(&g_disk[(20u + 4u) * 512u + 1u * 96u], "empty_sub",  EXFAT_ATTR_DIR, 1u, 7u, 512u);

    /* Cluster 8 (LBA 26): /audiobooks/Jekyll_Hyde -> .autoplay + ._JH_01.wav + JH_01.wav + JH_02.wav */
    write_exfat_entry_set(&g_disk[(20u + 6u) * 512u + 0u * 96u], ".autoplay",   0x0020u, 1u, 30u, 0u);
    write_exfat_entry_set(&g_disk[(20u + 6u) * 512u + 1u * 96u], "._JH_01.wav", 0x0020u, 1u, 30u, 4096u);
    write_exfat_entry_set(&g_disk[(20u + 6u) * 512u + 2u * 96u], "JH_01.wav",   0x0020u, 1u, 30u, 1024u);
    write_exfat_entry_set(&g_disk[(20u + 6u) * 512u + 3u * 96u], "JH_02.wav",   0x0020u, 1u, 30u, 1024u);

    /* Cluster 9 (LBA 27): /audiobooks/Series -> Book1 (Cluster 10) -> Ch01.wav */
    write_exfat_entry_set(&g_disk[(20u + 7u) * 512u + 0u * 96u], "Book1",    EXFAT_ATTR_DIR, 1u, 10u, 512u);
    write_exfat_entry_set(&g_disk[(20u + 8u) * 512u + 0u * 96u], "Ch01.wav", 0x0020u,        1u, 30u, 1024u);

    /* Cluster 11 (LBA 29): .hidden_dir contains Secret.wav (must remain hidden) */
    write_exfat_entry_set(&g_disk[(20u + 9u) * 512u + 0u * 96u], "Secret.wav", 0x0020u, 1u, 30u, 512u);

    /* Cluster 12 (LBA 30): LOST.DIR contains FOUND.WAV (must remain ignored) */
    write_exfat_entry_set(&g_disk[(20u + 10u) * 512u + 0u * 96u], "FOUND.WAV", 0x0020u, 1u, 30u, 512u);

    blkdev_t dev = { mem_read_sectors, NULL, MEM_DISK_SECTORS, NULL };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    exfat_entry_t ent;
    uint32_t direct_wavs = 99u;

    assert(exfat_find_path(&vol, "/DBROOT", &ent) == 0);
    assert(openfw_is_ignored_dir_name(ent.name) == 1);
    assert(openfw_dir_inspect_wavs(&vol, &ent, "/DBROOT", 56, NULL, &direct_wavs) == 0);
    assert(direct_wavs == 0u);

    assert(exfat_find_path(&vol, "/audiobooks/Notes_Only", &ent) == 0);
    assert(openfw_dir_inspect_wavs(&vol, &ent, "/audiobooks/Notes_Only", 56, NULL, &direct_wavs) == 0);
    assert(direct_wavs == 0u);

    assert(exfat_find_path(&vol, "/audiobooks/Jekyll_Hyde", &ent) == 0);
    assert(openfw_dir_inspect_wavs(&vol, &ent, "/audiobooks/Jekyll_Hyde", 56, NULL, &direct_wavs) == 1);
    assert(direct_wavs == 2u);

    assert(exfat_find_path(&vol, "/audiobooks/Series", &ent) == 0);
    assert(openfw_dir_inspect_wavs(&vol, &ent, "/audiobooks/Series", 56, NULL, &direct_wavs) == 1);
    assert(direct_wavs == 0u);
    assert(openfw_dir_inspect_wavs(&vol, &ent, "/audiobooks/Series", 20, NULL, &direct_wavs) == 0);

    assert(openfw_count_media_root_wavs(&vol, "/audiobooks", 56, 96u, NULL) == 2u);
    assert(openfw_count_media_root_wavs(&vol, "/music", 56, 96u, NULL) == 0u);

    printf("  [PASS] browse_filter (ignored dirs, nested empty, Jekyll_Hyde, transitive Series)\n");
}

static int test_m2_book_sum_cb(const exfat_vol_t *vol, const char *dir,
                               uint16_t *tot, uint16_t *done, uint16_t *cur)
{
    apmem_book_summary_t s;
    if (apmem_load_book_summary((exfat_vol_t *)vol, dir, &s) != 0) return -1;
    if (tot)  *tot  = s.total_chapters;
    if (done) *done = s.done_chapters;
    if (cur)  *cur  = s.cur_chapter_1based;
    return 0;
}

static void test_m2_structs_and_entry_dir(void)
{
    _Static_assert(sizeof(openfw_wav_loc_t) == 12u, "wav_loc_t must be 12 bytes");
    _Static_assert(sizeof(ui_file_entry_t) <= 88u, "ui_file_entry_t must be <= 88 bytes");
    _Static_assert(sizeof(music_shuffle_t) == 12u, "music_shuffle_t must be 12 bytes");
    _Static_assert(OPENFW_MENU_MAX_FILES == 160, "MENU_MAX_FILES must be 160");
    _Static_assert(OPENFW_MENU_DIR_CAP == 160, "MENU_DIR_CAP must be 160");

    /* wav_loc_t 12 B pack/unpack + overflow/flag guards */
    exfat_entry_t ok_e = { .size = 0x7FFFFFFFULL, .valid_data_len = 0x12345678ULL,
                           .first_cluster = 0x3FFFFFFFu, .no_fat_chain = 1u };
    assert(openfw_wav_loc_can_pack(&ok_e) == 1);
    openfw_wav_loc_t wl;
    openfw_wav_loc_pack(&wl, &ok_e);
    exfat_entry_t out_e = {0};
    openfw_wav_loc_to_exfat(&wl, &out_e);
    assert(out_e.size == 0x7FFFFFFFULL && out_e.valid_data_len == 0x12345678ULL);
    assert(out_e.first_cluster == 0x3FFFFFFFu && out_e.no_fat_chain == 1u);

    exfat_entry_t big_e = { .size = 0x100000000ULL, .first_cluster = 5u };
    assert(openfw_wav_loc_can_pack(&big_e) == 0);
    exfat_entry_t hi_cls_e = { .size = 1024u, .first_cluster = 0x80000005u };
    assert(openfw_wav_loc_can_pack(&hi_cls_e) == 0);

    /* O(1) entry_dir reconstruction */
    ui_file_entry_t ents[6];
    memset(ents, 0, sizeof(ents));
    strcpy(ents[0].filename, "Shuffle all");
    ents[0].mark = UI_MARK_SHUFFLE;
    ents[0].parent_hdr_idx = 0xFFu;

    strcpy(ents[1].filename, "Demo_Artist");
    ents[1].is_header = 1u;
    ents[1].parent_hdr_idx = 0xFFu;

    strcpy(ents[2].filename, "Sample_Album");
    ents[2].is_dir = 1u;
    ents[2].parent_hdr_idx = 1u;

    strcpy(ents[3].filename, "Other");
    ents[3].is_header = 1u;
    ents[3].parent_hdr_idx = 0xFFu;

    strcpy(ents[4].filename, "Singles");
    ents[4].is_dir = 1u;
    ents[4].parent_hdr_idx = 0xFFu;

    strcpy(ents[5].filename, "Loose tracks");
    ents[5].is_dir = 1u;
    ents[5].loose_root = 1u;
    ents[5].parent_hdr_idx = 0xFFu;

    char d[OPENFW_MENU_DIR_CAP];
    openfw_entry_dir(ents, 6, "/music", "/music", 0, d, (int)sizeof(d));
    assert(strcmp(d, "") == 0);
    openfw_entry_dir(ents, 6, "/music", "/music", 1, d, (int)sizeof(d));
    assert(strcmp(d, "") == 0);
    openfw_entry_dir(ents, 6, "/music", "/music", 2, d, (int)sizeof(d));
    assert(strcmp(d, "/music/Demo_Artist/Sample_Album") == 0);
    openfw_entry_dir(ents, 6, "/music", "/music", 4, d, (int)sizeof(d));
    assert(strcmp(d, "/music/Singles") == 0);
    openfw_entry_dir(ents, 6, "/music", "/music", 5, d, (int)sizeof(d));
    assert(strcmp(d, "/music") == 0);

    /* Books root loose .wav under Other */
    ui_file_entry_t bents[2];
    memset(bents, 0, sizeof(bents));
    strcpy(bents[0].filename, "Other"); bents[0].is_header = 1u; bents[0].parent_hdr_idx = 0xFFu;
    strcpy(bents[1].filename, "Short_Story.wav"); bents[1].loose_root = 1u; bents[1].parent_hdr_idx = 0xFFu;
    openfw_entry_dir(bents, 2, "/audiobooks", "/audiobooks", 1, d, (int)sizeof(d));
    assert(strcmp(d, "/audiobooks") == 0);

    /* Files root (/record vs /record-ns) & inside album */
    ui_file_entry_t fents[2];
    memset(fents, 0, sizeof(fents));
    strcpy(fents[0].filename, "REC_0001.wav"); fents[0].in_record_dir = 1u;
    strcpy(fents[1].filename, "EXT_0001.wav"); fents[1].in_record_dir = 0u;
    openfw_entry_dir(fents, 2, "", "", 0, d, (int)sizeof(d));
    assert(strcmp(d, "/record") == 0);
    openfw_entry_dir(fents, 2, "", "", 1, d, (int)sizeof(d));
    assert(strcmp(d, "/record-ns") == 0);
    openfw_entry_dir(fents, 2, "/music/Demo_Artist/Sample_Album", "/music", 0, d, (int)sizeof(d));
    assert(strcmp(d, "/music/Demo_Artist/Sample_Album") == 0);

    /* Aliasing safety: out == browse_dir and out == browse_root */
    char alias[OPENFW_MENU_DIR_CAP];
    strcpy(alias, "/music");
    openfw_entry_dir(ents, 6, alias, "/music", 2, alias, (int)sizeof(alias));
    assert(strcmp(alias, "/music/Demo_Artist/Sample_Album") == 0);
    strcpy(alias, "/music");
    openfw_entry_dir(ents, 6, alias, "/music", 4, alias, (int)sizeof(alias));
    assert(strcmp(alias, "/music/Singles") == 0);
    strcpy(alias, "/music");
    openfw_entry_dir(ents, 6, alias, "/music", 5, alias, (int)sizeof(alias));
    assert(strcmp(alias, "/music") == 0);
    alias[0] = '\0';
    openfw_entry_dir(fents, 2, alias, "", 0, alias, (int)sizeof(alias));
    assert(strcmp(alias, "/record") == 0);
    alias[0] = '\0';
    openfw_entry_dir(fents, 2, alias, "", 1, alias, (int)sizeof(alias));
    assert(strcmp(alias, "/record-ns") == 0);
    char alias_root[OPENFW_MENU_DIR_CAP];
    strcpy(alias_root, "/music");
    openfw_entry_dir(ents, 6, "/music", alias_root, 2, alias_root, (int)sizeof(alias_root));
    assert(strcmp(alias_root, "/music/Demo_Artist/Sample_Album") == 0);

    /* ui_home_build_tiles sd_ok guard (4-tile no-SD state) */
    ui_model_t um;
    memset(&um, 0, sizeof(um));
    um.books_count = 5u;
    um.music_count = 5u;
    uint8_t tiles[UI_HOME_MAX_TILES];
    um.sd_ok = 0;
    assert(ui_home_build_tiles(&um, tiles) == 4u);
    assert(tiles[0] == UI_HOME_TILE_LAST && tiles[1] == UI_HOME_TILE_FILES &&
           tiles[2] == UI_HOME_TILE_SETUP && tiles[3] == UI_HOME_TILE_SYNC);
    um.sd_ok = 1;
    assert(ui_home_build_tiles(&um, tiles) == 6u);

    printf("  [PASS] M2 structs, wav_loc_t 12 B, O(1) entry_dir, no-SD 4-tile guard\n");
}

static void test_m2_natcmp_title_strip_and_utf8(void)
{
    /* Natural numeric sort */
    assert(openfw_str_natcmp_ci("2.wav", "10.wav") < 0);
    assert(openfw_str_natcmp_ci("ch02.wav", "ch10.wav") < 0);
    assert(openfw_str_natcmp_ci("Track 9", "Track 10") < 0);
    assert(openfw_str_natcmp_ci("999999999999999999999", "1000000000000000000000") < 0);
    assert(openfw_str_natcmp_ci("a", "B") < 0);
    int zcmp = openfw_str_natcmp_ci("01", "1");
    assert(zcmp != 0 && openfw_str_natcmp_ci("1", "01") == -zcmp);

    /* UTF-8 codepoint-boundary truncation */
    char buf[16];
    openfw_utf8_copy_clean(buf, 6, "\xC4\x8C" "apek_\xC5\xBDlut\xC3\xBD", -1);
    /* "Čapek Žlutý" -> Č(2) a(1) p(1) e(1) = 5 bytes fits in cap=6; must not split Ž */
    assert(strcmp(buf, "\xC4\x8C" "ape") == 0);
    openfw_utf8_copy_clean(buf, 7, "ab_\xF0\x9F\x98\x80_end", -1);
    /* "ab " (3 B) + emoji (4 B) = 7 B > cap-1 (6 B) -> stops cleanly at "ab" after trim */
    assert(strcmp(buf, "ab") == 0);

    /* Safe title stripping cases */
    ui_file_entry_t e[3];
    char out0[64], out1[64];

    /* Date metadata belongs in the Music card footer. Keep bare numeric
     * titles, non-Music paths and the distinguishing volume suffix. */
    openfw_format_browse_title(out0, 24, "/MUSIC/Artist/2026 - Name");
    assert(!strcmp(out0, "Name"));
    openfw_format_browse_title(out0, 24, "/music/Artist/1984");
    assert(!strcmp(out0, "1984"));
    openfw_format_browse_title(out0, 24, "/books/Artist/2026 - Name");
    assert(!strcmp(out0, "2026 - Name"));
    openfw_format_browse_title(out0, 24, "/music/Artist/2026 - Demos (Acoustic Sessions), Vol. 1");
    openfw_format_browse_title(out1, 24, "/music/Artist/2026 - Demos (Acoustic Sessions), Vol. 2");
    assert(!strcmp(out0, "Demos, Vol. 1") && !strcmp(out1, "Demos, Vol. 2"));

    /* Some tracks repeat the album. Preserve a matching prefix if dropping
     * it would produce a duplicate, and never change the path on disk. */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "01 - Album - Intro.mp3");
    strcpy(e[1].filename, "02 - Intro.mp3");
    strcpy(e[2].filename, "03 - Album - Finale.mp3");
    openfw_compute_title_strips(e, 3, "2026 - Album");
    openfw_music_titles(e, 3, "2026 - Album");
    openfw_format_entry_title(out0, sizeof(out0), &e[0]);
    openfw_format_entry_title(out1, sizeof(out1), &e[2]);
    assert(!strcmp(out0, "Album - Intro") && !strcmp(out1, "Finale"));
    assert(!strcmp(e[2].filename, "03 - Album - Finale.mp3"));

    /* A repeated credit can be off screen. Keep the original display
     * offsets so a long row and its wider player label can fit separately. */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "01 - The Touring Band - First.mp3");
    strcpy(e[1].filename, "02 - Another Song.mp3");
    strcpy(e[2].filename, "03 - The Touring Band - Last.mp3");
    openfw_compute_title_strips(e, 3, "Sessions");
    openfw_music_titles(e, 3, "Sessions");
    assert(e[0].shared_credit && !e[1].shared_credit && e[2].shared_credit);
    assert(e[0].title_off == 5 && e[2].title_off == 5 && !e[0].has_versions);
    strcpy(e[1].filename, "02 - First.mp3");
    openfw_compute_title_strips(e, 3, "Sessions");
    openfw_music_titles(e, 3, "Sessions");
    assert(!e[0].shared_credit && e[2].shared_credit);
    strcpy(e[1].filename, "02 - Other Band - FIRST.mp3");
    openfw_compute_title_strips(e, 3, "Sessions");
    openfw_music_titles(e, 3, "Sessions");
    assert(!e[0].shared_credit && e[2].shared_credit);
    strcpy(e[0].filename, "01 - The Show (live 2024).mp3");
    strcpy(e[2].filename, "03 - The Show (live 2025).mp3");
    openfw_compute_title_strips(e, 3, "Sessions");
    openfw_music_titles(e, 3, "Sessions");
    assert(e[0].has_versions && !e[1].has_versions && e[2].has_versions);
    assert(!e[0].shared_credit && !e[2].shared_credit);
    strcpy(e[0].filename, "01 - The Show (Paris live).mp3");
    strcpy(e[2].filename, "03 - The Show (London live).mp3");
    openfw_compute_title_strips(e, 3, "Sessions");
    openfw_music_titles(e, 3, "Sessions");
    assert(!e[0].has_versions && !e[2].has_versions);

    /* 1. Preserve "Take One " in "01 Take One A" / "02 Take One Final" */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "01 Take One A.wav");
    strcpy(e[1].filename, "02 Take One Final.wav");
    openfw_compute_title_strips(e, 2, "Artists");
    openfw_format_entry_title(out0, (int)sizeof(out0), &e[0]);
    openfw_format_entry_title(out1, (int)sizeof(out1), &e[1]);
    assert(strcmp(out0, "Take One A") == 0 && strcmp(out1, "Take One Final") == 0);

    /* 2. Preserve "Chapter 1" / "Chapter 2" (no bare digits!) */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "Chapter 1.wav");
    strcpy(e[1].filename, "Chapter 2.wav");
    openfw_compute_title_strips(e, 2, "Book");
    openfw_format_entry_title(out0, (int)sizeof(out0), &e[0]);
    openfw_format_entry_title(out1, (int)sizeof(out1), &e[1]);
    assert(strcmp(out0, "Chapter 1") == 0 && strcmp(out1, "Chapter 2") == 0);

    /* 3. Preserve "01_Intro" / "02_Intro" (collision guard) */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "01_Intro.wav");
    strcpy(e[1].filename, "02_Intro.wav");
    openfw_compute_title_strips(e, 2, "Album");
    openfw_format_entry_title(out0, (int)sizeof(out0), &e[0]);
    openfw_format_entry_title(out1, (int)sizeof(out1), &e[1]);
    assert(strcmp(out0, "01 Intro") == 0 && strcmp(out1, "02 Intro") == 0);

    /* 4. Strip pre-number <ParentName> prefix in "Jekyll_Hyde_01_Story" */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "Jekyll_Hyde_01_Story.wav");
    strcpy(e[1].filename, "Jekyll_Hyde_02_Search.wav");
    openfw_compute_title_strips(e, 2, "Jekyll Hyde");
    openfw_format_entry_title(out0, (int)sizeof(out0), &e[0]);
    openfw_format_entry_title(out1, (int)sizeof(out1), &e[1]);
    assert(strcmp(out0, "Story") == 0 && strcmp(out1, "Search") == 0);

    /* 5. Strip number + explicit delimiter in "01 - Jekyll Hyde - Story" */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "01 - Jekyll Hyde - Story.wav");
    strcpy(e[1].filename, "02 - Jekyll Hyde - Search.wav");
    openfw_compute_title_strips(e, 2, "Jekyll Hyde");
    openfw_format_entry_title(out0, (int)sizeof(out0), &e[0]);
    openfw_format_entry_title(out1, (int)sizeof(out1), &e[1]);
    assert(strcmp(out0, "Story") == 0 && strcmp(out1, "Search") == 0);

    /* 6. Empty guard on "01.wav" */
    memset(e, 0, sizeof(e));
    strcpy(e[0].filename, "01.wav");
    strcpy(e[1].filename, "02.wav");
    openfw_compute_title_strips(e, 2, "Test");
    openfw_format_entry_title(out0, (int)sizeof(out0), &e[0]);
    assert(strcmp(out0, "01") == 0);

    printf("  [PASS] M2 natcmp, UTF-8 clean copy, safe title stripping\n");
}

static void init_big_exfat(uint8_t *disk, uint32_t total_secs)
{
    memset(disk, 0, (size_t)total_secs * 512u);
    disk[510] = 0x55u;
    disk[511] = 0xAAu;
    disk[0x1BEu + 4u] = 0x07u;
    put_le32(&disk[0x1BEu + 8u], 4u);
    put_le32(&disk[0x1BEu + 12u], total_secs - 4u);

    /* LBA 4: VBR (4 KiB clusters = 8 sectors/cluster; Heap @ LBA 32) */
    uint8_t *vbr = &disk[4u * 512u];
    memcpy(&vbr[3], "EXFAT   ", 8u);
    put_le64(&vbr[0x40], 4u);
    put_le64(&vbr[0x48], total_secs - 4u);
    put_le32(&vbr[0x50], 12u); /* FatOffset -> LBA 16 */
    put_le32(&vbr[0x54], 16u); /* FatLength = 16 sectors (2048 FAT entries) */
    put_le32(&vbr[0x58], 28u); /* ClusterHeapOffset -> LBA 32 */
    put_le32(&vbr[0x5C], (total_secs - 32u) / 8u);
    put_le32(&vbr[0x60], 2u);  /* RootDirCluster = Cluster 2 */
    vbr[0x6C] = 9u;
    vbr[0x6D] = 3u;            /* 8 sectors/cluster */
    vbr[0x6E] = 1u;
    vbr[510]  = 0x55u;
    vbr[511]  = 0xAAu;

    uint8_t *fat = &disk[16u * 512u];
    put_le32(fat + 0u * 4u, 0xFFFFFFF8u);
    put_le32(fat + 1u * 4u, 0xFFFFFFFFu);
    put_le32(fat + 2u * 4u, 0xFFFFFFFFu); /* root */
    put_le32(fat + 3u * 4u, 0xFFFFFFFFu); /* bitmap */

    uint8_t *root0 = &disk[32u * 512u];
    root0[0] = 0x81u;
    put_le32(root0 + 20u, 3u);
    put_le64(root0 + 24u, 64u);
    disk[(32u + 8u) * 512u] = 0x03u; /* clusters 2 & 3 used */
}

static int test_mkdir_in(exfat_vol_t *vol, const char *parent_dir, const char *name)
{
    exfat_writer_t w;
    if (exfat_create_file(vol, parent_dir, name, &w) != 0) return -1;
    uint32_t lba = w.dir_lba;
    uint8_t slot = w.dir_slot;
    uint8_t ents = w.total_ents;
    uint8_t zeros[512];
    memset(zeros, 0, sizeof(zeros));
    for (uint32_t wrote = 0u; wrote < vol->cluster_size; ) {
        uint32_t chunk = vol->cluster_size - wrote;
        if (chunk > sizeof(zeros)) chunk = sizeof(zeros);
        if (exfat_write(&w, zeros, chunk) != 0) return -1;
        wrote += chunk;
    }
    if (exfat_close_file(&w) != 0) return -1;
    uint8_t sec[512];
    if (vol->dev->read_sectors(vol->dev->ctx, lba, 1u, sec) != 0) return -1;
    uint8_t *dst = &sec[(uint32_t)slot * 32u];
    dst[4] = 0x10u; /* EXFAT_ATTR_DIR */
    dst[5] = 0x00u;
    uint16_t sum = 0u;
    uint32_t n = (uint32_t)ents * 32u;
    for (uint32_t i = 0u; i < n; i++) {
        if (i == 2u || i == 3u) continue;
        sum = (uint16_t)(((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + (uint16_t)dst[i]);
    }
    dst[2] = (uint8_t)(sum & 0xFFu);
    dst[3] = (uint8_t)(sum >> 8);
    return vol->dev->write_sectors(vol->dev->ctx, lba, 1u, sec);
}

static void create_dummy_file_ts(exfat_vol_t *vol, const char *dir, const char *name,
                                 const rtc_datetime_t *dt, uint32_t bytes)
{
    uint32_t yr = (dt->year >= 1980u) ? (uint32_t)(dt->year - 1980u) : 0u;
    uint32_t dos = (yr << 25) | ((uint32_t)dt->month << 21) | ((uint32_t)dt->day << 16) |
                   ((uint32_t)dt->hour << 11) | ((uint32_t)dt->minute << 5) | ((uint32_t)dt->second >> 1);
    exfat_set_timestamp(vol, dos);
    exfat_writer_t w;
    assert(exfat_create_file(vol, dir, name, &w) == 0);
    if (bytes > 0u) {
        uint8_t buf[64];
        memset(buf, 0x55u, sizeof(buf));
        while (bytes > 0u) {
            uint32_t c = (bytes > sizeof(buf)) ? (uint32_t)sizeof(buf) : bytes;
            assert(exfat_write(&w, buf, c) == 0);
            bytes -= c;
        }
    }
    assert(exfat_close_file(&w) == 0);
}

/* One album in disk order, deliberately larger than the two-row scratch window. */
static void test_folder_scan_windows(void)
{
    memset(g_disk, 0, sizeof(g_disk));
    init_tiny_exfat(g_disk, MEM_DISK_SECTORS);
    blkdev_t dev = { mem_read_sectors, mem_write_sectors, MEM_DISK_SECTORS, NULL };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(exfat_mkdir(&vol, "music") == 0);
    const rtc_datetime_t dt = { .year = 2026, .month = 12, .day = 8 };
    create_dummy_file_ts(&vol, "/music", "10.wav", &dt, 100);
    create_dummy_file_ts(&vol, "/music", "2.mp3", &dt, 144);
    create_dummy_file_ts(&vol, "/music", "2.wav", &dt, 200);
    create_dummy_file_ts(&vol, "/music", "1.m4b", &dt, 32);
    create_dummy_file_ts(&vol, "/music", ".hidden.wav", &dt, 0);
    create_dummy_file_ts(&vol, "/music", APMEM_STATE_NAME, &dt, 0);
    create_dummy_file_ts(&vol, "/music", "absent.cwx", &dt, 0);
    create_dummy_file_ts(&vol, "/music", "10.cwx", &dt, 0);
    create_dummy_file_ts(&vol, "/music", "2.CWX", &dt, 0);

    exfat_entry_t dir;
    assert(exfat_find_path(&vol, "/music", &dir) == 0);
    openfw_folder_scan_t scan;
    ui_file_entry_t rows[3];
    openfw_wav_loc_t locs[3];
    uint64_t hashes[3];
    /* Three sidecars fit on the first scan, but force the rescan on the second. */
    for (int cap = 3; cap >= 2; cap--) {
        assert(openfw_scan_folder(&vol, &dir, "/music", rows, locs, cap, hashes, cap, &scan, NULL) == 0);
        assert(scan.has_apmem && scan.count == cap && scan.truncated == (cap == 2));
        assert(strcmp(rows[0].filename, "1.m4b") == 0 && !rows[0].has_transcript && locs[0].size == 32);
        assert(strcmp(rows[1].filename, "2.wav") == 0 && rows[1].has_transcript && locs[1].size == 200);
    }
    int slot;
    assert(openfw_scan_shuffle_track(&vol, &dir, "", 2, rows, locs, 2, &slot, NULL));
    assert(slot == 0 && strcmp(rows[slot].filename, "10.wav") == 0 && locs[slot].size == 100);
    assert(!openfw_scan_shuffle_track(&vol, &dir, "", 3, rows, locs, 2, &slot, NULL));

    /* Bug #15a: Disk order {2.mp3, 1.wav, 2.p.wav, 2.wav} at capacity=2 must skip 2.mp3 before bounded
     * top-N admission so 2.mp3 ('m' < 'p') never falsely evicts 2.p.wav ('p' < 'w'). */
    assert(exfat_mkdir(&vol, "order") == 0);
    create_dummy_file_ts(&vol, "/order", "2.mp3",   &dt, 144);
    create_dummy_file_ts(&vol, "/order", "1.wav",   &dt, 200);
    create_dummy_file_ts(&vol, "/order", "2.p.wav", &dt, 200);
    create_dummy_file_ts(&vol, "/order", "2.wav",   &dt, 200);
    assert(exfat_find_path(&vol, "/order", &dir) == 0);
    assert(openfw_scan_folder(&vol, &dir, "/order", rows, locs, 2, hashes, 2, &scan, NULL) == 0);
    assert(scan.count == 2 && scan.truncated == 1);
    assert(strcmp(rows[0].filename, "1.wav") == 0 && strcmp(rows[1].filename, "2.p.wav") == 0);
    assert(openfw_scan_shuffle_track(&vol, &dir, "", 1, rows, locs, 2, &slot, NULL));
    assert(slot == 1 && strcmp(rows[slot].filename, "2.p.wav") == 0);
    assert(openfw_scan_shuffle_track(&vol, &dir, "", 2, rows, locs, 2, &slot, NULL));
    assert(slot == 0 && strcmp(rows[slot].filename, "2.wav") == 0);

    /* Bug #15b: Mixed-format same-stem .m4a + .wav are distinct tracks, never collapsed as WAV/MP3 companions. */
    assert(exfat_mkdir(&vol, "mixed") == 0);
    create_dummy_file_ts(&vol, "/mixed", "song.m4a", &dt, 128);
    create_dummy_file_ts(&vol, "/mixed", "song.wav", &dt, 200);
    create_dummy_file_ts(&vol, "/mixed", "song.mp3", &dt, 144);
    assert(exfat_find_path(&vol, "/mixed", &dir) == 0);
    assert(openfw_scan_folder(&vol, &dir, "/mixed", rows, locs, 3, hashes, 3, &scan, NULL) == 0);
    assert(scan.count == 2 && scan.truncated == 0);
    assert(strcmp(rows[0].filename, "song.m4a") == 0 && strcmp(rows[1].filename, "song.wav") == 0);
}

static void test_library_lookup(void)
{
    enum { SECS = 4096 };
    uint8_t *disk = calloc(SECS, 512);
    assert(disk);
    init_big_exfat(disk, SECS);
    stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
    blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    assert(exfat_mkdir(&vol, "/audiobooks") == 0);
    assert(exfat_mkdir(&vol, "/music") == 0);
    /* Force a resume of BOTH directory cursors to reach the final leaf. */
    for (int i = 0; i < 6; i++) {
        char name[] = "Set0";
        name[3] += i;
        assert(test_mkdir_in(&vol, "/audiobooks", name) == 0);
    }
    for (int i = 0; i < 6; i++) {
        char name[] = "Vol0";
        name[3] += i;
        assert(test_mkdir_in(&vol, "/audiobooks/Set5", name) == 0);
    }
    const rtc_datetime_t dt = { .year = 2026, .month = 12, .day = 8 };
    const char *leaf = "/audiobooks/Set5/Vol5";
    create_dummy_file_ts(&vol, leaf, "Same.wav", &dt, 20);
    char path[OPENFW_MENU_DIR_CAP], artist[24];
    exfat_entry_t ent;
    assert(openfw_find_book_track(&vol, "same.WAV", &ent, path, sizeof(path), NULL));
    assert(ent.size == 20 && strcmp(path, leaf) == 0);
    assert(!openfw_find_book_track(&vol, "Same.wav", &ent, path, strlen(leaf), NULL));
    create_dummy_file_ts(&vol, "/audiobooks/Set5", "Same.wav", &dt, 30);
    assert(openfw_find_book_track(&vol, "Same.wav", &ent, path, sizeof(path), NULL));
    assert(ent.size == 30 && strcmp(path, "/audiobooks/Set5") == 0);
    create_dummy_file_ts(&vol, "/audiobooks", "Same.wav", &dt, 40);
    assert(openfw_find_book_track(&vol, "Same.wav", &ent, path, sizeof(path), NULL));
    assert(ent.size == 40 && strcmp(path, "/audiobooks") == 0);
    assert(test_mkdir_in(&vol, leaf, "TooDeep") == 0);
    create_dummy_file_ts(&vol, "/audiobooks/Set5/Vol5/TooDeep", "Hidden.wav", &dt, 1);
    assert(!openfw_find_book_track(&vol, "Hidden.wav", &ent, path, sizeof(path), NULL));

    assert(test_mkdir_in(&vol, "/music", "The_Artist") == 0);
    assert(test_mkdir_in(&vol, "/music/The_Artist", "Album") == 0);
    exfat_entry_t album;
    assert(exfat_find_path(&vol, "/music/The_Artist/Album", &album) == 0);
    assert(openfw_find_music_album(&vol, album.first_cluster, 0, &ent, path, sizeof(path), artist, sizeof(artist), NULL));
    assert(!strcmp(path, "/music/The_Artist/Album") && !strcmp(artist, "The Artist"));
    assert(ent.is_dir && ent.first_cluster == album.first_cluster && ent.size == album.size);
    assert(openfw_find_music_album(&vol, 0, 1, &ent, path, sizeof(path), artist, sizeof(artist), NULL));
    assert(!strcmp(path, "/music") && !strcmp(artist, "Loose tracks"));

    /* Two four-row windows in an MP3-only album need at most three walks,
     * including the once-per-selection check for WAV companions. */
    for (int i = 9; i >= 1; i--) {
        char name[] = "0.mp3";
        name[0] += i;
        create_dummy_file_ts(&vol, "/music/The_Artist/Album", name, &dt, 144);
    }
    assert(exfat_find_path(&vol, "/music/The_Artist/Album", &album) == 0);
    list_ctx_t entries = {0};
    sd.read_calls = 0u;
    assert(exfat_list_dir_entry(&vol, &album, test_list_cb, &entries) == 0 && entries.count == 9);
    uint32_t walk_reads = sd.read_calls;
    ui_file_entry_t rows[4];
    openfw_wav_loc_t locs[4];
    int slot;
    sd.read_calls = 0u;
    assert(openfw_scan_shuffle_track(&vol, &album, "", 7, rows, locs, 4, &slot, NULL));
    assert(slot == 3 && !strcmp(rows[slot].filename, "8.mp3"));
    assert(sd.read_calls > 0u && sd.read_calls <= 3u * walk_reads);
    free(disk);
}

static void test_m2_2level_scan_and_merged_files(void)
{
    enum { SECS = 4096u };
    uint8_t *disk = (uint8_t *)calloc(SECS, 512u);
    assert(disk != NULL);
    init_big_exfat(disk, SECS);

    stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
    blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    assert(exfat_mkdir(&vol, "/cassini") == 0);
    assert(exfat_mkdir(&vol, "/record") == 0);
    assert(exfat_mkdir(&vol, "/record-ns") == 0);
    assert(exfat_mkdir(&vol, "/audiobooks") == 0);
    assert(exfat_mkdir(&vol, "/music") == 0);

    /* 1. /cassini contains audio-like file that MUST NEVER be listed */
    rtc_datetime_t dt_cas = { 2026, 11, 30, 6, 23, 59, 59 };
    create_dummy_file_ts(&vol, "/cassini", "INTERNAL_TRAP.wav", &dt_cas, 128u);

    /* 2. Merged /record + /record-ns (> 160 items -> retains 160 newest sorted dt desc) */
    assert(test_mkdir_in(&vol, "/record", "SubIgnored") == 0);
    rtc_datetime_t dt_sub = { 2026, 11, 30, 6, 23, 0, 0 };
    create_dummy_file_ts(&vol, "/record/SubIgnored", "SUB_TRAP.wav", &dt_sub, 128u);

    for (int i = 0; i < 85; i++) {
        char fn[32], cn[32];
        rtc_datetime_t dt_r = { 2026, 11, (uint8_t)(1 + (i % 28)), 0, (uint8_t)(i / 60), (uint8_t)(i % 60), 0 };
        snprintf(fn, sizeof(fn), "REC_%04d.wav", i);
        create_dummy_file_ts(&vol, "/record", fn, &dt_r, 128u);
        if (i == 84) {
            snprintf(cn, sizeof(cn), "REC_%04d.cwx", i);
            create_dummy_file_ts(&vol, "/record", cn, &dt_r, 32u);
        }
    }
    for (int i = 0; i < 85; i++) {
        char fn[32];
        rtc_datetime_t dt_ns = { 2026, 11, (uint8_t)(1 + (i % 28)), 0, (uint8_t)(i / 60), (uint8_t)(i % 60), 30 };
        snprintf(fn, sizeof(fn), "EXT_%04d.wav", i);
        create_dummy_file_ts(&vol, "/record-ns", fn, &dt_ns, 128u);
    }

    static ui_file_entry_t items[OPENFW_MENU_MAX_FILES];
    static openfw_wav_loc_t locs[OPENFW_MENU_MAX_FILES];
    static uint64_t cwx_h[OPENFW_MENU_MAX_CWX];
    int cwx_cnt = 0, cwx_ovf = 0;
    int mcnt = openfw_scan_merged_files(&vol, items, locs, OPENFW_MENU_MAX_FILES,
                                        cwx_h, OPENFW_MENU_MAX_CWX, &cwx_cnt, &cwx_ovf, NULL);
    assert(mcnt == 160);
    for (int i = 0; i < mcnt; i++) {
        assert(items[i].is_dir == 0u);
        assert(strcmp(items[i].filename, "INTERNAL_TRAP.wav") != 0);
        assert(strcmp(items[i].filename, "SUB_TRAP.wav") != 0);
        if (i > 0) {
            assert(openfw_files_entry_cmp_desc(&items[i - 1], &items[i]) <= 0);
        }
    }
    /* Newest item has day 28, second 30 (from /record-ns) */
    assert(items[0].dt.day == 28u && items[0].dt.second == 30u &&
           items[0].in_record_dir == 0u && items[0].in_record_ns == 1u);
    {
        int saw_rec = 0, saw_ns = 0;
        for (int i = 0; i < mcnt; i++) {
            if (strncmp(items[i].filename, "REC_", 4) == 0) {
                assert(items[i].in_record_dir == 1u && items[i].in_record_ns == 0u);
                saw_rec = 1;
            } else if (strncmp(items[i].filename, "EXT_", 4) == 0) {
                assert(items[i].in_record_dir == 0u && items[i].in_record_ns == 1u);
                saw_ns = 1;
            }
        }
        assert(saw_rec && saw_ns);
    }
    /* Verify oldest 10 (days 1..3, earlier times) were evicted */
    assert(items[159].dt.day >= 2u);

    /* 3. /audiobooks 2-level scan (Other, empty/.html ignore, >=160 B skip, 0-read vs 1-read apmem) */
    assert(test_mkdir_in(&vol, "/audiobooks", "Stevenson") == 0);
    assert(test_mkdir_in(&vol, "/audiobooks/Stevenson", "Treasure_Island") == 0);
    assert(test_mkdir_in(&vol, "/audiobooks/Stevenson", "Jekyll_Hyde") == 0);
    assert(test_mkdir_in(&vol, "/audiobooks", "Austen") == 0);
    assert(test_mkdir_in(&vol, "/audiobooks/Austen", "Emma") == 0);
    assert(test_mkdir_in(&vol, "/audiobooks", "EmptyAuthor") == 0);
    assert(test_mkdir_in(&vol, "/audiobooks/EmptyAuthor", "Sub") == 0);
    assert(test_mkdir_in(&vol, "/audiobooks", "Flat_Book") == 0);
    create_dummy_file_ts(&vol, "/audiobooks/Stevenson/Treasure_Island", "01.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/audiobooks/Stevenson/Treasure_Island", "02.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/audiobooks/Stevenson/Jekyll_Hyde", "01.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/audiobooks/Stevenson/Jekyll_Hyde", "02.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/audiobooks/Austen/Emma", "01.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/audiobooks/EmptyAuthor", "README.html", &dt_sub, 64u);
    create_dummy_file_ts(&vol, "/audiobooks/EmptyAuthor/Sub", "README.html", &dt_sub, 64u);
    create_dummy_file_ts(&vol, "/audiobooks/Flat_Book", "01.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/audiobooks", "Short_Tale.wav", &dt_sub, 128u);

    uint16_t b_works = 0u, b_auth = 0u, b_tr = 0u;
    openfw_scan_library_stats(&vol, "/audiobooks", 0, &b_works, &b_auth, &b_tr, NULL, NULL, 0u, NULL, NULL);
    assert(b_auth == 2u && b_works == 5u && b_tr == 7u);

    /* Measure read count when NO .autoplay.state exists */
    sd.read_calls = 0u;
    int bc0 = openfw_scan_library_root(&vol, "/audiobooks", 0, items, locs, OPENFW_MENU_MAX_FILES,
                                       0u, test_m2_book_sum_cb, NULL);
    uint32_t reads_no_apmem = sd.read_calls;
    assert(bc0 == 8); /* Austen, Emma, Stevenson, Jekyll_Hyde, Treasure_Island, Other, Flat_Book, Short_Tale.wav */
    assert(items[0].is_header && strcmp(items[0].filename, "Austen") == 0);
    assert(!items[1].is_header && strcmp(items[1].filename, "Emma") == 0 && items[1].parent_hdr_idx == 0u);
    assert(items[2].is_header && strcmp(items[2].filename, "Stevenson") == 0);
    assert(!items[3].is_header && strcmp(items[3].filename, "Jekyll_Hyde") == 0 && items[3].parent_hdr_idx == 2u);
    assert(!items[4].is_header && strcmp(items[4].filename, "Treasure_Island") == 0 && items[4].parent_hdr_idx == 2u);
    assert(items[5].is_header && strcmp(items[5].filename, "Other") == 0);
    assert(items[6].is_dir && strcmp(items[6].filename, "Flat_Book") == 0 && items[6].parent_hdr_idx == 0xFFu);
    assert(!items[7].is_dir && items[7].loose_root && strcmp(items[7].filename, "Short_Tale.wav") == 0);

    /* Add .autoplay.state to Jekyll_Hyde and verify exact 1 A/B pair read + summary fields */
    apmem_book_summary_t bsum = { 10u, 3u, 4u };
    assert(apmem_save_book_summary(&vol, "/audiobooks/Stevenson/Jekyll_Hyde", &bsum) == 0);
    sd.read_calls = 0u;
    int bc1 = openfw_scan_library_root(&vol, "/audiobooks", 0, items, locs, OPENFW_MENU_MAX_FILES,
                                       0u, test_m2_book_sum_cb, NULL);
    uint32_t reads_with_apmem = sd.read_calls;
    assert(bc1 == 8);
    assert(reads_with_apmem > reads_no_apmem && (reads_with_apmem - reads_no_apmem) <= 4u);
    assert(items[3].mark == UI_MARK_PLAY && items[3].resume_sec == 4u && items[3].duration_sec == 2u);

    /* Done book summary -> UI_MARK_DONE */
    apmem_book_summary_t bdone = { 2u, 2u, 2u };
    assert(apmem_save_book_summary(&vol, "/audiobooks/Stevenson/Treasure_Island", &bdone) == 0);
    int bc2 = openfw_scan_library_root(&vol, "/audiobooks", 0, items, locs, OPENFW_MENU_MAX_FILES,
                                       0u, test_m2_book_sum_cb, NULL);
    assert(bc2 == 8);
    assert(items[4].mark == UI_MARK_DONE && items[4].unplayed == 0u);

    /* 4. /music 2-level scan (Shuffle all at row 0, Artists A-Z, Other + Loose tracks last) */
    assert(test_mkdir_in(&vol, "/music", "Demo_Artist") == 0);
    assert(test_mkdir_in(&vol, "/music/Demo_Artist", "Sample_Album") == 0);
    assert(test_mkdir_in(&vol, "/music", "Band") == 0);
    assert(test_mkdir_in(&vol, "/music/Band", "Practice") == 0);
    assert(test_mkdir_in(&vol, "/music", "Singles") == 0);
    assert(test_mkdir_in(&vol, "/music", "DocsOnly") == 0);
    create_dummy_file_ts(&vol, "/music/Demo_Artist/Sample_Album", "01 Track One.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/music/Demo_Artist/Sample_Album", "02 Midway.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/music/Demo_Artist/Sample_Album", "03 End.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/music/Band/Practice", "01 Take.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/music/Band/Practice", "02 Mix1.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/music/Singles", "Hit.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/music/DocsOnly", "README.html", &dt_sub, 64u);
    create_dummy_file_ts(&vol, "/music", "Jam1.wav", &dt_sub, 128u);
    create_dummy_file_ts(&vol, "/music", "Jam2.wav", &dt_sub, 128u);

    uint16_t m_alb = 0u, m_art = 0u, m_trk = 0u, alb_cnt = 0u;
    uint32_t alb_loc[OPENFW_MUSIC_ALBUM_CAP];
    uint16_t alb_n[OPENFW_MUSIC_ALBUM_CAP];
    openfw_scan_library_stats(&vol, "/music", 1, &m_alb, &m_art, &m_trk,
                              alb_loc, alb_n, OPENFW_MUSIC_ALBUM_CAP, &alb_cnt, NULL);
    assert(m_art == 2u && m_alb == 4u && m_trk == 8u && alb_cnt == 4u);

    int mc = openfw_scan_library_root(&vol, "/music", 1, items, locs, OPENFW_MENU_MAX_FILES,
                                      m_trk, NULL, NULL);
    assert(mc == 8);
    assert(items[0].mark == UI_MARK_SHUFFLE && strcmp(items[0].filename, "Shuffle all") == 0 && items[0].duration_sec == 8u);
    assert(items[1].is_header && strcmp(items[1].filename, "Band") == 0);
    assert(strcmp(items[2].filename, "Practice") == 0 && items[2].parent_hdr_idx == 1u);
    assert(items[3].is_header && strcmp(items[3].filename, "Demo_Artist") == 0);
    assert(strcmp(items[4].filename, "Sample_Album") == 0 && items[4].parent_hdr_idx == 3u);
    assert(items[5].is_header && strcmp(items[5].filename, "Other") == 0);
    assert(strcmp(items[6].filename, "Singles") == 0 && items[6].parent_hdr_idx == 0xFFu);
    assert(items[7].loose_root && strcmp(items[7].filename, "Loose tracks") == 0);

    free(disk);
    printf("  [PASS] M2 2-level scan (/audiobooks, /music, Other, Loose tracks, apmem 0-read/1-read, /record+/record-ns merge, /cassini exclusion)\n");
}

static void test_m2_navigation_and_debounce(void)
{
    /* Grouped Music root: 0=Shuffle, 1=HdrA, 2=A1, 3=A2, 4=HdrB, 5=B1, 6=Other, 7=O1 */
    ui_file_entry_t g[8];
    memset(g, 0, sizeof(g));
    g[0].mark = UI_MARK_SHUFFLE;
    g[1].is_header = 1u;
    g[2].is_dir = 1u;
    g[3].is_dir = 1u;
    g[4].is_header = 1u;
    g[5].is_dir = 1u;
    g[6].is_header = 1u;
    g[7].is_dir = 1u;

    /* PREV/NEXT skips headers */
    assert(openfw_list_step_item(g, 8, 0, 1) == 2);
    assert(openfw_list_step_item(g, 8, 2, 1) == 3);
    assert(openfw_list_step_item(g, 8, 3, 1) == 5);
    assert(openfw_list_step_item(g, 8, 5, 1) == 7);
    assert(openfw_list_step_item(g, 8, 7, 1) == 7);
    assert(openfw_list_step_item(g, 8, 7, -1) == 5);
    assert(openfw_list_step_item(g, 8, 5, -1) == 3);
    assert(openfw_list_step_item(g, 8, 2, -1) == 0);
    assert(openfw_list_step_item(g, 8, 0, -1) == 0);

    /* VOL+/VOL- grouped root jumps Artist-to-Artist with Shuffle all top stop */
    assert(openfw_list_jump_fast(g, 8, 0, 1, 1) == 2);
    assert(openfw_list_jump_fast(g, 8, 2, 1, 1) == 5);
    assert(openfw_list_jump_fast(g, 8, 3, 1, 1) == 5);
    assert(openfw_list_jump_fast(g, 8, 5, 1, 1) == 7);
    assert(openfw_list_jump_fast(g, 8, 7, 1, 1) == 7);
    assert(openfw_list_jump_fast(g, 8, 7, -1, 1) == 5);
    assert(openfw_list_jump_fast(g, 8, 5, -1, 1) == 2);
    assert(openfw_list_jump_fast(g, 8, 2, -1, 1) == 0);

    /* Header-first framing (Books & Music root symmetry, incl. Shuffle all & Other) */
    assert(openfw_list_frame_sel(g, 8, 0, 0, 3, 1) == 0);
    assert(openfw_list_frame_sel(g, 8, 2, 0, 3, 1) == 1);
    assert(openfw_list_frame_sel(g, 8, 5, 0, 3, 1) == 4);
    assert(openfw_list_frame_sel(g, 8, 7, 0, 3, 1) == 6); /* final 1-work group keeps header visible */
    assert(openfw_list_frame_sel(g, 8, 7, 0, 3, 0) == 5); /* clamped to count-3 when header_first==0 */
    assert(openfw_list_frame_sel(g, 8, 2, 6, 3, 0) == 1); /* PREV onto first item under header */

    /* Ungrouped +/-5 jump */
    ui_file_entry_t flat[12];
    memset(flat, 0, sizeof(flat));
    assert(openfw_list_jump_fast(flat, 12, 0, 1, 0) == 5);
    assert(openfw_list_jump_fast(flat, 12, 5, 1, 0) == 10);
    assert(openfw_list_jump_fast(flat, 12, 10, 1, 0) == 11);
    assert(openfw_list_jump_fast(flat, 12, 11, -1, 0) == 6);
    assert(openfw_list_jump_fast(flat, 12, 2, -1, 0) == 0);

    /* Wrap-safe 80 ms WAV header debounce across UINT32_MAX rollover */
    uint32_t t0 = 0xFFFFFFF0u;
    uint32_t dl = t0 + OPENFW_WAV_DEBOUNCE_MS; /* 0x00000040 */
    assert(openfw_wav_probe_due(0, dl, dl) == 0);
    assert(openfw_wav_probe_due(1, 0xFFFFFFF5u, dl) == 0);
    assert(openfw_wav_probe_due(1, 0x0000003Fu, dl) == 0);
    assert(openfw_wav_probe_due(1, 0x00000040u, dl) == 1);
    assert(openfw_wav_probe_due(1, 0x00000050u, dl) == 1);

    printf("  [PASS] M2 navigation (header-skip, VOL+/- jumps, header-first framing, 80 ms wrap-safe debounce)\n");
}

static void test_m2_feistel_shuffle(void)
{
    static const uint16_t sizes[] = { 1u, 2u, 3u, 4u, 5u, 16u, 17u, 248u, 500u };
    uint8_t seen[500];
    uint16_t order[500];

    for (size_t si = 0u; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
        uint16_t n = sizes[si];
        music_shuffle_t sh;
        openfw_shuffle_init(&sh, n, 0x12345678u + (uint32_t)si * 97u);
        memset(seen, 0, n);
        for (uint16_t k = 0u; k < n; k++) {
            assert(sh.cursor == k);
            uint16_t idx = openfw_shuffle_current(&sh);
            assert(idx < n);
            assert(seen[idx] == 0u);
            seen[idx] = 1u;
            order[k] = idx;
            if (k + 1u < n) {
                openfw_shuffle_next(&sh);
            }
        }
        /* Deterministic PREV walks backwards in exact reverse order */
        for (uint16_t k = n; k > 1u; k--) {
            assert(openfw_shuffle_prev(&sh) == 1);
            assert(sh.cursor == (uint16_t)(k - 2u));
            assert(openfw_shuffle_current(&sh) == order[k - 2u]);
        }
        assert(openfw_shuffle_prev(&sh) == 0);

        /* Wrap re-seeds */
        uint32_t old_seed = sh.seed;
        sh.cursor = (uint16_t)(n - 1u);
        openfw_shuffle_next(&sh);
        assert(sh.cursor == 0u && sh.seed != old_seed);
    }

    /* Album/track resolution across 3 albums */
    static const uint16_t albs[3] = { 3u, 5u, 2u };
    uint16_t a = 0u, t = 0u;
    assert(openfw_shuffle_resolve_album(albs, 3u, 0u, &a, &t) == 1 && a == 0u && t == 0u);
    assert(openfw_shuffle_resolve_album(albs, 3u, 3u, &a, &t) == 1 && a == 1u && t == 0u);
    assert(openfw_shuffle_resolve_album(albs, 3u, 7u, &a, &t) == 1 && a == 1u && t == 4u);
    assert(openfw_shuffle_resolve_album(albs, 3u, 9u, &a, &t) == 1 && a == 2u && t == 1u);
    assert(openfw_shuffle_resolve_album(albs, 3u, 10u, &a, &t) == 0);

    printf("  [PASS] M2 12-byte Feistel shuffle (bijection N=1..500, deterministic PREV, wrap re-seed, album resolve)\n");
}

static int test_is_valid_utf8(const char *s)
{
    const uint8_t *p = (const uint8_t *)s;
    while (*p != 0u) {
        uint8_t c = *p;
        if (c < 0x80u) {
            p += 1;
        } else if ((c & 0xE0u) == 0xC0u) {
            if (c < 0xC2u || (p[1] & 0xC0u) != 0x80u) return 0;
            p += 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            if ((p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) return 0;
            p += 3;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (c > 0xF4u || (p[1] & 0xC0u) != 0x80u ||
                (p[2] & 0xC0u) != 0x80u || (p[3] & 0xC0u) != 0x80u) return 0;
            p += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static int test_other_gt(const ui_file_entry_t *a, const ui_file_entry_t *b)
{
    return ((a->loose_root && !b->loose_root) ||
            (a->loose_root == b->loose_root && openfw_str_natcmp_ci(a->filename, b->filename) > 0))
               ? 1
               : 0;
}

static void test_m2_remediation_regressions(void)
{
    /* 1. UTF-8 copy clean with mid-codepoint max_bytes (2/3/4-byte UTF-8) */
    {
        char buf[32];
        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "ab\xC3\xA9", 3);
        assert(strcmp(buf, "ab") == 0 && test_is_valid_utf8(buf));
        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "ab\xC3\xA9", 4);
        assert(strcmp(buf, "ab\xC3\xA9") == 0 && test_is_valid_utf8(buf));

        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "a\xE2\x82\xACz", 2);
        assert(strcmp(buf, "a") == 0 && test_is_valid_utf8(buf));
        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "a\xE2\x82\xACz", 3);
        assert(strcmp(buf, "a") == 0 && test_is_valid_utf8(buf));
        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "a\xE2\x82\xACz", 4);
        assert(strcmp(buf, "a\xE2\x82\xAC") == 0 && test_is_valid_utf8(buf));

        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "a\xF0\x9F\x98\x80z", 2);
        assert(strcmp(buf, "a") == 0 && test_is_valid_utf8(buf));
        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "a\xF0\x9F\x98\x80z", 3);
        assert(strcmp(buf, "a") == 0 && test_is_valid_utf8(buf));
        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "a\xF0\x9F\x98\x80z", 4);
        assert(strcmp(buf, "a") == 0 && test_is_valid_utf8(buf));
        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "a\xF0\x9F\x98\x80z", 5);
        assert(strcmp(buf, "a\xF0\x9F\x98\x80") == 0 && test_is_valid_utf8(buf));

        openfw_utf8_copy_clean(buf, (int)sizeof(buf), "ab_\xC3\xA9", 4);
        assert(strcmp(buf, "ab") == 0 && test_is_valid_utf8(buf));
    }

    /* 2. Strict weak ordering of Other comparator across mixed loose_root / is_dir items */
    {
        static const struct {
            const char *name;
            uint8_t     is_dir;
            uint8_t     loose_root;
        } cases[] = {
            { "2_Dir",       1u, 0u },
            { "10_Dir",      1u, 0u },
            { "A_Dir",       1u, 0u },
            { "Z_Dir",       1u, 0u },
            { "2_Loose.wav", 0u, 1u },
            { "10_Loose.wav",0u, 1u },
            { "A_Loose.wav", 0u, 1u },
            { "Z_Loose.wav", 0u, 1u },
            { "Loose tracks",1u, 1u },
        };
        enum { NC = (int)(sizeof(cases) / sizeof(cases[0])) };
        ui_file_entry_t vec[NC];
        for (int i = 0; i < NC; i++) {
            memset(&vec[i], 0, sizeof(vec[i]));
            strcpy(vec[i].filename, cases[i].name);
            vec[i].is_dir     = cases[i].is_dir;
            vec[i].loose_root = cases[i].loose_root;
        }
        for (int i = 0; i < NC; i++) {
            assert(test_other_gt(&vec[i], &vec[i]) == 0);
            for (int j = 0; j < NC; j++) {
                if (test_other_gt(&vec[i], &vec[j])) {
                    assert(test_other_gt(&vec[j], &vec[i]) == 0);
                    for (int k = 0; k < NC; k++) {
                        if (test_other_gt(&vec[j], &vec[k])) {
                            assert(test_other_gt(&vec[i], &vec[k]) == 1);
                        }
                    }
                }
            }
        }
    }

    enum { SECS = 4096u };
    uint8_t *disk = (uint8_t *)calloc(SECS, 512u);
    assert(disk != NULL);
    rtc_datetime_t dt_fix = { 2026, 11, 30, 6, 12, 0, 0 };
    static ui_file_entry_t items[OPENFW_MENU_MAX_FILES];
    static openfw_wav_loc_t locs[OPENFW_MENU_MAX_FILES];

    /* 3. > 128 albums (130 x 2 tracks): indexed shuffle resolves 100% with 0 failures */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/music") == 0);

        for (int a = 0; a < 130; a++) {
            char aname[16], apath[32];
            snprintf(aname, sizeof(aname), "Alb_%03d", a);
            snprintf(apath, sizeof(apath), "/music/%s", aname);
            assert(test_mkdir_in(&vol, "/music", aname) == 0);
            create_dummy_file_ts(&vol, apath, "01.wav", &dt_fix, 64u);
            create_dummy_file_ts(&vol, apath, "02.wav", &dt_fix, 64u);
        }

        uint16_t m_alb = 0u, m_art = 0u, m_trk = 0u, alb_cnt = 0u;
        uint32_t alb_loc[OPENFW_MUSIC_ALBUM_CAP];
        uint16_t alb_n[OPENFW_MUSIC_ALBUM_CAP];
        openfw_scan_library_stats(&vol, "/music", 1, &m_alb, &m_art, &m_trk,
                                  alb_loc, alb_n, OPENFW_MUSIC_ALBUM_CAP, &alb_cnt, NULL);
        assert(m_alb == 130u && m_trk == 260u && alb_cnt == OPENFW_MUSIC_ALBUM_CAP);

        uint16_t indexed_total = openfw_shuffle_indexed_total(alb_n, alb_cnt);
        assert(indexed_total == 256u);
        uint16_t shuf_total = m_trk;
        assert(shuf_total == 260u);

        music_shuffle_t sh;
        openfw_shuffle_init(&sh, shuf_total, 0xCAFEBABEu);
        uint8_t seen[260];
        uint16_t seq[260];
        memset(seen, 0, sizeof(seen));
        int saw_overflow = 0;
        for (uint16_t k = 0u; k < shuf_total; k++) {
            uint16_t g = openfw_shuffle_current(&sh);
            assert(g < shuf_total && seen[g] == 0u);
            seen[g] = 1u;
            seq[k]  = g;
            uint16_t ai = 0u, ti = 0u;
            if (g < indexed_total) {
                assert(openfw_shuffle_resolve_album(alb_n, alb_cnt, g, &ai, &ti) == 1);
                assert(ai < alb_cnt && ti < alb_n[ai]);
            } else {
                uint16_t atr = 0u;
                int lrt = -1;
                char adir[OPENFW_MENU_DIR_CAP], cart[24];
                exfat_entry_t dent = {0};
                assert(openfw_shuffle_resolve_overflow(&vol, alb_cnt, (uint32_t)(g - indexed_total),
                                                        &ai, &ti, &atr, &lrt, adir, (int)sizeof(adir),
                                                        cart, (int)sizeof(cart), &dent, NULL) == 1);
                assert(ai >= alb_cnt && ai < m_alb && atr == 2u && ti < atr && lrt == 0);
                saw_overflow++;
            }
            if (k + 1u < shuf_total) {
                openfw_shuffle_next(&sh);
            }
        }
        assert(saw_overflow == 4);
        /* Deterministic PREV across the full 260-track range (including 255/256 boundary) */
        for (int k = (int)shuf_total - 2; k >= 0; k--) {
            assert(openfw_shuffle_prev(&sh) == 1);
            assert(openfw_shuffle_current(&sh) == seq[k]);
        }
        assert(openfw_shuffle_prev(&sh) == 0);
    }

    /* 4a. openfw_scan_library_root at max_items==160 with other_count==16 (>=2) */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/audiobooks") == 0);

        for (int a = 0; a < 9; a++) {
            char aname[16], apath[32];
            snprintf(aname, sizeof(aname), "Author_%02d", a);
            snprintf(apath, sizeof(apath), "/audiobooks/%s", aname);
            assert(test_mkdir_in(&vol, "/audiobooks", aname) == 0);
            for (int b = 0; b < 15; b++) {
                char bname[16], bpath[64];
                snprintf(bname, sizeof(bname), "Book_%02d", b);
                snprintf(bpath, sizeof(bpath), "%s/%s", apath, bname);
                assert(test_mkdir_in(&vol, apath, bname) == 0);
                create_dummy_file_ts(&vol, bpath, "01.wav", &dt_fix, 64u);
            }
        }
        for (int o = 0; o < 16; o++) {
            char oname[16], opath[64];
            snprintf(oname, sizeof(oname), "Z_Other_%02d", o);
            snprintf(opath, sizeof(opath), "/audiobooks/%s", oname);
            assert(test_mkdir_in(&vol, "/audiobooks", oname) == 0);
            create_dummy_file_ts(&vol, opath, "01.wav", &dt_fix, 64u);
        }

        int cnt = openfw_scan_library_root(&vol, "/audiobooks", 0, items, locs,
                                           OPENFW_MENU_MAX_FILES, 0u, test_m2_book_sum_cb, NULL);
        assert(cnt == 160);
        assert(items[144].is_header == 1u && strcmp(items[144].filename, "Other") == 0);
        assert(items[144].duration_sec == 15u);
        for (int i = 145; i < 160; i++) {
            assert(items[i].is_header == 0u && items[i].parent_hdr_idx == 0xFFu);
            assert(strncmp(items[i].filename, "Z_Other_", 8) == 0);
        }
    }

    /* 4b. openfw_scan_library_root at max_items==160 with other_start == max_items - 1 (other_count==1) */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/audiobooks") == 0);

        for (int a = 0; a < 10; a++) {
            char aname[16], apath[32];
            snprintf(aname, sizeof(aname), "Author_%02d", a);
            snprintf(apath, sizeof(apath), "/audiobooks/%s", aname);
            assert(test_mkdir_in(&vol, "/audiobooks", aname) == 0);
            int nb = (a < 9) ? 15 : 14;
            for (int b = 0; b < nb; b++) {
                char bname[16], bpath[64];
                snprintf(bname, sizeof(bname), "Book_%02d", b);
                snprintf(bpath, sizeof(bpath), "%s/%s", apath, bname);
                assert(test_mkdir_in(&vol, apath, bname) == 0);
                create_dummy_file_ts(&vol, bpath, "01.wav", &dt_fix, 64u);
            }
        }
        assert(test_mkdir_in(&vol, "/audiobooks", "Z_Single_Other") == 0);
        create_dummy_file_ts(&vol, "/audiobooks/Z_Single_Other", "01.wav", &dt_fix, 64u);

        int cnt = openfw_scan_library_root(&vol, "/audiobooks", 0, items, locs,
                                           OPENFW_MENU_MAX_FILES, 0u, test_m2_book_sum_cb, NULL);
        assert(cnt == 159);
        for (int i = 0; i < cnt; i++) {
            assert(strcmp(items[i].filename, "Z_Single_Other") != 0);
            assert(strcmp(items[i].filename, "Other") != 0);
        }
    }

    /* 4c. openfw_scan_library_root mixed Other sorting when loose_root WAVs + flat dirs coexist */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/audiobooks") == 0);

        create_dummy_file_ts(&vol, "/audiobooks", "Z_Loose.wav", &dt_fix, 64u);
        create_dummy_file_ts(&vol, "/audiobooks", "10_Loose.wav", &dt_fix, 64u);
        create_dummy_file_ts(&vol, "/audiobooks", "2_Loose.wav", &dt_fix, 64u);
        assert(test_mkdir_in(&vol, "/audiobooks", "10_Book") == 0);
        create_dummy_file_ts(&vol, "/audiobooks/10_Book", "01.wav", &dt_fix, 64u);
        assert(test_mkdir_in(&vol, "/audiobooks", "2_Book") == 0);
        create_dummy_file_ts(&vol, "/audiobooks/2_Book", "01.wav", &dt_fix, 64u);

        int cnt = openfw_scan_library_root(&vol, "/audiobooks", 0, items, locs,
                                           OPENFW_MENU_MAX_FILES, 0u, test_m2_book_sum_cb, NULL);
        assert(cnt == 6);
        assert(items[0].is_header && strcmp(items[0].filename, "Other") == 0 && items[0].duration_sec == 5u);
        assert(items[1].is_dir && !items[1].loose_root && strcmp(items[1].filename, "2_Book") == 0);
        assert(items[2].is_dir && !items[2].loose_root && strcmp(items[2].filename, "10_Book") == 0);
        assert(!items[3].is_dir && items[3].loose_root && strcmp(items[3].filename, "2_Loose.wav") == 0);
        assert(!items[4].is_dir && items[4].loose_root && strcmp(items[4].filename, "10_Loose.wav") == 0);
        assert(!items[5].is_dir && items[5].loose_root && strcmp(items[5].filename, "Z_Loose.wav") == 0);
    }

    free(disk);
    printf("  [PASS] M2 remediation regressions (>128 albums shuffle, 160-cap Other header, UTF-8 max_bytes, Other strict weak order)\n");
}

static void test_m4_remediations(void)
{
    enum { SECS = 4096u };
    uint8_t *disk = (uint8_t *)calloc(SECS, 512u);
    assert(disk != NULL);
    static ui_file_entry_t items[OPENFW_MENU_MAX_FILES];
    static openfw_wav_loc_t locs[OPENFW_MENU_MAX_FILES];
    static uint64_t cwx_h[OPENFW_MENU_MAX_CWX];
    rtc_datetime_t dt_fix = { .year = 2026, .month = 11, .day = 30, .hour = 12 };

    /* 1. T2-F06-04 repro: 193 .cwx files (R_001..R_193) + R_193.wav in /record */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/record") == 0);
        assert(exfat_mkdir(&vol, "/record-ns") == 0);

        for (int i = 1; i <= 193; i++) {
            char cn[32];
            snprintf(cn, sizeof(cn), "R_%03d.cwx", i);
            create_dummy_file_ts(&vol, "/record", cn, &dt_fix, 32u);
        }
        create_dummy_file_ts(&vol, "/record", "R_193.wav", &dt_fix, 64u);

        int cwx_cnt = 0, cwx_ovf = 0;
        int mcnt = openfw_scan_merged_files(&vol, items, locs, OPENFW_MENU_MAX_FILES,
                                            cwx_h, OPENFW_MENU_MAX_CWX, &cwx_cnt, &cwx_ovf, NULL);
        assert(mcnt == 1);
        assert(cwx_ovf == 1);
        assert(strcmp(items[0].filename, "R_193.wav") == 0);
        assert(items[0].has_transcript == 1u);
    }

    /* 2. 200 .wav+.cwx pairs across /record (older) + /record-ns (newer) + 1 un-transcribed .wav */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/record") == 0);
        assert(exfat_mkdir(&vol, "/record-ns") == 0);

        for (int i = 0; i < 100; i++) {
            char wn[32], cn[32];
            rtc_datetime_t d = {
                .year = 2026, .month = 11, .day = (uint8_t)(1 + (i / 4)), .hour = (uint8_t)(i % 24)
            };
            snprintf(wn, sizeof(wn), "REC_%03d.wav", i);
            snprintf(cn, sizeof(cn), "rec_%03d.cwx", i);
            create_dummy_file_ts(&vol, "/record", wn, &d, 64u);
            create_dummy_file_ts(&vol, "/record", cn, &d, 0u);
        }
        for (int i = 0; i < 100; i++) {
            char wn[32], cn[32];
            rtc_datetime_t d = {
                .year = 2026, .month = 12, .day = (uint8_t)(1 + (i / 4)), .hour = (uint8_t)(i % 24)
            };
            snprintf(wn, sizeof(wn), "EXT_%03d.wav", i);
            snprintf(cn, sizeof(cn), "EXT_%03d.CWX", i);
            create_dummy_file_ts(&vol, "/record-ns", wn, &d, 64u);
            create_dummy_file_ts(&vol, "/record-ns", cn, &d, 0u);
        }
        rtc_datetime_t d_bare = { .year = 2026, .month = 12, .day = 28, .hour = 23, .minute = 59 };
        create_dummy_file_ts(&vol, "/record-ns", "NO_CWX.wav", &d_bare, 64u);

        int cwx_cnt = 0, cwx_ovf = 0;
        int mcnt = openfw_scan_merged_files(&vol, items, locs, OPENFW_MENU_MAX_FILES,
                                            cwx_h, OPENFW_MENU_MAX_CWX, &cwx_cnt, &cwx_ovf, NULL);
        assert(mcnt == 160);
        assert(cwx_ovf == 1);
        assert(strcmp(items[0].filename, "NO_CWX.wav") == 0 && items[0].has_transcript == 0u);
        for (int i = 1; i < mcnt; i++) {
            assert(items[i].has_transcript == 1u);
        }
    }

    /* 3. Single-dir 170 .wav+.cwx pairs + 1 bare .wav via openfw_match_dir_cwx() */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/audiobooks") == 0);
        assert(test_mkdir_in(&vol, "/audiobooks", "BigBook") == 0);

        for (int i = 0; i < 170; i++) {
            char wn[32], cn[32];
            snprintf(wn, sizeof(wn), "CH_%03d.wav", i);
            snprintf(cn, sizeof(cn), "CH_%03d.cwx", i);
            create_dummy_file_ts(&vol, "/audiobooks/BigBook", wn, &dt_fix, 64u);
            create_dummy_file_ts(&vol, "/audiobooks/BigBook", cn, &dt_fix, 0u);
        }
        create_dummy_file_ts(&vol, "/audiobooks/BigBook", "CH_999_NOCWX.wav", &dt_fix, 64u);

        memset(items, 0, sizeof(items));
        for (int i = 0; i < 159; i++) {
            snprintf(items[i].filename, sizeof(items[i].filename), "CH_%03d.wav", i + 11);
        }
        snprintf(items[159].filename, sizeof(items[159].filename), "CH_999_NOCWX.wav");

        exfat_entry_t dir_ent;
        assert(exfat_find_path(&vol, "/audiobooks/BigBook", &dir_ent) == 0 && dir_ent.is_dir);
        openfw_match_dir_cwx(&vol, &dir_ent, "/audiobooks/BigBook", items, 160, cwx_h, -1, NULL);
        for (int i = 0; i < 159; i++) {
            assert(items[i].has_transcript == 1u);
        }
        assert(items[159].has_transcript == 0u);
    }

    /* 4. apmem_store_pos EOF ended=1 vs ended=0 via apmem_save_pos/apmem_load_pos */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/audiobooks") == 0);
        assert(test_mkdir_in(&vol, "/audiobooks", "BookA") == 0);
        create_dummy_file_ts(&vol, "/audiobooks/BookA", "01.wav", &dt_fix, 1024u);

        uint32_t tag = 0u;
        assert(apmem_file_tag(&vol, "/audiobooks/BookA", "01.wav", &tag) == 0);

        uint32_t p_done = apmem_store_pos(0u, 120u, 1);
        assert(p_done == APMEM_POS_DONE);
        assert(apmem_save_pos(&vol, "/audiobooks/BookA", "01.wav", tag, p_done) == 0);

        uint32_t loaded = 0u;
        assert(apmem_load_pos(&vol, "/audiobooks/BookA", "01.wav", tag, &loaded) == 0);
        assert(loaded == APMEM_POS_DONE);

        /* Contrasting with ended=0 clears the slot (apmem_load_pos returns -1) */
        uint32_t p_clr = apmem_store_pos(0u, 120u, 0);
        assert(p_clr == 0u);
        assert(apmem_save_pos(&vol, "/audiobooks/BookA", "01.wav", tag, p_clr) == 0);
        loaded = 999u;
        assert(apmem_load_pos(&vol, "/audiobooks/BookA", "01.wav", tag, &loaded) != 0);
    }

    free(disk);
    printf("  [PASS] M4 remediations (aliased entry_dir, T2-F06-04 193 .cwx, 200 merged .wav+.cwx, 170 single-dir .cwx, apmem EOF ended=1)\n");
}

static void test_book_entry_focus_resolution(void)
{
    ui_file_entry_t ch[10];
    memset(ch, 0, sizeof(ch));
    for (int i = 0; i < 10; i++) {
        snprintf(ch[i].filename, sizeof(ch[i].filename), "%02d.wav", i + 1);
    }

    /* Boundary: NULL / empty */
    assert(openfw_resolve_book_entry_focus(NULL, 3, "", 1u, NULL) == 0);
    assert(openfw_resolve_book_entry_focus(ch, 0, "", 1u, NULL) == 0);

    /* Setup A: 01.wav DONE, 02.wav PLAY, 03.wav NONE */
    ch[0].mark = UI_MARK_DONE;
    ch[1].mark = UI_MARK_PLAY;
    ch[2].mark = UI_MARK_NONE;

    /* Case 1 (T3-02): empty focus + cur=2 (PLAY) + no loc -> 1 (02.wav) */
    assert(openfw_resolve_book_entry_focus(ch, 3, "", 2u, NULL) == 1);
    /* Case 2: explicit PLAY focus -> 1 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "02.wav", 2u, "02.wav") == 1);
    assert(openfw_resolve_book_entry_focus(ch, 3, "02.WAV", 2u, NULL) == 1);
    /* Case 3: stale DONE focus -> 1 (sum cur=2 PLAY) */
    assert(openfw_resolve_book_entry_focus(ch, 3, "01.wav", 2u, "01.wav") == 1);
    /* Case 4: explicit non-DONE focus ("03.wav" NONE) beats cur=2 & loc="02.wav" -> 2 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "03.wav", 2u, "02.wav") == 2);
    /* Case 11: cur=0 or cur=99 with empty focus -> first UI_MARK_PLAY (1) */
    assert(openfw_resolve_book_entry_focus(ch, 3, "", 0u, NULL) == 1);
    assert(openfw_resolve_book_entry_focus(ch, 3, "", 99u, NULL) == 1);
    /* Case 12: deleted/renamed focus -> 1 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "deleted.wav", 2u, "03.wav") == 1);
    assert(openfw_resolve_book_entry_focus(ch, 3, "deleted.wav", 0u, NULL) == 1);
    assert(openfw_resolve_book_entry_focus(ch, 3, "deleted.wav", 0u, "01.wav") == 1);
    /* Stale DONE focus with cur=0 -> first PLAY beats non-DONE loc */
    assert(openfw_resolve_book_entry_focus(ch, 3, "01.wav", 0u, "03.wav") == 1);

    /* Case 5 (T1-F04-05): 01..02 DONE, 03..10 NONE, empty focus, cur=3, no loc -> 0 */
    ch[0].mark = UI_MARK_DONE;
    ch[1].mark = UI_MARK_DONE;
    for (int i = 2; i < 10; i++) ch[i].mark = UI_MARK_NONE;
    assert(openfw_resolve_book_entry_focus(ch, 10, "", 3u, NULL) == 0);

    /* Setup B: 01.wav DONE, 02.wav NONE, 03.wav NONE */
    ch[1].mark = UI_MARK_NONE;
    /* Case 6: explicit NONE focus "02.wav" -> 1 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "02.wav", 2u, "02.wav") == 1);
    /* Case 7: empty focus, cur=2 (NONE), loc="02.wav" -> 1 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "", 2u, "02.wav") == 1);
    /* Case 8: stale DONE focus "01.wav", cur=1 (DONE), loc="01.wav" (DONE) -> 0 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "01.wav", 1u, "01.wav") == 0);
    /* Stale DONE focus "01.wav", cur=0, no PLAY, loc="03.wav" (NONE) -> 2 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "01.wav", 0u, "03.wav") == 2);

    /* Setup C: All DONE */
    ch[0].mark = UI_MARK_DONE;
    ch[1].mark = UI_MARK_DONE;
    ch[2].mark = UI_MARK_DONE;
    /* Case 9: explicit focus on DONE "03.wav" -> 2 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "03.wav", 3u, "03.wav") == 2);
    /* Case 10: all DONE, empty focus, no loc -> 0 */
    assert(openfw_resolve_book_entry_focus(ch, 3, "", 3u, NULL) == 0);

    /* Case 13 (T4-11): fresh book (all NONE, no .autoplay.state), loc="03.wav" -> 2 */
    ch[0].mark = UI_MARK_NONE;
    ch[1].mark = UI_MARK_NONE;
    ch[2].mark = UI_MARK_NONE;
    assert(openfw_resolve_book_entry_focus(ch, 3, "", 0u, "03.wav") == 2);

    printf("  [PASS] book entry focus resolution (13-case matrix + boundaries)\n");
}

typedef struct {
    stats_disk_t *base;
    uint32_t      fail_after_reads;
} err_read_disk_t;

static int err_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    err_read_disk_t *ed = (err_read_disk_t *)ctx;
    if (ed->base->read_calls >= ed->fail_after_reads) {
        return -1;
    }
    return stats_read_sectors(ed->base, lba, count, buf);
}

typedef struct {
    uint8_t  sec[32][512];
    int      fail_lba3_reads;
    int      fail_lba3_writes;
} fat_boundary_disk_t;

static int fat_boundary_rd(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    fat_boundary_disk_t *d = (fat_boundary_disk_t *)ctx;
    if (lba == 3u && d->fail_lba3_reads > 0) {
        d->fail_lba3_reads--;
        return -1;
    }
    if (lba + count > 32u) return -1;
    memcpy(buf, d->sec[lba], (size_t)count * 512u);
    return 0;
}

static int fat_boundary_wr(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    fat_boundary_disk_t *d = (fat_boundary_disk_t *)ctx;
    if (lba == 3u && d->fail_lba3_writes > 0) {
        d->fail_lba3_writes--;
        return -1;
    }
    if (lba + count > 32u) return -1;
    memcpy(d->sec[lba], buf, (size_t)count * 512u);
    return 0;
}

typedef struct {
    uint8_t *disk;
    uint32_t sectors;
    uint32_t fail_data_lba_min;
    uint32_t dir_lba;
    int      fail_next_data;
    int      data_failed;
    int      fail_fat_after_data;
} rollback_disk_t;

static int rollback_rd(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    rollback_disk_t *d = (rollback_disk_t *)ctx;
    if (lba + count > d->sectors) return -1;
    memcpy(buf, d->disk + lba * 512u, (size_t)count * 512u);
    return 0;
}

static int rollback_wr(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    rollback_disk_t *d = (rollback_disk_t *)ctx;
    if (lba + count > d->sectors) return -1;
    if (d->fail_next_data > 0 && lba >= d->fail_data_lba_min && lba != d->dir_lba) {
        d->fail_next_data--;
        d->data_failed = 1;
        return -1;
    }
    if (d->data_failed && d->fail_fat_after_data > 0 && lba >= 16u && lba < 20u) {
        d->fail_fat_after_data--;
        return -1;
    }
    memcpy(d->disk + lba * 512u, buf, (size_t)count * 512u);
    return 0;
}

static void test_record_unsynced_count(void)
{
    enum { SECS = 8192u };
    uint8_t *disk = (uint8_t *)calloc(SECS, 512u);
    assert(disk != NULL);
    static uint64_t scratch[OPENFW_MENU_MAX_CWX];
    rtc_datetime_t dt_fix = { .year = 2026, .month = 11, .day = 30, .hour = 12 };

    /* 1. Missing /record -> 0 */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(openfw_count_record_unsynced(&vol, scratch, OPENFW_MENU_MAX_CWX, NULL) == 0u);
        assert(openfw_count_record_unsynced(NULL, scratch, OPENFW_MENU_MAX_CWX, NULL) < 0);
        assert(openfw_count_record_unsynced(&vol, NULL, OPENFW_MENU_MAX_CWX, NULL) < 0);
        assert(openfw_count_record_unsynced(&vol, scratch, 0, NULL) < 0);
    }

    /* 2. Empty /record (0 .wavs; ignores dotfiles, subdirs, non-.wav) + <= 160 .cwx */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/record") == 0);
        assert(test_mkdir_in(&vol, "/record", "sub") == 0);
        create_dummy_file_ts(&vol, "/record/sub", "nested.wav", &dt_fix, 0u);
        create_dummy_file_ts(&vol, "/record", ".hidden.wav", &dt_fix, 0u);
        create_dummy_file_ts(&vol, "/record", "note.txt", &dt_fix, 0u);
        assert(openfw_count_record_unsynced(&vol, scratch, OPENFW_MENU_MAX_CWX, NULL) == 0u);

        for (int i = 0; i < 5; i++) {
            char cn[32];
            snprintf(cn, sizeof(cn), "REC_%03d.cwx", i);
            create_dummy_file_ts(&vol, "/record", cn, &dt_fix, 0u);
        }
        for (int i = 0; i < 3; i++) {
            char wn[32];
            snprintf(wn, sizeof(wn), "rec_%03d.WAV", i);
            create_dummy_file_ts(&vol, "/record", wn, &dt_fix, 0u);
        }
        create_dummy_file_ts(&vol, "/record", "BARE_01.wav", &dt_fix, 0u);
        create_dummy_file_ts(&vol, "/record", "BARE_02.wav", &dt_fix, 0u);
        assert(openfw_count_record_unsynced(&vol, scratch, OPENFW_MENU_MAX_CWX, NULL) == 2u);
    }

    /* 3. 193 .cwx (> 160 overflow) + 1 matched .wav + 1 bare .wav -> 1 */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/record") == 0);
        for (int i = 1; i <= 193; i++) {
            char cn[32];
            snprintf(cn, sizeof(cn), "R_%03d.cwx", i);
            create_dummy_file_ts(&vol, "/record", cn, &dt_fix, 0u);
        }
        create_dummy_file_ts(&vol, "/record", "R_193.wav", &dt_fix, 0u);
        create_dummy_file_ts(&vol, "/record", "BARE.wav", &dt_fix, 0u);
        assert(openfw_count_record_unsynced(&vol, scratch, OPENFW_MENU_MAX_CWX, NULL) == 1u);
    }

    /* 4. 250 .wav + 250 .cwx (multi-batch exfat_list_dir_resume) with linear read-count bound */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/record") == 0);
        for (int i = 0; i < 250; i++) {
            char wn[32], cn[32];
            snprintf(wn, sizeof(wn), "F_%03d.wav", i);
            snprintf(cn, sizeof(cn), "f_%03d.cwx", (i < 248) ? i : (i + 100));
            create_dummy_file_ts(&vol, "/record", wn, &dt_fix, 0u);
            create_dummy_file_ts(&vol, "/record", cn, &dt_fix, 0u);
        }
        sd.read_calls = 0u;
        uint8_t u = openfw_count_record_unsynced(&vol, scratch, OPENFW_MENU_MAX_CWX, NULL);
        assert(u == 2u);
        /* 5 linear directory scans over ~12 clusters << O(N^2) (which would be > 4000 read_calls) */
        assert(sd.read_calls > 0u && sd.read_calls < 400u);

        /* Also verify read error returns < 0 cleanly */
        err_read_disk_t ed = { &sd, 2u };
        blkdev_t edev = { err_read_sectors, stats_write_sectors, SECS, &ed };
        exfat_vol_t evol = vol;
        evol.dev = &edev;
        sd.read_calls = 0u;
        assert(openfw_count_record_unsynced(&evol, scratch, OPENFW_MENU_MAX_CWX, NULL) < 0);
    }

    /* 5. > 99 cap (both 0-.cwx fast path and > 160-.cwx batched path) */
    {
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/record") == 0);
        for (int i = 0; i < 110; i++) {
            char wn[32];
            snprintf(wn, sizeof(wn), "U_%03d.wav", i);
            create_dummy_file_ts(&vol, "/record", wn, &dt_fix, 0u);
        }
        assert(openfw_count_record_unsynced(&vol, scratch, OPENFW_MENU_MAX_CWX, NULL) == 99u);
        for (int i = 0; i < 170; i++) {
            char cn[32];
            snprintf(cn, sizeof(cn), "OTHER_%03d.cwx", i);
            create_dummy_file_ts(&vol, "/record", cn, &dt_fix, 0u);
        }
        assert(openfw_count_record_unsynced(&vol, scratch, OPENFW_MENU_MAX_CWX, NULL) == 99u);
    }

    free(disk);
    printf("  [PASS] /record unsynced counter (0, <=160, 193 .cwx, 250+250 O(N) batched, >99 cap, read error)\n");
}

static void test_m6_phase3_regressions(void)
{
    /* 1. F-06 & F-15/R4-16: apmem_load_pos / apmem_load_book_summary / apmem_load_book_batch
     *    distinguish -2 (I/O error) from -1 (missing slot) and batch-read slot sectors. */
    {
        enum { SECS = 148u };
        static uint8_t disk[SECS * 512u];
        init_tiny_exfat(disk, SECS);
        put_le64(&disk[20u * 512u] + 24u, 16u);
        fault_disk_t fd = { disk, SECS, -1, 0 };
        blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/book") == 0);
        apmem_make_file(&vol, "/book", "ch01.wav", 1000u);
        apmem_make_file(&vol, "/book", "ch02.wav", 2000u);
        assert(apmem_save_pos(&vol, "/book", "ch01.wav", 1000u, 123u) == 0);
        apmem_book_summary_t sum = { 2u, 0u, 1u };
        assert(apmem_save_book_summary(&vol, "/book", &sum) == 0);

        const char *names[2] = { "ch01.wav", "ch02.wav" };
        uint32_t    tags[2]  = { 1000u, 2000u };
        uint32_t    pos[2]   = { 0u, 0u };
        assert(apmem_load_book_batch(&vol, "/book", names, tags, 2u, pos) == 0);
        assert(pos[0] == 123u && pos[1] == 0u);
        uint32_t dummy = 0u;
        assert(apmem_load_pos(&vol, "/book", "ch02.wav", 2000u, &dummy) == -1);

        /* Warm state cache on evol, then inject read failure on pair read -> -2 */
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        err_read_disk_t ed = { &sd, 100u };
        blkdev_t edev = { err_read_sectors, stats_write_sectors, SECS, &ed };
        exfat_vol_t evol = vol;
        evol.dev = &edev;
        assert(apmem_load_pos(&evol, "/book", "ch01.wav", 1000u, &dummy) == 0 && dummy == 123u);
        ed.fail_after_reads = sd.read_calls;
        assert(apmem_load_pos(&evol, "/book", "ch01.wav", 1000u, &dummy) == -2);

        ed.fail_after_reads = sd.read_calls + 100u;
        assert(apmem_load_pos(&evol, "/book", "ch01.wav", 1000u, &dummy) == 0);
        ed.fail_after_reads = sd.read_calls;
        assert(apmem_load_book_summary(&evol, "/book", &sum) == -2);

        ed.fail_after_reads = sd.read_calls + 100u;
        assert(apmem_load_pos(&evol, "/book", "ch01.wav", 1000u, &dummy) == 0);
        ed.fail_after_reads = sd.read_calls;
        assert(apmem_load_book_batch(&evol, "/book", names, tags, 2u, pos) == -2);
        apmem_invalidate_cache();
    }

    /* 2. F-07: Surrogate lossy name ("__.wav") never aliases literal "__.wav" on delete/find_path */
    {
        enum { SECS = 128u };
        static uint8_t disk[SECS * 512u];
        init_tiny_exfat(disk, SECS);
        put_le64(&disk[20u * 512u] + 24u, 16u);
        fault_disk_t fd = { disk, SECS, -1, 0 };
        blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/record") == 0);
        exfat_entry_t rdir;
        assert(exfat_find_path(&vol, "/record", &rdir) == 0);
        static const uint16_t u16_book[] = { 0xD83Du, 0xDCD6u, '.', 'w', 'a', 'v' }; /* 📖.wav */
        write_u16le_entry_in_dir(&vol, &rdir, u16_book, 6u, 0u, 0u, 0u);
        exfat_entry_t ent;
        assert(exfat_find_path(&vol, "/record/__.wav", &ent) != 0);
        assert(exfat_delete_file(&vol, "/record", "__.wav") != 0);

        /* Add literal "__.wav" after 📖.wav: merged Files lists ONLY literal "__.wav",
         * deleting "__.wav" removes ONLY literal "__.wav", and lossy entry is hidden from Files delete */
        exfat_writer_t w;
        assert(exfat_create_file(&vol, "/record", "__.wav", &w) == 0);
        assert(exfat_write(&w, "LIT", 3u) == 0);
        assert(exfat_close_file(&w) == 0);
        ui_file_entry_t mitems[4];
        openfw_wav_loc_t mlocs[4];
        uint64_t mcwx[4];
        int mcwx_cnt = 0, mcwx_ovf = 0;
        assert(openfw_scan_merged_files(&vol, mitems, mlocs, 4, mcwx, 4, &mcwx_cnt, &mcwx_ovf, NULL) == 1);
        assert(strcmp(mitems[0].filename, "__.wav") == 0);
        assert(exfat_find_path(&vol, "/record/__.wav", &ent) == 0 && ent.size == 3u);
        assert(exfat_delete_file(&vol, "/record", "__.wav") == 0);
        assert(openfw_scan_merged_files(&vol, mitems, mlocs, 4, mcwx, 4, &mcwx_cnt, &mcwx_ovf, NULL) == 0);
        assert(exfat_find_path(&vol, "/record/__.wav", &ent) != 0);
        exfat_dir_pos_t pos = {0};
        assert(exfat_find_in_dir_resume(&vol, &rdir, "__.wav", &pos, NULL, NULL, &ent) == 0);
    }

    /* 3. F-12 & R4-11: persist.c rejects /cassini, "..", and separators in filename;
     *    round-trips 24-bit shuffle_seed & shuffle_cursor preserving 236 B / 720 B & resume_sec */
    {
        enum { SECS = 128u };
        static uint8_t disk[SECS * 512u];
        init_tiny_exfat(disk, SECS);
        put_le64(&disk[20u * 512u] + 24u, 16u);
        fault_disk_t fd = { disk, SECS, -1, 0 };
        blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);

        openfw_persist_loc_v2_t bad;
        memset(&bad, 0, sizeof(bad));
        bad.active_lib = OPENFW_LIB_FILES;
        strcpy(bad.lib[0].dir, "/cassini");
        strcpy(bad.lib[0].filename, "last_loc.bin");
        bad.lib[0].valid = 1u;
        strcpy(bad.lib[1].dir, "/audiobooks/A");
        strcpy(bad.lib[1].filename, "sub/ch01.wav");
        bad.lib[1].valid = 1u;
        strcpy(bad.lib[2].dir, "/music/Album");
        strcpy(bad.lib[2].filename, "01.wav");
        bad.lib[2].valid      = 1u;
        bad.lib[2].resume_sec = 999u;
        bad.lib[2].shuffle    = 1u;
        bad.lib[2].reserved   = 42u;
        bad.reserved0         = 0xABu;
        bad.reserved1         = 0xCDEFu;
        assert(ui_persist_save_loc_v2(&vol, &bad) == 0);

        openfw_persist_loc_v2_t got;
        memset(&got, 0, sizeof(got));
        assert(ui_persist_load_loc_v2(&vol, &got) == 0);
        assert(got.lib[0].valid == 0u); /* /cassini rejected */
        assert(got.lib[1].valid == 0u); /* '/' inside filename rejected */
        assert(got.lib[2].valid == 1u && got.lib[2].resume_sec == 999u && got.lib[2].shuffle == 1u);
        assert(got.lib[2].reserved == 42u);
        assert(got.reserved0 == 0xABu && got.reserved1 == 0xCDEFu);

        /* Double-slash bypass rejection (//cassini, //music in Files) */
        memset(&bad, 0, sizeof(bad));
        bad.active_lib = OPENFW_LIB_FILES;
        strcpy(bad.lib[0].dir, "//cassini");
        strcpy(bad.lib[0].filename, "secret.wav");
        bad.lib[0].valid = 1u;
        strcpy(bad.lib[1].dir, "/audiobooks");
        strcpy(bad.lib[1].filename, "ok.wav");
        bad.lib[1].valid = 1u;
        assert(ui_persist_save_loc_v2(&vol, &bad) == 0);
        assert(ui_persist_load_loc_v2(&vol, &got) == 0);
        assert(got.lib[0].valid == 0u);
        assert(got.lib[1].valid == 1u);
        strcpy(bad.lib[0].dir, "//music/Album");
        assert(ui_persist_save_loc_v2(&vol, &bad) == 0);
        assert(ui_persist_load_loc_v2(&vol, &got) == 0);
        assert(got.lib[0].valid == 0u);

        /* v1 migration rejects /cassini too */
        openfw_persist_loc_t v1;
        memset(&v1, 0, sizeof(v1));
        v1.magic = OPENFW_PERSIST_LOC_MAGIC_V1;
        v1.version = OPENFW_PERSIST_LOC_VERSION_V1;
        v1.has_last = 1u;
        strcpy(v1.last_dir, "/cassini");
        strcpy(v1.last_filename, "secret.wav");
        v1.crc16 = openfw_crc16_ccitt_false((const uint8_t *)&v1,
                                            (uint32_t)offsetof(openfw_persist_loc_t, crc16));
        assert(exfat_delete_file(&vol, "/cassini", "last_loc.bin") == 0);
        exfat_writer_t vw;
        assert(exfat_create_file(&vol, "/cassini", "last_loc.bin", &vw) == 0);
        assert(exfat_write(&vw, &v1, sizeof(v1)) == 0);
        assert(exfat_close_file(&vw) == 0);
        assert(ui_persist_load_loc_v2(&vol, &got) == 0);
        assert(got.lib[0].valid == 0u);
    }

    /* 4. F-13 & F-16: corrupt NoFatChain bounds check on delete + truncated bitmap check */
    {
        enum { SECS = 128u };
        static uint8_t disk[SECS * 512u];
        init_tiny_exfat(disk, SECS);
        put_le64(&disk[20u * 512u] + 24u, 16u);
        fault_disk_t fd = { disk, SECS, -1, 0 };
        blkdev_t dev = { fault_read_sectors, fault_write_sectors, SECS, &fd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        exfat_writer_t w;
        assert(exfat_create_file(&vol, "/", "HUGE.WAV", &w) == 0);
        assert(exfat_write(&w, "DATA", 4u) == 0);
        assert(exfat_close_file(&w) == 0);
        uint32_t free_before = 0u;
        assert(exfat_count_free_scan(&vol, &free_before) == 0);

        /* Corrupt HUGE.WAV's 0xC0 stream extension size to UINT64_MAX directly in root dir */
        uint32_t root_lba = 20u + (vol.root_dir_cluster - 2u) * vol.sectors_per_cluster;
        uint8_t *rsec = &disk[root_lba * 512u];
        int patched = 0;
        for (uint32_t s = 0u; s + 2u < 16u; s++) {
            uint8_t *e = rsec + s * 32u;
            if (e[0] == 0x85u && e[32] == 0xC0u && e[64] == 0xC1u && e[66] == 'H') {
                uint8_t *se = e + 32u;
                se[1] |= 0x02u; /* NoFatChain */
                put_le64(se + 8u, UINT64_MAX);
                put_le64(se + 24u, UINT64_MAX);
                patched = 1;
                break;
            }
        }
        assert(patched == 1);
        assert(exfat_delete_file(&vol, "/", "HUGE.WAV") == -1);
        uint32_t free_after = 0u;
        assert(exfat_count_free_scan(&vol, &free_after) == 0 && free_after == free_before);
        exfat_entry_t he;
        assert(exfat_find_path(&vol, "/HUGE.WAV", &he) == 0);

        /* F-16: short bitmap_bytes rejected */
        exfat_vol_t bvol = vol;
        bvol.bitmap_bytes = 1u;
        assert(exfat_count_free_scan(&bvol, &free_after) == -1);
    }

    /* 5. F-09, F-19, F-20, R3-2: >160 album tracks un-clamped, modified_timestamp preferred,
     *    per-row number strip, raw stem fallback on "___.wav", and openfw_list_sel_counts() */
    {
        enum { SECS = 8192u };
        uint8_t *disk = (uint8_t *)malloc((size_t)SECS * 512u);
        assert(disk != NULL);
        init_big_exfat(disk, SECS);
        stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
        blkdev_t dev = { stats_read_sectors, stats_write_sectors, SECS, &sd };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "/music") == 0);
        assert(test_mkdir_in(&vol, "/music", "BigAlbum") == 0);
        rtc_datetime_t dt_fix = { 2026u, 5u, 1u, 12u, 0u, 0u, 0u };
        for (int i = 0; i < 165; i++) {
            char nm[32];
            snprintf(nm, sizeof(nm), "T_%03d.wav", i);
            create_dummy_file_ts(&vol, "/music/BigAlbum", nm, &dt_fix, 0u);
        }
        uint16_t works = 0u, auth = 0u, trk = 0u, acnt = 0u;
        uint32_t alocs[4] = {0};
        uint16_t anum[4]  = {0};
        openfw_scan_library_stats(&vol, "/music", 1, &works, &auth, &trk, alocs, anum, 4u, &acnt, NULL);
        assert(acnt == 1u && anum[0] == 165u && trk == 165u);
        free(disk);

        /* F-19 */
        exfat_entry_t ts_ent = {0};
        ts_ent.created_timestamp  = ((2025u - 1980u) << 25) | (1u << 21) | (1u << 16);
        ts_ent.modified_timestamp = ((2026u - 1980u) << 25) | (8u << 21) | (15u << 16) | (9u << 11);
        rtc_datetime_t got_dt = openfw_entry_datetime(&ts_ent);
        assert(got_dt.year == 2026u && got_dt.month == 8u && got_dt.day == 15u && got_dt.hour == 9u);

        /* F-20 */
        ui_file_entry_t rows[5];
        memset(rows, 0, sizeof(rows));
        strcpy(rows[0].filename, "01 Intro.wav");
        strcpy(rows[1].filename, "02 Intro.wav");
        strcpy(rows[2].filename, "03 Finale.wav");
        strcpy(rows[3].filename, "___.wav");
        rows[4].is_header = 1u;
        strcpy(rows[4].filename, "Header");
        openfw_compute_title_strips(rows, 4, "Artist");
        char buf[64];
        openfw_format_entry_title(buf, sizeof(buf), &rows[0]);
        assert(strcmp(buf, "01 Intro") == 0);
        openfw_format_entry_title(buf, sizeof(buf), &rows[1]);
        assert(strcmp(buf, "02 Intro") == 0);
        openfw_format_entry_title(buf, sizeof(buf), &rows[2]);
        assert(strcmp(buf, "Finale") == 0);
        openfw_format_entry_title(buf, sizeof(buf), &rows[3]);
        assert(strcmp(buf, "___") == 0);

        /* R3-2 */
        int ord = 0, tot = 0;
        ui_file_entry_t g[4];
        memset(g, 0, sizeof(g));
        g[0].is_header = 1u;
        g[2].is_header = 1u;
        openfw_list_sel_counts(g, 4, 3, &ord, &tot);
        assert(ord == 2 && tot == 2);

        /* Library scan error propagation (transient read fault returns -1 instead of caching empty/partial) */
        {
            enum { SECS = 148u };
            static uint8_t sdisk[SECS * 512u];
            init_tiny_exfat(sdisk, SECS);
            put_le64(&sdisk[20u * 512u] + 24u, 16u);
            stats_disk_t ssd = { sdisk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
            blkdev_t sdev = { stats_read_sectors, stats_write_sectors, SECS, &ssd };
            exfat_vol_t svol;
            assert(exfat_mount(&svol, &sdev) == 0);
            assert(exfat_mkdir(&svol, "/music") == 0);
            assert(test_mkdir_in(&svol, "/music", "Artist") == 0);
            assert(test_mkdir_in(&svol, "/music/Artist", "Album") == 0);
            exfat_writer_t sw;
            assert(exfat_create_file(&svol, "/music/Artist/Album", "t.wav", &sw) == 0);
            assert(exfat_write(&sw, "RIFF", 4u) == 0);
            assert(exfat_close_file(&sw) == 0);

            err_read_disk_t sed = { &ssd, 10000u };
            blkdev_t edev = { err_read_sectors, stats_write_sectors, SECS, &sed };
            svol.dev = &edev;
            uint16_t ow = 0u, oa = 0u, ot = 0u, oac = 0u;
            uint32_t alocs[4] = {0};
            uint16_t an[4] = {0};
            assert(openfw_scan_library_stats(&svol, "/music", 1, &ow, &oa, &ot, alocs, an, 4u, &oac, NULL) == 0);
            assert(ow == 1u && oa == 1u && ot == 1u && oac == 1u);

            ui_file_entry_t m_items[4];
            openfw_wav_loc_t m_locs[4];
            int m_cnt = openfw_scan_library_root(&svol, "/music", 1, m_items, m_locs, 4, 1u, NULL, NULL);
            assert(m_cnt > 0);
            for (int k = 0; k < m_cnt; k++) {
                assert(m_items[k].in_record_dir == 0u && m_items[k].in_record_ns == 0u);
            }

            sed.fail_after_reads = ssd.read_calls + 2u; /* fail mid-scan inside subdirectories */
            assert(openfw_scan_library_stats(&svol, "/music", 1, &ow, &oa, &ot, alocs, an, 4u, &oac, NULL) < 0);
        }

        /* Iteration 8 Findings 4, 5, PM1 policy/identity regressions */
        {
            /* Finding 4: coalesced RECSTOP+PUTEND(cwx)+DEL(cwx) (recstop_reloaded == 1) and PUTEND+DEL (fs_delta == 2) */
            assert(openfw_bt_bg_can_fast_apply_cwx(0, 1u, 1u, 0) == 1);
            assert(openfw_bt_bg_can_fast_apply_cwx(1, 1u, 1u, 0) == 0);
            assert(openfw_bt_bg_can_fast_apply_cwx(1, 1u, 0u, 0) == 0);
            assert(openfw_bt_bg_can_fast_apply_cwx(0, 1u, 2u, 0) == 0);
            assert(openfw_bt_bg_can_fast_apply_cwx(0, 1u, 1u, 1) == 0);

            /* Finding 5: non-stop fs_seq change during UI_SCR_DELETE defers reload */
            assert(openfw_bt_bg_fs_action(5u, 5u, 0, 0) == OPENFW_BT_FS_NONE);
            assert(openfw_bt_bg_fs_action(6u, 5u, 1, 0) == OPENFW_BT_FS_NONE);
            assert(openfw_bt_bg_fs_action(6u, 5u, 0, 0) == OPENFW_BT_FS_RELOAD);
            assert(openfw_bt_bg_fs_action(6u, 5u, 0, 1) == OPENFW_BT_FS_DEFER);

            /* PM1: delete identity rejects replaced REC_NNNN.wav with same name */
            exfat_entry_t disk = {0};
            disk.size = 4096u;
            disk.first_cluster = 12u;
            disk.modified_timestamp = ((2026u - 1980u) << 25) | (12u << 21) | (1u << 16) | (10u << 11) | (5u << 5);
            ui_file_entry_t uent = {0};
            uent.dt = openfw_entry_datetime(&disk);
            openfw_wav_loc_t loc = {0};
            openfw_wav_loc_pack(&loc, &disk);
            assert(openfw_entry_matches_identity(&disk, &uent, &loc) == 1);
            disk.first_cluster = 13u; /* replaced file on same filename */
            assert(openfw_entry_matches_identity(&disk, &uent, &loc) == 0);
            disk.first_cluster = 12u;
            disk.size = 8192u;
            assert(openfw_entry_matches_identity(&disk, &uent, &loc) == 0);
            disk.size = 4096u;
            disk.modified_timestamp += 1u; /* 2 seconds later */
            assert(openfw_entry_matches_identity(&disk, &uent, &loc) == 0);
            disk.modified_timestamp -= 1u;
            disk.is_dir = 1u;
            assert(openfw_entry_matches_identity(&disk, &uent, &loc) == 0);

            /* Iteration 9 Finding 2: openfw_delete_allowed() blocks stale bg_fs_dirty and active recording */
            assert(openfw_delete_allowed(0u, "/record", "REC_0001.wav", 0, "REC_0001.wav") == 1);
            assert(openfw_delete_allowed(1u, "/record", "REC_0001.wav", 0, "") == 0);
            assert(openfw_delete_allowed(1u, "/record-ns", "EXT_0001.wav", 0, "") == 0);
            assert(openfw_delete_allowed(0u, "/record", "REC_0001.wav", 1, "rec_0001.wav") == 0);
            assert(openfw_delete_allowed(0u, "/record-ns", "REC_0001.wav", 1, "REC_0001.wav") == 1);
            assert(openfw_delete_allowed(0u, "/record", "REC_0002.wav", 1, "REC_0001.wav") == 1);
        }

        /* Iteration 9 Finding 3: writer_write_sectors() rollback preserves bitmap bit if prev_cluster unlink fails */
        {
            enum { SECS = 64u };
            static uint8_t rdisk[SECS * 512u];
            init_tiny_exfat(rdisk, SECS);
            rollback_disk_t rd = { rdisk, SECS, 23u, 0u, 0, 0, 0 };
            blkdev_t rdev = { rollback_rd, rollback_wr, SECS, &rd };
            exfat_vol_t rvol;
            assert(exfat_mount(&rvol, &rdev) == 0);
            assert(exfat_mkdir(&rvol, "/record") == 0);
            exfat_entry_t rec_ent;
            assert(exfat_find_path(&rvol, "/record", &rec_ent) == 0);
            rd.dir_lba = 20u + (rec_ent.first_cluster - 2u);
            rd.fail_data_lba_min = rd.dir_lba + 1u;

            uint8_t secA[512], secB[512];
            memset(secA, 0xA5, sizeof(secA));
            memset(secB, 0x5Au, sizeof(secB));

            exfat_writer_t wa;
            assert(exfat_create_file(&rvol, "/record", "A.wav", &wa) == 0);
            assert(exfat_write(&wa, secA, sizeof(secA)) == 0);
            uint32_t c0 = wa.first_cluster;
            assert(c0 >= 2u);

            /* Case 1: dev_write() fails AND fat_set_entry(c0, EOC) fails -> c1 must stay bitmap-allocated */
            rd.fail_next_data = 1;
            rd.data_failed = 0;
            rd.fail_fat_after_data = 1;
            assert(exfat_write(&wa, secA, sizeof(secA)) == -1);
            uint32_t c1 = rd.disk[16u * 512u + c0 * 4u] |
                          ((uint32_t)rd.disk[16u * 512u + c0 * 4u + 1u] << 8) |
                          ((uint32_t)rd.disk[16u * 512u + c0 * 4u + 2u] << 16) |
                          ((uint32_t)rd.disk[16u * 512u + c0 * 4u + 3u] << 24);
            assert(c1 >= 2u && c1 != c0);
            assert(get_le32(rd.disk + 16u * 512u + c1 * 4u) == 0xFFFFFFFFu);
            assert((rd.disk[21u * 512u + ((c1 - 2u) >> 3)] & (1u << ((c1 - 2u) & 7u))) != 0u);
            /* Retry write must land directly in c1 (offset 512) without skipping a cluster */
            assert(exfat_write(&wa, secB, sizeof(secB)) == 0);
            assert(wa.cur_cluster == c1);
            assert(exfat_close_file(&wa) == 0);
            {
                exfat_entry_t ea;
                uint8_t gotA[512];
                uint32_t got_a = 0u;
                assert(exfat_find_path(&rvol, "/record/A.wav", &ea) == 0 && ea.size == 1024u);
                assert(exfat_read_file(&rvol, &ea, 512u, gotA, sizeof(gotA), &got_a) == 0 && got_a == 512u);
                assert(memcmp(gotA, secB, sizeof(secB)) == 0);
            }

            /* Create B.wav: must NOT allocate c1 */
            exfat_writer_t wb;
            assert(exfat_create_file(&rvol, "/record", "B.wav", &wb) == 0);
            assert(exfat_write(&wb, secB, sizeof(secB)) == 0);
            uint32_t c2 = wb.first_cluster;
            assert(c2 >= 2u && c2 != c0 && c2 != c1);
            assert(exfat_close_file(&wb) == 0);

            /* Delete A.wav: frees c0 & c1 cleanly while keeping B.wav (c2) intact */
            assert(exfat_delete_file(&rvol, "/record", "A.wav") == 0);
            assert((rd.disk[21u * 512u + ((c0 - 2u) >> 3)] & (1u << ((c0 - 2u) & 7u))) == 0u);
            assert((rd.disk[21u * 512u + ((c1 - 2u) >> 3)] & (1u << ((c1 - 2u) & 7u))) == 0u);
            assert((rd.disk[21u * 512u + ((c2 - 2u) >> 3)] & (1u << ((c2 - 2u) & 7u))) != 0u);
            exfat_entry_t eb;
            assert(exfat_find_path(&rvol, "/record/B.wav", &eb) == 0 && eb.size == sizeof(secB));
            uint8_t gotB[512];
            uint32_t got_len = 0u;
            assert(exfat_read_file(&rvol, &eb, 0u, gotB, sizeof(gotB), &got_len) == 0 && got_len == sizeof(secB));
            assert(memcmp(gotB, secB, sizeof(secB)) == 0);

            /* Case 2: dev_write() fails and fat_set_entry(c2, EOC) succeeds -> new cluster is unlinked and freed */
            exfat_writer_t wc;
            assert(exfat_create_file(&rvol, "/record", "C.wav", &wc) == 0);
            assert(exfat_write(&wc, secA, sizeof(secA)) == 0);
            uint32_t cc0 = wc.first_cluster;
            rd.fail_next_data = 1;
            rd.data_failed = 0;
            rd.fail_fat_after_data = 0;
            assert(exfat_write(&wc, secA, sizeof(secA)) == -1);
            uint32_t cc1 = cc0 + 1u;
            assert(get_le32(rd.disk + 16u * 512u + cc0 * 4u) == 0xFFFFFFFFu);
            assert(get_le32(rd.disk + 16u * 512u + cc1 * 4u) == 0u);
            assert((rd.disk[21u * 512u + ((cc1 - 2u) >> 3)] & (1u << ((cc1 - 2u) & 7u))) == 0u);
            assert(exfat_close_file(&wc) == 0);
        }

        /* Cross-FAT-sector (127 -> 128 -> 129) abort retry with FAT sector 1 read fault & Pass-2 write fault */
        {
            static fat_boundary_disk_t fbd;
            memset(&fbd, 0, sizeof(fbd));
            fbd.fail_lba3_reads = 1;
            blkdev_t fdev = { fat_boundary_rd, fat_boundary_wr, 32u, &fbd };
            exfat_vol_t fvol = {
                .dev                 = &fdev,
                .sectors_per_cluster = 1u,
                .spc_shift           = 0u,
                .cluster_size        = 512u,
                .cluster_count       = 250u,
                .fat_lba             = 2u,
                .fat_sectors         = 2u,
                .heap_lba            = 10u,
                .bitmap_cluster      = 2u,
                .bitmap_bytes        = 32u,
            };
            exfat_writer_t fw = {
                .vol           = &fvol,
                .active        = 1u,
                .dir_lba       = 1u,
                .dir_slot      = 0u,
                .first_cluster = 127u,
                .cur_cluster   = 129u,
            };
            /* A boot sector at LBA 0 (part_lba): the free of the clusters sets VolumeDirty there first */
            memcpy(&fbd.sec[0][3], "EXFAT   ", 8u);
            fbd.sec[0][510] = 0x55u;
            fbd.sec[0][511] = 0xAAu;
            fbd.sec[1][0]  = 0x85u;
            fbd.sec[1][32] = 0xC0u;
            put_le32(fbd.sec[2] + (127u * 4u), 128u);
            put_le32(fbd.sec[3] + ((128u - 128u) * 4u), 129u);
            put_le32(fbd.sec[3] + ((129u - 128u) * 4u), 0xFFFFFFFFu);
            for (uint32_t c = 127u; c <= 129u; c++) {
                fbd.sec[10][(c - 2u) >> 3] |= (uint8_t)(1u << ((c - 2u) & 7u));
            }
            assert(exfat_abort_writer(&fw) == -1);
            assert(fw.active == 1u);
            /* Now inject a Pass-2 FAT sector 1 (LBA 3) write fault: Pass 1 still frees all 3 bitmap bits */
            fbd.fail_lba3_writes = 1;
            assert(exfat_abort_writer(&fw) == -1);
            assert(fw.active == 1u);
            for (uint32_t c = 127u; c <= 129u; c++) {
                assert((fbd.sec[10][(c - 2u) >> 3] & (1u << ((c - 2u) & 7u))) == 0u);
            }
            /* Retry succeeds cleanly with 0 leaked bitmap bits */
            assert(exfat_abort_writer(&fw) == 0);
            assert(fw.active == 0u);
            for (uint32_t c = 127u; c <= 129u; c++) {
                assert((fbd.sec[10][(c - 2u) >> 3] & (1u << ((c - 2u) & 7u))) == 0u);
            }
            assert(get_le32(fbd.sec[2] + (127u * 4u)) == 0u);
        }
    }

    printf("  [PASS] M6 Phase 3 regressions (F-06/F-07/F-09/F-12/F-13/F-16/F-19/F-20/R3-2/R4-11/F4/F5/PM1)\n");
}

typedef struct {
    stats_disk_t *base;
    uint32_t      fail_on_lba;
    int           fail_once;
} crash_rd_fault_t;

static int crash_fault_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    crash_rd_fault_t *f = (crash_rd_fault_t *)ctx;
    if (f->fail_once && f->fail_on_lba >= lba && f->fail_on_lba < lba + count) {
        f->fail_once = 0;
        return -1;
    }
    return stats_read_sectors(f->base, lba, count, buf);
}

static int crash_fault_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    crash_rd_fault_t *f = (crash_rd_fault_t *)ctx;
    return stats_write_sectors(f->base, lba, count, buf);
}

static void test_crash_log_persistence(void)
{
    enum { SECS = 512u };
    uint8_t *disk = (uint8_t *)malloc((size_t)SECS * 512u);
    assert(disk != NULL);
    init_big_exfat(disk, SECS);
    stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
    crash_rd_fault_t rflt = { &sd, 0xFFFFFFFFu, 0 };
    blkdev_t dev = { crash_fault_read_sectors, crash_fault_write_sectors, SECS, &rflt };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    /* 1. Breadcrumb validation rejects uninitialized / corrupted guard */
    openfw_crash_bc_t bc;
    memset(&bc, 0xA5, sizeof(bc));
    assert(openfw_crash_bc_is_valid(&bc) == 0);
    bc.magic      = OPENFW_CRASH_BC_MAGIC;
    bc.guard      = 0x1234u;
    assert(openfw_crash_bc_is_valid(&bc) == 0);
    bc.guard      = OPENFW_CRASH_BC_GUARD;
    bc.uptime_ms  = 42500u;
    bc.screen     = (uint8_t)UI_SCR_PLAYER;
    bc.active_lib = OPENFW_LIB_BOOKS;
    bc.flags      = OPENFW_CRASH_FLG_PLAY | OPENFW_CRASH_FLG_BT_HP;
    bc.vbat_mv    = 3845u;
    strcpy(bc.tag, "03_Jekyll.wav");
    assert(openfw_crash_bc_is_valid(&bc) == 1);

    /* 2. Wrapped log ring + non-printable byte sanitization + HardFault report */
    openfw_log_t ring;
    memset(&ring, 0, sizeof(ring));
    ring.magic = OPENFW_LOG_MAGIC;
    ring.size  = OPENFW_LOG_SIZE;
    for (uint32_t i = 0u; i < OPENFW_LOG_SIZE - 8u; i++) {
        ring.buf[i] = 'o';
    }
    ring.write_idx = OPENFW_LOG_SIZE - 8u;
    const char *tail_msg = "WRAP_HEAD\x01\xFF\nLAST_LINE_BEFORE_CRASH";
    for (uint32_t i = 0u; tail_msg[i] != '\0'; i++) {
        ring.buf[ring.write_idx & (OPENFW_LOG_SIZE - 1u)] = tail_msg[i];
        ring.write_idx++;
    }
    ring.dropped_bytes = 3u;

    openfw_crash_report_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.dt.year   = 2026u;
    rep.dt.month  = 12u;
    rep.dt.day    = 1u;
    rep.dt.hour   = 18u;
    rep.dt.minute = 45u;
    rep.dt.second = 9u;
    rep.fw_ver     = "v0.7";
    rep.fault_code = OPENFW_FAULT_MAGIC_BASE | 3u; /* HardFault */
    rep.pc         = 0x00C12345u;
    rep.lr         = 0x00C12301u;
    rep.cfsr       = 0x00008200u;
    rep.bfar       = 0xdeadbeefu;
    rep.in_exp     = 0u;
    rep.strike     = 1u;
    rep.vbat_mv    = 3842u;
    rep.pmu_pon0   = 0x01u;
    rep.pmu_pon1   = 0x00u;
    rep.pmu_poff   = 0x00u;
    rep.pmu_24     = 0x05u;
    rep.pmu_26     = 0x00u;
    rep.has_bc     = 1u;
    rep.bc         = bc;

    assert(openfw_crash_log_append(&vol, &rep, &ring) == 0);
    exfat_entry_t ent;
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0 && !ent.is_dir);
    assert(ent.size > OPENFW_LOG_SIZE && ent.size <= OPENFW_CRASH_LOG_MAX_BYTES);

    char *rb = (char *)malloc((size_t)OPENFW_CRASH_LOG_MAX_BYTES + 1u);
    assert(rb != NULL);
    uint32_t got = 0u;
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strstr(rb, "REASON=HARDFAULT") != NULL);
    assert(strstr(rb, "FAULT=0xFA017003 PC=0x00C12345 LR=0x00C12301 CFSR=0x00008200 BFAR=0xDEADBEEF") != NULL);
    assert(strstr(rb, "BC_VALID=1 SCR=4(PLAYER) LIB=1 FLAGS=0x06 UP_MS=42500 BC_VBAT=3845 TAG=03_Jekyll.wav") != NULL);
    assert(strstr(rb, "WRAP_HEAD..\nLAST_LINE_BEFORE_CRASH\n=== END CRASH REPORT ===") != NULL);

    /* 3. Append 5 more reports (WDT_TIMEOUT & CPU1_FAULT) with invalid/valid rings -> capped <= 16 KiB */
    openfw_log_t bad_ring;
    memset(&bad_ring, 0xCC, sizeof(bad_ring));
    for (uint32_t k = 0u; k < 5u; k++) {
        rep.fault_code = (k == 4u) ? (OPENFW_FAULT_CPU1_BASE | 1u) : OPENFW_FAULT_WDT_TIMEOUT;
        rep.pc   = 0x00820000u + k;
        rep.cfsr = 31000u + k;
        rep.bfar = 5000u + k;
        snprintf(rep.bc.tag, sizeof(rep.bc.tag), "hang_%u", k);
        assert(openfw_crash_log_append(&vol, &rep, (k == 4u) ? &bad_ring : &ring) == 0);
    }
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0);
    assert(ent.size <= OPENFW_CRASH_LOG_MAX_BYTES);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strstr(rb, "[... older crash entries truncated ...]\n") != NULL);
    assert(strstr(rb, "REASON=WDT_TIMEOUT") != NULL);
    assert(strstr(rb, "NOW_MS=31003 LAST_FED_MS=5003") != NULL);
    assert(strstr(rb, "REASON=CPU1_FAULT") != NULL);
    assert(strstr(rb, "TAG=hang_4") != NULL);
    assert(strstr(rb, "--- LOG RING (unavailable) ---") != NULL);

    /* 3b. The Bluetooth hard path is a deliberate reboot: its record holds a BT fault reason and a detail, not a
     *     PC and an LR (the device report "REASON=IRQ_FAULT ... PC=0x00000006" was BT fault reason 6). */
    for (uint32_t k = 0u; k < 2u; k++) {
        rep.fault_code = k ? OPENFW_FAULT_BT_REC : OPENFW_FAULT_BT;
        rep.pc   = 6u;
        rep.lr   = k ? 172u : 0u;
        snprintf(rep.bc.tag, sizeof(rep.bc.tag), "bt_%u", k);
        assert(openfw_crash_log_append(&vol, &rep, &bad_ring) == 0);
    }
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strstr(rb, "REASON=BT_FAULT\nFAULT=0xFA0170B1 BT_REASON=6 DETAIL=0 IN_EXP=") != NULL);
    assert(strstr(rb, "REASON=BT_FAULT_REC\nFAULT=0xFA0170B3 BT_REASON=6 DETAIL=172 IN_EXP=") != NULL);
    assert(strstr(rb, "FAULT=0xFA0170B1 PC=") == NULL);

    /* 4. One-shot SD read failures (root dir, /cassini dir, and crash.log data) keep old crash.log intact
     *    and never create a duplicate /cassini directory; idempotent retry skips already-published report */
    char *saved_copy = (char *)malloc(got);
    assert(saved_copy != NULL);
    memcpy(saved_copy, rb, got);
    uint32_t saved_len = got;

    uint32_t root_lba = vol.heap_lba + ((vol.root_dir_cluster - 2u) << vol.spc_shift);
    rflt.fail_on_lba = root_lba;
    rflt.fail_once   = 1;
    snprintf(rep.bc.tag, sizeof(rep.bc.tag), "root_rd_fail");
    assert(openfw_crash_log_append(&vol, &rep, &bad_ring) == -1);
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0 && ent.size == saved_len);

    exfat_entry_t cas_dir;
    assert(exfat_find_path(&vol, "/cassini", &cas_dir) == 0 && cas_dir.is_dir);
    uint32_t cas_lba = vol.heap_lba + ((cas_dir.first_cluster - 2u) << vol.spc_shift);
    rflt.fail_on_lba = cas_lba;
    rflt.fail_once   = 1;
    snprintf(rep.bc.tag, sizeof(rep.bc.tag), "dir_rd_fail");
    assert(openfw_crash_log_append(&vol, &rep, &bad_ring) == -1);
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0 && ent.size == saved_len);
    assert(exfat_read_file(&vol, &ent, 0u, rb, saved_len, &got) == 0 && got == saved_len);
    assert(memcmp(rb, saved_copy, saved_len) == 0);

    uint32_t data_lba = vol.heap_lba + ((ent.first_cluster - 2u) << vol.spc_shift);
    rflt.fail_on_lba = data_lba;
    rflt.fail_once   = 1;
    snprintf(rep.bc.tag, sizeof(rep.bc.tag), "tail_rd_fail");
    assert(openfw_crash_log_append(&vol, &rep, &bad_ring) == -1);
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0 && ent.size == saved_len);
    assert(exfat_read_file(&vol, &ent, 0u, rb, saved_len, &got) == 0 && got == saved_len);
    assert(memcmp(rb, saved_copy, saved_len) == 0);
    free(saved_copy);

    /* Re-submitting the exact same last report ("hang_4") is idempotent (size unchanged) */
    rep.fault_code = OPENFW_FAULT_CPU1_BASE | 1u;
    rep.pc   = 0x00820004u;
    rep.cfsr = 31004u;
    rep.bfar = 5004u;
    snprintf(rep.bc.tag, sizeof(rep.bc.tag), "hang_4");
    assert(openfw_crash_log_append(&vol, &rep, &bad_ring) == 0);
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0 && ent.size == saved_len);

    /* 5. 32-bit write_idx == 0 rollover with ring_wrapped == 1 still dumps full 4096 B ring */
    openfw_log_t wrap0_ring;
    memset(&wrap0_ring, 'W', sizeof(wrap0_ring));
    wrap0_ring.magic         = OPENFW_LOG_MAGIC;
    wrap0_ring.size          = OPENFW_LOG_SIZE;
    wrap0_ring.write_idx     = 0u;
    wrap0_ring.dropped_bytes = 0u;
    rep.ring_wrapped         = 1u;
    snprintf(rep.bc.tag, sizeof(rep.bc.tag), "wrap_zero");
    assert(openfw_crash_log_append(&vol, &rep, &wrap0_ring) == 0);
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0 && ent.size <= OPENFW_CRASH_LOG_MAX_BYTES);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0);
    rb[got] = '\0';
    assert(strstr(rb, "--- LOG RING (widx=0 drop=0 len=4096) ---") != NULL);

    /* 6. Corrupt 0xC0 DataLength = UINT64_MAX (ValidDataLength = 0) never wraps uint64_t or overflows 16 KiB */
    uint8_t *csec = &disk[cas_lba * 512u];
    int patched = 0;
    for (uint32_t sl = 0u; sl + 2u < 16u; sl++) {
        uint8_t *e = csec + sl * 32u;
        if (e[0] == 0x85u && e[32] == 0xC0u && get_le32(e + 32u + 20u) == ent.first_cluster) {
            put_le64(e + 32u + 8u, 0ull);
            put_le64(e + 32u + 24u, UINT64_MAX);
            put_le16(e + 2u, test_entry_checksum(e, 1u + (uint32_t)e[1]));
            patched = 1;
            break;
        }
    }
    assert(patched == 1);
    rep.ring_wrapped = 0u;
    snprintf(rep.bc.tag, sizeof(rep.bc.tag), "corrupt_sz");
    assert(openfw_crash_log_append(&vol, &rep, &bad_ring) == 0);
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) == 0 && ent.size <= OPENFW_CRASH_LOG_MAX_BYTES);

    /* 7. Invisible to audio browsers */
    assert(openfw_is_listable_wav_entry(&ent) == 0);

    free(rb);
    free(disk);
    printf("  [PASS] Persistent /cassini/crash.log formatting, ring wrap sanitization, & <=16 KiB rotation\n");
}

static void btlog_ring_push(openfw_log_t *ring, const char *text)
{
    for (uint32_t i = 0u; text[i] != '\0'; i++) {
        ring->buf[ring->write_idx & (OPENFW_LOG_SIZE - 1u)] = text[i];
        ring->write_idx++;
    }
}

/* uart.c openfw_log_reset() as the BT task's XREC LOG,CLEAR runs it */
static void btlog_ring_reset(openfw_log_t *ring)
{
    ring->reset_widx = ring->write_idx;
    ring->reset_gen++;
    ring->write_idx = 0u;
    memset(ring->buf, 0, sizeof(ring->buf));
}

/* SD:/cassini/bt.log: what the log ring gained since the last append, under a size cap (persist.c). */
static void test_bt_log_persistence(void)
{
    enum { SECS = 512u };
    uint8_t *disk = (uint8_t *)malloc((size_t)SECS * 512u);
    assert(disk != NULL);
    init_big_exfat(disk, SECS);
    stats_disk_t sd = { disk, SECS, 0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0 };
    crash_rd_fault_t rflt = { &sd, 0xFFFFFFFFu, 0 };
    blkdev_t dev = { crash_fault_read_sectors, crash_fault_write_sectors, SECS, &rflt };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);

    openfw_log_t *ring = (openfw_log_t *)calloc(1u, sizeof(*ring));
    char *rb = (char *)malloc((size_t)OPENFW_BT_LOG_MAX_BYTES + 1u);
    assert(ring != NULL && rb != NULL);
    rtc_datetime_t dt = { 2026u, 12u, 2u, 3u, 18u, 28u, 5u };
    exfat_entry_t ent;
    uint32_t got = 0u;
    openfw_bt_log_pos_t pos = { 0u, 0u };

    /* 1. An invalid ring is refused; a valid one with nothing new writes nothing */
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 1u) == -1);
    ring->magic = OPENFW_LOG_MAGIC;
    ring->size  = OPENFW_LOG_SIZE;
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 1u) == 0);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) != 0);

    /* 2. First session: header line with time, uptime, byte count; the ring text follows; /cassini is made */
    btlog_ring_push(ring, "BT bg sync started\nBT XREC poke started (paging bonded phone)\n");
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 123456u) == 0);
    assert(pos.widx == ring->write_idx);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0 && !ent.is_dir);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strcmp(rb, "--- BT LOG 2026-12-02 18:28:05 UP_MS=123456 BYTES=62 LOST=0 ---\n"
                      "BT bg sync started\nBT XREC poke started (paging bonded phone)\n") == 0);
    uint32_t size1 = (uint32_t)ent.size;
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 123999u) == 0);   /* nothing new: the file stays */
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0 && ent.size == size1);

    /* 3. Second session: appended behind the first; a byte that is no text is replaced, a missing line end added */
    dt.minute = 30u;
    btlog_ring_push(ring, "BT bg sync stop: phone not in range (75 s)\nhalf\x01line");
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 200000u) == 0);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strncmp(rb, "--- BT LOG 2026-12-02 18:28:05 ", 31u) == 0);
    assert(strstr(rb, "paging bonded phone)\n--- BT LOG 2026-12-02 18:30:05 UP_MS=200000 BYTES=52 LOST=0 ---\n"
                      "BT bg sync stop: phone not in range (75 s)\nhalf.line\n") != NULL);
    assert(rb[got - 1u] == '\n');

    /* 4. The ring wrapped before the append: the newest 4096 bytes in order, and the loss is stated */
    for (uint32_t i = 0u; i < 100u; i++) {
        char head[32], line[64];
        snprintf(head, sizeof(head), "BT mem heap free %05u", i);
        snprintf(line, sizeof(line), "%-49s\n", head);                                 /* 50 bytes */
        btlog_ring_push(ring, line);
    }
    assert(ring->write_idx - pos.widx == 5000u);
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 300000u) == 0 && pos.widx == ring->write_idx);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    const char *blk = strstr(rb, " UP_MS=300000 BYTES=4096 LOST=904 ---\n");
    assert(blk != NULL);
    blk = strchr(blk, '\n') + 1;
    assert(strlen(blk) == 4096u);
    /* 5000 new bytes, 4096 kept: the last 46 bytes of line 18, then lines 19..99 */
    assert(strncmp(blk, "em heap free 00018 ", 19u) == 0 && strstr(blk, "heap free 00017 ") == NULL);
    assert(strncmp(blk + 4096u - 50u, "BT mem heap free 00099 ", 23u) == 0 && blk[4095] == '\n');
    for (uint32_t i = 19u; i < 99u; i++) {                                    /* in order, none twice */
        char a[40], b[40];
        snprintf(a, sizeof(a), "heap free %05u ", i);
        snprintf(b, sizeof(b), "heap free %05u ", i + 1u);
        const char *pa = strstr(blk, a);
        assert(pa != NULL && strstr(pa + 1, a) == NULL && strstr(pa, b) != NULL);
    }

    /* 5. The ring was reset (XREC log reset) right after an append: its whole content is new, nothing lost */
    btlog_ring_reset(ring);
    btlog_ring_push(ring, "after reset\n");
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 400000u) == 0 && pos.widx == 12u && pos.gen == 1u);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strstr(rb, " UP_MS=400000 BYTES=12 LOST=0 RESET ---\nafter reset\n") != NULL);

    /* 6. A read error on the old file: nothing is replaced, the ring position stays, the retry appends */
    uint32_t size_before = (uint32_t)ent.size;
    btlog_ring_push(ring, "kept for the retry\n");
    rflt.fail_on_lba = vol.heap_lba + ((ent.first_cluster - 2u) << vol.spc_shift);
    rflt.fail_once   = 1;
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 500000u) == -1 && pos.widx == 12u);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0 && ent.size == size_before);
    assert(exfat_find_path(&vol, "/cassini/bt.tmp", &ent) != 0);
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 500001u) == 0 && pos.widx == ring->write_idx);

    /* 6b. Reset with unsaved lines, and the new log passes the saved position before the next append: before the
     *     fix only the bytes past the saved position were kept, with LOST=0. Now all of the new log, the old tail
     *     that the reset dropped counted as lost, and RESET in the header. */
    uint32_t saved_before = pos.widx;
    btlog_ring_push(ring, "lost tail\n");                                     /* 10 bytes never appended */
    btlog_ring_reset(ring);
    for (uint32_t i = 0u; i < 4u; i++) {
        char line[32];
        snprintf(line, sizeof(line), "new log line %02u ........\n", i);    /* 25 bytes */
        btlog_ring_push(ring, line);
    }
    assert(ring->write_idx == 100u && ring->write_idx > saved_before);
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 550000u) == 0 && pos.widx == 100u && pos.gen == 2u);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strstr(rb, " UP_MS=550000 BYTES=100 LOST=10 RESET ---\nnew log line 00 ") != NULL);
    assert(strstr(rb, "new log line 03 ........\n") != NULL && strstr(rb, "lost tail") == NULL);
    /* two resets since the append: the old tail is not known, RESET still marks the gap */
    btlog_ring_push(ring, "x\n");
    btlog_ring_reset(ring);
    btlog_ring_reset(ring);
    btlog_ring_push(ring, "twice\n");
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 560000u) == 0 && pos.widx == 6u && pos.gen == 4u);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strstr(rb, " UP_MS=560000 BYTES=6 LOST=0 RESET ---\ntwice\n") != NULL);
    /* a reset that lost nothing and nothing new since: no block */
    btlog_ring_reset(ring);
    uint32_t size_6b = (uint32_t)ent.size;
    btlog_ring_reset(ring);
    pos.gen = ring->reset_gen - 1u;
    pos.widx = 0u;
    assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 570000u) == 0 && pos.widx == 0u && pos.gen == ring->reset_gen);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0 && ent.size == size_6b);

    /* 7. Size cap: the oldest lines go, cut at a line start behind a marker; the newest block is whole */
    for (uint32_t k = 0u; k < 20u; k++) {
        for (uint32_t i = 0u; i < 60u; i++) {
            char head[32], line[64];
            snprintf(head, sizeof(head), "BT session %02u line %02u", k, i);
            snprintf(line, sizeof(line), "%-49s\n", head);                             /* 50 bytes */
            btlog_ring_push(ring, line);
        }
        assert(openfw_bt_log_append(&vol, ring, &pos, &dt, 600000u + k) == 0);
        assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0 && ent.size <= OPENFW_BT_LOG_MAX_BYTES);
    }
    assert(ent.size > OPENFW_BT_LOG_MAX_BYTES - 4096u);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    static const char k_cut[] = "[... older Bluetooth log lines truncated ...]\n";
    assert(strncmp(rb, k_cut, sizeof(k_cut) - 1u) == 0);
    assert(strncmp(rb + sizeof(k_cut) - 1u, "BT session ", 11u) == 0 ||
           strncmp(rb + sizeof(k_cut) - 1u, "--- BT LOG ", 11u) == 0);
    assert(strstr(rb, "after reset") == NULL && strstr(rb, "BT bg sync started") == NULL);
    assert(strstr(rb, " UP_MS=600019 BYTES=3000 LOST=0 ---\nBT session 19 line 00 ") != NULL);
    assert(strncmp(rb + got - 50u, "BT session 19 line 59 ", 22u) == 0 && rb[got - 1u] == '\n');
    assert(exfat_find_path(&vol, "/cassini/bt.tmp", &ent) != 0);
    assert(exfat_find_path(&vol, "/cassini/crash.log", &ent) != 0);          /* the crash log is a file of its own */

    /* 8. A session that ends in a soft reboot (XREC REBOOT, OTA, a BT hard path): no append before it. The kept
     *    position survives in .noinit with the ring; the next boot appends the session from there. Before, the boot
     *    started at its own write_idx and the session never reached bt.log. */
    openfw_bt_log_keep_t keep;
    memset(&keep, 0, sizeof(keep));
    openfw_bt_log_pos_t bootpos;
    assert(openfw_bt_log_pos_resume(&keep, ring, 1, &bootpos) == 0 && bootpos.widx == ring->write_idx);   /* cold */
    openfw_bt_log_keep_set(&keep, &pos);                       /* the last append of the session that rebooted */
    btlog_ring_push(ring, "BT XREC REBOOT requested by the phone\n");
    btlog_ring_push(ring, "boot banner of the next boot\n");
    assert(openfw_bt_log_pos_resume(&keep, ring, 0, &bootpos) == 0);                      /* ring lost: nothing */
    assert(openfw_bt_log_pos_resume(&keep, ring, 1, &bootpos) == 1 && bootpos.widx == pos.widx &&
           bootpos.gen == pos.gen);
    assert(openfw_bt_log_append(&vol, ring, &bootpos, &dt, 700000u) == 0 && bootpos.widx == ring->write_idx);
    assert(exfat_find_path(&vol, "/cassini/bt.log", &ent) == 0);
    assert(exfat_read_file(&vol, &ent, 0u, rb, (uint32_t)ent.size, &got) == 0 && got == (uint32_t)ent.size);
    rb[got] = '\0';
    assert(strstr(rb, " UP_MS=700000 BYTES=67 LOST=0 ---\nBT XREC REBOOT requested by the phone\n") != NULL);
    openfw_bt_log_keep_set(&keep, &bootpos);
    assert(openfw_bt_log_pos_resume(&keep, ring, 1, &bootpos) == 0);                      /* nothing unsaved */
    keep.pos.widx++;                                                                       /* a torn record */
    assert(openfw_bt_log_pos_resume(&keep, ring, 1, &bootpos) == 0 && bootpos.widx == ring->write_idx);
    openfw_bt_log_pos_t ahead = { ring->write_idx + 10u, ring->reset_gen };               /* not this ring's */
    openfw_bt_log_keep_set(&keep, &ahead);
    assert(openfw_bt_log_pos_resume(&keep, ring, 1, &bootpos) == 0);
    openfw_bt_log_pos_t oldgen = { 0u, ring->reset_gen - 1u };                            /* reset since */
    openfw_bt_log_keep_set(&keep, &oldgen);
    assert(openfw_bt_log_pos_resume(&keep, ring, 1, &bootpos) == 0);

    free(rb);
    free(ring);
    free(disk);
    printf("  [PASS] Persistent /cassini/bt.log (session append, ring wrap and reset, read error, <=32 KiB cap)\n");
}

/* Phone-sync review fixes (openfw_power_policy.h) */
static void test_bt_phone_review_policy(void)
{
    printf("Testing phone-sync give-up, fault hold-off and deferred BT reboot policies...\n");

    /* A peer that authenticated and left without +XREC:SYNC (range edge, app killed): the slow retry stays armed
     * while a recording waits; only when nothing waits is it switched off. */
    assert(openfw_bt_bg_legacy_idle_slow_off(1u) == 0u);
    assert(openfw_bt_bg_slow_retry_due(0u, 0, 0, 1u, openfw_bt_bg_legacy_idle_slow_off(1u), 0u) == 1);
    assert(openfw_bt_bg_legacy_idle_slow_off(0u) == 1u);

    /* After a BT hard path (0xB1): a 1 h hold-off, not the whole boot; a second 0xB1 in a row: off for the boot */
    const uint32_t mg = OPENFW_BT_FAULT_STREAK_MAGIC;
    assert(openfw_bt_fault_streak_next(0u, 0, mg) == 0u);                 /* no BT fault: the count restarts */
    assert(openfw_bt_fault_streak_next(mg | 1u, 0, mg) == 0u);
    assert(openfw_bt_fault_streak_next(0u, 1, mg) == 1u);                 /* first 0xB1 (AON cleared, cold boot) */
    assert(openfw_bt_fault_streak_next(0x12345678u, 1, mg) == 1u);        /* no valid word: counts as none */
    assert(openfw_bt_fault_streak_next(mg | 1u, 1, mg) == 2u);            /* the attempt after the hold-off faulted */
    assert(openfw_bt_fault_streak_next(mg | 0xFFFFu, 1, mg) == 0xFFFFu);  /* saturates */
    assert(openfw_bt_fault_start_allowed(0, 0u, 0u) == 1);
    assert(openfw_bt_fault_start_allowed(1, 1u, 0u) == 0);
    assert(openfw_bt_fault_start_allowed(1, 1u, OPENFW_BT_FAULT_HOLDOFF_MS - 1u) == 0);
    assert(openfw_bt_fault_start_allowed(1, 1u, OPENFW_BT_FAULT_HOLDOFF_MS) == 1);   /* a charger boot of days */
    assert(openfw_bt_fault_start_allowed(1, 2u, OPENFW_BT_FAULT_HOLDOFF_MS * 24u) == 0);
    assert(OPENFW_BT_FAULT_HOLDOFF_MS == 3600000u);

    /* The deferred BT reboot after a parked fault: idle (no recording, REC switch off) settled for 5 s without a key,
     * at most 30 s of idle; the clock restarts whenever idle ends (REC on again within a second: no reboot) */
    assert(openfw_bt_park_idle_since(0u, 0, 9000u) == 0u);
    assert(openfw_bt_park_idle_since(0u, 1, 9000u) == 9000u);
    assert(openfw_bt_park_idle_since(9000u, 1, 9500u) == 9000u);
    assert(openfw_bt_park_idle_since(9000u, 0, 10000u) == 0u);           /* REC on again / switch left on */
    assert(openfw_bt_park_idle_since(0u, 1, 0u) == 1u);
    assert(!openfw_bt_park_reboot_due(0u, 0, 0u, 500000u));                /* not idle */
    assert(!openfw_bt_park_reboot_due(9000u, 0, 0u, 9001u));               /* milliseconds after REC stopped */
    assert(!openfw_bt_park_reboot_due(9000u, 0, 0u, 9000u + OPENFW_BT_PARK_SETTLE_MS - 1u));
    assert(openfw_bt_park_reboot_due(9000u, 0, 0u, 9000u + OPENFW_BT_PARK_SETTLE_MS));
    assert(!openfw_bt_park_reboot_due(9000u, 1, 13000u, 15000u));          /* a key 2 s ago */
    assert(openfw_bt_park_reboot_due(9000u, 1, 13000u, 18000u));           /* 5 s after the last key */
    assert(!openfw_bt_park_reboot_due(9000u, 1, 15001u, 15000u));          /* key stamped after now: fresh */
    assert(openfw_bt_park_reboot_due(9000u, 1, 38900u, 9000u + OPENFW_BT_PARK_MAX_WAIT_MS));   /* bounded */
    assert(!openfw_bt_park_reboot_due(0xFFFFF000u, 0, 0u, 0x00000100u));    /* wrap: 4.3 s idle */
    assert(openfw_bt_park_reboot_due(0xFFFFF000u, 0, 0u, 0x00000400u));     /* wrap: 5.1 s idle */
    assert(OPENFW_BT_PARK_SETTLE_MS == 5000u && OPENFW_BT_PARK_MAX_WAIT_MS == 30000u);
    printf("  [PASS] phone-sync policies\n");
}

typedef struct {
    const uint8_t *buf;
    uint64_t       len;
} core_mp3_mem_t;

static int core_mp3_read_cb(void *user, uint64_t off, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    const core_mp3_mem_t *m = (const core_mp3_mem_t *)user;
    if (off >= m->len) {
        *out_got = 0u;
        return -1;
    }
    uint32_t avail = (uint32_t)((m->len - off > (uint64_t)len) ? len : (m->len - off));
    memcpy(dst, m->buf + off, avail);
    *out_got = avail;
    return 0;
}

static void test_mp3_probe_and_browse(void)
{
    printf("Testing MP3 stream probing, Xing TOC seeking, and browse filter...\n");
    uint8_t work[512];
    mp3_stream_info_t info;

    /* 1. Raw CBR 16 kHz mono 32 kbps MP3 (12 frames = 6,912 samples = 432 ms) */
    core_mp3_mem_t raw_m = { g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono) };
    assert(mp3_probe_stream(core_mp3_read_cb, &raw_m, raw_m.len, work, sizeof(work), &info) == 0);
    assert(info.sample_rate == 16000u && info.channels == 1u && info.layer == 3u);
    assert(info.samples_per_frame == 576u && info.bitrate_kbps == 32u);
    assert(info.audio_offset == 0u && info.audio_bytes == sizeof(g_test_mp3_16k_mono));
    assert(info.total_samples == 6912u && info.duration_ms == 432u);

    /* 2. Large 70 KiB ID3v2 header (e.g. embedded album art) + MP3 + 128 B ID3v1 "TAG" trailer */
    uint32_t id3_body = 70000u;
    size_t   big_sz   = 10u + id3_body + sizeof(g_test_mp3_16k_mono) + 128u;
    uint8_t *big      = (uint8_t *)calloc(1u, big_sz);
    assert(big != NULL);
    big[0] = 'I'; big[1] = 'D'; big[2] = '3';
    big[3] = 4u;  big[4] = 0u;  big[5] = 0u;
    big[6] = (uint8_t)((id3_body >> 21) & 0x7Fu);
    big[7] = (uint8_t)((id3_body >> 14) & 0x7Fu);
    big[8] = (uint8_t)((id3_body >> 7)  & 0x7Fu);
    big[9] = (uint8_t)(id3_body & 0x7Fu);
    /* Put fake MPEG sync inside ID3v2 body to prove O(1) synchsafe skip never false-syncs on cover art */
    memcpy(big + 128u, g_test_mp3_16k_mono, 32u);
    memcpy(big + 10u + id3_body, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
    memcpy(big + 10u + id3_body + sizeof(g_test_mp3_16k_mono), "TAGTitle", 8u);
    core_mp3_mem_t big_m = { big, big_sz };
    assert(mp3_probe_stream(core_mp3_read_cb, &big_m, big_m.len, work, sizeof(work), &info) == 0);
    assert(info.audio_offset == 10u + id3_body);
    assert(info.audio_bytes == sizeof(g_test_mp3_16k_mono));
    assert(info.total_samples == 6912u);
    free(big);

    /* 3. Xing VBR header + 100-entry TOC interpolation */
    uint8_t xing_mp3[144u + sizeof(g_test_mp3_16k_mono)];
    memset(xing_mp3, 0, sizeof(xing_mp3));
    /* MPEG-2 16 kHz mono 32 kbps header (144 B frame, side info = 9 B -> Xing at offset 4 + 9 = 13) */
    xing_mp3[0] = 0xFFu; xing_mp3[1] = 0xF3u; xing_mp3[2] = 0x48u; xing_mp3[3] = 0xC4u;
    memcpy(&xing_mp3[13], "Xing", 4u);
    xing_mp3[20] = 0x07u; /* FRAMES | BYTES | TOC */
    xing_mp3[24] = 12u;   /* 12 audio frames */
    uint32_t xb = (uint32_t)sizeof(xing_mp3);
    xing_mp3[25] = (uint8_t)(xb >> 24); xing_mp3[26] = (uint8_t)(xb >> 16);
    xing_mp3[27] = (uint8_t)(xb >> 8);  xing_mp3[28] = (uint8_t)xb;
    for (uint32_t t = 0u; t < 100u; t++) {
        uint32_t off_in_xb = (t == 0u) ? 0u : (144u + (t * (uint32_t)sizeof(g_test_mp3_16k_mono)) / 100u);
        xing_mp3[29u + t] = (uint8_t)((off_in_xb * 256u) / xb);
    }
    memcpy(xing_mp3 + 144u, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
    core_mp3_mem_t x_m = { xing_mp3, sizeof(xing_mp3) };
    assert(mp3_probe_stream(core_mp3_read_cb, &x_m, x_m.len, work, sizeof(work), &info) == 0);
    assert(info.is_vbr == 1u && info.has_toc == 1u);
    assert(info.audio_offset == 144u && info.audio_bytes == sizeof(g_test_mp3_16k_mono));
    assert(info.total_samples == 12u * 576u);
    uint32_t mid_off = mp3_seek_byte_offset(&info, info.total_samples / 2u);
    assert(mid_off >= 840u && mid_off <= 888u);

    /* 4. Browse filter: >=24B .mp3 listed, <24B stub ignored, .mp3 stripped from display stem */
    exfat_entry_t ok_mp3 = { .size = 1728u };
    strcpy(ok_mp3.name, "01_Chapter_One.MP3");
    assert(openfw_is_listable_wav_entry(&ok_mp3) == 1);
    assert(openfw_unprobed_duration_sec(&ok_mp3) == 0u);
    exfat_entry_t tiny_mp3 = { .size = 3u };
    strcpy(tiny_mp3.name, "notes.mp3");
    assert(openfw_is_listable_wav_entry(&tiny_mp3) == 0);
    ui_file_entry_t fe;
    memset(&fe, 0, sizeof(fe));
    strcpy(fe.filename, "01_Chapter_One.mp3");
    char title[32];
    openfw_format_entry_title(title, (int)sizeof(title), &fe);
    assert(strcmp(title, "01 Chapter One") == 0);

    /* 5. Independent ffmpeg mp3float golden sample check + 61-byte streaming decode (mp3_decode_frame_ex) */
    {
        static mp3_dec_t     dec;
        static mp3_scratch_t scr;
        static int16_t       pcm_all[12u * 576u];
        uint8_t              stream_buf[2048];
        int                  in_len = 0;
        size_t               src_pos = 0u;
        size_t               out_samples = 0u;
        mp3_dec_init(&dec);
        for (;;) {
            while (src_pos < sizeof(g_test_mp3_16k_mono) && in_len + 61 <= (int)sizeof(stream_buf)) {
                size_t chunk = sizeof(g_test_mp3_16k_mono) - src_pos;
                if (chunk > 61u) chunk = 61u;
                memcpy(stream_buf + in_len, g_test_mp3_16k_mono + src_pos, chunk);
                in_len  += (int)chunk;
                src_pos += chunk;
            }
            int at_eof = (src_pos >= sizeof(g_test_mp3_16k_mono)) ? 1 : 0;
            mp3_frame_info_t fi;
            int ns = mp3_decode_frame_ex(&dec, &scr, stream_buf, in_len, at_eof,
                                         pcm_all + out_samples, &fi);
            if (ns > 0) {
                assert(ns == 576 && fi.frame_bytes == 144);
                out_samples += (size_t)ns;
                memmove(stream_buf, stream_buf + fi.frame_bytes, (size_t)(in_len - fi.frame_bytes));
                in_len -= fi.frame_bytes;
            } else if (fi.frame_bytes > 0) {
                memmove(stream_buf, stream_buf + fi.frame_bytes, (size_t)(in_len - fi.frame_bytes));
                in_len -= fi.frame_bytes;
            } else {
                assert(at_eof && in_len == 0);
                break;
            }
        }
        assert(out_samples == 12u * 576u);
        for (size_t g = 0u; g < sizeof(g_test_mp3_16k_golden) / sizeof(g_test_mp3_16k_golden[0]); g++) {
            int diff = (int)pcm_all[g_test_mp3_16k_golden[g].idx] - (int)g_test_mp3_16k_golden[g].val;
            if (diff < 0) diff = -diff;
            assert(diff <= 1);
        }
    }

    /* 6. 8 kHz MPEG-2.5 mixed-block regression (g_scf_mixed[1] + L3_reorder bounds under ASan/UBSan) */
    {
        static mp3_dec_t     dec8;
        static mp3_scratch_t scr8;
        int16_t              pcm8[576];
        mp3_frame_info_t     fi8;
        mp3_dec_init(&dec8);
        int n0 = mp3_decode_frame(&dec8, &scr8, g_test_mp3_8k_mixed, (int)sizeof(g_test_mp3_8k_mixed), pcm8, &fi8);
        assert(n0 == 576 && fi8.hz == 8000 && fi8.channels == 1 && fi8.frame_bytes == 288);
    }

    /* 7. LAME/Xing gapless VBR: exact lead_skip, total_samples == 2500, and <= 1 LSB vs ffmpeg mp3float */
    {
        uint8_t work2k[2048];
        core_mp3_mem_t vm = { g_test_mp3_16k_vbr_lame, sizeof(g_test_mp3_16k_vbr_lame) };
        assert(mp3_probe_stream(core_mp3_read_cb, &vm, vm.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.duration_exact == 1u && info.has_toc == 1u);
        assert(info.lead_skip > 529u && info.total_samples == 2500u);
        static mp3_dec_t     vdec;
        static mp3_scratch_t vscr;
        static int16_t       vpcm[8u * 576u];
        mp3_dec_init(&vdec);
        size_t pos = info.audio_offset, raw_out = 0u;
        while (pos < sizeof(g_test_mp3_16k_vbr_lame)) {
            mp3_frame_info_t fi;
            int ns = mp3_decode_frame(&vdec, &vscr, g_test_mp3_16k_vbr_lame + pos,
                                      (int)(sizeof(g_test_mp3_16k_vbr_lame) - pos),
                                      vpcm + raw_out, &fi);
            if (ns <= 0) break;
            raw_out += (size_t)ns;
            pos     += (size_t)fi.frame_bytes;
        }
        assert(raw_out >= (size_t)info.lead_skip + (size_t)info.total_samples);
        const int16_t *trimmed = vpcm + info.lead_skip;
        for (size_t g = 0u; g < sizeof(g_test_mp3_16k_vbr_golden) / sizeof(g_test_mp3_16k_vbr_golden[0]); g++) {
            int diff = (int)trimmed[g_test_mp3_16k_vbr_golden[g].idx] - (int)g_test_mp3_16k_vbr_golden[g].val;
            if (diff < 0) diff = -diff;
            assert(diff <= 1);
        }
    }

    /* 8. Xing non-monotonic TOC rejection, VBRI v1 TOC normalization, chained ID3v2 (>32 rejected),
     *    152 B tiny-frame + ID3v1 & APEv2+ID3v1 stripping, and >= 4 GiB rejection */
    {
        uint8_t work2k[4096];
        /* Non-monotonic Xing TOC -> has_toc cleared */
        uint8_t bad_toc[sizeof(xing_mp3)];
        memcpy(bad_toc, xing_mp3, sizeof(xing_mp3));
        bad_toc[29u + 50u] = 10u;
        core_mp3_mem_t btm = { bad_toc, sizeof(bad_toc) };
        assert(mp3_probe_stream(core_mp3_read_cb, &btm, btm.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.has_toc == 0u && info.total_samples == 12u * 576u);

        /* Fraunhofer VBRI v1 header at offset 4 + 32 = 36 (strictly num_ent = 4 declared entries;
         * trailing non-zero bytes after entry 3 must NOT inflate cum_total or distort seek offsets) */
        uint8_t vbri_mp3[144u + sizeof(g_test_mp3_16k_mono)];
        memset(vbri_mp3, 0, sizeof(vbri_mp3));
        vbri_mp3[0] = 0xFFu; vbri_mp3[1] = 0xF3u; vbri_mp3[2] = 0x48u; vbri_mp3[3] = 0xC4u;
        memcpy(&vbri_mp3[36], "VBRI", 4u);
        vbri_mp3[41] = 1u; /* version 1 */
        uint32_t vb_tot = (uint32_t)sizeof(vbri_mp3);
        vbri_mp3[46] = (uint8_t)(vb_tot >> 24); vbri_mp3[47] = (uint8_t)(vb_tot >> 16);
        vbri_mp3[48] = (uint8_t)(vb_tot >> 8);  vbri_mp3[49] = (uint8_t)vb_tot;
        vbri_mp3[53] = 12u; /* 12 frames */
        vbri_mp3[55] = 4u;  /* 4 declared table entries */
        vbri_mp3[57] = 1u;  /* scale = 1 */
        vbri_mp3[59] = 2u;  /* 2 bytes per entry */
        vbri_mp3[61] = 3u;  /* 3 frames per entry */
        put_be16(&vbri_mp3[62], 432u);
        put_be16(&vbri_mp3[64], 432u);
        put_be16(&vbri_mp3[66], 432u);
        put_be16(&vbri_mp3[68], 576u);
        put_be16(&vbri_mp3[70], 60000u); /* non-zero bytes past declared num_ent=4 MUST be ignored! */
        memcpy(vbri_mp3 + 144u, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        core_mp3_mem_t vbm = { vbri_mp3, sizeof(vbri_mp3) };
        assert(mp3_probe_stream(core_mp3_read_cb, &vbm, vbm.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.is_vbr == 1u && info.has_toc == 1u && info.total_samples == 12u * 576u);
        uint32_t vb_mid = mp3_seek_byte_offset(&info, info.total_samples / 2u);
        assert(vb_mid >= 700u && vb_mid <= 760u);

        /* VBRI under-covered table (num_ent=1 * f_per_ent=6 < total_frames=12) MUST clear has_toc == 0 */
        uint8_t vbri_short[sizeof(vbri_mp3)];
        memcpy(vbri_short, vbri_mp3, sizeof(vbri_short));
        vbri_short[55] = 1u; /* num_ent = 1 */
        vbri_short[61] = 6u; /* f_per_ent = 6 -> covers only 6 of 12 frames */
        put_be16(&vbri_short[62], (uint16_t)sizeof(vbri_short));
        core_mp3_mem_t vbsm = { vbri_short, sizeof(vbri_short) };
        assert(mp3_probe_stream(core_mp3_read_cb, &vbsm, vbsm.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.has_toc == 0u);

        /* VBRI excess-segments table ((num_ent - 1) * f_per_ent >= total_frames) MUST also clear has_toc == 0 */
        uint8_t vbri_excess[sizeof(vbri_mp3)];
        memcpy(vbri_excess, vbri_mp3, sizeof(vbri_excess));
        vbri_excess[55] = 2u;  /* num_ent = 2 */
        vbri_excess[61] = 12u; /* f_per_ent = 12 -> (2 - 1) * 12 == 12 is NOT < 12 */
        put_be16(&vbri_excess[62], (uint16_t)(sizeof(vbri_excess) / 2u));
        put_be16(&vbri_excess[64], (uint16_t)(sizeof(vbri_excess) / 2u));
        core_mp3_mem_t vbem = { vbri_excess, sizeof(vbri_excess) };
        assert(mp3_probe_stream(core_mp3_read_cb, &vbem, vbem.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.has_toc == 0u);

        /* Chained ID3v2: 2 tags (second with v2.4 "3DI" footer flag 0x10) succeed; 33 tags rejected */
        uint8_t chain2[30u + sizeof(g_test_mp3_16k_mono)];
        memset(chain2, 0, sizeof(chain2));
        memcpy(&chain2[0], "ID3\x03\x00\x00\x00\x00\x00\x00", 10u);
        memcpy(&chain2[10], "ID3\x04\x00\x10\x00\x00\x00\x00", 10u);
        memcpy(&chain2[20], "3DI\x04\x00\x10\x00\x00\x00\x00", 10u);
        memcpy(&chain2[30], g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        core_mp3_mem_t c2m = { chain2, sizeof(chain2) };
        assert(mp3_probe_stream(core_mp3_read_cb, &c2m, c2m.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.audio_offset == 30u);

        uint8_t chain33[33u * 10u + sizeof(g_test_mp3_16k_mono)];
        for (uint32_t t = 0u; t < 33u; t++) {
            memcpy(&chain33[t * 10u], "ID3\x03\x00\x00\x00\x00\x00\x00", 10u);
        }
        memcpy(&chain33[330], g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        core_mp3_mem_t c33m = { chain33, sizeof(chain33) };
        assert(mp3_probe_stream(core_mp3_read_cb, &c33m, c33m.len, work2k, sizeof(work2k), &info) == -1);

        /* Stacked APEv2 (32B header + 16B valid item + 32B footer = 80B) + ID3v1 (128B) stripped cleanly */
        uint8_t ape_id3[sizeof(g_test_mp3_16k_mono) + 80u + 128u];
        memset(ape_id3, 0, sizeof(ape_id3));
        memcpy(ape_id3, g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        uint8_t *ape_h = ape_id3 + sizeof(g_test_mp3_16k_mono);
        memcpy(ape_h, "APETAGEX", 8u);
        put_le32(ape_h + 8u, 2000u);
        put_le32(ape_h + 12u, 48u); /* tag size excluding header = 16B item + 32B footer */
        put_le32(ape_h + 16u, 1u);  /* 1 item */
        put_le32(ape_h + 20u, 0xA0000000u); /* has header, is header */
        uint8_t *ape_it = ape_h + 32u;
        put_le32(ape_it + 0u, 2u);  /* 2-byte UTF-8 value */
        put_le32(ape_it + 4u, 0u);  /* UTF-8 text item flags */
        memcpy(ape_it + 8u, "Title\0Hi", 8u); /* 6B key+NUL + 2B value = 16B item total */
        uint8_t *ape_f = ape_h + 32u + 16u;
        memcpy(ape_f, "APETAGEX", 8u);
        put_le32(ape_f + 8u, 2000u);
        put_le32(ape_f + 12u, 48u);
        put_le32(ape_f + 16u, 1u);
        put_le32(ape_f + 20u, 0x80000000u); /* has header, is footer */
        memcpy(ape_f + 32u, "TAG+Song", 8u); /* ID3v1 title starting with '+' MUST still strip cleanly! */
        core_mp3_mem_t aim = { ape_id3, sizeof(ape_id3) };
        assert(mp3_probe_stream(core_mp3_read_cb, &aim, aim.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.audio_bytes == sizeof(g_test_mp3_16k_mono));
        assert(mp3_validate_stream(core_mp3_read_cb, &aim, aim.len, work2k, MP3_VALIDATE_WORK_MIN - 1u, &info) == -1);
        assert(mp3_validate_stream(core_mp3_read_cb, &aim, aim.len, work2k, sizeof(work2k), &info) == 0);

        /* Fake APEv2 footer (claiming has_header=1, ape_sz=32) after a 32-byte partial 3rd frame MUST fail validation! */
        uint8_t fake_ape[2u * 144u + 32u + 32u];
        memset(fake_ape, 0u, sizeof(fake_ape));
        memcpy(fake_ape, g_test_mp3_16k_mono, 2u * 144u);
        memcpy(fake_ape + 2u * 144u, g_test_mp3_16k_mono, 32u); /* partial 3rd MPEG frame */
        uint8_t *ff = fake_ape + 2u * 144u + 32u;
        memcpy(ff, "APETAGEX", 8u);
        put_le32(ff + 8u, 2000u);
        put_le32(ff + 12u, 32u);
        put_le32(ff + 16u, 0u);
        put_le32(ff + 20u, 0x80000000u); /* claims header exists at -64 (the partial frame!) */
        core_mp3_mem_t fape_m = { fake_ape, sizeof(fake_ape) };
        assert(mp3_validate_stream(core_mp3_read_cb, &fape_m, fape_m.len, work2k, sizeof(work2k), &info) == -1);

        /* >64-frame CBR prefix without Xing/VBRI keeps duration_exact == 0; mp3_validate_stream checks 100% of frames */
        uint8_t cbr72[6u * sizeof(g_test_mp3_16k_mono) + 144u];
        for (uint32_t b = 0u; b < 6u; b++) {
            memcpy(cbr72 + b * sizeof(g_test_mp3_16k_mono), g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
        }
        core_mp3_mem_t c72_ok = { cbr72, 6u * sizeof(g_test_mp3_16k_mono) };
        assert(mp3_probe_stream(core_mp3_read_cb, &c72_ok, c72_ok.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.duration_exact == 0u && info.total_samples == 72u * 576u);
        assert(mp3_validate_stream(core_mp3_read_cb, &c72_ok, c72_ok.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.duration_exact == 1u && info.total_samples == 72u * 576u);

        /* Corruption after frame 72 (or 4 zero bytes followed by non-zero data) MUST fail mp3_validate_stream */
        memset(cbr72 + 6u * sizeof(g_test_mp3_16k_mono), 0x55u, 144u);
        core_mp3_mem_t c72_bad = { cbr72, sizeof(cbr72) };
        assert(mp3_validate_stream(core_mp3_read_cb, &c72_bad, c72_bad.len, work2k, sizeof(work2k), &info) == -1);
        memset(cbr72 + 6u * sizeof(g_test_mp3_16k_mono), 0u, 8u);
        assert(mp3_validate_stream(core_mp3_read_cb, &c72_bad, c72_bad.len, work2k, sizeof(work2k), &info) == -1);

        /* 2 valid frames + 32-byte truncated partial 3rd frame: lenient probe trims for playback,
         * but strict mp3_validate_stream MUST reject the truncated stream! */
        uint8_t trunc3[2u * 144u + 32u];
        memcpy(trunc3, g_test_mp3_16k_mono, 2u * 144u);
        memcpy(trunc3 + 2u * 144u, g_test_mp3_16k_mono, 32u);
        core_mp3_mem_t tr3_m = { trunc3, sizeof(trunc3) };
        assert(mp3_probe_stream(core_mp3_read_cb, &tr3_m, tr3_m.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.audio_bytes == 2u * 144u);
        assert(mp3_validate_stream(core_mp3_read_cb, &tr3_m, tr3_m.len, work2k, sizeof(work2k), &info) == -1);

        /* Frame 0 with main_data_begin > 0 (bit-reservoir underflow) MUST fail mp3_validate_stream */
        uint8_t bad_res[2u * 144u];
        memset(bad_res, 0u, sizeof(bad_res));
        bad_res[0] = 0xFFu; bad_res[1] = 0xF3u; bad_res[2] = 0x48u; bad_res[3] = 0xC4u;
        bad_res[4] = 0x10u; /* main_data_begin = 16 B with 0 B reservoir available */
        bad_res[144] = 0xFFu; bad_res[145] = 0xF3u; bad_res[146] = 0x48u; bad_res[147] = 0xC4u;
        core_mp3_mem_t br_m = { bad_res, sizeof(bad_res) };
        assert(mp3_validate_stream(core_mp3_read_cb, &br_m, br_m.len, work2k, sizeof(work2k), &info) == -1);

        /* Layer-III granule whose scalefac_compress bits exceed part_23_length=0 MUST fail mp3_validate_stream */
        uint8_t bad_scf[2u * 144u];
        memset(bad_scf, 0u, sizeof(bad_scf));
        bad_scf[0] = 0xFFu; bad_scf[1] = 0xF3u; bad_scf[2] = 0x48u; bad_scf[3] = 0xC4u;
        bad_scf[9] = 0x02u; /* scalefac_compress = 1 (scf_size[3] = 1 -> 10 bits) while part_23_length = 0 */
        bad_scf[144] = 0xFFu; bad_scf[145] = 0xF3u; bad_scf[146] = 0x48u; bad_scf[147] = 0xC4u;
        core_mp3_mem_t bs_m = { bad_scf, sizeof(bad_scf) };
        assert(mp3_validate_stream(core_mp3_read_cb, &bs_m, bs_m.len, work2k, sizeof(work2k), &info) == -1);

        /* Incomplete Layer-III Huffman codeword (big_values=1, table 1, part_23_length=1, payload bit '0' -> 3-bit code)
         * MUST fail mp3_validate_stream, whereas payload bit '1' (1-bit '(0,0)' code in table 1) succeeds! */
        uint8_t huff_chk[2u * 144u];
        memset(huff_chk, 0u, sizeof(huff_chk));
        huff_chk[0] = 0xFFu; huff_chk[1] = 0xF3u; huff_chk[2] = 0x48u; huff_chk[3] = 0xC4u;
        huff_chk[6]  = 0x08u; /* part_23_length = 1 */
        huff_chk[7]  = 0x04u; /* big_values = 1 */
        huff_chk[10] = 0x08u; /* table_select[0] = 1 */
        huff_chk[13] = 0x00u; /* bit '0' -> incomplete 3-bit codeword in table 1 */
        huff_chk[144] = 0xFFu; huff_chk[145] = 0xF3u; huff_chk[146] = 0x48u; huff_chk[147] = 0xC4u;
        core_mp3_mem_t hc_m = { huff_chk, sizeof(huff_chk) };
        assert(mp3_validate_stream(core_mp3_read_cb, &hc_m, hc_m.len, work2k, sizeof(work2k), &info) == -1);
        huff_chk[13] = 0x80u; /* bit '1' -> complete 1-bit '(0,0)' codeword in table 1 */
        assert(mp3_validate_stream(core_mp3_read_cb, &hc_m, hc_m.len, work2k, sizeof(work2k), &info) == 0);

        /* Under-reported Xing vbr_bytes_raw bisecting a complete physical frame whose final 10 bytes are 0x00
         * MUST NOT discard the 3rd audio frame in mp3_probe_stream */
        uint8_t xing_bisect[4u * 144u];
        memset(xing_bisect, 0u, sizeof(xing_bisect));
        for (uint32_t f = 0u; f < 4u; f++) {
            xing_bisect[f * 144u + 0u] = 0xFFu;
            xing_bisect[f * 144u + 1u] = 0xF3u;
            xing_bisect[f * 144u + 2u] = 0x48u;
            xing_bisect[f * 144u + 3u] = 0xC4u;
        }
        memcpy(&xing_bisect[13], "Xing", 4u);
        xing_bisect[20] = 0x03u; /* frames + bytes */
        xing_bisect[24] = 3u;    /* 3 audio frames */
        put_be16(&xing_bisect[27], 566u); /* 566 instead of 576: bisects last 10 zero bytes of frame 3! */
        core_mp3_mem_t xbm = { xing_bisect, sizeof(xing_bisect) };
        assert(mp3_probe_stream(core_mp3_read_cb, &xbm, xbm.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.audio_bytes == 3u * 144u && info.total_samples == 3u * 576u);

        /* Short malformed Layer-I frame with max subband allocations (tests UB-free get_bits bounds under UBSan/ASan) */
        uint8_t bad_l1[2u * 48u];
        memset(bad_l1, 0xEEu, sizeof(bad_l1)); /* 0xE = 14 -> max valid 15-bit Layer-I subband allocation across all 32 bands */
        bad_l1[0] = 0xFFu; bad_l1[1] = 0xF7u; bad_l1[2] = 0x40u; bad_l1[3] = 0xC4u; /* MPEG-2 Layer-I 32 kbps 22.05 kHz mono -> 48 B */
        bad_l1[48] = 0xFFu; bad_l1[49] = 0xF7u; bad_l1[50] = 0x40u; bad_l1[51] = 0xC4u;
        core_mp3_mem_t bl1_m = { bad_l1, sizeof(bad_l1) };
        assert(mp3_validate_stream(core_mp3_read_cb, &bl1_m, bl1_m.len, work2k, sizeof(work2k), &info) == -1);
        mp3_dec_t l1_dec;
        mp3_scratch_t l1_scr;
        mp3_frame_info_t l1_fi;
        int16_t l1_pcm[MP3_MAX_SAMPLES_PER_FRAME];
        mp3_dec_init(&l1_dec);
        assert(mp3_decode_frame(&l1_dec, &l1_scr, bad_l1, (int)sizeof(bad_l1), l1_pcm, &l1_fi) == 0);

        /* Layer-I 12-sample-group validation: two 32-byte FF FF 14 C0 frames (MPEG-1 Layer I, 32 kbps, 48 kHz mono)
         * with first allocation nibble 0xE (ba = 15 -> 134 alloc/scf bits + 12 * 15 = 180 sample bits = 314 > 224)
         * fail decode AND MUST be rejected by mp3_validate_stream (4 groups = 60 bits would falsely fit in 224!). */
        uint8_t bad_l1_12g[64];
        memset(bad_l1_12g, 0u, sizeof(bad_l1_12g));
        for (unsigned fi = 0u; fi < 2u; fi++) {
            uint8_t *f = &bad_l1_12g[fi * 32u];
            f[0] = 0xFFu; f[1] = 0xFFu; f[2] = 0x14u; f[3] = 0xC0u;
            f[4] = 0xE0u;
        }
        mp3_dec_init(&l1_dec);
        assert(mp3_decode_frame(&l1_dec, &l1_scr, bad_l1_12g, 32, l1_pcm, &l1_fi) == 0);
        core_mp3_mem_t bad_l1_12g_m = { bad_l1_12g, sizeof(bad_l1_12g) };
        assert(mp3_validate_stream(core_mp3_read_cb, &bad_l1_12g_m, bad_l1_12g_m.len, work2k, sizeof(work2k), &info) == -1);

        /* Same 0xE0 allocation in a 160 kbps 48 kHz mono Layer-I frame (160 B -> 1248 payload bits >= 314) decodes 384 samples & validates */
        uint8_t ok_l1_12g[320];
        memset(ok_l1_12g, 0u, sizeof(ok_l1_12g));
        for (unsigned fi = 0u; fi < 2u; fi++) {
            uint8_t *f = &ok_l1_12g[fi * 160u];
            f[0] = 0xFFu; f[1] = 0xFFu; f[2] = 0x54u; f[3] = 0xC0u; /* bitrate idx 5 = 160 kbps -> 160 B */
            f[4] = 0xE0u;
        }
        mp3_dec_init(&l1_dec);
        assert(mp3_decode_frame(&l1_dec, &l1_scr, ok_l1_12g, 160, l1_pcm, &l1_fi) == 384);
        core_mp3_mem_t ok_l1_12g_m = { ok_l1_12g, sizeof(ok_l1_12g) };
        assert(mp3_validate_stream(core_mp3_read_cb, &ok_l1_12g_m, ok_l1_12g_m.len, work2k, sizeof(work2k), &info) == 0);

        /* MPEG-1 private bits MUST NOT leak into Granule-0 scfsi (both mono 5-bit private=0x1F and stereo 3-bit private=0x07):
         * with scalefac_compress=1 (part2_bits = 10 when scfsi=0), part_23_length=9 (<10) MUST fail validation while
         * part_23_length=10 MUST pass validation and decode 1152 samples. */
        for (int is_st = 0; is_st <= 1; is_st++) {
            for (int p23_val = 9; p23_val <= 10; p23_val++) {
                uint8_t priv_mp3[2u * 417u];
                memset(priv_mp3, 0xFFu, sizeof(priv_mp3));
                for (unsigned fi = 0u; fi < 2u; fi++) {
                    uint8_t *f = &priv_mp3[fi * 417u];
                    uint32_t side_bytes = is_st ? 32u : 17u;
                    f[0] = 0xFFu; f[1] = 0xFBu; f[2] = 0x90u; f[3] = is_st ? 0x04u : 0xC4u;
                    memset(f + 4u, 0u, side_bytes);
                    uint32_t bp = 0u;
                    #define PUT_SIDE_BIT(v) do { \
                        if (v) f[4u + (bp >> 3)] |= (uint8_t)(0x80u >> (bp & 7u)); \
                        bp++; \
                    } while (0)
                    #define PUT_SIDE_BITS(val, nb) do { \
                        for (int _b = (nb) - 1; _b >= 0; _b--) PUT_SIDE_BIT(((uint32_t)(val) >> _b) & 1u); \
                    } while (0)
                    PUT_SIDE_BITS(0u, 9);                        /* main_data_begin = 0 */
                    PUT_SIDE_BITS(is_st ? 0x7u : 0x1Fu, is_st ? 3 : 5); /* all private bits = 1 */
                    PUT_SIDE_BITS(0u, is_st ? 8 : 4);            /* scfsi = 0 */
                    int ngr_ch = is_st ? 4 : 2;
                    int target_g = is_st ? 1 : 0;                /* mono Gr0Ch0 or stereo Gr0Ch1 */
                    for (int gi = 0; gi < ngr_ch; gi++) {
                        PUT_SIDE_BITS((gi == target_g) ? (uint32_t)p23_val : 0u, 12); /* part_23_length */
                        PUT_SIDE_BITS(0u, 9);                    /* big_values = 0 */
                        PUT_SIDE_BITS(100u, 8);                  /* global_gain */
                        PUT_SIDE_BITS((gi == target_g) ? 1u : 0u, 4); /* scalefac_compress = 1 -> 10 bits */
                        PUT_SIDE_BITS(0u, 1 + 15 + 7 + 3);       /* long block, tables=0, regions=0, flags=0 */
                    }
                    assert(bp == side_bytes * 8u);
                    #undef PUT_SIDE_BITS
                    #undef PUT_SIDE_BIT
                }
                core_mp3_mem_t priv_m = { priv_mp3, sizeof(priv_mp3) };
                if (p23_val == 9) {
                    assert(mp3_validate_stream(core_mp3_read_cb, &priv_m, priv_m.len, work2k, sizeof(work2k), &info) == -1);
                } else {
                    assert(mp3_validate_stream(core_mp3_read_cb, &priv_m, priv_m.len, work2k, sizeof(work2k), &info) == 0);
                    mp3_dec_init(&l1_dec);
                    assert(mp3_decode_frame(&l1_dec, &l1_scr, priv_mp3, 417, l1_pcm, &l1_fi) == 1152);
                }
            }
        }

        /* Frame-boundary-truncated Xing stream (144 B Xing frame advertising 12 audio frames followed by only 2 valid
         * 144 B audio frames): lenient mp3_probe_stream falls back to physical 2 frames for best-effort playback, while
         * strict mp3_validate_stream MUST reject the mismatch (-1). */
        uint8_t trunc_xing[3u * 144u];
        memset(trunc_xing, 0u, 144u);
        trunc_xing[0] = 0xFFu; trunc_xing[1] = 0xF3u; trunc_xing[2] = 0x48u; trunc_xing[3] = 0xC4u;
        memcpy(&trunc_xing[13], "Xing", 4u);
        trunc_xing[20] = 0x01u; /* frames flag */
        trunc_xing[24] = 12u;   /* advertises 12 frames, only 2 follow */
        memcpy(trunc_xing + 144u, g_test_mp3_16k_mono, 288u);
        core_mp3_mem_t trunc_xing_m = { trunc_xing, sizeof(trunc_xing) };
        assert(mp3_probe_stream(core_mp3_read_cb, &trunc_xing_m, trunc_xing_m.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.total_samples == 2u * 576u);
        assert(mp3_validate_stream(core_mp3_read_cb, &trunc_xing_m, trunc_xing_m.len, work2k, sizeof(work2k), &info) == -1);

        /* Metadata-only 144 B Xing frame with ZERO following audio frames (both advertising 12 frames AND xflags=0):
         * lenient probe leaves hdr_frame_bytes == 0, while strict mp3_validate_stream MUST reject both (-1). */
        core_mp3_mem_t xing_only_12_m = { trunc_xing, 144u };
        assert(mp3_probe_stream(core_mp3_read_cb, &xing_only_12_m, xing_only_12_m.len, work2k, sizeof(work2k), &info) == 0);
        assert(info.hdr_frame_bytes == 0u);
        assert(mp3_validate_stream(core_mp3_read_cb, &xing_only_12_m, xing_only_12_m.len, work2k, sizeof(work2k), &info) == -1);
        uint8_t xing_only_0[144];
        memcpy(xing_only_0, trunc_xing, 144u);
        xing_only_0[20] = 0x00u;
        xing_only_0[24] = 0x00u;
        core_mp3_mem_t xing_only_0_m = { xing_only_0, sizeof(xing_only_0) };
        assert(mp3_validate_stream(core_mp3_read_cb, &xing_only_0_m, xing_only_0_m.len, work2k, sizeof(work2k), &info) == -1);

        /* Real LAME CBR/VBR vectors MUST pass full Huffman + reservoir mp3_validate_stream, while the synthetic
         * pseudo-random 8k mixed-block fuzz vector (truncated random Huffman tail) MUST be rejected by strict validation */
        core_mp3_mem_t v48_m  = { g_test_mp3_48k_stereo,   sizeof(g_test_mp3_48k_stereo)   };
        core_mp3_mem_t vvbr_m = { g_test_mp3_16k_vbr_lame, sizeof(g_test_mp3_16k_vbr_lame) };
        core_mp3_mem_t v8k_m  = { g_test_mp3_8k_mixed,     sizeof(g_test_mp3_8k_mixed)     };
        assert(mp3_validate_stream(core_mp3_read_cb, &v48_m,  v48_m.len,  work2k, sizeof(work2k), &info) == 0);
        assert(mp3_validate_stream(core_mp3_read_cb, &vvbr_m, vvbr_m.len, work2k, sizeof(work2k), &info) == 0);
        assert(mp3_validate_stream(core_mp3_read_cb, &v8k_m,  v8k_m.len,  work2k, sizeof(work2k), &info) == -1);

        /* >= 4 GiB rejected */
        assert(mp3_probe_stream(core_mp3_read_cb, &raw_m, 0x100000000ull, work2k, sizeof(work2k), &info) == -1);
    }

    /* 9. Mixed <stem>.wav + <stem>.mp3 deduplication in merged Files, unsynced counter, and book focus */
    {
        memset(g_disk, 0, sizeof(g_disk));
        init_tiny_exfat(g_disk, MEM_DISK_SECTORS);
        blkdev_t dev = { mem_read_sectors, mem_write_sectors, MEM_DISK_SECTORS, NULL };
        exfat_vol_t vol;
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "record") == 0);

        uint8_t wav_hdr[64];
        memset(wav_hdr, 0, sizeof(wav_hdr));
        assert(wav_build_header(wav_hdr, 16000u, 1u, 16u, 20u) == 0);

        exfat_writer_t w;
        /* REC_0001 has BOTH .mp3 and .wav (untranscribed); REC_0002 has .mp3 + .cwx; REC_0003 has .mp3 only */
        exfat_set_timestamp(&vol, 0x5D738420u);
        assert(exfat_create_file(&vol, "/record", "REC_0001.mp3", &w) == 0);
        assert(exfat_write(&w, g_test_mp3_16k_mono, 144u) == 0 && exfat_close_file(&w) == 0);
        assert(exfat_create_file(&vol, "/record", "REC_0001.wav", &w) == 0);
        assert(exfat_write(&w, wav_hdr, sizeof(wav_hdr)) == 0 && exfat_close_file(&w) == 0);

        exfat_set_timestamp(&vol, 0x5D738440u);
        assert(exfat_create_file(&vol, "/record", "REC_0002.mp3", &w) == 0);
        assert(exfat_write(&w, g_test_mp3_16k_mono, 144u) == 0 && exfat_close_file(&w) == 0);
        assert(exfat_create_file(&vol, "/record", "REC_0002.cwx", &w) == 0);
        assert(exfat_write(&w, "CWX1", 4u) == 0 && exfat_close_file(&w) == 0);

        exfat_set_timestamp(&vol, 0x5D738460u);
        assert(exfat_create_file(&vol, "/record", "REC_0003.mp3", &w) == 0);
        assert(exfat_write(&w, g_test_mp3_16k_mono, 144u) == 0 && exfat_close_file(&w) == 0);

        ui_file_entry_t items[16];
        openfw_wav_loc_t locs[16];
        uint64_t scratch_hashes[32];
        int cwx_cnt = 0, cwx_ovf = 0;
        int n_merged = openfw_scan_merged_files(&vol, items, locs, 16, scratch_hashes, 32, &cwx_cnt, &cwx_ovf, NULL);
        assert(n_merged == 3); /* REC_0003.mp3, REC_0002.mp3 [T], REC_0001.wav (REC_0001.mp3 deduplicated!) */
        assert(strcmp(items[0].filename, "REC_0003.mp3") == 0 && items[0].has_transcript == 0u);
        assert(strcmp(items[1].filename, "REC_0002.mp3") == 0 && items[1].has_transcript == 1u);
        assert(strcmp(items[2].filename, "REC_0001.wav") == 0 && items[2].has_transcript == 0u);

        int unsynced = openfw_count_record_unsynced(&vol, scratch_hashes, 32, NULL);
        assert(unsynced == 2); /* REC_0001 logical stem + REC_0003.mp3 */

        /* Book focus stem fallback: saved focus/loc "01_Intro.wav"/"02_Next.wav" resolve to ".mp3" */
        ui_file_entry_t book_items[2];
        memset(book_items, 0, sizeof(book_items));
        strcpy(book_items[0].filename, "01_Intro.mp3");
        strcpy(book_items[1].filename, "02_Next.mp3");
        assert(openfw_resolve_book_entry_focus(book_items, 2, "01_Intro.wav", 0u, NULL) == 0);
        assert(openfw_resolve_book_entry_focus(book_items, 2, "02_Next.wav", 0u, NULL) == 1);
        assert(openfw_resolve_book_entry_focus(book_items, 2, NULL, 0u, "02_Next.wav") == 1);

        /* Bounded top-2 newest-N dedup order: C.mp3(30), A.wav(20), B.wav(15), C.wav(10) -> [A.wav, B.wav] */
        memset(g_disk, 0, sizeof(g_disk));
        init_tiny_exfat(g_disk, MEM_DISK_SECTORS);
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_mkdir(&vol, "record") == 0);
        exfat_set_timestamp(&vol, 0x5D738480u); /* ts 30 */
        assert(exfat_create_file(&vol, "/record", "C.mp3", &w) == 0);
        assert(exfat_write(&w, g_test_mp3_16k_mono, 144u) == 0 && exfat_close_file(&w) == 0);
        exfat_set_timestamp(&vol, 0x5D738460u); /* ts 20 */
        assert(exfat_create_file(&vol, "/record", "A.wav", &w) == 0);
        assert(exfat_write(&w, wav_hdr, sizeof(wav_hdr)) == 0 && exfat_close_file(&w) == 0);
        exfat_set_timestamp(&vol, 0x5D738440u); /* ts 15 */
        assert(exfat_create_file(&vol, "/record", "B.wav", &w) == 0);
        assert(exfat_write(&w, wav_hdr, sizeof(wav_hdr)) == 0 && exfat_close_file(&w) == 0);
        exfat_set_timestamp(&vol, 0x5D738420u); /* ts 10 */
        assert(exfat_create_file(&vol, "/record", "C.wav", &w) == 0);
        assert(exfat_write(&w, wav_hdr, sizeof(wav_hdr)) == 0 && exfat_close_file(&w) == 0);
        int n_top2 = openfw_scan_merged_files(&vol, items, locs, 2, scratch_hashes, 32, &cwx_cnt, &cwx_ovf, NULL);
        assert(n_top2 == 2);
        assert(strcmp(items[0].filename, "A.wav") == 0);
        assert(strcmp(items[1].filename, "B.wav") == 0);

        /* Root-level loose audio dedup MUST NOT match or overwrite directory/header rows (e.g. ChapterBook vs Chapter.wav,
         * or directory Book.mp3 vs loose Book.wav) */
        assert(exfat_mkdir(&vol, "audiobooks") == 0);
        assert(test_mkdir_in(&vol, "/audiobooks", "ChapterBook") == 0);
        assert(test_mkdir_in(&vol, "/audiobooks", "Book.mp3") == 0);
        assert(exfat_mount(&vol, &dev) == 0);
        assert(exfat_create_file(&vol, "/audiobooks/ChapterBook", "01.mp3", &w) == 0);
        assert(exfat_write(&w, g_test_mp3_16k_mono, 144u) == 0 && exfat_close_file(&w) == 0);
        assert(exfat_create_file(&vol, "/audiobooks/Book.mp3", "01.mp3", &w) == 0);
        assert(exfat_write(&w, g_test_mp3_16k_mono, 144u) == 0 && exfat_close_file(&w) == 0);
        assert(exfat_create_file(&vol, "/audiobooks", "Chapter.wav", &w) == 0);
        assert(exfat_write(&w, wav_hdr, sizeof(wav_hdr)) == 0 && exfat_close_file(&w) == 0);
        assert(exfat_create_file(&vol, "/audiobooks", "Book.wav", &w) == 0);
        assert(exfat_write(&w, wav_hdr, sizeof(wav_hdr)) == 0 && exfat_close_file(&w) == 0);
        assert(exfat_create_file(&vol, "/audiobooks", "Book.mp3_sib_skip.mp3", &w) == 0);
        assert(exfat_write(&w, g_test_mp3_16k_mono, 144u) == 0 && exfat_close_file(&w) == 0);
        int n_books = openfw_scan_library_root(&vol, "/audiobooks", 0, items, locs, 16, 0u, NULL, NULL);
        int saw_dir_chbook = 0, saw_dir_bookmp3 = 0, saw_loose_chap = 0, saw_loose_book = 0;
        for (int bi = 0; bi < n_books; bi++) {
            if (items[bi].is_dir && strcmp(items[bi].filename, "ChapterBook") == 0) saw_dir_chbook = 1;
            if (items[bi].is_dir && strcmp(items[bi].filename, "Book.mp3") == 0) saw_dir_bookmp3 = 1;
            if (!items[bi].is_dir && !items[bi].is_header && strcmp(items[bi].filename, "Chapter.wav") == 0) saw_loose_chap = 1;
            if (!items[bi].is_dir && !items[bi].is_header && strcmp(items[bi].filename, "Book.wav") == 0) saw_loose_book = 1;
        }
        assert(saw_dir_chbook && saw_dir_bookmp3 && saw_loose_chap && saw_loose_book);
    }
    printf("  [PASS] MP3 stream probing, golden PCM, 8k mixed, LAME gapless, VBRI, chained ID3/APE, and stem dedup\n");
}

typedef struct {
    const uint8_t *data;
    uint32_t       len;
} mem_m4a_t;

static int mem_m4a_read_cb(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    const mem_m4a_t *m = (const mem_m4a_t *)user;
    if (offset >= (uint64_t)m->len) {
        *out_got = 0u;
        return -1;
    }
    uint32_t avail = m->len - (uint32_t)offset;
    uint32_t take  = (len < avail) ? len : avail;
    memcpy(dst, m->data + offset, take);
    *out_got = take;
    return 0;
}

/* One million variable-size access units in one chunk, without a giant
 * fixture. The only uncached metadata is stsz: sizes alternate 64/65. */
static int virtual_stsz_read(void *user, uint64_t off, uint8_t *dst, uint32_t len, uint32_t *got)
{
    assert(((off | len) & 3u) == 0u && off + len <= 4000000u);
    (*(unsigned *)user)++;
    for (uint32_t i = 0; i < len; i += 4) {
        dst[i] = dst[i + 1] = dst[i + 2] = 0;
        dst[i + 3] = 64 + (((off + i) / 4) & 1u);
    }
    *got = len;
    return 0;
}

static void test_m4a_long_chunk_seek(void)
{
    m4a_stream_info_t info = { .sample_count = 1000000, .chunk_count = 1, .stsc_count = 1,
                               .file_size = 68500000 };
    m4a_demux_cache_t d = { .stsc_win_cnt = 1, .stsc_win = {{ .spc = 1000000 }},
                            .stsc_next_first_sample = 1000000, .stco_win_cnt = 1, .stco_win = {4000000} };
    const uint32_t targets[] = {900000, 899990, 900011, 900012, 3};
    for (unsigned i = 0; i < sizeof(targets)/sizeof(targets[0]); i++) {
        uint32_t f = targets[i], off, size;
        unsigned reads = 0;
        assert(m4a_demux_locate(&d, &info, virtual_stsz_read, &reads, f, &off, &size) == 0);
        assert(off == 4000000 + 64*f + f/2 && size == 64 + (f & 1u));
        if (i) assert(reads <= 3); /* local seeks or near start, not 7000+ stsz reads */
    }
}

static void test_m4a_probe_decode_and_browse(void)
{
    static openfw_m4a_scratch_t ws;
    uint8_t pbuf[512];

    /* 1. Reject non-MP4 streams (WAV, MP3, empty, truncated, >= 4 GiB) cleanly */
    {
        mem_m4a_t mp3_m = { g_test_mp3_16k_mono, (uint32_t)sizeof(g_test_mp3_16k_mono) };
        m4a_stream_info_t bad;
        assert(m4a_probe_stream(mem_m4a_read_cb, &mp3_m, mp3_m.len, pbuf, sizeof(pbuf), &bad) < 0);
        assert(m4a_probe_stream(mem_m4a_read_cb, &mp3_m, 16u, pbuf, sizeof(pbuf), &bad) < 0);
        assert(m4a_probe_stream(mem_m4a_read_cb, &mp3_m, 0x100000000ull, pbuf, sizeof(pbuf), &bad) < 0);
    }

    /* A 44.1 kHz stereo PCE with seven associated data tags crosses the
     * 24-bit reader limit. Reject every truncated prefix, including one
     * with the END element still in memory just past the declared AU. */
    {
        static const uint8_t pce[] = { 0xA0, 0xA0, 0x80, 0x1C, 0x04, 0x00, 0x48, 0xD1, 0x58, 0x00, 0xE0 };
        m4a_stream_info_t info = { .sample_rate = 44100u, .channels = 2u, .sr_idx = 4u, .aot = 2u };
        m4a_aac_dec_init(&ws.dec, &info);
        memcpy(ws.mid.io.in_buf, pce, sizeof(pce));
        for (uint32_t len = 0u; len < sizeof(pce); len++) {
            assert(m4a_aac_decode_frame(&ws, len) < 0);
        }
        assert(m4a_aac_decode_frame(&ws, sizeof(pce)) == 1024);
    }

    /* 2. 22.05 kHz stereo transient .m4a (EIGHT_SHORT + ONLY_LONG + M/S + TNS): golden PCM parity vs FFmpeg */
    {
        mem_m4a_t m2 = { g_test_m4a_22k_stereo, (uint32_t)sizeof(g_test_m4a_22k_stereo) };
        m4a_stream_info_t info;
        assert(m4a_probe_stream(mem_m4a_read_cb, &m2, m2.len, pbuf, sizeof(pbuf), &info) == 0);
        assert(info.sample_rate == 22050u && info.channels == 2u && info.aot == 2u);
        assert(m4a_demux_init(&ws.demux, &info, mem_m4a_read_cb, &m2, ws.mid.io.in_buf, sizeof(ws.mid.io.in_buf)) == 0);
        m4a_aac_dec_init(&ws.dec, &info);

        uint32_t ref_total_frames = (uint32_t)(sizeof(g_test_m4a_22k_ref_pcm) / (2u * sizeof(int16_t)));
        uint32_t skip_rem         = info.lead_skip;
        uint32_t out_pos          = 0u;
        double   sig_e            = 0.0;
        double   err_e            = 0.0;
        int32_t  max_diff         = 0;

        for (uint32_t fidx = 0u; fidx < info.sample_count; fidx++) {
            uint32_t off = 0u, sz = 0u, got = 0u;
            assert(m4a_demux_locate(&ws.demux, &info, mem_m4a_read_cb, &m2, fidx, &off, &sz) == 0);
            assert(mem_m4a_read_cb(&m2, off, ws.mid.io.in_buf, sz, &got) == 0 && got == sz);
            assert(m4a_aac_decode_frame(&ws, sz) == 1024);

            uint32_t s0 = 0u;
            if (skip_rem > 0u) {
                uint32_t sk = (skip_rem > 1024u) ? 1024u : skip_rem;
                s0 = sk;
                skip_rem -= sk;
            }
            uint32_t cnt = 1024u - s0;
            if (out_pos + cnt > info.total_samples) {
                cnt = info.total_samples - out_pos;
            }
            for (uint32_t i = 0u; i < cnt && (out_pos + i) < ref_total_frames; i++) {
                for (uint32_t c = 0u; c < 2u; c++) {
                    int32_t got_s = ws.dec_pcm[(s0 + i) * 2u + c];
                    int32_t ref_s = g_test_m4a_22k_ref_pcm[(out_pos + i) * 2u + c];
                    int32_t d     = (got_s > ref_s) ? (got_s - ref_s) : (ref_s - got_s);
                    if (d > max_diff) max_diff = d;
                    sig_e += (double)ref_s * (double)ref_s;
                    err_e += (double)d * (double)d;
                }
            }
            out_pos += cnt;
        }
        assert(out_pos == info.total_samples);
        assert(sig_e > 1e8 && err_e * 1e9 < sig_e); /* SNR > 90 dB (~109.5 dB across ONLY_LONG+8SHORT+TNS+MS+IS) */
        assert(max_diff <= 1);
    }

    /* 3. 16 kHz 3-chapter .m4b: QuickTime tref/chap extraction + PNS decode + corruption guards */
    {
        mem_m4a_t b1 = { g_test_m4b_16k_3chap, (uint32_t)sizeof(g_test_m4b_16k_3chap) };
        m4a_stream_info_t info;
        assert(m4a_probe_stream(mem_m4a_read_cb, &b1, b1.len, pbuf, sizeof(pbuf), &info) == 0);
        assert(info.sample_rate == 16000u && info.channels == 1u);
        assert(m4a_demux_init(&ws.demux, &info, mem_m4a_read_cb, &b1, ws.mid.io.in_buf, sizeof(ws.mid.io.in_buf)) == 0);
        assert(ws.demux.chap_cnt == 3u);
        assert(ws.demux.chap_starts[0] == 0u);
        assert(ws.demux.chap_starts[1] >= 55000u && ws.demux.chap_starts[1] <= 57000u); /* ~3.5 s * 16000 */
        assert(ws.demux.chap_starts[2] >= 66000u && ws.demux.chap_starts[2] <= 68500u); /* ~4.2 s * 16000 */
        assert(m4a_chapter_for_sample(&ws.demux, 0u) == 0u);
        assert(m4a_chapter_for_sample(&ws.demux, 50000u) == 0u);
        assert(m4a_chapter_for_sample(&ws.demux, 60000u) == 1u);
        assert(m4a_chapter_for_sample(&ws.demux, 72000u) == 2u);

        /* Decode all frames of PNS-enabled 16 kHz 3-chapter .m4b and verify healthy signal energy */
        m4a_aac_dec_init(&ws.dec, &info);
        double b1_nrg = 0.0;
        for (uint32_t f = 0u; f < info.sample_count; f++) {
            uint32_t off = 0u, sz = 0u, got = 0u;
            assert(m4a_demux_locate(&ws.demux, &info, mem_m4a_read_cb, &b1, f, &off, &sz) == 0);
            assert(mem_m4a_read_cb(&b1, off, ws.mid.io.in_buf, sz, &got) == 0 && got == sz);
            assert(m4a_aac_decode_frame(&ws, sz) == 1024);
            for (uint32_t i = 0u; i < 1024u; i++) {
                double s = (double)ws.dec_pcm[i];
                b1_nrg += s * s;
            }
        }
        assert(b1_nrg > 1e10);

        /* Random backward & forward demux seeks land at identical byte offsets as sequential walk */
        uint32_t off10_seq = 0u, sz10_seq = 0u;
        for (uint32_t f = 0u; f <= 10u; f++) {
            assert(m4a_demux_locate(&ws.demux, &info, mem_m4a_read_cb, &b1, f, &off10_seq, &sz10_seq) == 0);
        }
        uint32_t off_end = 0u, sz_end = 0u, off10_rnd = 0u, sz10_rnd = 0u;
        assert(m4a_demux_locate(&ws.demux, &info, mem_m4a_read_cb, &b1, info.sample_count - 1u, &off_end, &sz_end) == 0);
        assert(m4a_demux_locate(&ws.demux, &info, mem_m4a_read_cb, &b1, 10u, &off10_rnd, &sz10_rnd) == 0);
        assert(off10_rnd == off10_seq && sz10_rnd == sz10_seq);

        /* Corrupt/fuzzed raw AAC frame bitstreams must never crash or overrun under ASan/UBSan */
        m4a_aac_dec_init(&ws.dec, &info);
        for (uint32_t seed = 1u; seed <= 64u; seed++) {
            uint32_t r = seed * 2654435761u;
            uint32_t flen = 1u + (r % 96u);
            for (uint32_t b = 0u; b < flen; b++) {
                r = r * 1664525u + 1013904223u;
                ws.mid.io.in_buf[b] = (uint8_t)(r >> 24);
            }
            (void)m4a_aac_decode_frame(&ws, flen);
        }
    }

    /* 4. Browse filter & library scanner recognize .m4b (Books) and .m4a (Music) */
    {
        assert(openfw_is_playable_audio_name("book.m4b") == 1);
        assert(openfw_is_playable_audio_name("track.M4A") == 1);
        assert(openfw_stem_len("01 Intro.m4b") == 8);
        exfat_entry_t e_ok  = { .name = "Novel.m4b", .size = 1024u, .is_dir = 0u };
        exfat_entry_t e_min = { .name = "Tiny.m4a",  .size = 16u,   .is_dir = 0u };
        assert(openfw_is_listable_wav_entry(&e_ok) == 1);
        assert(openfw_is_listable_wav_entry(&e_min) == 0);
        assert(openfw_unprobed_duration_sec(&e_ok) == 0u);
    }

    /* 5. Bug #12: Multi-ID QuickTime tref->chap ([99 (cover/video track), 2 (text track)]) still binds text track 2.
     *    Bug #11: Explicit HE-AAC (AOT 5, 24 kHz core / 48 kHz SBR) scales 48 kHz iTunSMPB delay & samples to 24 kHz core. */
    {
        #define WBE32(p, v) do { (p)[0]=(uint8_t)((v)>>24); (p)[1]=(uint8_t)((v)>>16); (p)[2]=(uint8_t)((v)>>8); (p)[3]=(uint8_t)(v); } while (0)
        /* Bug #12: Minimal 2-track MP4: track 1 (soun, tref->chap [99, 2]) + track 2 (text, 3 chapters @ 1000 Hz) */
        {
            static uint8_t qt_m4b[1024];
            memset(qt_m4b, 0, sizeof(qt_m4b));
            uint8_t *q = qt_m4b;
            WBE32(q, 20u); memcpy(q + 4, "ftypM4B \0\0\0\0M4B ", 16); q += 20;
            uint32_t mdat_pay_off = 28u;
            WBE32(q, 16u); memcpy(q + 4, "mdat\0\0\0\0\0\0\0\0", 12); q += 16;
            uint8_t *moov_p = q; q += 8; memcpy(moov_p + 4, "moov", 4);
            WBE32(q, 28u); memcpy(q + 4, "mvhd", 4); memset(q + 8, 0, 20); WBE32(q + 20, 16000u); q += 28;

            /* Track 1: soun (16 kHz mono AAC-LC, 80 frames = 5.12 s), tref -> chap [99, 2] */
            uint8_t *t1_p = q; q += 8; memcpy(t1_p + 4, "trak", 4);
            WBE32(q, 32u); memcpy(q + 4, "tkhd", 4); memset(q + 8, 0, 24); WBE32(q + 20, 1u); q += 32;
            /* tref (24 B) -> chap (16 B: [99, 2]) */
            WBE32(q, 24u); memcpy(q + 4, "tref", 4); q += 8;
            WBE32(q, 16u); memcpy(q + 4, "chap", 4); WBE32(q + 8, 99u); WBE32(q + 12, 2u); q += 16;
            uint8_t *mdia1 = q; q += 8; memcpy(mdia1 + 4, "mdia", 4);
            WBE32(q, 28u); memcpy(q + 4, "mdhd", 4); memset(q + 8, 0, 20); WBE32(q + 20, 16000u); q += 28;
            WBE32(q, 20u); memcpy(q + 4, "hdlr\0\0\0\0\0\0\0\0soun", 16); q += 20;
            uint8_t *minf1 = q; q += 8; memcpy(minf1 + 4, "minf", 4);
            uint8_t *stbl1 = q; q += 8; memcpy(stbl1 + 4, "stbl", 4);
            uint8_t *stsd1 = q; q += 16; memset(stsd1, 0, 16); memcpy(stsd1 + 4, "stsd", 4); WBE32(stsd1 + 12, 1u);
            uint8_t *mp4a1 = q; q += 36; memset(mp4a1, 0, 36); memcpy(mp4a1 + 4, "mp4a", 4);
            uint8_t esds1[] = {
                0,0,0,34, 'e','s','d','s', 0,0,0,0,
                0x03, 20, 0,1, 0,
                0x04, 15, 0x40, 0x15, 0,0,0, 0,0,0,0, 0,0,0,0,
                0x05, 2,  0x14, 0x08
            };
            esds1[3]  = (uint8_t)sizeof(esds1);
            esds1[13] = (uint8_t)(sizeof(esds1) - 14u);
            esds1[18] = (uint8_t)(sizeof(esds1) - 19u);
            memcpy(q, esds1, sizeof(esds1)); q += sizeof(esds1);
            WBE32(mp4a1, (uint32_t)(q - mp4a1));
            WBE32(stsd1, (uint32_t)(q - stsd1));
            WBE32(q, 24u); memcpy(q + 4, "stts\0\0\0\0\0\0\0\1", 12); WBE32(q + 16, 80u); WBE32(q + 20, 1024u); q += 24;
            WBE32(q, 28u); memcpy(q + 4, "stsc\0\0\0\0\0\0\0\1", 12); WBE32(q + 16, 1u); WBE32(q + 20, 80u); WBE32(q + 24, 1u); q += 28;
            WBE32(q, 20u); memcpy(q + 4, "stsz\0\0\0\0", 8); WBE32(q + 12, 8u); WBE32(q + 16, 80u); q += 20;
            WBE32(q, 20u); memcpy(q + 4, "stco\0\0\0\0\0\0\0\1", 12); WBE32(q + 16, mdat_pay_off); q += 20;
            WBE32(stbl1, (uint32_t)(q - stbl1));
            WBE32(minf1, (uint32_t)(q - minf1));
            WBE32(mdia1, (uint32_t)(q - mdia1));
            WBE32(t1_p,  (uint32_t)(q - t1_p));

            /* Track 2: text chapter track (track_id = 2, timescale = 1000, 3 chapters: 0..2000, 2000..3500, 3500..5120 ms) */
            uint8_t *t2_p = q; q += 8; memcpy(t2_p + 4, "trak", 4);
            WBE32(q, 32u); memcpy(q + 4, "tkhd", 4); memset(q + 8, 0, 24); WBE32(q + 20, 2u); q += 32;
            uint8_t *mdia2 = q; q += 8; memcpy(mdia2 + 4, "mdia", 4);
            WBE32(q, 28u); memcpy(q + 4, "mdhd", 4); memset(q + 8, 0, 20); WBE32(q + 20, 1000u); q += 28;
            WBE32(q, 20u); memcpy(q + 4, "hdlr\0\0\0\0\0\0\0\0text", 16); q += 20;
            uint8_t *minf2 = q; q += 8; memcpy(minf2 + 4, "minf", 4);
            uint8_t *stbl2 = q; q += 8; memcpy(stbl2 + 4, "stbl", 4);
            WBE32(q, 40u); memcpy(q + 4, "stts\0\0\0\0\0\0\0\3", 12);
            WBE32(q + 16, 1u); WBE32(q + 20, 2000u);
            WBE32(q + 24, 1u); WBE32(q + 28, 1500u);
            WBE32(q + 32, 1u); WBE32(q + 36, 1620u);
            q += 40;
            WBE32(stbl2, (uint32_t)(q - stbl2));
            WBE32(minf2, (uint32_t)(q - minf2));
            WBE32(mdia2, (uint32_t)(q - mdia2));
            WBE32(t2_p,  (uint32_t)(q - t2_p));
            WBE32(moov_p, (uint32_t)(q - moov_p));

            mem_m4a_t bm = { qt_m4b, (uint32_t)(q - qt_m4b) };
            m4a_stream_info_t minfo;
            assert(m4a_probe_stream(mem_m4a_read_cb, &bm, bm.len, pbuf, sizeof(pbuf), &minfo) == 0);
            assert(minfo.chap_kind == M4A_CHAP_QT_STTS);
            assert(m4a_demux_init(&ws.demux, &minfo, mem_m4a_read_cb, &bm, ws.mid.io.in_buf, sizeof(ws.mid.io.in_buf)) == 0);
            assert(ws.demux.chap_cnt == 3u);
            assert(ws.demux.chap_starts[0] == 0u && ws.demux.chap_starts[1] == 32000u && ws.demux.chap_starts[2] == 56000u);
        }

        /* Bug #11: Synthetic explicit HE-AAC (AOT=5, core=24 kHz, SBR=48 kHz) with 48 kHz iTunSMPB */
        {
            static uint8_t he_m4a[1024];
            memset(he_m4a, 0, sizeof(he_m4a));
            uint8_t *q = he_m4a;
            WBE32(q, 20u); memcpy(q + 4, "ftypM4A \0\0\0\0M4A ", 16); q += 20;
            uint32_t mdat_pay_off = 28u;
            WBE32(q, 16u); memcpy(q + 4, "mdat\0\0\0\0\0\0\0\0", 12); q += 16;
            uint8_t *moov_p = q; q += 8; memcpy(moov_p + 4, "moov", 4);
            WBE32(q, 28u); memcpy(q + 4, "mvhd", 4); memset(q + 8, 0, 20); WBE32(q + 20, 48000u); q += 28;
            uint8_t *trak_p = q; q += 8; memcpy(trak_p + 4, "trak", 4);
            WBE32(q, 32u); memcpy(q + 4, "tkhd", 4); memset(q + 8, 0, 24); WBE32(q + 20, 1u); q += 32;
            uint8_t *mdia_p = q; q += 8; memcpy(mdia_p + 4, "mdia", 4);
            uint8_t *mdhd_ts_ptr = q + 20;
            WBE32(q, 28u); memcpy(q + 4, "mdhd", 4); memset(q + 8, 0, 20); WBE32(q + 20, 24000u); q += 28;
            WBE32(q, 20u); memcpy(q + 4, "hdlr\0\0\0\0\0\0\0\0soun", 16); q += 20;
            uint8_t *minf_p = q; q += 8; memcpy(minf_p + 4, "minf", 4);
            uint8_t *stbl_p = q; q += 8; memcpy(stbl_p + 4, "stbl", 4);
            uint8_t *stsd_p = q; q += 16; memset(stsd_p, 0, 16); memcpy(stsd_p + 4, "stsd", 4); WBE32(stsd_p + 12, 1u);
            uint8_t *mp4a_p = q; q += 36; memset(mp4a_p, 0, 36); memcpy(mp4a_p + 4, "mp4a", 4);
            uint8_t esds_box[] = {
                0,0,0,30, 'e','s','d','s', 0,0,0,0,
                0x03, 20, 0,1, 0,
                0x04, 12, 0x40, 0x15, 0,0,0, 0,0,0,0, 0,0,0,0,
                0x05, 4,  0x2B, 0x09, 0x88, 0x00
            };
            esds_box[3]  = (uint8_t)sizeof(esds_box);
            esds_box[13] = (uint8_t)(sizeof(esds_box) - 14u);
            esds_box[18] = (uint8_t)(sizeof(esds_box) - 19u);
            memcpy(q, esds_box, sizeof(esds_box)); q += sizeof(esds_box);
            WBE32(mp4a_p, (uint32_t)(q - mp4a_p));
            WBE32(stsd_p, (uint32_t)(q - stsd_p));
            uint8_t *stts_delta_ptr = q + 20;
            WBE32(q, 24u); memcpy(q + 4, "stts\0\0\0\0\0\0\0\1", 12); WBE32(q + 16, 75u); WBE32(q + 20, 1024u); q += 24;
            WBE32(q, 28u); memcpy(q + 4, "stsc\0\0\0\0\0\0\0\1", 12); WBE32(q + 16, 1u); WBE32(q + 20, 75u); WBE32(q + 24, 1u); q += 28;
            WBE32(q, 20u); memcpy(q + 4, "stsz\0\0\0\0", 8); WBE32(q + 12, 8u); WBE32(q + 16, 75u); q += 20;
            WBE32(q, 20u); memcpy(q + 4, "stco\0\0\0\0\0\0\0\1", 12); WBE32(q + 16, mdat_pay_off); q += 20;
            WBE32(stbl_p, (uint32_t)(q - stbl_p));
            WBE32(minf_p, (uint32_t)(q - minf_p));
            WBE32(mdia_p, (uint32_t)(q - mdia_p));
            WBE32(trak_p, (uint32_t)(q - trak_p));

            static const char k_smpb48[] =
                " 00000000 00000840 000007C0 0000000000024800 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000";
            uint32_t str_len = (uint32_t)(sizeof(k_smpb48) - 1u);
            uint32_t mean_sz = 12u + 16u;
            uint32_t name_sz = 12u + 8u;
            uint32_t data_sz = 16u + str_len;
            uint32_t dash_sz = 8u + mean_sz + name_sz + data_sz;
            uint32_t ilst_sz = 8u + dash_sz;
            uint32_t meta_sz = 12u + ilst_sz;
            uint32_t udta_sz = 8u + meta_sz;
            WBE32(q, udta_sz); memcpy(q + 4, "udta", 4); q += 8;
            WBE32(q, meta_sz); memcpy(q + 4, "meta\0\0\0\0", 8); q += 12;
            WBE32(q, ilst_sz); memcpy(q + 4, "ilst", 4); q += 8;
            WBE32(q, dash_sz); memcpy(q + 4, "----", 4); q += 8;
            WBE32(q, mean_sz); memcpy(q + 4, "mean\0\0\0\0com.apple.iTunes", 24); q += mean_sz;
            WBE32(q, name_sz); memcpy(q + 4, "name\0\0\0\0iTunSMPB", 16); q += name_sz;
            WBE32(q, data_sz); memcpy(q + 4, "data\0\0\0\1\0\0\0\0", 12); memcpy(q + 12, k_smpb48, str_len); q += data_sz;
            WBE32(moov_p, (uint32_t)(q - moov_p));

            mem_m4a_t hm = { he_m4a, (uint32_t)(q - he_m4a) };
            m4a_stream_info_t hinfo;
            assert(m4a_probe_stream(mem_m4a_read_cb, &hm, hm.len, pbuf, sizeof(pbuf), &hinfo) == 0);
            assert(hinfo.sample_rate == 24000u && hinfo.lead_skip == 1056u && hinfo.total_samples == 74752u);

            WBE32(mdhd_ts_ptr, 48000u);
            WBE32(stts_delta_ptr, 2048u);
            assert(m4a_probe_stream(mem_m4a_read_cb, &hm, hm.len, pbuf, sizeof(pbuf), &hinfo) == 0);
            assert(hinfo.sample_rate == 24000u && hinfo.lead_skip == 1056u && hinfo.total_samples == 74752u);
        }
        #undef WBE32
    }

    printf("  [PASS] M4A/M4B streaming MP4 demuxer, chapters, 22.05k stereo transient AAC-LC parity, fuzz & browse\n");
}

/* Root cursors belong to the three lists, not to the folder last opened under each. */
static void test_browse_root_navigation(void)
{
    browse_nav_t nav = {0};
    browse_cursor_t cursor;
    assert(browse_at_root(&nav, OPENFW_LIB_FILES));
    browse_remember_root(&nav, 12, 10);

    cursor = browse_open_root(&nav, OPENFW_LIB_BOOKS);
    assert(cursor.selected == 0 && cursor.scroll == 0);
    browse_remember_root(&nav, 5, 3);
    ui_file_entry_t author = { .filename = "Austen", .is_dir = 1 };
    cursor = browse_enter_author(&nav, 5, 3, &author);
    assert(nav.books_level == BOOKS_WORKS && !strcmp(nav.dir, "/audiobooks/Austen"));
    browse_remember_root(&nav, 99, 97);
    nav.books_level = BOOKS_NONE;
    strcpy(nav.dir, "/audiobooks/Austen/Emma");
    browse_remember_root(&nav, 22, 20); /* chapter, not a root */
    assert(browse_back(&nav, &cursor));
    assert(nav.books_level == BOOKS_WORKS && !strcmp(nav.dir, "/audiobooks/Austen"));
    assert(cursor.selected == 99 && cursor.scroll == 97);
    assert(browse_back(&nav, &cursor));
    assert(browse_at_root(&nav, OPENFW_LIB_BOOKS) && cursor.selected == 5 && cursor.scroll == 3);
    assert(!browse_back(&nav, &cursor)); /* exit to Home */

    browse_open_root(&nav, OPENFW_LIB_MUSIC);
    browse_remember_root(&nav, 7, 6);
    nav.loose_only = 1u; /* same path as root, different rows */
    assert(!browse_at_root(&nav, OPENFW_LIB_MUSIC));
    browse_remember_root(&nav, 2, 1);
    assert(browse_back(&nav, &cursor));
    assert(browse_at_root(&nav, OPENFW_LIB_MUSIC) && cursor.selected == 7 && cursor.scroll == 6);

    cursor = browse_open_root(&nav, OPENFW_LIB_FILES);
    assert(cursor.selected == 12 && cursor.scroll == 10);
    strcpy(nav.dir, "/record-ns/one/two");
    assert(browse_back(&nav, &cursor) && strcmp(nav.dir, "/record-ns/one") == 0);
    assert(cursor.selected == 0 && cursor.scroll == 0);
    assert(browse_back(&nav, &cursor) && browse_at_root(&nav, OPENFW_LIB_FILES));
    assert(cursor.selected == 12 && cursor.scroll == 10);
    assert(!browse_back(&nav, &cursor));
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--exfat-img") == 0) {
        run_exfat_img_test(argv[2]);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--exfat-dirty-img") == 0) {
        run_exfat_dirty_img_test(argv[2]);
        return 0;
    }

    printf("Running open_fw host unit tests...\n");
    test_crypto();
    test_wav();
    test_wav_stream_and_ima_adpcm();
    test_xrec_z();
    test_cwx_engine();
    test_cwr_scrub();
    test_exfat();
    test_album_cover();
    test_exfat_write();
    test_exfat_eod_sector_boundary();
    test_exfat_remount_cache_invalidation();
    test_exfat_interleaved_readers();
    test_exfat_checkpoint_fault_injection();
    test_exfat_replace_fault_injection();
    test_exfat_hardening_and_batching();
    test_exfat_utf8();
    test_persist_loc_v2();
    test_apmem_format();
    test_apmem_policy();
    test_apmem_storage();
    test_usb_msc();
    test_exfat_usb_msc_sha256_parity();
    test_usb_msc_async_pingpong();
    test_usb_msc_vendor_e0();
    test_xrec_flow_control();
    test_xrec_session();
    test_bt_ui_pace();
    test_auto_poweroff_policy();
    test_completed_sync_idle();
    test_browse_filter();
    test_browse_root_navigation();
    test_folder_scan_windows();
    test_library_lookup();
    test_m2_structs_and_entry_dir();
    test_m2_natcmp_title_strip_and_utf8();
    test_m2_2level_scan_and_merged_files();
    test_m2_navigation_and_debounce();
    test_m2_feistel_shuffle();
    test_m2_remediation_regressions();
    test_m4_remediations();
    test_book_entry_focus_resolution();
    test_record_unsynced_count();
    test_m6_phase3_regressions();
    test_crash_log_persistence();
    test_bt_log_persistence();
    test_bt_phone_review_policy();
    test_mp3_probe_and_browse();
    test_m4a_long_chunk_seek();
    test_m4a_probe_decode_and_browse();
    printf("All open_fw host unit tests PASSED!\n");
    return 0;
}
