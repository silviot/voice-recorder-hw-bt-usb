/*
 * Host test: +XREC PUT target REC,<stem>.cwx (transcript sidecar next to /record/<stem>.wav).
 *
 * Drives the real src/xrec_proto.c over a file-backed exFAT image (mkfs.exfat, see the test-host target):
 * happy path + idempotent resend + strict order, replace, name rejection (never a recording, never a hidden or long
 * name), disconnect abort, interleaving with CAS and OTA staging, DEL of the busy temp, LOCKED; a refused header's
 * payload is discarded unparsed; only for an existing <stem>.wav (NOENT), DEL of a recording takes its sidecar;
 * CRC mismatch, idempotent PUTEND, SDIO failure mid-upload, power loss mid-upload (checkpointed temp is freed).
 *
 * Built a second time with -DOPENFW_BT_BENCH_IMAGE=1 (+ src/bench_meas.c): section 10 checks the bench-only +XREC:DBG
 * reply and the GETS byte count (docs/BT_SYNC_SPEED_AND_RECORDING.md F0).
 *
 * Usage: test_xrec_rec <exfat image>
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "openfw_crypto.h"
#include "openfw_fs.h"
#include "openfw_xrec.h"
#include "openfw_bench_meas.h"
#include "mp3_test_vec.h"

static char     g_out[65536];
static uint32_t g_out_len;
static int      g_send_fail;        /* the next g_send_fail sends fail (a full TX ring) */
static uint32_t g_reads;            /* read_sectors calls */
static uint32_t g_writes;           /* write_sectors calls */
static uint32_t g_read_cost_us;     /* fake time one read_sectors call takes */
static uint32_t g_now_us = 5000000u;
static uint32_t g_tx_room_cap;   /* 0 = unlimited; else all-or-nothing send limit (like bt_xrec_bluedroid xo_send) */

static uint32_t fake_tx_free(void *user)
{
    (void)user;
    return g_tx_room_cap ? g_tx_room_cap : 65536u;
}

static int cap_send(void *user, const uint8_t *data, uint16_t len)
{
    (void)user;
    if (g_send_fail > 0) {
        g_send_fail--;
        return -1;
    }
    if (g_tx_room_cap != 0u && len > g_tx_room_cap) {
        return -1;
    }
    assert(g_out_len + len < sizeof(g_out));
    memcpy(&g_out[g_out_len], data, len);
    g_out_len += len;
    g_out[g_out_len] = '\0';
    return 0;
}

static int g_fail_reads;          /* fault injection: every sector read fails while set */

static int file_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    FILE *fp = (FILE *)ctx;
    g_reads++;
    g_now_us += g_read_cost_us;
    if (g_fail_reads) {
        return -1;
    }
    if (fseek(fp, (long)lba * 512L, SEEK_SET) != 0) {
        return -1;
    }
    return fread(buf, 512u, count, fp) == count ? 0 : -1;
}

static int g_fail_writes;         /* fault injection: every sector write fails while set */
static int g_fail_write_after = -1; /* >= 0: succeed N writes, then fail g_fail_write_n writes */
static int g_fail_write_n     = 1;

static int file_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    FILE *fp = (FILE *)ctx;
    g_writes++;
    if (g_fail_writes) {
        return -1;
    }
    if (g_fail_write_after == 0 && g_fail_write_n > 0) {
        g_fail_write_n--;
        return -1;
    }
    if (g_fail_write_after > 0) {
        g_fail_write_after--;
    }
    if (fseek(fp, (long)lba * 512L, SEEK_SET) != 0) {
        return -1;
    }
    if (fwrite(buf, 512u, count, fp) != count) {
        return -1;
    }
    return fflush(fp) == 0 ? 0 : -1;
}

static exfat_vol_t g_vol;
static xrec_ctx_t  g_x;
static uint32_t    g_now = 1000u;   /* ops.now_ms: the transfer status' clock */

static int      g_rep_fail;
static unsigned g_rep_calls;
static unsigned g_rep_fin_calls;
static int      g_rep_wav_existed_at_fin;
static char     g_rep_old[EXFAT_MAX_NAME];
static char     g_rep_new[EXFAT_MAX_NAME];
static uint32_t g_rep_old_tag;
static uint32_t g_rep_new_tag;

static int fake_on_file_replace_prepare(void *user, exfat_vol_t *vol, const char *dir,
                                        const char *old_name, uint32_t old_size_tag,
                                        const char *new_name, uint32_t new_size_tag)
{
    (void)user;
    assert(vol == &g_vol && strcmp(dir, "/record") == 0);
    g_rep_calls++;
    snprintf(g_rep_old, sizeof(g_rep_old), "%s", old_name);
    snprintf(g_rep_new, sizeof(g_rep_new), "%s", new_name);
    g_rep_old_tag = old_size_tag;
    g_rep_new_tag = new_size_tag;
    return g_rep_fail ? -1 : 0;
}

static int fake_on_file_replace_finalize(void *user, exfat_vol_t *vol, const char *dir)
{
    (void)user;
    assert(vol == &g_vol && strcmp(dir, "/record") == 0);
    g_rep_fin_calls++;
    exfat_entry_t e;
    g_rep_wav_existed_at_fin = (exfat_find_path(&g_vol, "/record/REC_COMP.wav", &e) == 0) ? 1 : 0;
    return 0;
}

static uint32_t fake_now(void *user)
{
    (void)user;
    return g_now;
}
static const uint8_t g_key[32] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
};

static void rx(const void *data, size_t len)
{
    assert(xrec_on_rx(&g_x, (const uint8_t *)data, (uint16_t)len) == (uint16_t)len);
    xrec_poll(&g_x);
}

static void rx_str(const char *s)
{
    rx(s, strlen(s));
}

static void clear_out(void)
{
    g_out_len = 0u;
    g_out[0]  = '\0';
}

/* Sends one command line and returns the reply text (all lines). */
static const char *cmd(const char *line)
{
    clear_out();
    rx_str(line);
    rx_str("\r");
    return g_out;
}

static void authenticate(void)
{
    const char *r = cmd("+XREC:CHAL");
    assert(strncmp(r, "+XREC:CHAL,", 11) == 0);
    uint8_t nonce[16];
    for (int i = 0; i < 16; i++) {
        unsigned v = 0u;
        assert(sscanf(&r[11 + 2 * i], "%2x", &v) == 1);
        nonce[i] = (uint8_t)v;
    }
    uint8_t mac[32];
    openfw_hmac_sha256(g_key, 32u, nonce, 16u, mac);
    char line[128];
    int pos = snprintf(line, sizeof(line), "+XREC:AUTH,");
    for (int i = 0; i < 32; i++) {
        pos += snprintf(&line[pos], sizeof(line) - (size_t)pos, "%02x", mac[i]);
    }
    assert(strcmp(cmd(line), "+XREC:OK,AUTH\r\n") == 0);
}

/* One PUT chunk; returns the reply text. */
static const char *put(uint32_t off, const char *target, const uint8_t *data, uint16_t len)
{
    char hdr[128];
    snprintf(hdr, sizeof(hdr), "+XREC:PUT,%u,%u,%u,%s:", (unsigned)off, (unsigned)len,
             (unsigned)openfw_crc16_ccitt_false(data, len), target);
    clear_out();
    rx_str(hdr);
    rx(data, len);
    return g_out;
}

static void expect_put_ok(uint32_t off, const char *target, const uint8_t *data, uint16_t len)
{
    char want[64];
    snprintf(want, sizeof(want), "+XREC:OK,PUT,%u,%u\r\n", (unsigned)off, (unsigned)len);
    const char *r = put(off, target, data, len);
    if (strcmp(r, want) != 0) {
        fprintf(stderr, "PUT %s @%u: got '%s' want '%s'\n", target, (unsigned)off, r, want);
        assert(0);
    }
}

static int exists(const char *path)
{
    exfat_entry_t e;
    return exfat_find_path(&g_vol, path, &e) == 0;
}

static void expect_file(const char *path, const uint8_t *data, uint32_t len)
{
    exfat_entry_t e;
    assert(exfat_find_path(&g_vol, path, &e) == 0 && !e.is_dir);
    assert(e.size == len);
    static uint8_t buf[4096];
    uint32_t got = 0u;
    assert(len <= sizeof(buf));
    assert(exfat_read_file(&g_vol, &e, 0u, buf, len, &got) == 0 && got == len);
    assert(memcmp(buf, data, len) == 0);
}

/* LS listing (text between the replies). */
static const char *ls(void)
{
    const char *r = cmd("+XREC:LS");
    assert(strstr(r, "+XREC:END\r\n") != NULL);
    return r;
}

static void make_wav(const char *name, const uint8_t *data, uint32_t len)
{
    exfat_writer_t w;
    (void)exfat_mkdir(&g_vol, "/record");
    assert(exfat_create_file(&g_vol, "/record", name, &w) == 0);
    assert(exfat_write(&w, data, len) == 0);
    assert(exfat_close_file(&w) == 0);
}

static void fill(uint8_t *b, uint32_t n, uint8_t seed)
{
    for (uint32_t i = 0u; i < n; i++) {
        b[i] = (uint8_t)(seed + i * 13u);
    }
}

/* ---- 11. Sync while recording (docs/BT_SYNC_SPEED_AND_RECORDING.md F1, F1b, F6, F7): fake recorder state ---- */
static uint8_t  g_rec_ch;           /* 0 idle, 1 mono, 2 stereo */
static uint32_t g_rec_pending;      /* audio blocks the recorder has not taken */
static uint32_t g_rec_flushed;      /* checkpointed flushed bytes of active file */
static uint32_t g_us_step;          /* added to g_now_us at every now_us() read: card reads that take time */
static int      g_rtc_sets;
static uint32_t g_fs_changes;

static uint8_t  fake_rec_channels(void *u) { (void)u; return g_rec_ch; }
static uint32_t fake_rec_pending(void *u) { (void)u; return g_rec_pending; }
static uint32_t fake_rec_flushed_size(void *u) { (void)u; return g_rec_flushed; }
static void fake_on_fs_change(void *u) { (void)u; g_fs_changes++; }
static int fake_rec_stop(void *u)
{
    (void)u;
    g_rec_ch = 0u;
    g_rec_flushed = 0u;
    return 0;
}
static uint32_t fake_now_us(void *u)
{
    (void)u;
    uint32_t t = g_now_us;
    g_now_us += g_us_step;
    return t;
}
static int fake_file_busy(void *u, const char *name)
{
    (void)u;
    return g_rec_ch != 0u && strcasecmp(name, "REC_0009.wav") == 0;
}
static void fake_get_stat(void *u, xrec_stat_t *st)
{
    (void)u;
    st->media_status = g_rec_ch ? 0x21u : 0x10u;
    st->rec_idx = 9u;                /* xrec_proto reports it only while recording */
    st->rec_bytes = g_rec_flushed;
}
static int fake_set_rtc(void *u, const xrec_rtc_t *rt)
{
    (void)u;
    (void)rt;
    g_rtc_sets++;
    return 0;
}

/* Payload bytes of the GETS frames in g_out (all frames well formed and in offset order from *next_off). */
static uint32_t frames_payload(uint32_t *next_off)
{
    uint32_t i = 0u, total = 0u;
    while (i + 12u <= g_out_len) {
        const uint8_t *f = (const uint8_t *)&g_out[i];
        assert(memcmp(f, "XREC", 4) == 0);
        uint32_t off = (uint32_t)f[4] | ((uint32_t)f[5] << 8) | ((uint32_t)f[6] << 16) | ((uint32_t)f[7] << 24);
        uint32_t n = (uint32_t)f[8] | ((uint32_t)f[9] << 8);
        assert(off == *next_off && i + 12u + n <= g_out_len);
        *next_off += n;
        total += n;
        i += 12u + n;
    }
    assert(i == g_out_len);
    return total;
}

static exfat_entry_t live_file;

static int fake_live_entry(const exfat_vol_t *vol, const char *name, exfat_entry_t *entry)
{
    if (vol != &g_vol || !fake_file_busy(NULL, name) || g_rec_flushed <= 44u) return 0;
    *entry = live_file;
    entry->size = entry->valid_data_len = g_rec_flushed;
    return 1;
}

static void test_sync_while_recording(void)
{
    xrec_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.send = cap_send;
    ops.now_ms = fake_now;
    ops.get_stat = fake_get_stat;
    ops.set_rtc = fake_set_rtc;
    ops.file_busy = fake_file_busy;
    ops.rec_channels = fake_rec_channels;
    ops.rec_pending = fake_rec_pending;
    ops.rec_flushed_size = fake_rec_flushed_size;
    ops.now_us = fake_now_us;
    ops.rec_stop = fake_rec_stop;
    ops.on_fs_change = fake_on_fs_change;
    g_fs_changes = 0u;
    xrec_init(&g_x, &g_vol, &ops, NULL);
    xrec_set_bound_key(&g_x, g_key);
    authenticate();
    xrec_pace_stats_t ps;

    static uint8_t big[60000];
    fill(big, sizeof(big), 0x3Cu);
    make_wav("OLD_0001.wav", big, sizeof(big));
    make_wav("REC_0009.wav", big, 4096u);         /* "the file being recorded" while g_rec_ch != 0 */

    /* STAT fields 9 (rec_idx), 10 (pace_ms), 11 (rec_bytes): 0,0,0 when idle; mono 342 ms; stereo 456 ms */
    g_rec_flushed = 0u;
    const char *r = cmd("+XREC:STAT");
    assert(strncmp(r, "+XREC:STAT,", 11) == 0 && strstr(r, ",0,0,0\r\n") != NULL);
    g_rec_ch = 1u;
    g_rec_flushed = 2048u;
    r = cmd("+XREC:STAT");
    assert(strstr(r, ",9,342,2048\r\n") != NULL);
    g_rec_ch = 2u;
    r = cmd("+XREC:STAT");
    assert(strstr(r, ",9,456,2048\r\n") != NULL);
    {
        int commas = 0;                          /* 11 numeric fields */
        for (const char *q = r; *q; q++) {
            commas += *q == ',';
        }
        assert(commas == 11);
    }

    /* When flushed <= 44 B, active file still answers BUSY; when flushed > 44 B, GETS streams up to flushed size */
    g_rec_flushed = 44u;
    for (uint8_t ch = 1u; ch <= 2u; ch++) {
        g_rec_ch = ch;
        assert(strcmp(cmd("+XREC:GETS,0,4096,640,REC_0009.wav"), "+XREC:ERR,BUSY\r\n") == 0);
        assert(strcmp(cmd("+XREC:GET,0,640,rec_0009.WAV"), "+XREC:ERR,BUSY\r\n") == 0);
    }
    g_rec_flushed = 2048u;
    for (uint8_t ch = 1u; ch <= 2u; ch++) {
        g_rec_ch = ch;
        g_now_us += 2000000u;                    /* refill tokens for live test */
        assert(strstr(ls(), "+XREC:F,2048,REC_0009.wav\r\n") != NULL);
        {
            const char *lt = cmd("+XREC:LS,T");
            assert(strstr(lt, "+XREC:FT,2048,-,REC_0009.wav\r\n") != NULL &&
                   strstr(lt, "+XREC:END\r\n") != NULL);
        }
        if (ch == 2u) {
            assert(exfat_find_path(&g_vol, "/record/REC_0009.wav", &live_file) == 0);
            g_x.ops.live_entry = fake_live_entry;
        }
        /* No payload read at the checkpoint boundary. All card reads here are lookup overhead. */
        clear_out();
        uint32_t reads_before = g_reads;
        rx_str("+XREC:GETS,2048,640,640,REC_0009.wav\r");
        while (g_x.gets_lookup || g_x.gets_active) xrec_poll(&g_x);
        assert(g_out_len == 12u);
        assert(ch == 2u ? g_reads == reads_before : g_reads > reads_before);
        clear_out();
        rx_str("+XREC:GETS,0,4096,640,REC_0009.wav\r");
        for (int p = 0; p < 50 && (g_x.gets_lookup || g_x.gets_active); p++) {
            g_now_us += 20000u;
            xrec_poll(&g_x);
        }
        assert(!g_x.gets_lookup && !g_x.gets_active);
        uint32_t next_live = 0u;
        assert(frames_payload(&next_live) == 2048u);
    }
    /* Finished files also stream best-effort during stereo recording (at stereo cap) */
    g_rec_ch = 2u;
    g_now_us += 2000000u;
    clear_out();
    rx_str("+XREC:GETS,0,1280,640,OLD_0001.wav\r");
    for (int p = 0; p < 50 && (g_x.gets_lookup || g_x.gets_active); p++) {
        g_now_us += 20000u;
        xrec_poll(&g_x);
    }
    {
        uint32_t next_old = 0u;
        assert(!g_x.gets_lookup && !g_x.gets_active && frames_payload(&next_old) == 1280u);
    }
    /* the whole 4096-byte file is readable once REC stopped */
    g_rec_ch = 0u;
    g_rec_flushed = 0u;
    r = cmd("+XREC:GET,0,640,REC_0009.wav");
    assert(g_out_len == 12u + 640u && memcmp(r, "XREC", 4) == 0);

    /* F6: no card writer while recording: DEL, PUT (sidecar / CAS / OTA), PUTEND, OTA, PAIR -> LATER; RTC not set */
    make_wav("REC_0007.wav", big, 100u);
    expect_put_ok(0u, "REC,REC_0007.cwx", big, 64u);   /* staged before the recording starts */
    g_rec_ch = 1u;
    assert(strcmp(cmd("+XREC:DEL,OLD_0001.wav"), "+XREC:ERR,LATER,30000\r\n") == 0);
    assert(strcmp(cmd("+XREC:DEL,REC_0009.wav"), "+XREC:ERR,BUSY\r\n") == 0);
    assert(exists("/record/OLD_0001.wav") && exists("/record/REC_0009.wav"));
    assert(strcmp(put(64u, "REC,REC_0007.cwx", big, 32u), "+XREC:ERR,LATER,30000\r\n") == 0);
    assert(strcmp(put(0u, "CAS,NOTE.TXT", big, 32u), "+XREC:ERR,LATER,30000\r\n") == 0);
    assert(strcmp(put(0u, "OTA", big, 32u), "+XREC:ERR,LATER,30000\r\n") == 0);
    assert(!exists("/cassini/.xrec_cas.tmp") && !exists("/.xrec_ota.tmp"));
    assert(strcmp(put(0u, "EXP", big, 32u), "+XREC:ERR,UNSUP\r\n") == 0);  /* RAM target: not a card writer */
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,LATER,30000\r\n") == 0);
    assert(exists("/record/.xrec_rec.tmp") && !exists("/record/REC_0007.cwx"));   /* staged upload kept */
    assert(strcmp(cmd("+XREC:RTC,2026,11,25,10,00,00,2"), "+XREC:OK,RTC,LATER\r\n") == 0 && g_rtc_sets == 0);
    xrec_open_pairing(&g_x, "123456");
    {
        char pl[128];
        snprintf(pl, sizeof(pl), "+XREC:PAIR,123456,%064d", 0);
        assert(strcmp(cmd(pl), "+XREC:ERR,LATER,30000\r\n") == 0);
        assert(g_x.pair_active && g_x.pair_fails == 0u);   /* no PIN attempt used */
    }
    xrec_close_pairing(&g_x);
    assert(strcmp(cmd("+XREC:LS"), "") != 0);            /* LS (read only) still works */
    /* after REC: the same upload resumes and commits, the clock can be set, DEL works */
    g_rec_ch = 0u;
    expect_put_ok(64u, "REC,REC_0007.cwx", big + 64, 32u);
    {
        uint32_t fsc_put = g_fs_changes;
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,96\r\n") == 0);
        assert(g_fs_changes == fsc_put + 1u);
    }
    assert(strcmp(cmd("+XREC:RTC,2026,11,25,10,00,00,2"), "+XREC:OK,RTC\r\n") == 0 && g_rtc_sets == 1);
    xrec_get_pace_stats(&g_x, &ps);
    assert(ps.later == 7u && ps.busy == 4u);   /* DEL + 3 PUT + PUTEND + RTC + PAIR; 4 active-GETS/GET(44B) */

    /* F1: recorder first. A command waits (bytes not consumed) while the recorder has blocks pending. */
    g_rec_ch = 1u;
    g_rec_pending = 1u;
    clear_out();
    {
        const char *line = "+XREC:STAT\r";
        uint16_t n = (uint16_t)strlen(line);
        uint16_t took = xrec_on_rx(&g_x, (const uint8_t *)line, n);
        assert(took == n - 1u && g_out_len == 0u);   /* everything but the CR that would run it */
        g_rec_pending = 0u;
        assert(xrec_on_rx(&g_x, (const uint8_t *)&line[took], (uint16_t)(n - took)) == n - took);
        assert(strncmp(g_out, "+XREC:STAT,", 11) == 0);
    }
    /* LS waits too, and resumes */
    g_rec_pending = 1u;
    clear_out();
    rx_str("+XREC:LS");
    g_rec_pending = 0u;
    rx_str("\r");
    assert(strstr(g_out, "+XREC:END\r\n") != NULL);
    g_rec_pending = 0u;

    /* F1b: rate cap. A 60000 B GETS while recording mono: 1 s of fake time moves at most 48000 + the 2048 B bucket */
    g_us_step = 0u;
    clear_out();
    rx_str("+XREC:GETS,0,60000,640,OLD_0001.wav");
    rx_str("\r");
    uint32_t next = 0u, moved = frames_payload(&next);
    assert(moved == 3u * 640u);                         /* the full bucket: 3 chunks, then cap */
    uint32_t moved_1s = moved;
    for (int ms = 0; ms < 1000; ms++) {
        g_now_us += 1000u;
        clear_out();
        xrec_poll(&g_x);
        moved_1s += frames_payload(&next);
    }
    assert(moved_1s <= 48000u + 2048u && moved_1s >= 48000u - 640u);
    /* a pending audio block stops reading at once, even with tokens */
    g_now_us += 100000u;
    g_rec_pending = 2u;
    clear_out();
    xrec_poll(&g_x);
    assert(g_out_len == 0u);
    g_rec_pending = 0u;
    clear_out();
    xrec_poll(&g_x);
    assert(frames_payload(&next) > 0u);
    /* F1: 5 ms budget per pass. Slow card reads (2 ms per clock read) and a huge cap: at most 3 chunks per pass */
    xrec_set_rec_pace(&g_x, 1000000u, 0u);
    g_us_step = 2000u;
    xrec_get_pace_stats(&g_x, &ps);
    uint32_t stops0 = ps.budget_stops;
    clear_out();
    xrec_poll(&g_x);
    uint32_t one = frames_payload(&next);
    assert(one > 0u && one <= 3u * 640u);
    xrec_get_pace_stats(&g_x, &ps);
    assert(ps.budget_stops == stops0 + 1u && ps.rate_bps == 1000000u && ps.budget_us == XREC_REC_PASS_BUDGET_US);
    g_us_step = 0u;
    /* not recording: no cap, the rest of the window moves in one pass */
    g_rec_ch = 0u;
    clear_out();
    xrec_poll(&g_x);
    uint32_t rest = frames_payload(&next);
    assert(next == 60000u && rest > 3u * 640u && !g_x.gets_active);
    /* stereo recording: rate-capped at 36000 B/s + 2.5 ms pass budget, continues best-effort cleanly */
    g_rec_ch = 0u;
    xrec_set_rec_pace(&g_x, 48000u, 0u);
    clear_out();
    rx_str("+XREC:GETS,0,60000,640,OLD_0001.wav");
    g_rec_ch = 2u;                                     /* stereo from here: paced at <= 36 KB/s */
    rx_str("\r");
    next = 0u;
    uint32_t st_moved = frames_payload(&next);
    assert(g_x.gets_active);
    for (int ms = 0; ms < 1000; ms++) {
        g_now_us += 1000u;
        clear_out();
        xrec_poll(&g_x);
        st_moved += frames_payload(&next);
    }
    assert(st_moved <= 36000u + 2048u && st_moved >= 36000u - 640u);
    g_rec_ch = 0u;
    clear_out();
    xrec_poll(&g_x);
    (void)frames_payload(&next);
    assert(next == 60000u && !g_x.gets_active);
    g_rec_ch = 1u;
    {
        uint32_t fsc_rec = g_fs_changes;
        assert(strcmp(cmd("+XREC:RECSTOP"), "+XREC:OK,RECSTOP\r\n") == 0);
        assert(g_rec_ch == 0u && g_fs_changes == fsc_rec + 1u);
        assert(strcmp(cmd("+XREC:DEL,OLD_0001.wav"), "+XREC:OK,DEL\r\n") == 0);
        assert(g_fs_changes == fsc_rec + 2u);
    }

    assert(exfat_delete_file(&g_vol, "/record", "REC_0009.wav") == 0);
    assert(exfat_delete_file(&g_vol, "/record", "REC_0007.wav") == 0);
    assert(exfat_delete_file(&g_vol, "/record", "REC_0007.cwx") == 0);
    printf("xrec sync while recording (recorder first, cap, budget, LATER, BUSY, STAT 9/10): OK\n");
}

/* ---- 12. Review fixes for sync while recording: bounded LS / GETS lookups on a large /record, no card write for a
 * link lost during a recording, the stereo LATER line never lost ---- */
static uint16_t g_mtu = 100u;
static uint16_t fake_mtu(void *u) { (void)u; return g_mtu; }

#define BIG_DIR_FILES 300u

/* Runs xrec_poll until LS ends; checks each name appears once and every pass reads at most max_reads_per_pass. */
static uint32_t ls_drain(uint32_t max_reads_per_pass, uint32_t *passes_out)
{
    static char all[65536];
    uint32_t all_len = 0u, passes = 0u;
    memcpy(all, g_out, g_out_len);
    all_len = g_out_len;
    while (g_x.ls_active) {
        uint32_t r0 = g_reads;
        clear_out();
        xrec_poll(&g_x);
        assert(g_reads - r0 <= max_reads_per_pass);
        assert(all_len + g_out_len < sizeof(all));
        memcpy(&all[all_len], g_out, g_out_len);
        all_len += g_out_len;
        g_now_us += 1000u;
        assert(++passes < 100000u);
    }
    all[all_len] = '\0';
    assert(all_len >= 11u && strcmp(&all[all_len - 11u], "+XREC:END\r\n") == 0);
    for (uint32_t i = 0u; i < BIG_DIR_FILES; i++) {
        char want[64];
        snprintf(want, sizeof(want), ",LS_%04u.wav\r\n", (unsigned)i);
        const char *a = strstr(all, want);
        assert(a != NULL && strstr(a + 1, want) == NULL);       /* listed exactly once */
    }
    uint32_t lines = 0u;
    for (const char *q = all; (q = strstr(q, "+XREC:F,")) != NULL; q++) {
        lines++;
    }
    if (passes_out) {
        *passes_out = passes;
    }
    return lines;
}

static void test_rec_hardening(void)
{
    xrec_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.send = cap_send;
    ops.now_ms = fake_now;
    ops.get_stat = fake_get_stat;
    ops.set_rtc = fake_set_rtc;
    ops.file_busy = fake_file_busy;
    ops.rec_channels = fake_rec_channels;
    ops.rec_pending = fake_rec_pending;
    ops.now_us = fake_now_us;
    ops.get_mtu = fake_mtu;
    xrec_init(&g_x, &g_vol, &ops, NULL);
    xrec_set_bound_key(&g_x, g_key);
    authenticate();
    g_rec_ch = 0u;
    g_rec_pending = 0u;
    g_us_step = 0u;

    /* a large /record: BIG_DIR_FILES files, 3 directory entries each */
    static uint8_t data[640];
    fill(data, sizeof(data), 0x77u);
    for (uint32_t i = 0u; i < BIG_DIR_FILES; i++) {
        char n[32];
        snprintf(n, sizeof(n), "LS_%04u.wav", (unsigned)i);
        make_wav(n, data, (i == BIG_DIR_FILES - 1u) ? 600u : 0u);
    }
    uint32_t base_lines = 0u;
    {
        /* idle: unbudgeted, the whole listing in one command (the transport takes it all) */
        uint32_t r0 = g_reads;
        cmd("+XREC:LS");
        assert(!g_x.ls_active);
        base_lines = ls_drain(0u, NULL);
        assert(base_lines >= BIG_DIR_FILES);
        uint32_t idle_reads = g_reads - r0;
        /* recording mono, 1 ms per card read, 5 ms budget: each pass reads at most 5 times (the read that
         * reaches the budget is the last one); the listing still completes, each name once, and the whole walk
         * reads about once per directory chunk instead of once per entry (no O(N^2) re-walk) */
        g_rec_ch = 1u;
        g_read_cost_us = 1000u;
        xrec_pace_stats_t ps0, ps1;
        xrec_get_pace_stats(&g_x, &ps0);
        r0 = g_reads;
        clear_out();
        rx_str("+XREC:LS\r");
        assert(g_x.ls_active);
        uint32_t passes = 0u;
        assert(ls_drain(5u, &passes) == base_lines);
        uint32_t rec_reads = g_reads - r0;
        xrec_get_pace_stats(&g_x, &ps1);
        assert(ps1.budget_stops > ps0.budget_stops);
        assert(rec_reads <= 2u * idle_reads + 2u * passes);   /* a resume re-reads at most its first chunk */
        /* a full TX ring in the middle: the listing resumes after the last line that was sent */
        r0 = g_reads;
        clear_out();
        rx_str("+XREC:LS\r");
        for (int k = 0; k < 40 && g_x.ls_active; k++) {
            uint32_t keep = g_out_len;
            g_send_fail = 1;
            xrec_poll(&g_x);
            assert(g_out_len == keep);                         /* nothing sent, nothing lost */
            g_now_us += 1000u;
            xrec_poll(&g_x);
        }
        assert(ls_drain(5u, NULL) == base_lines);
        /* the recorder has blocks: no directory read at all */
        clear_out();
        rx_str("+XREC:LS\r");
        g_rec_pending = 1u;
        r0 = g_reads;
        for (int k = 0; k < 10; k++) {
            xrec_poll(&g_x);
        }
        assert(g_reads == r0 && g_x.ls_active);
        g_rec_pending = 0u;
        assert(ls_drain(5u, NULL) == base_lines);
    }

    /* GETS / GET while recording: the lookup in the large /record runs within the budget over several passes */
    {
        clear_out();
        uint32_t r0 = g_reads;
        rx_str("+XREC:GETS,0,600,256,LS_0299.wav\r");
        assert(g_reads - r0 <= 2u * 6u);                     /* /record lookup in / + one budgeted pass, twice */
        uint32_t next = 0u, got = 0u;
        static uint8_t back[600];
        for (int k = 0; k < 2000 && (g_x.gets_lookup || g_x.gets_active); k++) {
            uint32_t r1 = g_reads;
            uint32_t o0 = g_out_len;
            xrec_poll(&g_x);
            assert(g_reads - r1 <= 6u);
            (void)o0;
            g_now_us += 20000u;                              /* tokens for the cap */
        }
        assert(!g_x.gets_lookup && !g_x.gets_active);
        /* the frames, in order */
        uint32_t i = 0u;
        while (i + 12u <= g_out_len) {
            const uint8_t *f = (const uint8_t *)&g_out[i];
            assert(memcmp(f, "XREC", 4) == 0);
            uint32_t off = (uint32_t)f[4] | ((uint32_t)f[5] << 8);
            uint32_t n = (uint32_t)f[8] | ((uint32_t)f[9] << 8);
            assert(off == next && off + n <= sizeof(back));
            memcpy(&back[off], f + 12, n);
            next += n;
            got += n;
            i += 12u + n;
        }
        assert(i == g_out_len && got == 600u && memcmp(back, data, 600u) == 0);
        /* a name not in /record: NOENT after the bounded walk */
        clear_out();
        rx_str("+XREC:GET,0,64,NOPE_0001.wav\r");
        for (int k = 0; k < 2000 && g_x.gets_lookup; k++) {
            uint32_t r1 = g_reads;
            xrec_poll(&g_x);
            assert(g_reads - r1 <= 6u);
        }
        assert(strcmp(g_out, "+XREC:ERR,NOENT\r\n") == 0);
        /* LS cancels a lookup in progress */
        clear_out();
        rx_str("+XREC:GET,0,64,LS_0299.wav\r");
        assert(g_x.gets_lookup);
        rx_str("+XREC:LS\r");
        assert(!g_x.gets_lookup);
        (void)ls_drain(5u, NULL);
        /* switching to stereo mid-lookup tightens the pass budget (2.5 ms) cleanly without aborting */
        clear_out();
        rx_str("+XREC:GET,0,64,LS_0299.wav\r");
        assert(g_x.gets_lookup);
        g_rec_ch = 2u;
        g_now_us += 200000u;
        clear_out();
        for (int k = 0; k < 2000 && (g_x.gets_lookup || g_x.gets_active); k++) {
            uint32_t r1 = g_reads;
            xrec_poll(&g_x);
            assert(g_reads - r1 <= 4u);
            g_now_us += 20000u;
        }
        assert(!g_x.gets_lookup && !g_x.gets_active && g_out_len == 12u + 64u);
        g_rec_ch = 1u;
    }
    g_read_cost_us = 0u;

    /* A stream running across a 1ch -> 2ch transition continues cleanly under stereo pacing */
    {
        static uint8_t big4k[4096];
        fill(big4k, sizeof(big4k), 0x21u);
        make_wav("BIGL_0001.wav", big4k, sizeof(big4k));   /* more than the 2 KiB bucket: the stream stays open */
        g_rec_ch = 0u;
        clear_out();
        rx_str("+XREC:GETS,0,4096,64,BIGL_0001.wav");
        g_rec_ch = 1u;
        xrec_set_rec_pace(&g_x, 48000u, 0u);
        rx_str("\r");
        for (int k = 0; k < 50 && !g_x.gets_active; k++) {
            xrec_poll(&g_x);                                 /* lookup passes */
        }
        assert(g_x.gets_active);
        g_rec_ch = 2u;
        g_send_fail = 1;
        uint32_t keep_len = g_out_len;
        xrec_poll(&g_x);
        assert(g_out_len == keep_len && g_x.gets_active);     /* TX full: staged frame preserved */
        for (int k = 0; k < 400 && g_x.gets_active; k++) {
            g_now_us += 20000u;
            xrec_poll(&g_x);
        }
        assert(!g_x.gets_active);
        uint32_t got_tot = 0u;
        assert(frames_payload(&got_tot) == 4096u);
        g_rec_ch = 0u;
        assert(exfat_delete_file(&g_vol, "/record", "BIGL_0001.wav") == 0);
    }

    /* F6: a link lost during a recording writes nothing to the card; its staged upload goes after the recording */
    {
        make_wav("REC_0042.wav", data, 100u);
        g_rec_ch = 0u;
        expect_put_ok(0u, "REC,REC_0042.cwx", data, 64u);
        assert(exists("/record/.xrec_rec.tmp"));
        g_rec_ch = 1u;
        uint32_t w0 = g_writes;
        xrec_on_disconnect(&g_x);
        assert(g_writes == w0 && g_x.put_stream_mode == XREC_PUT_NONE && g_x.put_orphan == XREC_PUT_REC);
        xrec_deferred_poll(&g_x);
        xrec_poll(&g_x);
        assert(g_writes == w0);
        /* the next link sees no staged upload */
        authenticate();
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOPUT\r\n") == 0);
        assert(strcmp(put(64u, "REC,REC_0042.cwx", data, 16u), "+XREC:ERR,LATER,30000\r\n") == 0);
        assert(g_writes == w0 && exists("/record/.xrec_rec.tmp"));
        /* REC stops: the first session poll drops it */
        g_rec_ch = 0u;
        xrec_deferred_poll(&g_x);
        assert(g_x.put_orphan == XREC_PUT_NONE && !exists("/record/.xrec_rec.tmp") && !exists("/record/REC_0042.cwx"));
        assert(strcmp(put(64u, "REC,REC_0042.cwx", data, 16u), "+XREC:ERR,OFF\r\n") == 0);
        /* a new upload after it works */
        expect_put_ok(0u, "REC,REC_0042.cwx", data, 32u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,32\r\n") == 0);
        expect_file("/record/REC_0042.cwx", data, 32u);
        /* orphan + RX after REC stopped: dropped before the next command runs */
        expect_put_ok(0u, "CAS,NOTE.TXT", data, 32u);
        g_rec_ch = 1u;
        xrec_on_disconnect(&g_x);
        assert(g_x.put_orphan == XREC_PUT_CAS && exists("/cassini/.xrec_cas.tmp"));
        g_rec_ch = 0u;
        authenticate();
        assert(g_x.put_orphan == XREC_PUT_NONE && !exists("/cassini/.xrec_cas.tmp"));
        /* session end during a recording: forced */
        expect_put_ok(0u, "CAS,NOTE.TXT", data, 32u);
        g_rec_ch = 1u;
        xrec_on_disconnect(&g_x);
        assert(exists("/cassini/.xrec_cas.tmp"));
        xrec_deferred_flush(&g_x);
        assert(g_x.put_orphan == XREC_PUT_NONE && !exists("/cassini/.xrec_cas.tmp"));
        /* idle disconnect: dropped at once, as before */
        g_rec_ch = 0u;
        authenticate();
        expect_put_ok(0u, "CAS,NOTE.TXT", data, 32u);
        xrec_on_disconnect(&g_x);
        assert(g_x.put_orphan == XREC_PUT_NONE && !exists("/cassini/.xrec_cas.tmp"));
        assert(exfat_delete_file(&g_vol, "/record", "REC_0042.wav") == 0);
        assert(exfat_delete_file(&g_vol, "/record", "REC_0042.cwx") == 0);
    }

    /* Regression: canceled deferred GETZ while recording does not cache wav_probed=1 before probing */
    {
        static uint8_t zwav[1068];
        memset(zwav, 0, sizeof(zwav));
        memcpy(&zwav[0], "RIFF", 4u);
        uint32_t rsz = sizeof(zwav) - 8u, fsz = 16u, sr = 16000u, br = 32000u, dsz = sizeof(zwav) - 44u;
        memcpy(&zwav[4], &rsz, 4u);
        memcpy(&zwav[8], "WAVEfmt ", 8u);
        memcpy(&zwav[16], &fsz, 4u);
        zwav[20] = 1u; zwav[22] = 1u;
        memcpy(&zwav[24], &sr, 4u);
        memcpy(&zwav[28], &br, 4u);
        zwav[32] = 2u; zwav[34] = 16u;
        memcpy(&zwav[36], "data", 4u);
        memcpy(&zwav[40], &dsz, 4u);
        make_wav("REC_ZREC.wav", zwav, (uint32_t)sizeof(zwav));

        authenticate();
        g_rec_ch = 1u;
        clear_out();
        {
            const char *get10 = "+XREC:GETZ,10,0,1068,1024,REC_ZREC.wav\r";
            assert(xrec_on_rx(&g_x, (const uint8_t *)get10, (uint16_t)strlen(get10)) == (uint16_t)strlen(get10));
        }
        /* Lookup yields/completes across xrec_poll() and returns before WAV header probe runs */
        while (g_x.gets_lookup) {
            clear_out();
            xrec_poll(&g_x);
        }
        assert(g_x.gets_active && !g_x.gets_wav_probed && g_x.file_cache.valid && !g_x.file_cache.wav_probed);
        clear_out();
        {
            const char *stop10 = "+XREC:GETZ,STOP,10\r";
            assert(xrec_on_rx(&g_x, (const uint8_t *)stop10, (uint16_t)strlen(stop10)) == (uint16_t)strlen(stop10));
        }
        assert(strcmp(g_out, "+XREC:OK,GETZ,STOP,10\r\n") == 0 && !g_x.gets_active);

        g_rec_ch = 0u;
        (void)cmd("+XREC:GETZ,11,0,1068,1024,REC_ZREC.wav");
        assert(g_x.file_cache.valid && g_x.file_cache.wav_probed && g_x.file_cache.wav_pcm_ok);
        /* Frame 0 is RAW header (0..44); frame 1 starts at 44 and uses CONST for zero PCM */
        uint16_t f0_wlen = (uint16_t)(uint8_t)g_out[14] | ((uint16_t)(uint8_t)g_out[15] << 8);
        uint32_t f1_pos = 20u + f0_wlen;
        assert(f1_pos + 20u <= g_out_len && (uint8_t)g_out[f1_pos + 16u] == XREC_Z_KIND_CONST);
        assert(exfat_delete_file(&g_vol, "/record", "REC_ZREC.wav") == 0);
    }

    for (uint32_t i = 0u; i < BIG_DIR_FILES; i++) {
        char n[32];
        snprintf(n, sizeof(n), "LS_%04u.wav", (unsigned)i);
        assert(exfat_delete_file(&g_vol, "/record", n) == 0);
    }
    g_rec_ch = 0u;
    printf("xrec sync while recording, review fixes (bounded LS / lookup, deferred abort, LATER retry): OK\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <exfat image>\n", argv[0]);
        return 2;
    }
    FILE *fp = fopen(argv[1], "r+b");
    assert(fp != NULL);
    assert(fseek(fp, 0L, SEEK_END) == 0);
    long sz = ftell(fp);
    blkdev_t dev = { file_read_sectors, file_write_sectors, (uint32_t)(sz / 512L), fp };
    assert(exfat_mount(&g_vol, &dev) == 0);

    xrec_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.send = cap_send;
    ops.tx_free = fake_tx_free;
    ops.now_ms = fake_now;
    xrec_init(&g_x, &g_vol, &ops, NULL);
    xrec_set_bound_key(&g_x, g_key);

    static uint8_t a[640], b[640], c[640];
    fill(a, sizeof(a), 0x11u);
    fill(b, sizeof(b), 0x5Au);
    fill(c, sizeof(c), 0xC3u);

    /* 0. Unauthenticated: LOCKED, nothing staged */
    assert(strcmp(put(0u, "REC,REC_0001.cwx", a, 16u), "+XREC:ERR,LOCKED\r\n") == 0);
    assert(!exists("/record"));
    authenticate();

    /* 1a. Only for an existing recording: no /record/REC_0001.wav -> NOENT, nothing created */
    assert(strcmp(put(0u, "REC,REC_0001.cwx", a, 16u), "+XREC:ERR,NOENT\r\n") == 0);
    assert(!exists("/record"));
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOPUT\r\n") == 0);

    /* a recording */
    make_wav("REC_0001.wav", c, 300u);

    /* 1. Happy path: staged as a dot-file, committed by PUTEND */
    expect_put_ok(0u, "REC,REC_0001.cwx", a, 600u);
    assert(exists("/record/.xrec_rec.tmp") && !exists("/record/REC_0001.cwx"));
    assert(strstr(ls(), ".xrec_rec") == NULL);                              /* temp hidden from LS */
    assert(strcmp(cmd("+XREC:DEL,.xrec_rec.tmp"), "+XREC:ERR,BUSY\r\n") == 0);   /* its writer is open */
    expect_put_ok(600u, "REC,REC_0001.cwx", b, 100u);
    expect_put_ok(600u, "REC,REC_0001.cwx", b, 100u);                       /* idempotent resend: not written twice */
    assert(strcmp(put(600u, "REC,REC_0001.cwx", b, 100u + 1u), "+XREC:ERR,OFF\r\n") == 0);   /* not the last chunk */
    assert(strcmp(put(800u, "REC,REC_0001.cwx", b, 10u), "+XREC:ERR,OFF\r\n") == 0);         /* gap */
    assert(strcmp(put(700u, "REC,REC_0002.cwx", b, 10u), "+XREC:ERR,OFF\r\n") == 0);         /* other name */
    assert(strcmp(put(700u, "CAS,REC_0001.cwx", b, 10u), "+XREC:ERR,OFF\r\n") == 0);         /* other target */
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,700\r\n") == 0);
    {
        static uint8_t want[700];
        memcpy(want, a, 600u);
        memcpy(&want[600], b, 100u);
        expect_file("/record/REC_0001.cwx", want, 700u);
    }
    assert(!exists("/record/.xrec_rec.tmp"));
    assert(!exists("/cassini/REC_0001.cwx"));
    /* PUTEND is idempotent until the next PUT: a retry after a lost reply gets the same OK */
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,700\r\n") == 0);
    /* Any next PUT header (even one rejected early on length/offset with ERR,ARG) invalidates the previous PUTEND */
    clear_out();
    rx_str("+XREC:PUT,0,9999,0,REC,REC_0001.cwx:");
    assert(strcmp(g_out, "+XREC:ERR,ARG\r\n") == 0);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOPUT\r\n") == 0);
    {
        const char *l = ls();
        assert(strstr(l, "+XREC:F,700,REC_0001.cwx\r\n") != NULL && strstr(l, "+XREC:F,300,REC_0001.wav\r\n") != NULL);
        assert(strstr(l, ".xrec") == NULL);
    }

    /* 2. Replace the existing sidecar (shorter), upper-case extension accepted; the .wav is untouched */
    expect_put_ok(0u, "REC,REC_0001.CWX", c, 50u);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,50\r\n") == 0);
    expect_file("/record/REC_0001.cwx", c, 50u);
    expect_file("/record/REC_0001.wav", c, 300u);
    {
        const char *l = ls();
        assert(strstr(l, "+XREC:F,50,REC_0001.") != NULL && strstr(l, "+XREC:F,300,REC_0001.wav\r\n") != NULL);
        assert(strstr(l, ".xrec") == NULL);
    }
    /* offset 0 restarts a staged upload */
    expect_put_ok(0u, "REC,REC_0001.cwx", a, 20u);
    expect_put_ok(0u, "REC,REC_0001.cwx", b, 30u);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,30\r\n") == 0);
    expect_file("/record/REC_0001.cwx", b, 30u);

    /* 3. Names that are not a transcript sidecar: ERR,NAME, nothing staged, recordings never touched */
    {
        static const char *bad[] = {
            "REC,REC_0001.wav", "REC,../x.cwx", "REC,x/y.cwx", "REC,..\\x.cwx", "REC,.cwx", "REC,.hidden.cwx",
            "REC,.xrec_rec.tmp", "REC,abcdefghijklmnopqrstuvwxyzA.cwx" /* 31 chars */,
            "REC,REC_0001.cwx.wav", "REC,REC_0001.cw", "REC,REC_0001", "REC,cwx", "REC,a.cwx ", "REC,a.cwx.",
            "REC,", "REC,\xc3\xa9t\xc3\xa9.cwx", "REC,a:b.cwx",
        };
        for (size_t i = 0u; i < sizeof(bad) / sizeof(bad[0]); i++) {
            static const uint8_t junk[8] = { 'j', 'u', 'n', 'k', 'j', 'u', 'n', 'k' };
            const char *r = put(0u, bad[i], junk, sizeof(junk));
            /* "a:b.cwx": the header ends at the first ':' -> "REC,a" (NAME) */
            if (strcmp(r, "+XREC:ERR,NAME\r\n") != 0) {
                fprintf(stderr, "bad name '%s': got '%s'\n", bad[i], r);
                assert(0);
            }
            assert(strcmp(cmd(""), "") == 0);   /* the payload was discarded, nothing pending */
            assert(g_x.put_stream_mode == XREC_PUT_NONE);
        }
        assert(!exists("/record/.xrec_rec.tmp"));
        expect_file("/record/REC_0001.wav", c, 300u);
        expect_file("/record/REC_0001.cwx", b, 30u);
        /* 30 chars is the limit */
        make_wav("abcdefghijklmnopqrstuvwxyz.wav", c, 10u);
        expect_put_ok(0u, "REC,abcdefghijklmnopqrstuvwxyz.cwx", a, 5u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,5\r\n") == 0);
        expect_file("/record/abcdefghijklmnopqrstuvwxyz.cwx", a, 5u);
        assert(strcmp(cmd("+XREC:DEL,abcdefghijklmnopqrstuvwxyz.cwx"), "+XREC:OK,DEL\r\n") == 0);
        expect_file("/record/abcdefghijklmnopqrstuvwxyz.wav", c, 10u);       /* DEL of a sidecar keeps the .wav */
        assert(strcmp(cmd("+XREC:DEL,abcdefghijklmnopqrstuvwxyz.wav"), "+XREC:OK,DEL\r\n") == 0);
    }

    /* 3b. A refused header's payload is eaten unparsed: no command inside it runs, no ERR,LINE, no extra reply */
    {
        static uint8_t evil[600];
        memset(evil, 'x', sizeof(evil));
        static const char inj[] = "\r+XREC:DEL,REC_0001.wav\r+XREC:PING\r";
        memcpy(&evil[10], inj, sizeof(inj) - 1u);
        memcpy(&evil[400], inj, sizeof(inj) - 1u);
        static const char *refused[][2] = {
            { "REC,ABCDEFGHIJKLMNOPQRSTUVWXYZ0.cwx", "+XREC:ERR,NAME\r\n" },   /* 31 chars */
            { "REC,REC_0001.wav", "+XREC:ERR,NAME\r\n" },
            { "CAS,../x", "+XREC:ERR,NAME\r\n" },
            { "FOO,REC_0001.cwx", "+XREC:ERR,ARG\r\n" },                       /* unknown target (as old fw) */
        };
        for (size_t i = 0u; i < sizeof(refused) / sizeof(refused[0]); i++) {
            const char *r = put(0u, refused[i][0], evil, sizeof(evil));
            if (strcmp(r, refused[i][1]) != 0) {
                fprintf(stderr, "refused '%s': got '%s'\n", refused[i][0], r);
                assert(0);
            }
            expect_file("/record/REC_0001.wav", c, 300u);
        }
        /* bad crc field (> 0xFFFF), payload split across receives */
        clear_out();
        rx_str("+XREC:PUT,0,600,70000,REC,REC_0001.cwx:");
        rx(evil, 7u);
        rx(&evil[7], 500u);
        rx(&evil[507], 93u);
        assert(strcmp(g_out, "+XREC:ERR,ARG\r\n") == 0);
        assert(strncmp(cmd("+XREC:PING"), "+XREC:PONG,", 11) == 0);   /* parser in sync right after */
        expect_file("/record/REC_0001.wav", c, 300u);
        expect_file("/record/REC_0001.cwx", b, 30u);
    }

    /* 3c. CRC mismatch: ERR,CRC, the staged upload survives, the good chunk is then accepted */
    {
        expect_put_ok(0u, "REC,REC_0001.cwx", a, 600u);
        char hdr[96];
        snprintf(hdr, sizeof(hdr), "+XREC:PUT,600,40,%u,REC,REC_0001.cwx:",
                 (unsigned)(openfw_crc16_ccitt_false(b, 40u) ^ 1u));
        clear_out();
        rx_str(hdr);
        rx(b, 40u);
        assert(strcmp(g_out, "+XREC:ERR,CRC\r\n") == 0);
        assert(exists("/record/.xrec_rec.tmp"));
        expect_put_ok(600u, "REC,REC_0001.cwx", b, 40u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,640\r\n") == 0);
        static uint8_t want[640];
        memcpy(want, a, 600u);
        memcpy(&want[600], b, 40u);
        expect_file("/record/REC_0001.cwx", want, 640u);
        /* back to the earlier content for the checks below */
        expect_put_ok(0u, "REC,REC_0001.cwx", b, 30u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,30\r\n") == 0);
    }

    /* 4. Disconnect mid-upload: temp deleted, target unchanged, a re-authenticated session starts clean */
    make_wav("REC_0002.wav", c, 100u);
    make_wav("REC_0003.wav", c, 100u);
    expect_put_ok(0u, "REC,REC_0001.cwx", a, 640u);
    expect_put_ok(0u, "REC,REC_0002.cwx", a, 640u);
    assert(exists("/record/.xrec_rec.tmp"));
    xrec_on_disconnect(&g_x);
    assert(!exists("/record/.xrec_rec.tmp"));
    assert(!exists("/record/REC_0002.cwx"));
    expect_file("/record/REC_0001.cwx", b, 30u);
    authenticate();
    assert(strcmp(put(640u, "REC,REC_0002.cwx", a, 10u), "+XREC:ERR,OFF\r\n") == 0);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOPUT\r\n") == 0);

    /* 5. Interleaving: a new CAS upload aborts a staged REC one and vice versa; OTA likewise */
    expect_put_ok(0u, "REC,REC_0002.cwx", a, 100u);
    expect_put_ok(0u, "CAS,demo.cwx", b, 40u);
    assert(!exists("/record/.xrec_rec.tmp") && exists("/cassini/.xrec_cas.tmp"));
    assert(strcmp(put(100u, "REC,REC_0002.cwx", a, 10u), "+XREC:ERR,OFF\r\n") == 0);
    expect_put_ok(40u, "CAS,demo.cwx", c, 8u);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,48\r\n") == 0);
    {
        uint8_t want[48];
        memcpy(want, b, 40u);
        memcpy(&want[40], c, 8u);
        expect_file("/cassini/demo.cwx", want, 48u);
    }
    assert(!exists("/record/REC_0002.cwx") && !exists("/record/demo.cwx"));

    expect_put_ok(0u, "CAS,demo2.cwx", b, 40u);
    expect_put_ok(0u, "REC,REC_0002.cwx", c, 64u);
    assert(!exists("/cassini/.xrec_cas.tmp") && exists("/record/.xrec_rec.tmp"));
    assert(strcmp(put(40u, "CAS,demo2.cwx", b, 10u), "+XREC:ERR,OFF\r\n") == 0);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,64\r\n") == 0);
    expect_file("/record/REC_0002.cwx", c, 64u);
    assert(!exists("/cassini/demo2.cwx"));

    expect_put_ok(0u, "REC,REC_0003.cwx", a, 100u);
    expect_put_ok(0u, "OTA", b, 100u);
    assert(!exists("/record/.xrec_rec.tmp") && exists("/.xrec_ota.tmp"));
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOPUT\r\n") == 0);        /* PUTEND never commits an OTA image */
    expect_put_ok(0u, "REC,REC_0003.cwx", a, 100u);
    assert(!exists("/.xrec_ota.tmp") && exists("/record/.xrec_rec.tmp"));
    assert(strcmp(cmd("+XREC:OTA"), "+XREC:ERR,NOOTA\r\n") == 0);           /* OTA never commits a REC upload */
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,100\r\n") == 0);
    expect_file("/record/REC_0003.cwx", a, 100u);
    assert(!exists("/update.up"));

    /* 6. DEL of a recording takes its sidecar; a sidecar whose recording vanished mid-upload is never committed */
    assert(strcmp(cmd("+XREC:DEL,REC_0003.wav"), "+XREC:OK,DEL\r\n") == 0);
    assert(!exists("/record/REC_0003.cwx") && !exists("/record/REC_0003.wav"));
    make_wav("REC_0003.wav", c, 100u);
    expect_put_ok(0u, "REC,REC_0003.cwx", a, 100u);
    assert(strcmp(cmd("+XREC:DEL,REC_0003.WAV"), "+XREC:OK,DEL\r\n") == 0);
    assert(!exists("/record/.xrec_rec.tmp"));                  /* temp closed & removed at once when its .wav is deleted */
    make_wav("REC_0003.wav", c, 100u);                         /* next recording reuses REC_0003.wav before PUTEND */
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOENT\r\n") == 0);   /* old sidecar NEVER attaches to the new .wav */
    assert(!exists("/record/REC_0003.cwx") && !exists("/record/.xrec_rec.tmp"));
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOPUT\r\n") == 0);
    expect_put_ok(0u, "REC,REC_0003.cwx", a, 100u);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,100\r\n") == 0);

    /* 7. SDIO failure mid-upload: ERR,SDIO, upload dropped (later chunks ERR,OFF), the old sidecar stays */
    expect_put_ok(0u, "REC,REC_0002.cwx", a, 600u);
    g_fail_writes = 1;
    assert(strcmp(put(600u, "REC,REC_0002.cwx", b, 600u), "+XREC:ERR,SDIO\r\n") == 0);
    g_fail_writes = 0;
    assert(strcmp(put(1200u, "REC,REC_0002.cwx", b, 10u), "+XREC:ERR,OFF\r\n") == 0);
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOPUT\r\n") == 0);
    expect_file("/record/REC_0002.cwx", c, 64u);
    expect_put_ok(0u, "REC,REC_0002.cwx", c, 64u);   /* a new upload starts clean (any leftover temp deleted) */
    assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,64\r\n") == 0);
    assert(!exists("/record/.xrec_rec.tmp"));

    /* 8. Power loss / reset mid-upload: the temp left behind owns its clusters (checkpointed after every chunk), so
     * the next upload's delete frees them (fsck below finds no leaked cluster) */
    {
        expect_put_ok(0u, "REC,REC_0002.cwx", a, 600u);
        expect_put_ok(600u, "REC,REC_0002.cwx", b, 600u);
        expect_put_ok(1200u, "REC,REC_0002.cwx", c, 600u);
        /* reset: RAM state (writer, context, volume) is lost without any close */
        assert(exfat_mount(&g_vol, &dev) == 0);
        xrec_init(&g_x, &g_vol, &ops, NULL);
        xrec_set_bound_key(&g_x, g_key);
        exfat_entry_t e;
        assert(exfat_find_path(&g_vol, "/record/.xrec_rec.tmp", &e) == 0 && e.size >= 1536u && e.first_cluster >= 2u);
        expect_file("/record/REC_0002.cwx", c, 64u);
        authenticate();
        expect_put_ok(0u, "REC,REC_0002.cwx", b, 64u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,64\r\n") == 0);
        expect_file("/record/REC_0002.cwx", b, 64u);
        assert(!exists("/record/.xrec_rec.tmp"));
    }

    /* 9. Transfer status for the BT screen (xrec_get_xfer; the user saw "Sending 3162 of 41"): GETS progress is the
     * highest offset sent of the file's size on the card, held XREC_XFER_HOLD_MS after the last chunk so the pauses
     * of an app sync do not flicker, a GETS of another file switches the name, PUT shows the staged bytes (total
     * unknown), a disconnect clears it. */
    {
        xrec_xfer_t x;
        g_now += 5000u;
        xrec_get_xfer(&g_x, g_now, &x);
        assert(!x.active && x.name[0] == '\0' && x.done == 0u && x.total == 0u);   /* the earlier uploads timed out */

        static uint8_t big[3000];
        fill(big, sizeof(big), 0x2Bu);
        make_wav("XFER_LONG_NAME_0123456789.wav", big, sizeof(big));
        cmd("+XREC:GETS,0,1000,256,XFER_LONG_NAME_0123456789.wav");
        assert(strncmp(g_out, "XREC", 4) == 0);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && !x.upload && x.done == 1000u && x.total == 3000u);
        assert(strcmp(x.name, "XFER_LONG_NAME_01234\xE2\x80\xA6") == 0);     /* cut to 20 bytes + U+2026 + NUL */
        g_now += 1900u;                                                        /* a pause between bursts */
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.done == 1000u);
        cmd("+XREC:GETS,1000,2000,640,XFER_LONG_NAME_0123456789.wav");
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.done == 3000u && x.total == 3000u);
        g_now += 1500u;
        cmd("+XREC:GETS,1000,500,256,XFER_LONG_NAME_0123456789.wav");          /* a retried window: never goes back */
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.done == 3000u);
        cmd("+XREC:GETS,3000,100,64,XFER_LONG_NAME_0123456789.wav");           /* EOF probe: no byte moves, no change */
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.done == 3000u && x.total == 3000u);
        cmd("+XREC:GETS,0,500,256,XFER_LONG_NAME_0123456789.wav");             /* a fresh download from 0 starts over */
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.done == 500u && x.total == 3000u);
        g_now += 1999u;
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active);
        g_now += 1u;
        xrec_get_xfer(&g_x, g_now, &x);
        assert(!x.active);                                                     /* 2 s without a chunk */
        cmd("+XREC:GETS,0,200,64,XFER_LONG_NAME_0123456789.wav");              /* after the timeout: starts over */
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.done == 200u);

        /* another file: the name switches at once; an LS in between does not touch it */
        g_now += 100u;
        cmd("+XREC:GETS,0,100,64,REC_0003.wav");
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && !x.upload && strcmp(x.name, "REC_0003.wav") == 0 && x.done == 100u && x.total == 100u);
        ls();
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && strcmp(x.name, "REC_0003.wav") == 0);
        assert(strcmp(cmd("+XREC:GETS,0,100,64,NOPE.wav"), "+XREC:ERR,NOENT\r\n") == 0);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && strcmp(x.name, "REC_0003.wav") == 0);
        cmd("+XREC:GETS,5000,100,64,XFER_LONG_NAME_0123456789.wav");           /* past EOF of another file: no view */
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && strcmp(x.name, "REC_0003.wav") == 0 && x.done == 100u && x.total == 100u);
        g_now += 2000u;
        cmd("+XREC:GETS,5000,100,64,XFER_LONG_NAME_0123456789.wav");
        xrec_get_xfer(&g_x, g_now, &x);
        assert(!x.active);

        /* upload: bytes staged, total unknown; PUTEND keeps it shown, then it times out */
        g_now += 100u;
        expect_put_ok(0u, "REC,REC_0001.cwx", a, 600u);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.upload && strcmp(x.name, "REC_0001.cwx") == 0 && x.done == 600u && x.total == 0u);
        g_now += 1000u;
        expect_put_ok(600u, "REC,REC_0001.cwx", b, 40u);
        expect_put_ok(600u, "REC,REC_0001.cwx", b, 40u);                      /* resend: counted once */
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,640\r\n") == 0);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.upload && x.done == 640u);
        expect_put_ok(0u, "REC,REC_0001.cwx", b, 40u);                        /* the same file again from 0 */
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.upload && x.done == 40u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,40\r\n") == 0);
        g_now += 2000u;
        xrec_get_xfer(&g_x, g_now, &x);
        assert(!x.active);
        /* an upload that aborts mid-way (SDIO) clears the upload view at once instead of holding stale progress */
        expect_put_ok(0u, "REC,REC_0001.cwx", a, 600u);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.upload && x.done == 600u);
        g_fail_writes = 1;
        assert(strcmp(put(600u, "REC,REC_0001.cwx", b, 40u), "+XREC:ERR,SDIO\r\n") == 0);
        g_fail_writes = 0;
        xrec_get_xfer(&g_x, g_now, &x);
        assert(!x.active);

        /* a UTF-8 name longer than the display copy is cut on a character boundary (12 x U+00E0 = 24 bytes) */
        static const char utf_name[] = "\xC3\xA0\xC3\xA0\xC3\xA0\xC3\xA0\xC3\xA0\xC3\xA0\xC3\xA0\xC3\xA0\xC3\xA0\xC3\xA0"
                                       "\xC3\xA0\xC3\xA0.bin";
        char tgt[64];
        snprintf(tgt, sizeof(tgt), "CAS,%s", utf_name);
        expect_put_ok(0u, tgt, c, 32u);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(x.active && x.upload && strlen(x.name) == 23u && memcmp(x.name, utf_name, 20u) == 0 &&
               memcmp(x.name + 20, "\xE2\x80\xA6", 4u) == 0);                    /* 10 letters + U+2026 */
        /* an odd cut (2-byte letters after one ASCII byte) backs up to the character boundary */
        snprintf(tgt, sizeof(tgt), "CAS,x%s", utf_name);
        expect_put_ok(0u, tgt, c, 32u);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(strlen(x.name) == 22u && memcmp(x.name, "x", 1u) == 0 && memcmp(x.name + 1, utf_name, 18u) == 0 &&
               memcmp(x.name + 19, "\xE2\x80\xA6", 4u) == 0);
        /* exactly 23 bytes: shown whole, no ellipsis */
        expect_put_ok(0u, "CAS,ABCDEFGHIJKLMNOPQRSTUVW", c, 32u);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(strcmp(x.name, "ABCDEFGHIJKLMNOPQRSTUVW") == 0);

        /* the link drops: nothing shown (the staged upload is aborted) */
        xrec_on_disconnect(&g_x);
        xrec_get_xfer(&g_x, g_now, &x);
        assert(!x.active);
        authenticate();
        printf("xrec transfer status (BT screen) tests: OK\n");
    }

#if OPENFW_BENCH_MEAS
    /* 10. Bench images: +XREC:DBG (authenticated) and the GETS payload count. */
    {
        bench_meas_reset(&g_bench_meas);
        static uint8_t gb[1500];
        fill(gb, sizeof(gb), 0x77u);
        make_wav("DBG_GETS.wav", gb, sizeof(gb));
        bench_meas_rec_start(&g_bench_meas, "REC_0042.wav", 1u, 20u, 3u, 0u, 1000u);
        cmd("+XREC:GETS,0,1500,640,DBG_GETS.wav");          /* 640 + 640 + 220 */
        assert(g_bench_meas.gets_b_total == 1500u && g_bench_meas.gets_frames_total == 3u &&
               g_bench_meas.cur.gets_b == 1500u);
        const char *r = cmd("+XREC:DBG");
        assert(strncmp(r, "+XREC:DBG,LIVE,seq=1,file=REC_0042.wav,rec=1,ch=1,gain=20,dsp=3,vor=0,", 70) == 0);
        assert(strstr(r, ",gets_b=1500,") != NULL && strstr(r, ",gets_tot=1500,gets_fr=3,idle_pm=-,") != NULL);
        assert(strstr(r, ",acct=0,") != NULL && strstr(r, ",idle_min_pm=-,") != NULL);
        size_t n = strlen(r);
        assert(n <= XREC_REPLY_MAX && strcmp(&r[n - 2], "\r\n") == 0 && strchr(r, '\n') == &r[n - 1]);
        assert(strcmp(cmd("+XREC:DBG,REC,0"), "+XREC:ERR,NOENT\r\n") == 0);   /* nothing finished yet */
        bench_meas_capture_end(&g_bench_meas, 2000u);
        bench_meas_rec_stop(&g_bench_meas, 0u, 0u);
        r = cmd("+XREC:DBG,REC,0");
        assert(strncmp(r, "+XREC:DBG,REC,0,seq=1,file=REC_0042.wav,rec=0,", 46) == 0);
        assert(strstr(r, "gets_tot") == NULL && strstr(r, ",t_ms=1,") != NULL);
        assert(strcmp(cmd("+XREC:DBG,REC,1"), "+XREC:ERR,NOENT\r\n") == 0);
        assert(strcmp(cmd("+XREC:DBG,REC,x"), "+XREC:ERR,ARGS\r\n") == 0);
        assert(strcmp(cmd("+XREC:DBG,REC,0,1"), "+XREC:ERR,ARGS\r\n") == 0);
        assert(strcmp(cmd("+XREC:DBG,FOO"), "+XREC:ERR,ARGS\r\n") == 0);
        assert(strcmp(cmd("+XREC:DBGX"), "+XREC:ERR,CMD\r\n") == 0);
        /* DBG,PACE: the sync-while-recording cap for M3 (read, set, set with budget, bad values) */
        assert(strncmp(cmd("+XREC:DBG,PACE"), "+XREC:DBG,PACE,rate=48000,budget_us=5000,ring_waits=0,", sizeof("+XREC:DBG,PACE,rate=48000,budget_us=5000,ring_waits=0,") - 1u) == 0);
        assert(strncmp(cmd("+XREC:DBG,PACE,24000"), "+XREC:DBG,PACE,rate=24000,budget_us=5000,", sizeof("+XREC:DBG,PACE,rate=24000,budget_us=5000,") - 1u) == 0);
        assert(strncmp(cmd("+XREC:DBG,PACE,96000,8000"), "+XREC:DBG,PACE,rate=96000,budget_us=8000,", sizeof("+XREC:DBG,PACE,rate=96000,budget_us=8000,") - 1u) == 0);
        assert(strcmp(cmd("+XREC:DBG,PACE,10"), "+XREC:ERR,ARGS\r\n") == 0);
        assert(strcmp(cmd("+XREC:DBG,PACE,48000,1"), "+XREC:ERR,ARGS\r\n") == 0);
        assert(strcmp(cmd("+XREC:DBG,PACE,48000,5000,1"), "+XREC:ERR,ARGS\r\n") == 0);
        assert(strncmp(cmd("+XREC:DBG,PACE,48000,5000"), "+XREC:DBG,PACE,rate=48000,budget_us=5000,", sizeof("+XREC:DBG,PACE,rate=48000,budget_us=5000,") - 1u) == 0);
        /* Worst-case +XREC:DBG,LIVE with exactly XREC_REPLY_MAX bytes free in the TX ring must not be dropped */
        {
            bench_meas_rec_t *wr = &g_bench_meas.cur;
            memset(wr, 0xFF, sizeof(*wr));
            memcpy(wr->file, "ABCDEFGHIJKLMNO", 16u);
            wr->idle_min_pm = 65534u;
            wr->dma_blk = 0x1FFFFFu;
            wr->ov = 4000000000u;
            wr->comp = 1000000000u;
            wr->wav_frames = 3219126272u;
            wr->el_ms = 134217600u;
            wr->el_us_rem = 0u;
            wr->b_el_ms = 134217600u;
            wr->b_el_us_rem = 0u;
            wr->b_first_blk = 0u;
            wr->b_last_blk = 0x1FFFFFu;
            g_bench_meas.take_max_us = 0xFFFFFFFFu;
            g_bench_meas.gets_b_total = g_bench_meas.gets_frames_total = 0xFFFFFFFFu;
            g_bench_meas.idle_pm = g_bench_meas.app_pm = g_bench_meas.btc_pm = 0xFFFFu;
            g_bench_meas.cpu_win_ms = 0xFFFFu;
            g_tx_room_cap = XREC_REPLY_MAX;
            r = cmd("+XREC:DBG");
            g_tx_room_cap = 0u;
            n = strlen(r);
            assert(n > 0u && n <= XREC_REPLY_MAX && strncmp(r, "+XREC:DBG,LIVE,", 15) == 0);
            assert(strstr(r, ",take_us=4294967295\r\n") != NULL);
        }
        xrec_on_disconnect(&g_x);                            /* a new link: DBG needs AUTH like every data command */
        assert(strcmp(cmd("+XREC:DBG"), "+XREC:ERR,LOCKED\r\n") == 0);
        authenticate();
        printf("xrec bench DBG / GETS count tests: OK\n");
    }
#endif

    /* 11. Sync while recording (own ops; the context is set up again afterwards) */
    test_sync_while_recording();
    test_rec_hardening();
    xrec_init(&g_x, &g_vol, &ops, NULL);
    xrec_set_bound_key(&g_x, g_key);
    authenticate();

    /* 12. PUT validation: unrecovered ERR,CRC taints stream -> ERR,FMT; malformed CWX1 -> ERR,FMT; recovery OK */
    {
        uint8_t val_wav[100];
        fill(val_wav, sizeof(val_wav), 0x3Cu);
        make_wav("REC_VAL.wav", val_wav, sizeof(val_wav));

        uint8_t cwx_ok[64];
        memset(cwx_ok, 0, sizeof(cwx_ok));
        memcpy(cwx_ok, "CWX1", 4u);
        cwx_ok[4] = 1u;
        cwx_ok[16] = 64u;
        cwx_ok[20] = 64u;
        cwx_ok[28] = 64u;

        /* Start valid 64B header, inject bad-CRC second chunk, try PUTEND without recovery -> ERR,FMT */
        expect_put_ok(0u, "REC,REC_VAL.cwx", cwx_ok, 64u);
        {
            uint8_t tail[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            char bad_hdr[128];
            uint16_t bad_crc = (uint16_t)(openfw_crc16_ccitt_false(tail, sizeof(tail)) ^ 0x0001u);
            snprintf(bad_hdr, sizeof(bad_hdr), "+XREC:PUT,64,%u,%u,REC,REC_VAL.cwx:",
                     (unsigned)sizeof(tail), (unsigned)bad_crc);
            clear_out();
            rx_str(bad_hdr);
            rx(tail, sizeof(tail));
            assert(strcmp(g_out, "+XREC:ERR,CRC\r\n") == 0);
        }
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,FMT\r\n") == 0);
        assert(!exists("/record/.xrec_rec.tmp") && !exists("/record/REC_VAL.cwx"));

        /* Bad-CRC second chunk followed by valid retry at same offset recovers and commits */
        expect_put_ok(0u, "REC,REC_VAL.cwx", cwx_ok, 64u);
        {
            uint8_t tail[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            char bad_hdr[128];
            uint16_t bad_crc = (uint16_t)(openfw_crc16_ccitt_false(tail, sizeof(tail)) ^ 0x00FFu);
            snprintf(bad_hdr, sizeof(bad_hdr), "+XREC:PUT,64,%u,%u,REC,REC_VAL.cwx:",
                     (unsigned)sizeof(tail), (unsigned)bad_crc);
            clear_out();
            rx_str(bad_hdr);
            rx(tail, sizeof(tail));
            assert(strcmp(g_out, "+XREC:ERR,CRC\r\n") == 0);
            expect_put_ok(64u, "REC,REC_VAL.cwx", tail, sizeof(tail));
        }
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,72\r\n") == 0);
        assert(exists("/record/REC_VAL.cwx"));

        /* Malformed CWX1 (words_off > total) rejected with ERR,FMT */
        cwx_ok[28] = 200u;
        expect_put_ok(0u, "REC,REC_VAL.cwx", cwx_ok, 64u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,FMT\r\n") == 0);
        assert(!exists("/record/.xrec_rec.tmp"));
        assert(exfat_delete_file(&g_vol, "/record", "REC_VAL.wav") == 0);
        assert(exfat_delete_file(&g_vol, "/record", "REC_VAL.cwx") == 0);
    }

    /* 13. +XREC:GETZ lossless compressed transfer, sector alignment, F3 cache & invalidation, GETZ,STOP, KIND_END */
    {
        assert(strstr(cmd("+XREC:PING"), ",getz=1") != NULL);

        /* Build a real 16 kHz mono 16-bit PCM WAV (44 B header + 4096 B smooth speech-like wave = 4140 B) */
        static uint8_t wav[4140];
        memset(wav, 0, sizeof(wav));
        memcpy(&wav[0], "RIFF", 4u);
        uint32_t riff_sz = sizeof(wav) - 8u, fmt_sz = 16u, sr = 16000u, br = 32000u, dsz = sizeof(wav) - 44u;
        memcpy(&wav[4], &riff_sz, 4u);
        memcpy(&wav[8], "WAVEfmt ", 8u);
        memcpy(&wav[16], &fmt_sz, 4u);
        wav[20] = 1u; wav[22] = 1u;
        memcpy(&wav[24], &sr, 4u);
        memcpy(&wav[28], &br, 4u);
        wav[32] = 2u; wav[34] = 16u;
        memcpy(&wav[36], "data", 4u);
        memcpy(&wav[40], &dsz, 4u);
        for (uint32_t i = 0u; i < 2048u; i++) {
            int16_t s = (int16_t)(8000 * ((i & 31u) < 16u ? (int32_t)(i & 15u) - 8 : 8 - (int32_t)(i & 15u)) / 8);
            wav[44u + i * 2u] = (uint8_t)(uint16_t)s;
            wav[44u + i * 2u + 1u] = (uint8_t)((uint16_t)s >> 8);
        }
        make_wav("REC_Z001.wav", wav, (uint32_t)sizeof(wav));

        static uint8_t got_wav[4140];
        uint32_t rec_off = 0u;
        uint32_t wire_total = 0u;
        uint32_t reads0 = g_reads;
        /* Window 1 (cache miss): 0..2048 -> expects 0..44 RAW, 44..512 (sector aligned!), 512..1536, 1536..2048 */
        const char *r = cmd("+XREC:GETZ,1,0,2048,1024,REC_Z001.wav");
        (void)r;
        uint32_t pos = 0u;
        uint32_t first_off = 0u;
        int saw_44_to_512 = 0, saw_1024 = 0;
        while (pos < g_out_len) {
            assert(pos + 20u <= g_out_len && memcmp(&g_out[pos], "XREZ", 4u) == 0);
            uint16_t wcrc  = (uint16_t)(uint8_t)g_out[pos + 4u] | ((uint16_t)(uint8_t)g_out[pos + 5u] << 8);
            uint16_t rid   = (uint16_t)(uint8_t)g_out[pos + 6u] | ((uint16_t)(uint8_t)g_out[pos + 7u] << 8);
            uint32_t foff  = (uint32_t)(uint8_t)g_out[pos + 8u] | ((uint32_t)(uint8_t)g_out[pos + 9u] << 8) |
                             ((uint32_t)(uint8_t)g_out[pos + 10u] << 16) | ((uint32_t)(uint8_t)g_out[pos + 11u] << 24);
            uint16_t rlen  = (uint16_t)(uint8_t)g_out[pos + 12u] | ((uint16_t)(uint8_t)g_out[pos + 13u] << 8);
            uint16_t wlen  = (uint16_t)(uint8_t)g_out[pos + 14u] | ((uint16_t)(uint8_t)g_out[pos + 15u] << 8);
            uint8_t  kh    = (uint8_t)g_out[pos + 16u];
            uint8_t  param = (uint8_t)g_out[pos + 17u];
            uint16_t pcrc  = (uint16_t)(uint8_t)g_out[pos + 18u] | ((uint16_t)(uint8_t)g_out[pos + 19u] << 8);
            assert(pos + 20u + wlen <= g_out_len);
            assert(wcrc == openfw_crc16_ccitt_false((const uint8_t *)&g_out[pos + 6u], 14u + wlen));
            assert(rid == 1u && foff == rec_off);
            if (foff == 44u && rlen == 468u) {
                saw_44_to_512 = 1;
            }
            if (foff == 512u && rlen == 1024u) {
                saw_1024 = 1;
            }
            assert(xrec_z_decode((const uint8_t *)&g_out[pos + 20u], wlen, rlen, kh, param, &got_wav[rec_off]) == 0);
            assert(pcrc == openfw_crc16_ccitt_false(&got_wav[rec_off], rlen));
            rec_off += rlen;
            wire_total += 20u + wlen;
            pos += 20u + wlen;
            first_off++;
        }
        assert(rec_off == 2048u && saw_44_to_512 && saw_1024 && wire_total < 1400u && first_off == 4u);
        uint32_t reads_miss = g_reads - reads0;

        /* Window 2 (F3 cache hit): 2048..4140 -> zero dir walk / header probe reads! */
        reads0 = g_reads;
        (void)cmd("+XREC:GETZ,2,2048,2092,1024,REC_Z001.wav");
        pos = 0u;
        while (pos < g_out_len) {
            uint16_t rid  = (uint16_t)(uint8_t)g_out[pos + 6u] | ((uint16_t)(uint8_t)g_out[pos + 7u] << 8);
            uint32_t foff = (uint32_t)(uint8_t)g_out[pos + 8u] | ((uint32_t)(uint8_t)g_out[pos + 9u] << 8) |
                            ((uint32_t)(uint8_t)g_out[pos + 10u] << 16) | ((uint32_t)(uint8_t)g_out[pos + 11u] << 24);
            uint16_t rlen = (uint16_t)(uint8_t)g_out[pos + 12u] | ((uint16_t)(uint8_t)g_out[pos + 13u] << 8);
            uint16_t wlen = (uint16_t)(uint8_t)g_out[pos + 14u] | ((uint16_t)(uint8_t)g_out[pos + 15u] << 8);
            assert(rid == 2u && foff == rec_off);
            assert(xrec_z_decode((const uint8_t *)&g_out[pos + 20u], wlen, rlen,
                                 (uint8_t)g_out[pos + 16u], (uint8_t)g_out[pos + 17u], &got_wav[rec_off]) == 0);
            rec_off += rlen;
            pos += 20u + wlen;
        }
        uint32_t reads_hit = g_reads - reads0;
        assert(rec_off == sizeof(wav) && memcmp(wav, got_wav, sizeof(wav)) == 0);
        assert(reads_hit < reads_miss);

        /* EOF probe -> KIND_END */
        (void)cmd("+XREC:GETZ,3,4140,512,1024,REC_Z001.wav");
        assert(g_out_len == 20u && memcmp(g_out, "XREZ", 4u) == 0 && (uint8_t)g_out[16] == XREC_Z_KIND_END);

        /* GETZ,STOP cleanly stops in-flight stream */
        g_send_fail = 1;
        clear_out();
        {
            const char *get4  = "+XREC:GETZ,4,0,4140,1024,REC_Z001.wav\r";
            const char *stop4 = "+XREC:GETZ,STOP,4\r";
            assert(xrec_on_rx(&g_x, (const uint8_t *)get4, (uint16_t)strlen(get4)) == (uint16_t)strlen(get4));
            assert(g_x.gets_active == 1u && g_x.gets_staged == 1u && g_send_fail == 0);
            assert(xrec_on_rx(&g_x, (const uint8_t *)stop4, (uint16_t)strlen(stop4)) == (uint16_t)strlen(stop4));
        }
        assert(strcmp(g_out, "+XREC:OK,GETZ,STOP,4\r\n") == 0);
        assert(g_x.gets_active == 0u && g_x.gets_staged == 0u);
        clear_out();
        xrec_poll(&g_x);
        assert(g_out_len == 0u);

        /* Regression: wildcard GETZ,STOP,0 never interrupts an active legacy GETS stream */
        g_send_fail = 1;
        clear_out();
        {
            const char *gets4 = "+XREC:GETS,0,4140,640,REC_Z001.wav\r";
            const char *stop0 = "+XREC:GETZ,STOP,0\r";
            assert(xrec_on_rx(&g_x, (const uint8_t *)gets4, (uint16_t)strlen(gets4)) == (uint16_t)strlen(gets4));
            assert(g_x.gets_active == 1u && g_x.gets_z_mode == 0u && g_x.gets_staged == 1u);
            assert(xrec_on_rx(&g_x, (const uint8_t *)stop0, (uint16_t)strlen(stop0)) == (uint16_t)strlen(stop0));
        }
        assert(strncmp(g_out, "+XREC:OK,GETZ,STOP,0\r\n", 22u) == 0);
        assert(g_x.gets_active == 1u && g_x.gets_z_mode == 0u && g_x.gets_staged == 1u);
        clear_out();
        xrec_poll(&g_x);
        assert(g_out_len >= 12u && memcmp(g_out, "XREC", 4u) == 0);
        assert(!g_x.gets_active);

        /* DEL invalidates F3 cache so next GETZ gets ERR,NOENT */
        assert(strcmp(cmd("+XREC:DEL,REC_Z001.wav"), "+XREC:OK,DEL\r\n") == 0);
        assert(strcmp(cmd("+XREC:GETZ,5,0,4140,1024,REC_Z001.wav"), "+XREC:ERR,NOENT\r\n") == 0);
        printf("xrec GETZ / XREZ / F3 cache tests: OK\n");
    }

    /* final LS: recordings + sidecars, no temps */
    {
        const char *l = ls();
        assert(strstr(l, ".xrec") == NULL && strstr(l, "REC_0001.wav") != NULL &&
               strstr(l, "+XREC:F,64,REC_0002.cwx\r\n") != NULL && strstr(l, "+XREC:F,100,REC_0003.cwx\r\n") != NULL);
    }
    expect_file("/record/REC_0001.wav", c, 300u);

    /* 12. /record-ns, /audiobooks, /music, /cassini strict +XREC /record-only isolation */
    {
        static const uint8_t ext_wav[64] = { 'R','I','F','F', 56,0,0,0, 'W','A','V','E', 0x5Au };
        static const uint8_t ext_cwx[16] = { 'C','W','X','1', 1, 2, 3, 4 };
        exfat_writer_t w;
        assert(exfat_mkdir(&g_vol, "/record-ns") == 0);
        assert(exfat_create_file(&g_vol, "/record-ns", "EXT_CLIP.wav", &w) == 0);
        assert(exfat_write(&w, ext_wav, sizeof(ext_wav)) == 0);
        assert(exfat_close_file(&w) == 0);
        assert(exfat_create_file(&g_vol, "/record-ns", "EXT_CLIP.cwx", &w) == 0);
        assert(exfat_write(&w, ext_cwx, sizeof(ext_cwx)) == 0);
        assert(exfat_close_file(&w) == 0);

        assert(exfat_mkdir(&g_vol, "/audiobooks") == 0);
        assert(exfat_create_file(&g_vol, "/audiobooks", "Stevenson", &w) == 0);
        {
            uint32_t lba = w.dir_lba;
            uint8_t slot = w.dir_slot, ents = w.total_ents;
            uint8_t zeros[512];
            memset(zeros, 0, sizeof(zeros));
            for (uint32_t wr = 0u; wr < g_vol.cluster_size; ) {
                uint32_t ch = g_vol.cluster_size - wr;
                if (ch > sizeof(zeros)) ch = sizeof(zeros);
                assert(exfat_write(&w, zeros, ch) == 0);
                wr += ch;
            }
            assert(exfat_close_file(&w) == 0);
            uint8_t sec[512];
            assert(g_vol.dev->read_sectors(g_vol.dev->ctx, lba, 1u, sec) == 0);
            uint8_t *dst = &sec[(uint32_t)slot * 32u];
            dst[4] = 0x10u; dst[5] = 0x00u;
            uint16_t sum = 0u;
            for (uint32_t i = 0u; i < (uint32_t)ents * 32u; i++) {
                if (i == 2u || i == 3u) continue;
                sum = (uint16_t)(((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + (uint16_t)dst[i]);
            }
            dst[2] = (uint8_t)(sum & 0xFFu);
            dst[3] = (uint8_t)(sum >> 8);
            assert(g_vol.dev->write_sectors(g_vol.dev->ctx, lba, 1u, sec) == 0);
        }
        assert(exfat_create_file(&g_vol, "/audiobooks/Stevenson", "CH01.wav", &w) == 0);
        assert(exfat_write(&w, ext_wav, sizeof(ext_wav)) == 0);
        assert(exfat_close_file(&w) == 0);

        assert(exfat_mkdir(&g_vol, "/music") == 0);
        assert(exfat_create_file(&g_vol, "/music", "SONG01.wav", &w) == 0);
        assert(exfat_write(&w, ext_wav, sizeof(ext_wav)) == 0);
        assert(exfat_close_file(&w) == 0);

        assert(exfat_mkdir(&g_vol, "/cassini") == 0);
        assert(exfat_create_file(&g_vol, "/cassini", "CAS_TRAP.wav", &w) == 0);
        assert(exfat_write(&w, ext_wav, sizeof(ext_wav)) == 0);
        assert(exfat_close_file(&w) == 0);

        const char *l = ls();
        assert(strstr(l, "EXT_CLIP") == NULL);
        assert(strstr(l, "CH01.wav") == NULL);
        assert(strstr(l, "SONG01.wav") == NULL);
        assert(strstr(l, "CAS_TRAP.wav") == NULL);

        const char *lt = cmd("+XREC:LS,T");
        assert(strstr(lt, "+XREC:END\r\n") != NULL && strstr(lt, "EXT_CLIP") == NULL);

        assert(strcmp(cmd("+XREC:GET,0,64,EXT_CLIP.wav"), "+XREC:ERR,NOENT\r\n") == 0);
        assert(strcmp(cmd("+XREC:GETS,0,64,64,EXT_CLIP.wav"), "+XREC:ERR,NOENT\r\n") == 0);
        assert(strcmp(cmd("+XREC:GETZ,9,0,64,64,EXT_CLIP.wav"), "+XREC:ERR,NOENT\r\n") == 0);
        assert(strcmp(cmd("+XREC:DEL,EXT_CLIP.wav"), "+XREC:ERR,DEL\r\n") == 0);
        assert(strcmp(put(0u, "REC,EXT_CLIP.cwx", ext_cwx, 8u), "+XREC:ERR,NOENT\r\n") == 0);

        expect_file("/record-ns/EXT_CLIP.wav", ext_wav, sizeof(ext_wav));
        expect_file("/record-ns/EXT_CLIP.cwx", ext_cwx, sizeof(ext_cwx));
        printf("xrec /record-ns & library isolation tests: OK\n");
    }

    /* 12. F-07: surrogate lossy entry ("__.wav") in /record cannot be deleted or overwritten via __.wav alias */
    {
        static const uint8_t lw[32] = "WAVDATA";
        static const uint8_t lc[16] = "CWXDATA";
        exfat_entry_t rec_dir;
        assert(exfat_find_path(&g_vol, "/record", &rec_dir) == 0 && rec_dir.is_dir);
        exfat_writer_t w;
        assert(exfat_create_file(&g_vol, "/record", "LOSSY_T.wav", &w) == 0);
        assert(exfat_write(&w, lw, sizeof(lw)) == 0);
        uint32_t lba = w.dir_lba;
        uint8_t  slot = w.dir_slot, ents = w.total_ents;
        assert(exfat_close_file(&w) == 0);
        /* Replace filename slot's UTF-16LE chars with { 0xD83D, 0xDCD6, '.', 'w', 'a', 'v' } (renders "__.wav") */
        uint8_t sec[512];
        assert(g_vol.dev->read_sectors(g_vol.dev->ctx, lba, 1u, sec) == 0);
        uint8_t *p = &sec[(uint32_t)slot * 32u];
        uint8_t *se = p + 32u;
        uint8_t *ne = p + 64u;
        assert(slot <= 13u && ents == 3u);
        assert(p[0] == 0x85u && se[0] == 0xC0u && ne[0] == 0xC1u);
        se[3] = 6u; /* NameLength = 6 UTF-16 chars */
        static const uint16_t u16[6] = { 0xD83Du, 0xDCD6u, '.', 'w', 'a', 'v' };
        memset(ne + 2u, 0, 30u);
        for (uint32_t i = 0u; i < 6u; i++) {
            ne[2u + i * 2u] = (uint8_t)(u16[i] & 0xFFu);
            ne[3u + i * 2u] = (uint8_t)(u16[i] >> 8);
        }
        uint16_t nh = 0u;
        for (uint32_t i = 0u; i < 6u; i++) {
            uint16_t ch = u16[i];
            if (ch >= 'a' && ch <= 'z') ch = (uint16_t)(ch - ('a' - 'A'));
            uint8_t lo = (uint8_t)(ch & 0xFFu);
            uint8_t hi = (uint8_t)(ch >> 8);
            nh = (uint16_t)(((nh & 1u) ? 0x8000u : 0u) + (nh >> 1) + (uint16_t)lo);
            nh = (uint16_t)(((nh & 1u) ? 0x8000u : 0u) + (nh >> 1) + (uint16_t)hi);
        }
        se[4] = (uint8_t)(nh & 0xFFu);
        se[5] = (uint8_t)(nh >> 8);
        uint16_t sum = 0u;
        for (uint32_t i = 0u; i < (uint32_t)ents * 32u; i++) {
            if (i == 2u || i == 3u) continue;
            sum = (uint16_t)(((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + (uint16_t)p[i]);
        }
        p[2] = (uint8_t)(sum & 0xFFu);
        p[3] = (uint8_t)(sum >> 8);
        assert(g_vol.dev->write_sectors(g_vol.dev->ctx, lba, 1u, sec) == 0);

        assert(strstr(ls(), "__.wav") == NULL);
        assert(strstr(cmd("+XREC:LS,T"), "__.wav") == NULL);
        assert(strcmp(cmd("+XREC:DEL,__.wav"), "+XREC:ERR,DEL\r\n") == 0);
        assert(strcmp(put(0u, "REC,__.cwx", lc, 8u), "+XREC:ERR,NOENT\r\n") == 0);
        /* While recording, GETS __.wav must NOT match preceding lossy 📖.wav; once literal __.wav is created,
         * GETS __.wav must fetch the literal file (never the preceding lossy 📖.wav). */
        g_rec_ch = 1u;
        clear_out();
        rx_str("+XREC:GETS,0,32,32,__.wav\r");
        while (g_x.gets_lookup || g_x.gets_active) { g_now_us += 2000000u; xrec_poll(&g_x); }
        assert(strcmp(g_out, "+XREC:ERR,NOENT\r\n") == 0);
        g_rec_ch = 0u;
        exfat_writer_t wl;
        assert(exfat_create_file(&g_vol, "/record", "__.wav", &wl) == 0);
        static const char lit[] = "LITERAL_DATA";
        assert(exfat_write(&wl, (const uint8_t *)lit, 12u) == 0);
        assert(exfat_close_file(&wl) == 0);
        {
            const char *r = ls();
            const char *first = strstr(r, "__.wav");
            assert(first != NULL && strstr(first + 6, "__.wav") == NULL);
            assert(strstr(r, "+XREC:F,12,__.wav\r\n") != NULL);
            assert(strstr(r, "+XREC:F,32,__.wav") == NULL);
        }
        g_rec_ch = 1u;
        clear_out();
        rx_str("+XREC:GETS,0,12,12,__.wav\r");
        while (g_x.gets_lookup || g_x.gets_active) { g_now_us += 2000000u; xrec_poll(&g_x); }
        g_rec_ch = 0u;
        uint32_t next_lit = 0u;
        assert(frames_payload(&next_lit) == 12u);
        assert(g_out_len >= 24u && memcmp(&g_out[12], lit, 12u) == 0);
        assert(exfat_delete_file(&g_vol, "/record", "__.wav") == 0);
        g_rec_ch = 1u;
        clear_out();
        rx_str("+XREC:GETS,0,32,32,__.wav\r");
        while (g_x.gets_lookup || g_x.gets_active) { g_now_us += 2000000u; xrec_poll(&g_x); }
        assert(strcmp(g_out, "+XREC:ERR,NOENT\r\n") == 0);
        g_rec_ch = 0u;
        printf("xrec F-07 lossy name DEL/PUT guard tests: OK\n");
    }

    /* 13. Iteration 9 Finding 4: partial exfat_delete_file() (dir_lba cleared, free_file_clusters fails)
     * must still fire on_fs_change() and invalidate file_cache so stale entries are never served. */
    {
        assert(fseek(fp, 0L, SEEK_END) == 0);
        long img_sz = ftell(fp);
        assert(img_sz > 0);
        uint8_t *img_snap = (uint8_t *)malloc((size_t)img_sz);
        assert(img_snap != NULL);
        assert(fseek(fp, 0L, SEEK_SET) == 0);
        assert(fread(img_snap, 1u, (size_t)img_sz, fp) == (size_t)img_sz);

        static const uint8_t pdel_wav[64] = { 'R','I','F','F', 56,0,0,0, 'W','A','V','E', 0x42u };
        static const uint8_t pdel_cwx[16] = { 'C','W','X','1', 1, 2, 3, 4 };
        make_wav("PART_DEL.wav", pdel_wav, sizeof(pdel_wav));
        make_wav("PART_DEL.cwx", pdel_cwx, sizeof(pdel_cwx));
        g_x.ops.on_fs_change = fake_on_fs_change;
        clear_out();
        rx_str("+XREC:GETZ,7,0,64,64,PART_DEL.wav\r");
        while (g_x.gets_active || g_x.gets_lookup) { xrec_poll(&g_x); }
        assert(g_x.file_cache.valid == 1u);

        /* Non-existent DEL must NOT increment g_fs_changes */
        uint32_t fsc0 = g_fs_changes;
        assert(strcmp(cmd("+XREC:DEL,NO_SUCH_FILE.wav"), "+XREC:ERR,DEL\r\n") == 0);
        assert(g_fs_changes == fsc0);

        /* Allow write #1 (dir_lba clear) then fail write #2 (free_file_clusters bitmap flush);
         * sidecar PART_DEL.cwx is still cleaned up so a future PART_DEL.wav cannot inherit it. */
        g_fail_write_after = 1;
        g_fail_write_n     = 1;
        assert(strcmp(cmd("+XREC:DEL,PART_DEL.wav"), "+XREC:ERR,DEL\r\n") == 0);
        g_fail_write_after = -1;
        g_fail_write_n     = 1;
        assert(g_fs_changes == fsc0 + 1u);
        assert(g_x.file_cache.valid == 0u);
        assert(!exists("/record/PART_DEL.cwx"));
        assert(strcmp(cmd("+XREC:GETZ,8,0,64,64,PART_DEL.wav"), "+XREC:ERR,NOENT\r\n") == 0);

        /* Restore clean image so fsck.exfat -n validates the persisted image cleanly */
        assert(fseek(fp, 0L, SEEK_SET) == 0);
        assert(fwrite(img_snap, 1u, (size_t)img_sz, fp) == (size_t)img_sz);
        assert(fflush(fp) == 0);
        free(img_snap);
        printf("xrec partial DEL fs_change + cache invalidation test: OK\n");
    }

    /* 14. Phone compressed-companion workflow: PUT REC,<stem>.mp3 + DEL <stem>.wav keeps <stem>.cwx */
    {
        assert(strstr(cmd("+XREC:PING"), ",mp3=1") != NULL);
        assert(strcmp(put(0u, "REC,NO_ORIG.mp3", g_test_mp3_16k_mono, 256u), "+XREC:ERR,NOENT\r\n") == 0);

        const uint32_t orig_ts = 0x5A894321u;
        exfat_set_timestamp(&g_vol, orig_ts);
        uint8_t orig_wav[128];
        fill(orig_wav, sizeof(orig_wav), 0x4Du);
        make_wav("REC_COMP.wav", orig_wav, sizeof(orig_wav));
        exfat_set_timestamp(&g_vol, 0x5D738420u); /* advance clock so we prove .mp3 inherits orig_ts! */

        exfat_entry_t wav_before;
        assert(exfat_find_path(&g_vol, "/record/REC_COMP.wav", &wav_before) == 0);
        assert(wav_before.modified_timestamp == orig_ts);

        uint8_t cwx_ok[64];
        memset(cwx_ok, 0, sizeof(cwx_ok));
        memcpy(cwx_ok, "CWX1", 4u);
        cwx_ok[4]  = 1u;
        cwx_ok[16] = 64u;
        cwx_ok[20] = 64u;
        cwx_ok[28] = 64u;
        expect_put_ok(0u, "REC,REC_COMP.cwx", cwx_ok, sizeof(cwx_ok));
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,64\r\n") == 0);

        /* Non-MP3 payload uploaded to .mp3 must be rejected with ERR,FMT */
        uint8_t bad_mp3[64];
        memset(bad_mp3, 0x33u, sizeof(bad_mp3));
        expect_put_ok(0u, "REC,REC_COMP.mp3", bad_mp3, sizeof(bad_mp3));
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,FMT\r\n") == 0);
        assert(!exists("/record/REC_COMP.mp3") && !exists("/record/.xrec_rec.tmp"));

        /* 24-byte fake ID3v2 header with no MPEG frames must ALSO be rejected by mp3_probe_stream (ERR,FMT) */
        uint8_t fake_id3[24] = { 'I', 'D', '3', 4u, 0u, 0u, 0u, 0u, 0u, 14u };
        expect_put_ok(0u, "REC,REC_COMP.mp3", fake_id3, sizeof(fake_id3));
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,FMT\r\n") == 0);
        assert(!exists("/record/REC_COMP.mp3") && !exists("/record/.xrec_rec.tmp"));

        /* Truncated 32-byte partial MPEG frame (144 B declared in header) must ALSO be rejected (ERR,FMT) */
        expect_put_ok(0u, "REC,REC_COMP.mp3", g_test_mp3_16k_mono, 32u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,FMT\r\n") == 0);
        assert(!exists("/record/REC_COMP.mp3") && !exists("/record/.xrec_rec.tmp"));

        /* 72 valid frames (>64-frame probe window!) followed by corruption at frame 73 MUST ALSO fail PUTEND (ERR,FMT) */
        {
            uint8_t long_bad[6u * sizeof(g_test_mp3_16k_mono) + 144u];
            for (uint32_t b = 0u; b < 6u; b++) {
                memcpy(long_bad + b * sizeof(g_test_mp3_16k_mono), g_test_mp3_16k_mono, sizeof(g_test_mp3_16k_mono));
            }
            memset(long_bad + 6u * sizeof(g_test_mp3_16k_mono), 0x55u, 144u);
            uint32_t lb_len = (uint32_t)sizeof(long_bad);
            for (uint32_t off = 0u; off < lb_len; ) {
                uint32_t clen = (lb_len - off > 600u) ? 600u : (lb_len - off);
                expect_put_ok(off, "REC,REC_COMP.mp3", long_bad + off, (uint16_t)clen);
                off += clen;
            }
            assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,FMT\r\n") == 0);
            assert(!exists("/record/REC_COMP.mp3") && !exists("/record/.xrec_rec.tmp"));
        }

        /* Live/checkpointed WAV growth during .cwx upload MUST still succeed at PUTEND */
        {
            expect_put_ok(0u, "REC,REC_COMP.cwx", cwx_ok, sizeof(cwx_ok));
            exfat_entry_t before_grow;
            assert(exfat_find_path(&g_vol, "/record/REC_COMP.wav", &before_grow) == 0);
            assert(exfat_delete_file(&g_vol, "/record", "REC_COMP.wav") == 0);
            uint8_t grown_wav[256];
            fill(grown_wav, sizeof(grown_wav), 0x4Du);
            exfat_set_timestamp(&g_vol, orig_ts);
            make_wav("REC_COMP.wav", grown_wav, sizeof(grown_wav));
            exfat_set_timestamp(&g_vol, 0x5D738420u);
            exfat_entry_t after_grow;
            assert(exfat_find_path(&g_vol, "/record/REC_COMP.wav", &after_grow) == 0);
            if (after_grow.first_cluster == before_grow.first_cluster) {
                assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,64\r\n") == 0);
            } else {
                assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOENT\r\n") == 0);
            }
        }

        /* Long >=40-byte filename DEL of .wav when .mp3 exists MUST preserve .cwx sidecar (Codex Pass-2 #3) */
        {
            static const char *const placeholders[3] = {
                "CJK012345678901.wav", "CJK012345678901.mp3", "CJK012345678901.cwx"
            };
            static const char *const exts[3] = { ".wav", ".mp3", ".cwx" };
            char long_names[3][64];
            for (int fi = 0; fi < 3; fi++) {
                exfat_writer_t lw_w;
                assert(exfat_create_file(&g_vol, "/record", placeholders[fi], &lw_w) == 0);
                if (fi == 0) {
                    assert(exfat_write(&lw_w, orig_wav, sizeof(orig_wav)) == 0);
                } else if (fi == 1) {
                    assert(exfat_write(&lw_w, g_test_mp3_16k_mono, 144u) == 0);
                } else {
                    assert(exfat_write(&lw_w, cwx_ok, sizeof(cwx_ok)) == 0);
                }
                uint32_t lba = lw_w.dir_lba;
                uint8_t slot = lw_w.dir_slot, ents = lw_w.total_ents;
                assert(exfat_close_file(&lw_w) == 0);
                /* 15 x U+4E00 (45 UTF-8 bytes, caseless in exFAT Up-case Table) + 4-byte ext = 49 bytes (>= 40!) */
                assert(ents == 4u && slot <= 12u);
                uint16_t u16[19];
                int up = 0;
                for (int k = 0; k < 15; k++) {
                    u16[k] = 0x4E00u;
                    long_names[fi][up++] = (char)0xE4u;
                    long_names[fi][up++] = (char)0xB8u;
                    long_names[fi][up++] = (char)0x80u;
                }
                for (int k = 0; k < 4; k++) {
                    u16[15 + k] = (uint16_t)(uint8_t)exts[fi][k];
                    long_names[fi][up++] = exts[fi][k];
                }
                long_names[fi][up] = '\0';
                assert(strlen(long_names[fi]) == 49u);

                uint8_t sec[512];
                assert(g_vol.dev->read_sectors(g_vol.dev->ctx, lba, 1u, sec) == 0);
                uint8_t *p = &sec[(uint32_t)slot * 32u];
                uint8_t *se = p + 32u, *ne0 = p + 64u, *ne1 = p + 96u;
                se[3] = 19u;
                memset(ne0 + 2u, 0, 30u);
                memset(ne1 + 2u, 0, 30u);
                for (int k = 0; k < 15; k++) {
                    ne0[2 + k * 2] = (uint8_t)(u16[k] & 0xFFu);
                    ne0[3 + k * 2] = (uint8_t)(u16[k] >> 8);
                }
                for (int k = 0; k < 4; k++) {
                    ne1[2 + k * 2] = (uint8_t)(u16[15 + k] & 0xFFu);
                    ne1[3 + k * 2] = (uint8_t)(u16[15 + k] >> 8);
                }
                uint16_t nh = 0u;
                for (int k = 0; k < 19; k++) {
                    uint16_t ch = u16[k];
                    if (ch >= 'a' && ch <= 'z') ch = (uint16_t)(ch - ('a' - 'A'));
                    nh = (uint16_t)(((nh & 1u) ? 0x8000u : 0u) + (nh >> 1) + (uint16_t)(ch & 0xFFu));
                    nh = (uint16_t)(((nh & 1u) ? 0x8000u : 0u) + (nh >> 1) + (uint16_t)(ch >> 8));
                }
                se[4] = (uint8_t)(nh & 0xFFu);
                se[5] = (uint8_t)(nh >> 8);
                uint16_t sum = 0u;
                for (uint32_t b = 0u; b < (uint32_t)ents * 32u; b++) {
                    if (b == 2u || b == 3u) continue;
                    sum = (uint16_t)(((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + (uint16_t)p[b]);
                }
                p[2] = (uint8_t)(sum & 0xFFu);
                p[3] = (uint8_t)(sum >> 8);
                assert(g_vol.dev->write_sectors(g_vol.dev->ctx, lba, 1u, sec) == 0);
            }

            char del_cmd[96], path_mp3[96], path_cwx[96];
            snprintf(del_cmd, sizeof(del_cmd), "+XREC:DEL,%s", long_names[0]);
            snprintf(path_mp3, sizeof(path_mp3), "/record/%s", long_names[1]);
            snprintf(path_cwx, sizeof(path_cwx), "/record/%s", long_names[2]);
            assert(exists(path_mp3) && exists(path_cwx));
            assert(strcmp(cmd(del_cmd), "+XREC:OK,DEL\r\n") == 0);
            assert(exists(path_mp3) && exists(path_cwx)); /* 49-byte .cwx MUST survive when .mp3 remains! */
            snprintf(del_cmd, sizeof(del_cmd), "+XREC:DEL,%s", long_names[1]);
            assert(strcmp(cmd(del_cmd), "+XREC:OK,DEL\r\n") == 0);
            assert(!exists(path_cwx));
        }

        /* 1) Deleting REC_COMP.wav mid-upload aborts staged .mp3 immediately (PUTEND -> ERR,NOENT) */
        expect_put_ok(0u, "REC,REC_COMP.mp3", g_test_mp3_16k_mono, 600u);
        assert(exists("/record/.xrec_rec.tmp"));
        assert(strcmp(cmd("+XREC:DEL,REC_COMP.wav"), "+XREC:OK,DEL\r\n") == 0);
        assert(!exists("/record/.xrec_rec.tmp") && !exists("/record/REC_COMP.cwx"));
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOENT\r\n") == 0);
        assert(!exists("/record/REC_COMP.mp3"));

        /* 2) Replacing REC_COMP.wav out-of-band with a different size/cluster mid-upload also fails PUTEND (ERR,NOENT) */
        exfat_set_timestamp(&g_vol, orig_ts);
        make_wav("REC_COMP.wav", orig_wav, sizeof(orig_wav));
        exfat_set_timestamp(&g_vol, 0x5D738420u);
        expect_put_ok(0u,    "REC,REC_COMP.mp3", g_test_mp3_16k_mono, 600u);
        expect_put_ok(600u,  "REC,REC_COMP.mp3", g_test_mp3_16k_mono + 600u, 600u);
        expect_put_ok(1200u, "REC,REC_COMP.mp3", g_test_mp3_16k_mono + 1200u, 528u);
        assert(exfat_delete_file(&g_vol, "/record", "REC_COMP.wav") == 0);
        exfat_set_timestamp(&g_vol, orig_ts);
        make_wav("REC_COMP.wav", orig_wav, sizeof(orig_wav) - 16u);
        exfat_set_timestamp(&g_vol, 0x5D738420u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:ERR,NOENT\r\n") == 0);
        assert(!exists("/record/REC_COMP.mp3") && !exists("/record/.xrec_rec.tmp"));

        expect_put_ok(0u, "REC,REC_COMP.cwx", cwx_ok, sizeof(cwx_ok));
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,64\r\n") == 0);

        /* Valid multi-chunk MP3 upload commits atomically and preserves REC_COMP.wav's original DOS timestamp */
        expect_put_ok(0u,    "REC,REC_COMP.mp3", g_test_mp3_16k_mono, 600u);
        expect_put_ok(600u,  "REC,REC_COMP.mp3", g_test_mp3_16k_mono + 600u, 600u);
        expect_put_ok(1200u, "REC,REC_COMP.mp3", g_test_mp3_16k_mono + 1200u, 528u);
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,1728\r\n") == 0);
        expect_file("/record/REC_COMP.mp3", g_test_mp3_16k_mono, (uint32_t)sizeof(g_test_mp3_16k_mono));
        exfat_entry_t mp3_after;
        assert(exfat_find_path(&g_vol, "/record/REC_COMP.mp3", &mp3_after) == 0);
        assert(mp3_after.modified_timestamp == orig_ts);

        /* Deleting lossless REC_COMP.wav runs two-stage prepare (before unlink) + finalize (after unlink),
         * aborting DEL on SDIO/lookup failure and rolling back via finalize if exfat_delete_file fails */
        g_x.ops.on_file_replace_prepare  = fake_on_file_replace_prepare;
        g_x.ops.on_file_replace_finalize = fake_on_file_replace_finalize;
        g_rep_calls     = 0u;
        g_rep_fin_calls = 0u;
        g_vol.fat_cache_valid = 0u;
        g_fail_reads = 1;
        assert(strcmp(cmd("+XREC:DEL,REC_COMP.wav"), "+XREC:ERR,SDIO\r\n") == 0);
        g_fail_reads = 0;
        assert(g_rep_calls == 0u && g_rep_fin_calls == 0u && exists("/record/REC_COMP.wav"));

        g_rep_fail  = 1;
        assert(strcmp(cmd("+XREC:DEL,REC_COMP.wav"), "+XREC:ERR,SDIO\r\n") == 0);
        assert(g_rep_calls == 1u && g_rep_fin_calls == 0u && exists("/record/REC_COMP.wav"));
        g_rep_fail = 0;

        /* Write failure during exfat_delete_file keeps REC_COMP.wav on disk AND calls finalize so prepare rolls back */
        g_fail_writes = 1;
        assert(strcmp(cmd("+XREC:DEL,REC_COMP.wav"), "+XREC:ERR,DEL\r\n") == 0);
        g_fail_writes = 0;
        assert(g_rep_calls == 2u && g_rep_fin_calls == 1u && g_rep_wav_existed_at_fin == 1);
        assert(exists("/record/REC_COMP.wav"));

        assert(strcmp(cmd("+XREC:DEL,REC_COMP.wav"), "+XREC:OK,DEL\r\n") == 0);
        assert(g_rep_calls == 3u && g_rep_fin_calls == 2u && g_rep_wav_existed_at_fin == 0);
        assert(strcmp(g_rep_old, "REC_COMP.wav") == 0 && g_rep_old_tag == (uint32_t)(sizeof(orig_wav) - 16u));
        assert(strcmp(g_rep_new, "REC_COMP.mp3") == 0 && g_rep_new_tag == 1728u);
        assert(!exists("/record/REC_COMP.wav"));
        assert(exists("/record/REC_COMP.mp3"));
        assert(exists("/record/REC_COMP.cwx"));

        /* Transcript sidecar can still be updated when only REC_COMP.mp3 remains */
        expect_put_ok(0u, "REC,REC_COMP.cwx", cwx_ok, sizeof(cwx_ok));
        assert(strcmp(cmd("+XREC:PUTEND"), "+XREC:OK,PUTEND,64\r\n") == 0);

        /* Deleting the last audio file (REC_COMP.mp3) also deletes REC_COMP.cwx */
        assert(strcmp(cmd("+XREC:DEL,REC_COMP.mp3"), "+XREC:OK,DEL\r\n") == 0);
        assert(!exists("/record/REC_COMP.mp3"));
        assert(!exists("/record/REC_COMP.cwx"));
        printf("xrec PUT REC,<stem>.mp3 compressed replacement + sidecar lifecycle tests: OK\n");
    }

    fclose(fp);
    printf("xrec PUT REC (transcript sidecar) tests: OK\n");
    return 0;
}
