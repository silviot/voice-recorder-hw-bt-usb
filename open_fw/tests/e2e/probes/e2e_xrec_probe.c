/*
 * E2E Host Probe: +XREC v5 (/record-only isolation)
 * Exercises xrec_proto.c against an exFAT image with /record, /record-ns, /cassini.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw_xrec.h"
#include "openfw_crypto.h"
#include "openfw_fs.h"

typedef struct {
    FILE    *fp;
    uint32_t total_sectors;
} img_ctx_t;

static int img_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    img_ctx_t *c = (img_ctx_t *)ctx;
    if ((uint64_t)lba + count > c->total_sectors) return -1;
    if (fseeko(c->fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    if (fread(buf, 512u, count, c->fp) != count) return -1;
    return 0;
}

static int img_write(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    img_ctx_t *c = (img_ctx_t *)ctx;
    if ((uint64_t)lba + count > c->total_sectors) return -1;
    if (fseeko(c->fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    if (fwrite(buf, 512u, count, c->fp) != count) return -1;
    fflush(c->fp);
    return 0;
}

static uint8_t g_tx_buf[65536];
static uint32_t g_tx_len = 0u;
static uint32_t g_now_ms = 1000u;

static int xrec_send_cb(void *user, const uint8_t *data, uint16_t len)
{
    (void)user;
    if (g_tx_len + len <= sizeof(g_tx_buf)) {
        memcpy(g_tx_buf + g_tx_len, data, len);
        g_tx_len += len;
    }
    return 0;
}

static void xrec_entropy_cb(void *user, uint8_t out[16])
{
    (void)user;
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(0x10 + i);
}

static uint32_t xrec_now_ms_cb(void *user) { (void)user; return g_now_ms; }

static void feed_cmd(xrec_ctx_t *ctx, const char *cmd)
{
    g_tx_len = 0u;
    xrec_on_rx(ctx, (const uint8_t *)cmd, (uint16_t)strlen(cmd));
    for (int i = 0; i < 64; i++) {
        xrec_poll(ctx);
    }
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void print_json_str(const char *s, uint32_t len)
{
    putchar('"');
    for (uint32_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c == '\r') printf("\\r");
        else if (c == '\n') printf("\\n");
        else if (c < 0x20u) printf("\\u%04x", (unsigned)c);
        else putchar((int)c);
    }
    putchar('"');
}

static void auth_xrec(xrec_ctx_t *ctx, const uint8_t key[32])
{
    xrec_set_bound_key(ctx, key);
    feed_cmd(ctx, "+XREC:CHAL\r\n");
    g_tx_buf[g_tx_len] = '\0';
    const char *p = strstr((char *)g_tx_buf, "+XREC:CHAL,");
    if (!p) return;
    p += 11;
    uint8_t nonce[16];
    for (int i = 0; i < 16; i++) {
        nonce[i] = (uint8_t)((hex_val(p[i * 2]) << 4) | hex_val(p[i * 2 + 1]));
    }
    uint8_t tag[32];
    openfw_hmac_sha256(key, 32u, nonce, 16u, tag);
    char auth_cmd[128];
    strcpy(auth_cmd, "+XREC:AUTH,");
    for (int i = 0; i < 32; i++) {
        snprintf(auth_cmd + 11 + i * 2, 3, "%02x", tag[i]);
    }
    strcat(auth_cmd, "\r\n");
    feed_cmd(ctx, auth_cmd);
}

static void do_put_file(xrec_ctx_t *ctx, const char *target, const char *name, const uint8_t *data, uint32_t len, char *out_put, size_t out_put_cap, char *out_end, size_t out_end_cap)
{
    uint16_t crc = openfw_crc16_ccitt_false(data, len);
    char hdr[160];
    snprintf(hdr, sizeof(hdr), "+XREC:PUT,0,%u,%u,%s,%s:", (unsigned)len, (unsigned)crc, target, name);
    g_tx_len = 0u;
    xrec_on_rx(ctx, (const uint8_t *)hdr, (uint16_t)strlen(hdr));
    xrec_on_rx(ctx, data, (uint16_t)len);
    for (int i = 0; i < 8; i++) xrec_poll(ctx);
    uint32_t n1 = (g_tx_len < out_put_cap - 1u) ? g_tx_len : (uint32_t)(out_put_cap - 1u);
    memcpy(out_put, g_tx_buf, n1);
    out_put[n1] = '\0';

    feed_cmd(ctx, "+XREC:PUTEND\r\n");
    uint32_t n2 = (g_tx_len < out_end_cap - 1u) ? g_tx_len : (uint32_t)(out_end_cap - 1u);
    memcpy(out_end, g_tx_buf, n2);
    out_end[n2] = '\0';
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    const char *img_path = argv[2];
    img_ctx_t ic;
    ic.fp = fopen(img_path, "r+b");
    if (!ic.fp) return 1;
    fseeko(ic.fp, 0, SEEK_END);
    ic.total_sectors = (uint32_t)(ftello(ic.fp) / 512);
    blkdev_t bd = { img_read, img_write, ic.total_sectors, &ic };
    exfat_vol_t vol;
    if (exfat_mount(&vol, &bd) != 0) { fclose(ic.fp); return 1; }

    xrec_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.send        = xrec_send_cb;
    ops.get_entropy = xrec_entropy_cb;
    ops.now_ms      = xrec_now_ms_cb;

    xrec_ctx_t ctx;
    xrec_init(&ctx, &vol, &ops, NULL);
    static const uint8_t k_key[32] = {
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
        17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
    };
    auth_xrec(&ctx, k_key);

    if (strcmp(argv[1], "ls_and_put") == 0) {
        feed_cmd(&ctx, "+XREC:LS\r\n");
        char ls1[4096];
        uint32_t ls1_len = g_tx_len < sizeof(ls1) - 1 ? g_tx_len : (uint32_t)(sizeof(ls1) - 1);
        memcpy(ls1, g_tx_buf, ls1_len); ls1[ls1_len] = '\0';

        feed_cmd(&ctx, "+XREC:LS,T\r\n");
        char ls_t[4096];
        uint32_t lst_len = g_tx_len < sizeof(ls_t) - 1 ? g_tx_len : (uint32_t)(sizeof(ls_t) - 1);
        memcpy(ls_t, g_tx_buf, lst_len); ls_t[lst_len] = '\0';

        char put_ns[256] = "", end_ns[256] = "";
        static const uint8_t dummy_cwx[64] = {
            'C','W','X','1', 1,0, 0,0, 0,0,0,0, 0,0,0,0,
            64,0,0,0, 64,0,0,0, 0,0,0,0, 64,0,0,0
        };
        if (argc >= 4) {
            /* Test PUT REC,<name>.cwx against a file only in /record-ns vs /record */
            do_put_file(&ctx, "REC", argv[3], dummy_cwx, 64u, put_ns, sizeof(put_ns), end_ns, sizeof(end_ns));
        }

        printf("{\"ls\":"); print_json_str(ls1, ls1_len);
        printf(",\"ls_t\":"); print_json_str(ls_t, lst_len);
        printf(",\"put_reply\":"); print_json_str(put_ns, (uint32_t)strlen(put_ns));
        printf(",\"putend_reply\":"); print_json_str(end_ns, (uint32_t)strlen(end_ns));
        puts("}");
    } else if (strcmp(argv[1], "put_cas_and_del") == 0) {
        static const uint8_t wav_stub[44] = "RIFF";
        char p1[256], e1[256];
        do_put_file(&ctx, "CAS", "meeting.wav", wav_stub, 44u, p1, sizeof(p1), e1, sizeof(e1));
        feed_cmd(&ctx, "+XREC:LS\r\n");
        char ls1[2048];
        uint32_t ls1_len = g_tx_len < sizeof(ls1) - 1 ? g_tx_len : (uint32_t)(sizeof(ls1) - 1);
        memcpy(ls1, g_tx_buf, ls1_len);

        feed_cmd(&ctx, "+XREC:DEL,settings.bin\r\n");
        char del1[256]; uint32_t d1 = g_tx_len < sizeof(del1) - 1 ? g_tx_len : (uint32_t)(sizeof(del1) - 1);
        memcpy(del1, g_tx_buf, d1);

        feed_cmd(&ctx, "+XREC:DEL,../cassini/settings.bin\r\n");
        char del2[256]; uint32_t d2 = g_tx_len < sizeof(del2) - 1 ? g_tx_len : (uint32_t)(sizeof(del2) - 1);
        memcpy(del2, g_tx_buf, d2);

        printf("{\"put_cas\":"); print_json_str(p1, (uint32_t)strlen(p1));
        printf(",\"putend_cas\":"); print_json_str(e1, (uint32_t)strlen(e1));
        printf(",\"ls\":"); print_json_str(ls1, ls1_len);
        printf(",\"del_set\":"); print_json_str(del1, d1);
        printf(",\"del_trav\":"); print_json_str(del2, d2);
        puts("}");
    }

    fclose(ic.fp);
    return 0;
}
