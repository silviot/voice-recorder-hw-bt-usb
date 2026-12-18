/* Scenario S (docs/BT_A2DP_DESIGN.md §8.2): the headphones session (bt_port/bt_hp_bluedroid.c) end to end over the real
 * Bluedroid stack, bt_ctrl with the headphones rows forwarded (test_bt_host_hp) and tests/fake_rom.c, against a fake
 * headset written here: L2CAP acceptor, SDP server (A2DP sink + AVRCP CT/TG records), AVDTP acceptor (SBC sink SEP,
 * configurable rates and max bitpool, delay report), a media receiver that checks RTP / SBC framing, decodes the SBC
 * with the vendored decoder and measures the pacing, and a minimal AVCTP/AVRCP peer (passthrough keys, absolute
 * volume capability, registration, CHANGED, SetAbsoluteVolume).
 *
 *   S1  start -> READY: GAP/AVRCP/A2DP config, both SEPs registered, scan off; teardown back to the baseline
 *   S2  discovery: headset + phone + speaker found, CoD audio filter, the headset's name
 *   S3  pick the headset with the pairing window: discovery off, 0405 as master, Just Works accepted through patch
 *       0036 (window + gate), bond in bt_hp_bonds.bin, SDP, AVDTP discover/caps/set config/open -> CONNECTED; 48 kHz
 *       chosen (SEID 0), bitpool <= HP_MAX_BITPOOL (53); delay report reaches the pacer
 *   S4  stream a 1 kHz tone (16 kHz mono through hp_sink, resampled x3) for 4 s: RTP sequence and timestamps
 *       contiguous, frames per packet = fpp, packets <= MTU, decoded tone at 1 kHz, rate within 10 % of real time
 *   S5  remote SUSPEND (player pause event), demand START resumes; media again
 *   S6  AVRCP: headset opens AVCTP, PLAY / PAUSE / FORWARD presses -> player keys; absolute volume: capability,
 *       registration, INTERIM, CHANGED -> bt_vol and re-registration, SetAbsoluteVolume from vol31
 *   S7  headset drops the link: LINK_LOST, reconnect at once with the stored key (no new pairing) -> OPEN
 *   S8  credit stall: the headset stops acknowledging while STARTED -> STALLED event, ACL closed through BTA,
 *       reconnect
 *   S9  headset forgets the key: a reconnect needs pairing, the window is closed -> Just Works refused (0036)
 *   S9b headset holds another key (SD card swap): Authentication Failure 0x05 on two reconnects -> PAIR_AGAIN, no
 *       further page (patch 0051 reports the refused stored key); 260 play presses after that all say PAIR_AGAIN
 *       (the refusal count saturates instead of wrapping)
 *   S10 teardown while STARTED with a frozen headset: < 2 s, no hard path; a second full start/READY/stop works
 *   S11 (STEP10 C3) the Just Works hook reads the RNG latch live (pool ran dry since the last poll: refused);
 *       (A3, patch 0042) a headset bonded with numeric comparison (MITM key) is re-paired by a keyless NoIO peer with its
 *       address inside an open window: Just Works refused before a key exists, the failed pairing keeps the stored
 *       bond, and the real headset reconnects with its MITM key after a restart
 * Review fixes (each check fails without its fix):
 *   S1  a headphones stop never writes phone mode's bt_bonds.bin; the M2.3 gate is never evaluated inside the
 *       session lock (a critical section on target)
 *   S5b a local SUSPEND (REC switch, idle) is not counted or reported as a remote suspend
 *   S5c START rejected twice: the retry waits BT_HP_START_RETRY_MS, START_FAILED; a later play press starts again
 *   S5f as S5e with the SUSPEND's acknowledgement lost: its SUSPENDED state, after the 5 s wait for the ack, is still
 *       ours while the player waits (no REMOTE_SUSPEND) and the demand STARTs the stream once
 *   S6  PLAY is the player's PLAY key, PAUSE and STOP its PAUSE key (a wear sensor's PAUSE never toggles: field log
 *       2026-12-03); VOL passthrough is one player key (bt_vol changes only through the player); S6b keys and player
 *       events from before a file are dropped by bt_hp_player_begin(); S6c the headset learns our playback status
 *       (patch 0052): GetCapabilities lists PLAY_STATUS_CHANGE, RegisterNotification gets an INTERIM with the player's
 *       state, a change its one CHANGED (none before the next registration), GetPlayStatus answers the state; the
 *       re-registration that repeats the state just sent logs nothing; S6d once registered, PLAY is the RESUME key
 *       (playing it does not pause)
 *   S8b credit stall without a Disconnection Complete: the escalation restarts headphones mode, which reconnects
 *   S10 (A6) the frozen stop with BTU_TASK's BT_HDR-sized allocations failing still confirms the A2DP deinit (0039's
 *       local close is allocation-free, patch 0043); with AVCTP up, the frozen teardowns leave no AVDTP/AVCTP blocks
 *   S10a (C13) late CONNECTED / DISCONNECTED / AUDIO_CFG of another device leave the stream's transmitter alone
 *   S10d (A6) a failed profile teardown (job rc 5) ends FAULTED (the screen's "BT fault"), the next start refused
 *   S12 (silicon 2026-11-25 bond loss) a bond file whose bonds a session cannot take over (bt_store_load rejects it,
 *       or Bluedroid's config parse fails: patch 0045) is never replaced by the empty config btc_config_init() saves
 *       at every start; the next clean start loads the bond again
 *   S12e/f (review) a good two-bond file this start could not read (SD error) or use (0045 parse out of memory) is
 *       not replaced by a deliberate pairing (the hold of a transient failure stays); the next start loads both bonds
 *   G   (test_bt_host, rows refused) scan and connect fail at once with BT_HP_MSG_UNSUPPORTED, no reconnect
 * Not covered here (listed in docs/BT_A2DP_HP_SESSION.md): 44.1 kHz-only peers (SEID 1 fallback), page-scan / LM
 * state variants, AVRCP FF/REW scrub, the player integration (test_player BT=1 variant), soak runs.
 * SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "openfw.h"
#include "hp_tx.h"   /* HP_MAX_BITPOOL */
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "bt_ctrl.h"
#include "bt_hp.h"
#include "bt_store.h"
#include "fake_rom.h"
#include "host_env.h"
#include "host_xrec.h"
#include "hp_sink.h"
#include "hp_tx.h"
#include "hp_tx_bd.h"
#include "oi_codec_sbc.h"

int bth_headphones_scenario(const char *img_path);
int bth_headphones_gated(const char *img_path);

static int s_fail, s_checks;
#define SCHECK(cond, ...)                                                                                             \
    do {                                                                                                              \
        s_checks++;                                                                                                   \
        if (!(cond)) {                                                                                                \
            s_fail++;                                                                                                 \
            bth_log("FAIL %s:%d: ", __FILE__, __LINE__);                                                              \
            bth_log(__VA_ARGS__);                                                                                     \
            bth_log("\n");                                                                                            \
        }                                                                                                             \
    } while (0)

static uint32_t peer_poll(void);
#define WAIT(cond, ms)                                                                                                \
    ({                                                                                                                \
        int ok_ = 0;                                                                                                  \
        for (uint32_t t_ = 0u; t_ < (uint32_t)(ms); t_++) {                                                           \
            peer_poll();                                                                                              \
            if (cond) {                                                                                               \
                ok_ = 1;                                                                                              \
                break;                                                                                                \
            }                                                                                                         \
            vTaskDelay(1);                                                                                            \
        }                                                                                                             \
        ok_;                                                                                                          \
    })

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint16_t rdbe16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rdbe32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

/* ============================================ the headset's address book ====================================== */
static const uint8_t k_hp_wire[6] = { 0xC1, 0xC2, 0xC3, 0x1B, 0x00, 0x88 };     /* 88:00:1B:C3:C2:C1 */
static const uint8_t k_ph_wire[6] = { 0x61, 0x62, 0x63, 0x64, 0x65, 0x66 };
static const uint8_t k_sp_wire[6] = { 0x71, 0x72, 0x73, 0x74, 0x75, 0x76 };
static const uint8_t k_hp2_wire[6] = { 0xD1, 0xD2, 0xD3, 0x1B, 0x00, 0x88 };    /* S11: a headset with a display */
static uint8_t s_hp_bda[6], s_hp2_bda[6];

/* ============================================ platform seam for bt_hp (host) ================================== */
#define CFG_FILE "bt_hp_cfg.bin"
static uint8_t s_cfg_blob[160];
static uint32_t s_cfg_len, s_cfg_saves;
static volatile int s_cfg_fail_once;
static volatile void *s_att_tx, *s_att_sink;
static const void *volatile s_att_link;

int bt_hp_plat_cfg_load(uint8_t *buf, uint32_t cap, uint32_t *len)
{
    if (s_cfg_len == 0u || s_cfg_len > cap) {
        return -1;
    }
    memcpy(buf, s_cfg_blob, s_cfg_len);
    *len = s_cfg_len;
    return 0;
}

int bt_hp_plat_cfg_save(const uint8_t *buf, uint32_t len)
{
    if (s_cfg_fail_once) {
        s_cfg_fail_once = 0;
        return -1;
    }
    if (len > sizeof(s_cfg_blob)) {
        return -1;
    }
    memcpy(s_cfg_blob, buf, len);
    s_cfg_len = len;
    s_cfg_saves++;
    return 0;
}

void bt_hp_plat_attach_sink(void *tx, void *sink, const void *link, int ring_is_dac_buf)
{
    (void)ring_is_dac_buf;
    s_att_tx = tx;
    s_att_sink = sink;
    s_att_link = link;
}

int16_t *bt_hp_plat_borrow_dac_buf(uint32_t *bytes)
{
    (void)bytes;
    return NULL;
}

/* ============================================ the fake app task (player) ====================================== */
typedef struct {
    int (*stream_ready)(void);
    void (*request_start)(void);
} link_t;

static volatile int s_feed;            /* the "player" writes a 1 kHz tone, 16 kHz mono. 1: it also demands the stream
                                          on every pass (a play press); 2: only with frames written, as aout_write() */
static volatile uint32_t s_fed, s_keys[8], s_pev;
static uint32_t s_phase;
static volatile uint32_t s_vol31_req = 0xFFu;
static volatile int s_hold;            /* the "player" is not running: keys and events stay queued (S6b) */

static void app_hook(void)
{
    bt_hp_poll();
    int k;
    while (!s_hold && (k = bt_hp_take_key()) != BT_HP_KEY_NONE) {
        if (k >= 0 && k < 8) {
            s_keys[k]++;
        }
    }
    if (!s_hold) {
        s_pev |= bt_hp_take_player_events();
    }
    if (s_vol31_req != 0xFFu) {
        bt_hp_set_vol31((uint8_t)s_vol31_req);
        s_vol31_req = 0xFFu;
    }
    hp_sink_t *sk = (hp_sink_t *)s_att_sink;
    const link_t *l = (const link_t *)s_att_link;
    if (!s_feed || sk == NULL || l == NULL || !l->stream_ready()) {
        return;
    }
    int16_t buf[256];
    uint32_t wrote = 0u;
    for (int round = 0; round < 8; round++) {
        uint32_t fr = hp_sink_free(sk);
        if (fr < 256u) {
            break;
        }
        for (int i = 0; i < 256; i++) {
            buf[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 1000.0 * (double)(s_phase + (uint32_t)i) / 16000.0));
        }
        uint32_t w = hp_sink_write(sk, buf, 256u, 1u);
        s_phase += w;
        s_fed += w;
        wrote += w;
        if (w == 0u) {
            break;
        }
    }
    if (s_feed == 1 || wrote != 0u) {
        l->request_start();            /* demand start; mode 2: only when the ring took frames, as aout_write does */
    }
}

static int fn_start(uint32_t a) { (void)a; return bt_hp_start(bthx_card(), 1); }
static int fn_stop(uint32_t a) { (void)a; return bt_hp_stop(); }
static int fn_scan(uint32_t a) { return bt_hp_scan((uint8_t)a); }
static int fn_pair_hp(uint32_t a) { return bt_hp_connect_addr(s_hp_bda, (int)a); }
static int fn_suspend(uint32_t a) { (void)a; bt_hp_suspend(); return 0; }
/* One player loop pass: bt_hp_poll() sends a SUSPEND (the idle one; here bt_hp_suspend's), then the player asks for
 * audio (unpause: aout_set_mute(0), or a write that took frames) before the SUSPEND has completed. */
static int fn_suspend_then_demand(uint32_t a)
{
    (void)a;
    const link_t *l = (const link_t *)s_att_link;
    if (l == NULL) {
        return -1;
    }
    bt_hp_suspend();
    l->request_start();
    return 0;
}
/* The player mutes and flushes before a recovery pause. Test a Play in
 * the very same app pass too, before any acknowledgement can arrive. */
static int fn_recover_pause(uint32_t action)
{
    hp_sink_t *sk = (hp_sink_t *)s_att_sink;
    const link_t *l = (const link_t *)s_att_link;
    if (!sk || !l) return -1;
    if (action != 2u) {
        hp_sink_set_mute(sk, 1);
        hp_tx_request_flush(hp_tx_bd());
        bt_hp_pause_stream();
        if (!HP_LD(&sk->pause_pending)) return -1;
    }
    if (action) {
        hp_sink_set_mute(sk, 0);
        l->request_start();
        s_feed = 2;
    }
    return 0;
}
static int fn_forget(uint32_t a) { (void)a; return bt_hp_forget(); }
/* the remembered headset's key removed without Forget (what a Forget that left the name behind did) */
static int fn_remove_last_bond(uint32_t a)
{
    (void)a;
    bt_hp_ui_t u;
    bt_hp_get_ui(&u);
    return u.has_last && esp_bt_gap_remove_bond_device(u.last) == ESP_OK ? 0 : -1;
}
static int fn_connect_last_nopair(uint32_t a)
{
    (void)a;
    bt_hp_ui_t u;
    bt_hp_get_ui(&u);
    return u.has_last ? bt_hp_connect_addr(u.last, 0) : -1;
}
static int fn_set_out(uint32_t a) { bt_hp_set_out_mode((uint8_t)a); return (int)bt_hp_out_mode(); }
static int fn_pair_hp2(uint32_t a) { return bt_hp_connect_addr(s_hp2_bda, (int)a); }
static int fn_disconnect(uint32_t a) { (void)a; return bt_hp_disconnect(); }
/* STEP10 C3: in one app-task step (no poll in between), the ROM RNG pool runs dry (a nonce drawn from the legacy
 * generator) and then the Just Works hook decides, still with the gate_ok of the poll before */
static int fn_jw_after_starve(uint32_t a)
{
    (void)a;
    bthx_rng_starve();
    return openfw_just_works_allowed(s_hp2_bda);
}
static int fn_player_begin(uint32_t a) { (void)a; bt_hp_player_begin(); return 0; }
static int fn_play_state(uint32_t a) { bt_hp_set_play_state((uint8_t)a); return 0; }
static int fn_fmt(uint32_t a)
{
    hp_sink_t *sk = (hp_sink_t *)s_att_sink;
    if (sk == NULL) {
        return -1;
    }
    hp_sink_set_format(sk, a, 1u);
    hp_sink_set_mute(sk, 0);
    hp_sink_set_gain_q15(sk, 32768u);
    return 0;
}

static bt_hp_ui_t UI(void);
static bool found_named(const uint8_t bda[6])
{
    bt_hp_ui_t u = UI();
    for (int i = 0; i < u.n_found; i++) {
        if (memcmp(u.found[i].bda, bda, 6) == 0) {
            return u.found[i].name[0] != '\0';
        }
    }
    return false;
}

static bt_hp_ui_t UI(void)
{
    bt_hp_ui_t u;
    bt_hp_get_ui(&u);   /* read-only snapshot of app-task state; racy by a few fields at worst */
    return u;
}

/* ============================================ the fake headset: L2CAP ========================================== */
#define CID_SDP   0x0040u
#define CID_SIG   0x0041u
#define CID_MEDIA 0x0042u
#define CID_AVCT  0x0043u
#define PEER_MTU  895u
static uint16_t media_mtu = PEER_MTU;

typedef struct {
    uint16_t lcid, rcid, psm;
    uint8_t  open, cfg_in, cfg_out;
} ch_t;

static struct {
    uint8_t asm_buf[2048];
    uint32_t asm_len;
    uint8_t sig_id;
    ch_t sdp, sig, media, avct;
    uint8_t frozen;                /* answers nothing (S10) */
    uint8_t refuse_avdtp;          /* L2CAP connections to AVDTP refused: the A2DP connect fails after pairing (S13c) */
    /* SDP */
    uint32_t sdp_reqs, sdp_a2dp, sdp_avrc;
    /* AVDTP */
    uint8_t  caps_freq;            /* SBC freq bits the sink advertises */
    uint8_t  caps_max_bp;
    uint32_t avdt_cmds[16];
    uint8_t  cfg_cie[4];
    uint8_t  int_seid, acp_seid_cfg;
    uint8_t  streaming;
    uint8_t  tl;
    uint32_t avdt_rejects;
    uint8_t  reject_start;         /* START commands to reject (BAD_STATE) before accepting again (S5c) */
    uint8_t  already_suspended;    /* SUSPEND collision, the peer is already paused */
    uint32_t n_start;
    uint32_t start_ms[4];          /* when the first STARTs arrived */
    /* media */
    uint32_t pkts, frames, bytes, bad, seq_err, ts_err, fpp_err, len_err, hdr_err;
    uint16_t last_seq;
    uint32_t last_ts, last_nf;
    uint8_t  have_last;
    uint32_t max_pkt;
    uint64_t first_us, last_us;
    int16_t *pcm;
    size_t   pcm_n, pcm_cap;
    uint32_t dec_err;
    /* AVCTP */
    uint32_t avct_rx, getcaps, regs, setvol, setvol_last, psth_acks;
    uint8_t  avct_tl;
    /* our TG's vendor responses to the headset's CT commands (S6c): count, last ctype / PDU / parameters */
    uint32_t tg_rsp;
    uint8_t  tg_ctype, tg_pdu, tg_prm[16];
    uint16_t tg_plen;
    uint8_t  reg_tl;
    uint8_t  reg_pending;
} H;

static uint64_t now_us(void) { return (uint64_t)bt_xrec_plat_now_ms() * 1000u; }

/* WAIT() counts loop passes (each at least one tick, more under load), so WAIT(0, ms) can last well over ms. Where a
 * step must stay inside a session timer, wait on the session's own clock: until cond, at most ms. */
#define WAIT_CLOCK(cond, ms)                                                                                          \
    ({                                                                                                                \
        int ok_ = 0;                                                                                                  \
        uint32_t t0_ = bt_xrec_plat_now_ms();                                                                         \
        for (;;) {                                                                                                    \
            peer_poll();                                                                                              \
            if (cond) {                                                                                               \
                ok_ = 1;                                                                                              \
                break;                                                                                                \
            }                                                                                                         \
            if (bt_xrec_plat_now_ms() - t0_ >= (uint32_t)(ms)) {                                                      \
                break;                                                                                                \
            }                                                                                                         \
            vTaskDelay(1);                                                                                            \
        }                                                                                                             \
        ok_;                                                                                                          \
    })

static int acl_send(const uint8_t *f, uint16_t len)
{
    for (int i = 0; i < 2000; i++) {
        bth_rom_lock();
        int r = fake_peer_send_acl(f, len);
        bool up = fake_peer.connected;
        bth_rom_unlock();
        bth_ctrl_kick();
        if (r == 0) {
            return 0;
        }
        if (!up) {
            return -1;
        }
        vTaskDelay(1);
    }
    SCHECK(0, "headset ACL could not be injected");
    return -1;
}

static void l2_send(uint16_t cid, const uint8_t *p, uint16_t len)
{
    uint8_t f[1100];
    put16(f, len);
    put16(&f[2], cid);
    memcpy(&f[4], p, len);
    (void)acl_send(f, (uint16_t)(len + 4u));
}

static void sig_send(uint8_t code, uint8_t id, const uint8_t *d, uint16_t len)
{
    uint8_t b[64];
    b[0] = code;
    b[1] = id;
    put16(&b[2], len);
    memcpy(&b[4], d, len);
    l2_send(0x0001u, b, (uint16_t)(4u + len));
}

static ch_t *ch_lcid(uint16_t lcid)
{
    if (lcid == CID_SDP) return &H.sdp;
    if (lcid == CID_SIG) return &H.sig;
    if (lcid == CID_MEDIA) return &H.media;
    if (lcid == CID_AVCT) return &H.avct;
    return NULL;
}

static void l2_cfg_req(ch_t *c)
{
    uint8_t d[8];
    put16(d, c->rcid);
    put16(&d[2], 0u);
    d[4] = 0x01u;
    d[5] = 2u;
    put16(&d[6], c == &H.media ? media_mtu : PEER_MTU);
    sig_send(0x04u, ++H.sig_id, d, 8u);
}

/* The headset opens a channel itself (AVCTP, S6). */
static void l2_connect(ch_t *c, uint16_t psm, uint16_t lcid)
{
    memset(c, 0, sizeof(*c));
    c->psm = psm;
    c->lcid = lcid;
    uint8_t d[4];
    put16(d, psm);
    put16(&d[2], lcid);
    sig_send(0x02u, ++H.sig_id, d, 4u);
}

static void sig_in(const uint8_t *p, uint32_t n)
{
    while (n >= 4u) {
        uint8_t code = p[0], id = p[1];
        uint16_t len = rd16(&p[2]);
        const uint8_t *d = &p[4];
        if (4u + len > n) {
            return;
        }
        uint8_t r[16];
        memset(r, 0, sizeof(r));
        ch_t *c = NULL;
        switch (code) {
        case 0x02: {                                     /* Connection Request from the device */
            uint16_t psm = rd16(d), scid = rd16(&d[2]);
            uint16_t lcid = 0u;
            if (psm == 0x0001u) {
                c = &H.sdp;
                lcid = CID_SDP;
            } else if (psm == 0x0019u && !H.refuse_avdtp) {
                c = H.sig.open && H.sig.cfg_in ? &H.media : &H.sig;   /* second AVDTP channel = media (§AVDTP 1.3) */
                lcid = c == &H.media ? CID_MEDIA : CID_SIG;
            } else if (psm == 0x0017u) {
                c = &H.avct;
                lcid = CID_AVCT;
            }
            put16(r, lcid);
            put16(&r[2], scid);
            put16(&r[4], c != NULL ? 0u : 0x0002u);
            sig_send(0x03u, id, r, 8u);
            if (c != NULL) {
                memset(c, 0, sizeof(*c));
                c->lcid = lcid;
                c->rcid = scid;
                c->psm = psm;
                c->open = 1u;
                l2_cfg_req(c);
            }
            break;
        }
        case 0x03:                                       /* Connection Response (our AVCTP) */
            c = ch_lcid(rd16(&d[2]));
            if (c != NULL && rd16(&d[4]) == 0u) {
                c->rcid = rd16(d);
                c->open = 1u;
                l2_cfg_req(c);
            }
            break;
        case 0x04:                                       /* Configuration Request */
            c = ch_lcid(rd16(d));
            put16(r, c != NULL ? c->rcid : 0u);
            sig_send(0x05u, id, r, 6u);
            if (c != NULL) {
                c->cfg_in = 1u;
            }
            break;
        case 0x05:
            c = ch_lcid(rd16(d));
            if (c != NULL) {
                c->cfg_out = 1u;
            }
            break;
        case 0x06:                                       /* Disconnection Request */
            memcpy(r, d, 4u);
            sig_send(0x07u, id, r, 4u);
            c = ch_lcid(rd16(d));
            if (c != NULL) {
                c->open = 0u;
                if (c == &H.media) {
                    H.streaming = 0u;
                }
            }
            break;
        case 0x0A: {                                     /* Information Request */
            uint16_t type = rd16(d);
            put16(r, type);
            uint16_t rl = 4u;
            if (type == 1u) {
                put16(&r[4], 672u);
                rl = 6u;
            } else if (type == 2u) {
                rl = 8u;
            } else if (type == 3u) {
                r[4] = 0x02u;
                rl = 12u;
            } else {
                put16(&r[2], 1u);
            }
            sig_send(0x0Bu, id, r, rl);
            break;
        }
        case 0x08:
            sig_send(0x09u, id, r, 0u);
            break;
        default:
            break;
        }
        p += 4u + len;
        n -= 4u + len;
    }
}

/* ============================================ SDP server ====================================================== */
/* DE helpers: write into b at *o */
static void de_u16(uint8_t *b, uint32_t *o, uint16_t v) { b[(*o)++] = 0x09; b[(*o)++] = (uint8_t)(v >> 8); b[(*o)++] = (uint8_t)v; }
static void de_u32(uint8_t *b, uint32_t *o, uint32_t v)
{
    b[(*o)++] = 0x0A;
    b[(*o)++] = (uint8_t)(v >> 24);
    b[(*o)++] = (uint8_t)(v >> 16);
    b[(*o)++] = (uint8_t)(v >> 8);
    b[(*o)++] = (uint8_t)v;
}
static void de_uuid(uint8_t *b, uint32_t *o, uint16_t v) { b[(*o)++] = 0x19; b[(*o)++] = (uint8_t)(v >> 8); b[(*o)++] = (uint8_t)v; }
static uint32_t de_seq_open(uint8_t *b, uint32_t *o) { b[(*o)++] = 0x35; uint32_t at = (*o)++; return at; }
static void de_seq_close(uint8_t *b, uint32_t *o, uint32_t at) { b[at] = (uint8_t)(*o - at - 1u); }

/* rec 0: A2DP sink, 1: AVRCP controller (the headset's buttons), 2: AVRCP target (category 2: absolute volume) */
static void sdp_record(uint8_t *b, uint32_t *o, int rec)
{
    uint32_t r = de_seq_open(b, o);
    de_u16(b, o, 0x0000u);
    de_u32(b, o, 0x00010001u + (uint32_t)rec);
    de_u16(b, o, 0x0001u);                                   /* ServiceClassIDList */
    uint32_t s = de_seq_open(b, o);
    if (rec == 0) {
        de_uuid(b, o, 0x110Bu);
    } else if (rec == 1) {
        de_uuid(b, o, 0x110Eu);
        de_uuid(b, o, 0x110Fu);
    } else {
        de_uuid(b, o, 0x110Cu);
    }
    de_seq_close(b, o, s);
    de_u16(b, o, 0x0004u);                                   /* ProtocolDescriptorList */
    s = de_seq_open(b, o);
    uint32_t a = de_seq_open(b, o);
    de_uuid(b, o, 0x0100u);
    de_u16(b, o, rec == 0 ? 0x0019u : 0x0017u);
    de_seq_close(b, o, a);
    a = de_seq_open(b, o);
    de_uuid(b, o, rec == 0 ? 0x0019u : 0x0017u);
    de_u16(b, o, rec == 0 ? 0x0103u : 0x0104u);
    de_seq_close(b, o, a);
    de_seq_close(b, o, s);
    de_u16(b, o, 0x0009u);                                   /* BluetoothProfileDescriptorList */
    s = de_seq_open(b, o);
    a = de_seq_open(b, o);
    de_uuid(b, o, rec == 0 ? 0x110Du : 0x110Eu);
    de_u16(b, o, rec == 0 ? 0x0103u : 0x0106u);
    de_seq_close(b, o, a);
    de_seq_close(b, o, s);
    de_u16(b, o, 0x0311u);                                   /* SupportedFeatures */
    de_u16(b, o, rec == 0 ? 0x0001u : rec == 1 ? 0x0001u : 0x0002u);
    de_seq_close(b, o, r);
}

static bool pattern_has(const uint8_t *p, uint32_t n, uint16_t uuid)
{
    for (uint32_t i = 0u; i + 3u <= n; i++) {
        if (p[i] == 0x19u && rdbe16(&p[i + 1u]) == uuid) {
            return true;
        }
    }
    return false;
}

static void sdp_in(const uint8_t *p, uint16_t n)
{
    if (n < 5u) {
        return;
    }
    H.sdp_reqs++;
    uint8_t pdu = p[0];
    uint8_t rsp[400];
    uint32_t o = 0u;
    rsp[o++] = pdu == 0x06u ? 0x07u : 0x01u;
    rsp[o++] = p[1];
    rsp[o++] = p[2];
    uint32_t plen_at = o;
    o += 2u;
    if (pdu != 0x06u) {
        rsp[o++] = 0x00u;
        rsp[o++] = 0x03u;                                    /* Invalid request syntax (only 0x06 is served) */
    } else {
        /* pattern = first DES after the header */
        const uint8_t *pat = &p[5];
        uint32_t plen = (pat[0] == 0x35u) ? (uint32_t)pat[1] + 2u : 0u;
        bool a2dp = pattern_has(pat, plen, 0x110Bu) || pattern_has(pat, plen, 0x110Du);
        bool ct = pattern_has(pat, plen, 0x110Eu) || pattern_has(pat, plen, 0x110Fu);
        bool tg = pattern_has(pat, plen, 0x110Cu) || pattern_has(pat, plen, 0x110Eu);
        if (a2dp) {
            H.sdp_a2dp++;
        }
        if (ct || tg) {
            H.sdp_avrc++;
        }
        uint32_t cnt_at = o;
        o += 2u;
        uint32_t lists_start = o;
        uint32_t all = de_seq_open(rsp, &o);
        if (a2dp) {
            sdp_record(rsp, &o, 0);
        }
        if (ct) {
            sdp_record(rsp, &o, 1);
        }
        if (tg) {
            sdp_record(rsp, &o, 2);
        }
        de_seq_close(rsp, &o, all);
        uint32_t cnt = o - lists_start;
        rsp[cnt_at] = (uint8_t)(cnt >> 8);
        rsp[cnt_at + 1u] = (uint8_t)cnt;
        rsp[o++] = 0x00u;                                    /* no continuation */
    }
    uint32_t pl = o - plen_at - 2u;
    rsp[plen_at] = (uint8_t)(pl >> 8);
    rsp[plen_at + 1u] = (uint8_t)pl;
    l2_send(H.sdp.rcid, rsp, (uint16_t)o);
}

/* ============================================ AVDTP acceptor ================================================== */
#define SEID_SNK 1u

static void avdt_send(uint8_t tl, uint8_t msg_type, uint8_t sig, const uint8_t *d, uint16_t len)
{
    uint8_t b[64];
    b[0] = (uint8_t)((tl << 4) | msg_type);
    b[1] = sig;
    if (len != 0u) {
        memcpy(&b[2], d, len);
    }
    l2_send(H.sig.rcid, b, (uint16_t)(2u + len));
}

static uint16_t caps_build(uint8_t *c, bool all)
{
    uint16_t o = 0u;
    c[o++] = 0x01u;                                          /* Media Transport */
    c[o++] = 0u;
    c[o++] = 0x07u;                                          /* Media Codec */
    c[o++] = 6u;
    c[o++] = 0x00u;                                          /* audio */
    c[o++] = 0x00u;                                          /* SBC */
    c[o++] = (uint8_t)((H.caps_freq << 4) | 0x0Fu);          /* freq | all channel modes */
    c[o++] = 0xFFu;                                          /* blocks 4..16, subbands 4/8, SNR + loudness */
    c[o++] = 2u;
    c[o++] = H.caps_max_bp;
    if (all) {
        c[o++] = 0x08u;                                      /* Delay Reporting */
        c[o++] = 0u;
    }
    return o;
}

static void avdt_in(const uint8_t *p, uint16_t n)
{
    if (n < 2u) {
        return;
    }
    uint8_t tl = (uint8_t)(p[0] >> 4), mt = (uint8_t)(p[0] & 3u), sig = (uint8_t)(p[1] & 0x3Fu);
    if (mt != 0u) {
        return;                                              /* responses to our own commands (delay report) */
    }
    if (sig < 16u) {
        H.avdt_cmds[sig]++;
    }
    uint8_t r[32];
    uint16_t rl = 0u;
    switch (sig) {
    case 0x01:                                               /* DISCOVER */
        r[0] = (uint8_t)(SEID_SNK << 2);
        r[1] = (uint8_t)((0u << 4) | (1u << 3));             /* audio, sink */
        rl = 2u;
        break;
    case 0x02:                                               /* GET_CAPABILITIES */
    case 0x0C:                                               /* GET_ALL_CAPABILITIES */
        rl = caps_build(r, sig == 0x0Cu);
        break;
    case 0x03: {                                             /* SET_CONFIGURATION */
        if (n >= 4u) {
            H.acp_seid_cfg = (uint8_t)(p[2] >> 2);
            H.int_seid = (uint8_t)(p[3] >> 2);
            for (uint16_t o = 4u; o + 2u <= n; o = (uint16_t)(o + 2u + p[o + 1u])) {
                if (p[o] == 0x07u && p[o + 1u] >= 6u) {
                    memcpy(H.cfg_cie, &p[o + 4u], 4u);
                }
            }
        }
        avdt_send(tl, 2u, sig, NULL, 0u);
        /* the sink reports its delay (1/10 ms) once configured (AVDTP 1.3 §8.19) */
        uint8_t dr[3] = { (uint8_t)(H.int_seid << 2), 0x05u, 0xDCu };   /* 150.0 ms */
        avdt_send(++H.tl & 0x0Fu, 0u, 0x0Du, dr, 3u);
        return;
    }
    case 0x06:                                               /* OPEN */
    case 0x08:                                               /* CLOSE */
    case 0x0A:                                               /* ABORT */
        if (sig != 0x06u) {
            H.streaming = 0u;
        }
        break;
    case 0x07:                                               /* START */
        if (H.n_start < 4u) {
            H.start_ms[H.n_start] = bt_xrec_plat_now_ms();
        }
        H.n_start++;
        if (H.reject_start != 0u) {
            H.reject_start--;
            r[0] = n >= 3u ? p[2] : (uint8_t)(SEID_SNK << 2);  /* first failing SEID, BAD_STATE */
            r[1] = 0x31u;
            avdt_send(tl, 3u, sig, r, 2u);
            return;
        }
        H.streaming = 1u;
        H.have_last = 0u;
        break;
    case 0x09:                                               /* SUSPEND */
        H.streaming = 0u;
        if (H.already_suspended) {
            H.already_suspended = 0u;
            r[0] = n >= 3u ? p[2] : (uint8_t)(SEID_SNK << 2);
            r[1] = 0x31u;                                    /* BAD_STATE */
            avdt_send(tl, 3u, sig, r, 2u);
            return;
        }
        break;
    case 0x0D:                                               /* DELAY_REPORT (as SNK we never get one) */
        break;
    default:
        H.avdt_rejects++;
        r[0] = 0x19u;                                        /* NOT_SUPPORTED_COMMAND */
        avdt_send(tl, 1u, sig, r, 1u);
        return;
    }
    avdt_send(tl, 2u, sig, r, rl);
}

static void avdt_cmd(uint8_t sig)            /* the headset's own command (remote SUSPEND) */
{
    uint8_t d[1] = { (uint8_t)(H.int_seid << 2) };
    avdt_send(++H.tl & 0x0Fu, 0u, sig, d, 1u);
    if (sig == 0x09u) {
        H.streaming = 0u;
    }
}

/* ============================================ media receiver ================================================== */
static OI_CODEC_SBC_DECODER_CONTEXT s_dec;
static OI_UINT32 s_dec_data[CODEC_DATA_WORDS(2, SBC_CODEC_FAST_FILTER_BUFFERS)];

static void media_in(const uint8_t *p, uint16_t n)
{
    if (n < 13u || (p[0] & 0xC0u) != 0x80u) {
        H.hdr_err++;
        return;
    }
    uint64_t t = now_us();
    if (H.pkts == 0u) {
        H.first_us = t;
    }
    H.last_us = t;
    uint16_t seq = rdbe16(&p[2]);
    uint32_t ts = rdbe32(&p[4]);
    uint8_t nf = (uint8_t)(p[12] & 0x0Fu);
    if (H.have_last) {
        if ((uint16_t)(H.last_seq + 1u) != seq) {
            H.seq_err++;
        }
        if (ts != H.last_ts + H.last_nf * 128u) {
            H.ts_err++;
        }
    }
    H.have_last = 1u;
    H.last_seq = seq;
    H.last_ts = ts;
    H.last_nf = nf;
    H.pkts++;
    H.bytes += n;
    if (n > H.max_pkt) {
        H.max_pkt = n;
    }
    const OI_BYTE *f = &p[13];
    OI_UINT32 left = (OI_UINT32)(n - 13u);
    uint32_t got = 0u;
    while (left > 0u) {
        if (H.pcm_n + 256u * 2u > H.pcm_cap) {
            H.pcm_cap = H.pcm_cap ? H.pcm_cap * 2u : 1u << 20;
            H.pcm = (int16_t *)realloc(H.pcm, H.pcm_cap * sizeof(int16_t));
        }
        OI_UINT32 bytes = (OI_UINT32)((H.pcm_cap - H.pcm_n) * sizeof(int16_t));
        OI_STATUS st = OI_CODEC_SBC_DecodeFrame(&s_dec, &f, &left, H.pcm + H.pcm_n, &bytes);
        if (st != OI_OK) {
            H.dec_err++;
            break;
        }
        H.pcm_n += bytes / sizeof(int16_t);
        got++;
    }
    if (got != nf) {
        H.fpp_err++;
    }
    H.frames += got;
}

/* Goertzel power of f over the last n stereo frames' left channel, relative to total power. */
static double tone_purity(double f, double rate, size_t n)
{
    if (H.pcm_n < 2u * n) {
        return 0.0;
    }
    const int16_t *x = H.pcm + H.pcm_n - 2u * n;
    double w = 2.0 * M_PI * f / rate, c = 2.0 * cos(w), s1 = 0, s2 = 0, tot = 0;
    for (size_t i = 0; i < n; i++) {
        double v = x[2u * i];
        double s0 = v + c * s1 - s2;
        s2 = s1;
        s1 = s0;
        tot += v * v;
    }
    double pw = s1 * s1 + s2 * s2 - c * s1 * s2;
    return tot > 0 ? (2.0 * pw / (double)n) / tot : 0.0;
}

/* ============================================ AVCTP / AVRCP ==================================================== */
static void avct_send(uint8_t tl, int cr, const uint8_t *avc, uint16_t len)
{
    uint8_t b[64];
    b[0] = (uint8_t)((tl << 4) | (cr ? 0x02u : 0u));
    b[1] = 0x11u;
    b[2] = 0x0Eu;
    memcpy(&b[3], avc, len);
    l2_send(H.avct.rcid, b, (uint16_t)(3u + len));
}

static void avrc_vendor_rsp(uint8_t tl, uint8_t ctype, uint8_t pdu, const uint8_t *prm, uint16_t pl)
{
    uint8_t a[40];
    a[0] = ctype;
    a[1] = 0x48u;
    a[2] = 0x00u;                                            /* VENDOR DEPENDENT */
    a[3] = 0x00u;
    a[4] = 0x19u;
    a[5] = 0x58u;                                            /* BT SIG company id */
    a[6] = pdu;
    a[7] = 0x00u;
    a[8] = (uint8_t)(pl >> 8);
    a[9] = (uint8_t)pl;
    memcpy(&a[10], prm, pl);
    avct_send(tl, 1, a, (uint16_t)(10u + pl));
}

static void avct_in(const uint8_t *p, uint16_t n)
{
    if (n < 6u) {
        return;
    }
    H.avct_rx++;
    uint8_t tl = (uint8_t)(p[0] >> 4);
    int cr = (p[0] & 0x02u) != 0u;
    const uint8_t *a = &p[3];
    uint16_t al = (uint16_t)(n - 3u);
    if (cr) {
        if (al >= 3u && a[2] == 0x7Cu && a[0] == 0x09u) {
            H.psth_acks++;                                   /* ACCEPTED to our passthrough */
        } else if (al >= 10u && a[2] == 0x00u) {             /* VENDOR DEPENDENT response from the device's TG */
            uint16_t pl = (uint16_t)((a[8] << 8) | a[9]);
            H.tg_ctype = a[0];
            H.tg_pdu = a[6];
            H.tg_plen = pl;
            memset(H.tg_prm, 0, sizeof(H.tg_prm));
            memcpy(H.tg_prm, &a[10], (al - 10u) < sizeof(H.tg_prm) ? (al - 10u) : sizeof(H.tg_prm));
            H.tg_rsp++;
        }
        return;
    }
    if (al >= 10u && a[2] == 0x00u) {                        /* VENDOR DEPENDENT command from the device's CT */
        uint8_t pdu = a[6];
        uint8_t prm[8];
        if (pdu == 0x10u) {                                  /* GetCapabilities */
            H.getcaps++;
            prm[0] = a[10];
            if (a[10] == 0x03u) {
                prm[1] = 1u;
                prm[2] = 0x0Du;                              /* EVENT_VOLUME_CHANGED */
                avrc_vendor_rsp(tl, 0x0Cu, pdu, prm, 3u);
            } else {
                prm[1] = 1u;
                prm[2] = 0x00u;
                prm[3] = 0x19u;
                prm[4] = 0x58u;
                avrc_vendor_rsp(tl, 0x0Cu, pdu, prm, 5u);
            }
        } else if (pdu == 0x31u) {                           /* RegisterNotification */
            H.regs++;
            H.reg_tl = tl;
            H.reg_pending = 1u;
            prm[0] = 0x0Du;
            prm[1] = 50u;
            avrc_vendor_rsp(tl, 0x0Fu, pdu, prm, 2u);        /* INTERIM, volume 50 */
        } else if (pdu == 0x50u) {                           /* SetAbsoluteVolume */
            H.setvol++;
            H.setvol_last = a[10] & 0x7Fu;
            prm[0] = (uint8_t)H.setvol_last;
            avrc_vendor_rsp(tl, 0x09u, pdu, prm, 1u);
        } else {
            prm[0] = 0x00u;
            avrc_vendor_rsp(tl, 0x0Au, pdu, prm, 1u);        /* REJECTED */
        }
        return;
    }
    uint8_t rsp[8];
    memcpy(rsp, a, al < 8u ? al : 8u);
    rsp[0] = 0x08u;                                          /* NOT IMPLEMENTED */
    avct_send(tl, 1, rsp, al < 8u ? al : 8u);
}

static void avrc_key(uint8_t op)                 /* press + release from the headset's buttons */
{
    for (int rel = 0; rel < 2; rel++) {
        uint8_t a[5] = { 0x00u, 0x48u, 0x7Cu, (uint8_t)(op | (rel ? 0x80u : 0u)), 0u };
        avct_send(++H.avct_tl & 0x0Fu, 0, a, 5u);
        (void)WAIT(0, 30);
    }
}

/* A vendor-dependent command from the headset's CT to the device's TG (ctype 0x01 STATUS, 0x03 NOTIFY). */
static void avrc_tg_cmd(uint8_t ctype, uint8_t pdu, const uint8_t *prm, uint16_t pl)
{
    uint8_t a[24];
    a[0] = ctype;
    a[1] = 0x48u;
    a[2] = 0x00u;
    a[3] = 0x00u;
    a[4] = 0x19u;
    a[5] = 0x58u;
    a[6] = pdu;
    a[7] = 0x00u;
    a[8] = (uint8_t)(pl >> 8);
    a[9] = (uint8_t)pl;
    memcpy(&a[10], prm, pl);
    avct_send(++H.avct_tl & 0x0Fu, 0, a, (uint16_t)(10u + pl));
}

static void avrc_vol_changed(uint8_t v)
{
    if (!H.reg_pending) {
        return;
    }
    H.reg_pending = 0u;
    uint8_t prm[2] = { 0x0Du, v };
    avrc_vendor_rsp(H.reg_tl, 0x0Du, 0x31u, prm, 2u);        /* CHANGED */
}

/* ============================================ air ============================================================== */
static fake_acl_rec_t s_acl_copy[FAKE_ROM_LOG_MAX];

static void l2_frame_in(const uint8_t *f, uint32_t n)
{
    uint16_t cid = rd16(&f[2]);
    const uint8_t *p = &f[4];
    uint16_t len = (uint16_t)(n - 4u);
    if (H.frozen) {
        return;
    }
    if (cid == 0x0001u) {
        sig_in(p, len);
    } else if (cid == CID_SDP && H.sdp.open) {
        sdp_in(p, len);
    } else if (cid == CID_SIG && H.sig.open) {
        avdt_in(p, len);
    } else if (cid == CID_MEDIA && H.media.open) {
        media_in(p, len);
    } else if (cid == CID_AVCT && H.avct.open) {
        avct_in(p, len);
    } else {
        H.bad++;
    }
}

static uint32_t peer_poll(void)
{
    bth_rom_lock();
    uint32_t n = fake_rom.n_acl;
    if (n != 0u) {
        memcpy(s_acl_copy, fake_rom.acl, n * sizeof(fake_acl_rec_t));
        fake_rom.n_acl = 0u;
    }
    bth_rom_unlock();
    for (uint32_t i = 0u; i < n; i++) {
        const fake_acl_rec_t *r = &s_acl_copy[i];
        if ((r->pb_bc & 3u) != 1u) {
            H.asm_len = 0u;
        }
        if (H.asm_len + r->len > sizeof(H.asm_buf)) {
            H.asm_len = 0u;
            continue;
        }
        memcpy(&H.asm_buf[H.asm_len], r->data, r->len);
        H.asm_len += r->len;
        if (H.asm_len >= 4u && H.asm_len >= 4u + rd16(H.asm_buf)) {
            l2_frame_in(H.asm_buf, 4u + rd16(H.asm_buf));
            H.asm_len = 0u;
        }
    }
    return n;
}

static void peer_link_reset(void)
{
    uint8_t f = H.caps_freq, bp = H.caps_max_bp;
    int16_t *pcm = H.pcm;
    size_t cap = H.pcm_cap;
    memset(&H, 0, sizeof(H));
    H.caps_freq = f;
    H.caps_max_bp = bp;
    H.pcm = pcm;
    H.pcm_cap = cap;
    OI_CODEC_SBC_DecoderReset(&s_dec, s_dec_data, sizeof(s_dec_data), 2, 2, FALSE, FALSE);
}

/* ============================================ bookkeeping ====================================================== */
typedef struct {
    size_t bytes, blocks;
    UBaseType_t tasks;
    uint32_t timers;
    uint32_t seq;
} sbase_t;

static sbase_t ssnap(void)
{
    sbase_t b;
    bth_heap_stats_t h;
    bth_heap_stats(&h);
    b.bytes = h.live_bytes;
    b.blocks = h.live_blocks;
    b.tasks = uxTaskGetNumberOfTasks();
    b.timers = bth_timers_in_use();
    b.seq = bth_heap_seq();
    return b;
}

static int ssettle(const sbase_t *base, sbase_t *now)
{
    for (int i = 0; i < 600; i++) {
        *now = ssnap();
        if (now->bytes == base->bytes && now->blocks == base->blocks && now->tasks == base->tasks &&
            now->timers == base->timers) {
            return 1;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return 0;
}

static void controller_clean(const char *where)
{
    bt_ctrl_stats_t s;
    bt_ctrl_get_stats(&s);
    bth_rom_lock();
    uint32_t errs = fake_rom.errors;
    char first[160];
    memcpy(first, fake_rom.first_error, sizeof(first));
    bth_rom_unlock();
    SCHECK(errs == 0u, "%s: fake ROM contract error: %s", where, first);
    SCHECK(s.cmd_unknown == 0u, "%s: %u unknown opcodes (last %04X)", where, s.cmd_unknown, s.unknown_opcode_last);
    SCHECK(s.invariant == 0u && s.lock_violations == 0u, "%s: bt_ctrl invariant", where);
    SCHECK(s.rom_unknown_ids == 0u, "%s: %u ROM ids without a packer", where, s.rom_unknown_ids);
    SCHECK(bth_ctrl_faults() == 0u, "%s: BT fault (first code %u)", where, bth_ctrl_first_fault());
    SCHECK(bth_hci_cmd_timeouts() == 0u, "%s: HCI command timeout", where);
    SCHECK(bthx_hard_path_reason() == 0u, "%s: hard path (reason %u)", where, bthx_hard_path_reason());
}

static uint32_t rom_count(uint16_t id)
{
    uint32_t n = 0u;
    bth_rom_lock();
    for (uint32_t i = 0u; i < fake_rom.n_cmds; i++) {
        n += fake_rom.cmds[i].id == id;
    }
    bth_rom_unlock();
    return n;
}

static uint32_t rom_stops(void)
{
    bth_rom_lock();
    uint32_t n = fake_rom.stops;
    bth_rom_unlock();
    return n;
}

static void rom_log_clear(void)
{
    bth_rom_lock();
    fake_rom.n_cmds = 0u;
    bth_rom_unlock();
}

static void hp_peer_cfg(fake_peer_cfg_t *cp, const uint8_t wire[6])
{
    fake_peer_cfg_t c;
    memset(&c, 0, sizeof(c));
    memcpy(c.addr, wire, 6);
    c.cod[0] = 0x18; c.cod[1] = 0x04; c.cod[2] = 0x24;         /* 0x240418 headphones */
    c.io_cap = 0x03;                                           /* NoInputNoOutput: Just Works */
    c.auth_req = 0x04;
    c.key_type = 0x04;                                         /* unauthenticated combination P-192 */
    c.user_confirms = true;
    c.auto_encrypt = true;
    static const uint8_t f0[8] = { 0xBF, 0xFE, 0xCF, 0xFE, 0xDB, 0xFF, 0x7B, 0x87 };
    memcpy(c.features, f0, 8);
    c.features_p1[0] = 0x01;
    /* like the laptop of silicon 2026-11-25 (BlueZ): max_page 2, page 2 bit 0 (CSB) clear, and the fake ROM makes the
     * initiator pairing decision from the single "remote page 1" slot (docs/BT_ROM_HCI_MAP.md §12, patch 0040) */
    c.features_p2[0] = 0x00;
    c.features_p2[1] = 0x03;                                   /* SC host/controller-ish bits: anything but bit 0 */
    c.max_page = 2;
    c.rom_auth_decision = true;
    c.lmp_ver = 0x09;
    c.manuf = 0x001D;
    c.clk_off = 0x2468;
    c.psrm = 1;
    c.rssi = -48;
    c.discoverable = true;
    memcpy(c.name, "HP-Fake", 7);
    *cp = c;
}

static void world(void)
{
    fake_peer_cfg_t c;
    hp_peer_cfg(&c, k_hp_wire);
    fake_dev_t d;
    bth_rom_lock();
    fake_peer_init(&c);
    memset(&d, 0, sizeof(d));
    memcpy(d.addr, k_ph_wire, 6);
    d.cod[0] = 0x0C; d.cod[1] = 0x02; d.cod[2] = 0x5A;
    d.psrm = 1;
    d.answers_name = true;
    memcpy(d.name, "Phone-1", 7);
    (void)fake_rom_add_device(&d);
    memset(&d, 0, sizeof(d));
    memcpy(d.addr, k_sp_wire, 6);
    d.cod[0] = 0x14; d.cod[1] = 0x04; d.cod[2] = 0x24;
    d.psrm = 2;
    (void)fake_rom_add_device(&d);
    fake_rom.inq_auto_complete = true;
    fake_rom.auto_ack_acl = true;
    bth_rom_unlock();
    for (int i = 0; i < 6; i++) {
        s_hp_bda[i] = k_hp_wire[5 - i];
        s_hp2_bda[i] = k_hp2_wire[5 - i];
    }
}

static bool start_ready(const char *what)
{
    bth_step(what, 20000u);
    SCHECK(bthx_call_fn(fn_start, 0u, 3000u) == 0, "%s: bt_hp_start", what);
    bool ok = WAIT(UI().state == BT_HP_ST_READY || UI().state == BT_HP_ST_FAULTED, 15000);
    bth_step_done();
    bt_hp_ui_t u = UI();
    SCHECK(ok && u.state == BT_HP_ST_READY, "%s: not READY (state %u)", what, u.state);
    return u.state == BT_HP_ST_READY;
}

static uint32_t stop_session(const char *what)
{
    bth_step(what, 10000u);
    uint64_t t0 = now_us();
    uint32_t seq = bthx_post_fn(fn_stop, 0u);
    int r = -1000;
    (void)WAIT(bthx_done(seq, &r), 8000);
    uint32_t ms = (uint32_t)((now_us() - t0) / 1000u);
    bth_step_done();
    SCHECK(r == 0, "%s: bt_hp_stop result %d (hard path reason)", what, r);
    SCHECK(ms < BT_XREC_SHUTDOWN_DEADLINE_MS, "%s: stop took %u ms (deadline %u)", what, ms,
           BT_XREC_SHUTDOWN_DEADLINE_MS);
    SCHECK(UI().state == BT_HP_ST_OFF, "%s: state %u after stop", what, UI().state);
    bth_log("    %s: %u ms (profile teardown rc %u)\n", what, ms, bthx_profile_down_rc());
    return ms;
}

static bool wait_link(uint8_t link, uint32_t ms) { return WAIT(UI().link == link, ms); }

/* A late A2DP event of another device (STEP10 C13), delivered to the session's A2DP callback on BTC_TASK, where
 * btc_av delivers its own (bth_btc_run). */
static esp_a2d_cb_event_t s_late_ev;
static esp_a2d_cb_param_t s_late_p;
static void late_cb(void *arg)
{
    (void)arg;
    esp_a2d_cb_t cb = (esp_a2d_cb_t)bth_a2dp_app_cb();
    if (cb != NULL) {
        cb(s_late_ev, &s_late_p);
    }
}
static bool late_a2d(esp_a2d_cb_event_t ev, const esp_a2d_cb_param_t *p)
{
    s_late_ev = ev;
    s_late_p = *p;
    return bth_btc_run(late_cb, NULL, 2000u) == 0;
}

/* S5f: the filter holds SUSPENDED for late_a2d(). Mode 1 also drops the
 * acknowledgement. In mode 2 only the state is late. */
static esp_a2d_cb_t s_flt_app;
static volatile int s_flt_armed, s_flt_ack_seen, s_flt_held;
static esp_a2d_cb_param_t s_flt_state;
static void flt_cb(esp_a2d_cb_event_t ev, esp_a2d_cb_param_t *p)
{
    if (s_flt_armed && ev == ESP_A2D_MEDIA_CTRL_ACK_EVT && p->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_SUSPEND &&
        !s_flt_ack_seen) {
        s_flt_ack_seen = 1;
        if (s_flt_armed == 1) return;
    }
    if (s_flt_armed && ev == ESP_A2D_AUDIO_STATE_EVT && p->audio_stat.state != ESP_A2D_AUDIO_STATE_STARTED &&
        !s_flt_held) {
        s_flt_state = *p;
        s_flt_held = 1;
        return;
    }
    s_flt_app(ev, p);
}

/* ============================================ scenario ========================================================= */
#define CARD_SECTORS 4096u
static uint8_t s_disk[CARD_SECTORS * 512u];
static exfat_vol_t s_card;
static int disk_read(void *ctx, uint32_t lba, uint32_t n, void *buf)
{
    (void)ctx;
    if (lba + n > CARD_SECTORS) return -1;
    memcpy(buf, &s_disk[lba * 512u], n * 512u);
    return 0;
}
static int disk_write(void *ctx, uint32_t lba, uint32_t n, const void *buf)
{
    (void)ctx;
    if (lba + n > CARD_SECTORS) return -1;
    memcpy(&s_disk[lba * 512u], buf, n * 512u);
    return 0;
}
static const blkdev_t s_dev = { disk_read, disk_write, CARD_SECTORS, NULL };

static int bond_file_size(void)
{
    static uint8_t img[BT_STORE_IMAGE_MAX];
    return bthx_read_root_file("bt_hp_bonds.bin", img, sizeof(img));
}

/* S11: the card's bt_hp_bonds.bin replaced by a test image (BT off). */
static bool put_bond_file(const uint8_t *img, uint32_t n)
{
    exfat_writer_t w;
    (void)exfat_delete_file(&s_card, "/", "bt_hp_bonds.bin");
    return exfat_create_file(&s_card, "/", "bt_hp_bonds.bin", &w) == 0 && exfat_write(&w, img, n) == 0 &&
           exfat_close_file(&w) == 0;
}

/* Length of the first entry named key in a BTS1 image (bt_store.h layout), 0 if absent. */
static uint32_t bts1_value_len(const uint8_t *img, uint32_t n, const char *key)
{
    if (n < 14u || memcmp(img, "BTS1", 4u) != 0) {
        return 0u;
    }
    uint32_t count = (uint32_t)img[4] | ((uint32_t)img[5] << 8), o = 6u;
    for (uint32_t i = 0u; i < count && o < n - 8u; i++) {
        uint32_t nl = img[o++];
        o += nl;
        uint32_t kl = img[o++];
        bool hit = kl == strlen(key) && memcmp(&img[o], key, kl) == 0;
        o += kl;
        uint32_t vl = (uint32_t)img[o] | ((uint32_t)img[o + 1u] << 8);
        o += 2u;
        if (hit) {
            return vl;
        }
        o += vl;
    }
    return 0u;
}

static int fn_pick_first_saved(uint32_t unused)
{
    (void)unused;
    return bt_hp_select_saved(s_hp_bda);
}

static int fn_check_picker(uint32_t unused)
{
    (void)unused;
    bt_hp_saved_t peers[BT_HP_SAVED_MAX];
    unsigned n = bt_hp_saved_list(peers);
    int seen = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (!memcmp(peers[i].bda, s_hp_bda, 6)) seen |= 1;
        if (!memcmp(peers[i].bda, s_hp2_bda, 6)) seen |= 2;
    }
    const uint8_t stale[6] = {0};
    if (bt_hp_select_saved(stale) == 0 || bt_hp_select_saved(s_hp2_bda) != 0) return -1;
    return seen;
}

static int fn_bond_num(uint32_t a)
{
    (void)a;
    return esp_bt_gap_get_bond_device_num();
}

int bth_headphones_scenario(const char *img_path)
{
    size_t known_leak_blocks = 0u, known_leak_bytes = 0u;
    bth_log("[S] headphones mode end to end: bt_hp session + Bluedroid A2DP/AVRCP + bt_ctrl + fake ROM headset (heap seq %u)\n", (unsigned)bth_heap_seq());
    FILE *fimg = fopen(img_path, "rb");
    if (fimg == NULL || fread(s_disk, 1u, sizeof(s_disk), fimg) != sizeof(s_disk) || exfat_mount(&s_card, &s_dev) != 0) {
        bth_log("S: %s is not a %u-sector exFAT image\n", img_path, CARD_SECTORS);
        if (fimg) fclose(fimg);
        return 1;
    }
    fclose(fimg);
    exfat_set_timestamp(&s_card, 0x5B2A6000u);
    H.caps_freq = 0x03u;                                     /* 44.1 | 48 */
    H.caps_max_bp = 53u;
    peer_link_reset();
    world();
    SCHECK(bthx_init(&s_card) == 0, "bthx_init");
    bthx_set_app_hook(app_hook);
    vTaskDelay(pdMS_TO_TICKS(20));

    /* Old BHP1 settings remain readable and migrate on the first change. */
    memcpy(s_cfg_blob, "BHP1", 4);
    s_cfg_len = 40;
    s_cfg_blob[4] = 1u;
    s_cfg_blob[5] = BT_HP_OUT_HEADPHONES;
    s_cfg_blob[6] = 82u;
    SCHECK(bt_hp_out_mode() == BT_HP_OUT_HEADPHONES, "S1: v1 settings lost");

    /* ---- S1 ---- */
    bth_log("[S1] start -> READY, stop (warm-up and baseline) (heap seq %u)\n", (unsigned)bth_heap_seq());
    sbase_t base0 = ssnap();
    if (!start_ready("S1 start")) {
        goto out;
    }
    SCHECK(s_att_tx != NULL && s_att_sink != NULL && s_att_link != NULL, "sink not attached to the audio output");
    SCHECK(bt_ctrl_scan_enable() == 0u, "scan enable 0x%02X (want off)", bt_ctrl_scan_enable());
    uint32_t saves_before_stop = s_cfg_saves;
    stop_session("S1 stop");
    SCHECK(s_cfg_saves == saves_before_stop, "stopping an unchanged session rewrote settings");
    SCHECK(s_att_tx == NULL, "sink still attached after stop");
    {
        static uint8_t img[BT_STORE_IMAGE_MAX];
        SCHECK(bthx_read_root_file("bt_bonds.bin", img, sizeof(img)) < 0,
               "a headphones stop wrote phone mode's bt_bonds.bin");
        SCHECK(bthx_gate_in_lock() == 0u, "pairing gate evaluated inside the session lock %u times",
               bthx_gate_in_lock());
    }
    {
        /* Settings -> Audio output (main.c UI_SET_ROW_AOUT): the mode is saved in bt_hp_cfg.bin (byte 5, after magic
         * and version), only when it changes, and survives the session */
        uint32_t saves = s_cfg_saves;
        SCHECK(bthx_call_fn(fn_set_out, BT_HP_OUT_BOTH, 1000u) == (int)BT_HP_OUT_BOTH, "out mode Both not taken");
        SCHECK(s_cfg_saves == saves + 1u && s_cfg_len == 136u && s_cfg_blob[4] == 2u && s_cfg_blob[5] == BT_HP_OUT_BOTH,
               "out mode Both not saved (saves %u -> %u, byte %u)", saves, s_cfg_saves, s_cfg_blob[5]);
        SCHECK(bthx_call_fn(fn_set_out, BT_HP_OUT_BOTH, 1000u) == (int)BT_HP_OUT_BOTH && s_cfg_saves == saves + 1u,
               "unchanged out mode saved again");
        SCHECK(bthx_call_fn(fn_set_out, BT_HP_OUT_SPEAKER, 1000u) == (int)BT_HP_OUT_SPEAKER &&
               s_cfg_saves == saves + 2u && s_cfg_blob[5] == BT_HP_OUT_SPEAKER, "out mode Speaker not saved");
    }
    controller_clean("S1");
    sbase_t w;
    (void)ssettle(&base0, &w);
    bth_log("    S1 warm-up left %zd blocks / %zd B (Bluedroid residents)\n", (ssize_t)(w.blocks - base0.blocks),
            (ssize_t)(w.bytes - base0.bytes));
    sbase_t base = ssnap();

    /* ---- S2 ---- */
    bth_log("[S2] discovery (heap seq %u)\n", (unsigned)bth_heap_seq());
    if (!start_ready("S2 start")) {
        goto out;
    }
    rom_log_clear();
    /* user report 2026-11-25: the headset's name missed by BTA's name pass stayed a MAC (list, Forget row,
     * bt_hp_cfg.bin). Its first remote name request fails here; the session asks again after the search. */
    bth_rom_lock();
    fake_peer.name_fail_n = 1u;
    bth_rom_unlock();
    SCHECK(bthx_call_fn(fn_scan, 4u, 2000u) == 0, "bt_hp_scan");
    SCHECK(WAIT(UI().scanning == 0u && UI().n_found >= 3u, 20000), "discovery did not finish (found %u)",
           UI().n_found);
    SCHECK(WAIT(found_named(s_hp_bda), 15000), "S2: headset name not resolved after BTA's failed name request");
    SCHECK(fake_peer.name_fail_n == 0u, "S2: BTA's name request for the headset did not fail (knob unused)");
    {
        bt_hp_ui_t u = UI();
        int hp = -1, audio = 0;
        for (int i = 0; i < u.n_found; i++) {
            audio += u.found[i].is_audio;
            if (memcmp(u.found[i].bda, s_hp_bda, 6) == 0) {
                hp = i;
            }
        }
        SCHECK(hp >= 0 && u.found[hp].is_audio && strcmp(u.found[hp].name, "HP-Fake") == 0,
               "headset not found / not audio / name '%s'", hp >= 0 ? u.found[hp].name : "-");
        SCHECK(audio == 2, "audio-class devices %d (want headset + speaker)", audio);
        SCHECK(rom_count(0xE000u) >= 1u, "no 0401 inquiry (%u)", rom_count(0xE000u));
    }

    /* ---- S3 ---- */
    bth_log("[S3] pick + Just Works in the window + A2DP connect (heap seq %u)\n", (unsigned)bth_heap_seq());
    peer_link_reset();
    rom_log_clear();
    bt_hp_debug_t d0;
    SCHECK(bthx_call_fn(fn_pair_hp, 1u, 2000u) == 0, "bt_hp_connect_addr(pair)");
    bth_step("S3 connect", 30000u);
    bool open = wait_link(BT_HP_LINK_OPEN, 20000);
    bth_step_done();
    {
        bt_hp_ui_t u = UI();
        bt_hp_get_debug(&d0);
        SCHECK(open, "link not OPEN (link %u msg %u)", u.link, u.msg);
        SCHECK(d0.jw_allowed == 1u && d0.jw_refused == 0u, "Just Works allowed %u refused %u", d0.jw_allowed,
               d0.jw_refused);
        SCHECK(fake_peer.pairings == 1u && fake_peer.we_paged, "pairings %u we_paged %u", fake_peer.pairings,
               fake_peer.we_paged);
        /* patch 0040: page 1 only, so the ROM's slot keeps the host-SSP bit and the initiator decision picks SSP */
        SCHECK(fake_peer.ext_reads[1] >= 1u && fake_peer.ext_reads[2] == 0u,
               "remote ext features read page 1 %u, page 2 %u (want page 1 only, patch 0040)", fake_peer.ext_reads[1],
               fake_peer.ext_reads[2]);
        SCHECK(fake_peer.pin_requests == 0u && fake_peer.io_cap_requests >= 1u && d0.pin_rejected == 0u,
               "initiator pairing: PIN requests %u (legacy), IO capability requests %u (SSP), PIN rejected %u",
               fake_peer.pin_requests, fake_peer.io_cap_requests, d0.pin_rejected);
        /* patch 0041: our IO Capability Reply as initiator asks for general bonding (BTM_AUTH_GB_BIT 0x04, MITM bit
         * unchanged); without it 0x01 (MITM, no bonding), whose key BlueZ dropped at disconnect */
        SCHECK(fake_peer.host_io_replies >= 1u && (fake_peer.host_auth_req & 0x06u) == 0x04u,
               "042B auth_req 0x%02X (want general bonding, patch 0041)", fake_peer.host_auth_req);
        SCHECK(H.sdp_a2dp >= 1u, "no A2DP SDP query");
        SCHECK(H.avdt_cmds[1] >= 1u && (H.avdt_cmds[2] + H.avdt_cmds[12]) >= 1u && H.avdt_cmds[3] == 1u &&
               H.avdt_cmds[6] == 1u, "AVDTP discover %u caps %u/%u setcfg %u open %u", H.avdt_cmds[1], H.avdt_cmds[2],
               H.avdt_cmds[12], H.avdt_cmds[3], H.avdt_cmds[6]);
        SCHECK((H.cfg_cie[0] >> 4) == 0x1u, "configured freq bits 0x%X (want 48 kHz)", H.cfg_cie[0] >> 4);
        SCHECK(H.cfg_cie[3] <= HP_MAX_BITPOOL && H.cfg_cie[3] >= 2u, "configured max bitpool %u (want <= %u)", H.cfg_cie[3],
               HP_MAX_BITPOOL);
        SCHECK(WAIT(UI().rate == 48000u, 2000), "session rate %u", UI().rate);
        SCHECK(strcmp(u.target_name, "HP-Fake") == 0, "target name '%s'", u.target_name);
        /* OPEN is published before the app task finishes saving the peer. */
        SCHECK(WAIT((u = UI(), u.has_last && memcmp(u.last, s_hp_bda, 6) == 0), 2000), "last headset not stored");
        SCHECK(WAIT(d0.delay_reports >= 1u || (bt_hp_get_debug(&d0), d0.delay_reports >= 1u), 2000),
               "delay report not seen");
        hp_tx_t *t = hp_tx_bd();
        SCHECK(hp_tx_lat_ms(t) == 150u, "pacer latency %u ms (sink reported 150.0)", hp_tx_lat_ms(t));
    }
    SCHECK(WAIT(bond_file_size() > 0, 3000), "bt_hp_bonds.bin not written");
    /* owner decision 2026-12-02: pairing a headset makes it the output (S1 left Speaker), saved in bt_hp_cfg.bin like
     * the Settings row (byte 5); main.c follows bt_hp_out_mode() */
    SCHECK(bt_hp_out_mode() == BT_HP_OUT_HEADPHONES && s_cfg_len >= 6u && s_cfg_blob[5] == BT_HP_OUT_HEADPHONES,
           "S3: pairing did not select the headset as the output (mode %u, saved %u)", bt_hp_out_mode(),
           s_cfg_len >= 6u ? s_cfg_blob[5] : 0xFFu);
    /* the user sets Speaker by hand afterwards: nothing but a new pairing or a Forget changes it (S7 checks a
     * reconnect does not) */
    SCHECK(bthx_call_fn(fn_set_out, BT_HP_OUT_SPEAKER, 1000u) == (int)BT_HP_OUT_SPEAKER && s_cfg_blob[5] == 0u,
           "S3: Speaker by hand not taken");

    /* ---- S4 ---- */
    bth_log("[S4] stream a 1 kHz tone (heap seq %u)\n", (unsigned)bth_heap_seq());
    SCHECK(bthx_call_fn(fn_fmt, 16000u, 2000u) == 0, "sink format");
    s_feed = 1;
    bth_step("S4 START", 10000u);
    SCHECK(wait_link(BT_HP_LINK_STARTED, 5000) && WAIT(H.streaming && H.pkts > 0u, 3000), "not streaming (link %u)",
           UI().link);
    bth_step_done();
    uint32_t p0 = H.frames;
    uint64_t t0 = now_us();
    bth_step("S4 media", 20000u);
    (void)WAIT(0, 4000);
    bth_step_done();
    {
        double secs = (double)(now_us() - t0) / 1e6;
        double fps = (double)(H.frames - p0) / secs, want = 48000.0 / 128.0;
        hp_tx_t *t = hp_tx_bd();
        bth_log("    S4: %u pkts, %u frames, %.1f frames/s (want %.1f), fpp %u, max pkt %u B, mtu %u, pads %u\n",
                H.pkts, H.frames, fps, want, t->fpp, H.max_pkt, t->audio_mtu, t->st.pad_pkts);
        SCHECK(fabs(fps - want) / want < 0.10, "rate %.1f frames/s vs %.1f", fps, want);
        SCHECK(H.seq_err == 0u && H.ts_err == 0u && H.hdr_err == 0u, "RTP seq %u ts %u hdr %u errors", H.seq_err,
               H.ts_err, H.hdr_err);
        SCHECK(H.fpp_err == 0u && H.dec_err == 0u, "frames/packet mismatch %u, decode errors %u", H.fpp_err, H.dec_err);
        SCHECK(H.max_pkt <= t->audio_mtu + 13u, "packet %u > MTU %u", H.max_pkt, t->audio_mtu);
        double pur = tone_purity(1000.0, 48000.0, 9600u);
        bth_log("    S4: 1 kHz share of the decoded signal %.3f\n", pur);
        SCHECK(pur > 0.9, "decoded tone purity %.3f", pur);
        SCHECK(t->st.tx_lost_sbc == 0u, "tx_lost %u", t->st.tx_lost_sbc);

        /* S4b: 350 ms RF back-pressure fills L2CAP (l2c_bufs == 5), parks a packet in BTA's a2d_list (cong == FALSE,
         * below L2CAP's 20-buffer quota) and fills audio_tx_q (qlen == 4, room == 0). When NOCPs drain xmit_hold_q,
         * bd_tick's bta_av_ci_src_data_ready nudge must wake bta_av_data_path so a2d_list + audio_tx_q drain and
         * streaming continues with contiguous RTP seq/ts and zero false stalls. */
        s_pev = 0u;
        bth_rom_lock();
        fake_rom.auto_ack_acl = false;
        bth_rom_unlock();
        SCHECK(WAIT(t->last_st.qlen >= HP_TXQ_PKT_CAP, 600), "S4b: audio_tx_q did not fill (qlen %u)",
               t->last_st.qlen);
        (void)WAIT(0, 40);   /* at least one room == 0 tick while a2d_list + audio_tx_q are both full */
        uint32_t pk_bp = H.pkts;
        bth_rom_lock();
        fake_rom.auto_ack_acl = true;
        (void)fake_rom_ack_acl(64u);
        bth_rom_unlock();
        bth_ctrl_kick();
        SCHECK(WAIT(H.pkts >= pk_bp + 30u, 2500),
               "S4b: stream deadlocked in a2d_list/audio_tx_q after RF stall cleared (pkts %u -> %u, qlen %u)",
               pk_bp, H.pkts, t->last_st.qlen);
        SCHECK(UI().link == BT_HP_LINK_STARTED && (s_pev & BT_HP_PEV_STALLED) == 0u,
               "S4b: unexpected stall after RF recovery (link %u, pev 0x%x)", UI().link, s_pev);
        SCHECK(H.seq_err == 0u && H.ts_err == 0u && t->st.tx_lost_sbc == 0u,
               "S4b: RTP seq %u ts %u tx_lost %u after RF recovery", H.seq_err, H.ts_err, t->st.tx_lost_sbc);
    }

    /* ---- S5 ---- */
    bth_log("[S5] remote SUSPEND, demand START (heap seq %u)\n", (unsigned)bth_heap_seq());
    s_pev = 0u;
    s_feed = 0;
    avdt_cmd(0x09u);
    SCHECK(WAIT(UI().link == BT_HP_LINK_OPEN, 3000), "remote suspend not seen (link %u)", UI().link);
    SCHECK(WAIT(s_pev & BT_HP_PEV_REMOTE_SUSPEND, 1000), "no REMOTE_SUSPEND player event (0x%x)", s_pev);
    uint32_t pk = H.pkts;
    s_feed = 1;
    SCHECK(wait_link(BT_HP_LINK_STARTED, 5000) && WAIT(H.pkts > pk + 20u, 3000), "no resume (link %u)", UI().link);
    {
        bt_hp_debug_t d;
        bt_hp_get_debug(&d);
        SCHECK(d.remote_suspends == 1u && d.starts >= 2u, "remote suspends %u starts %u", d.remote_suspends,
               d.starts);
    }
    bth_log("[S5] player recovery pause, immediate Play, peer already suspended\n");
    for (unsigned trial = 0; trial < 3u; trial++) {
        bt_hp_debug_t a, b;
        s_feed = 0;
        s_pev = 0u;
        bt_hp_get_debug(&a);
        H.already_suspended = trial == 2u;
        SCHECK(bthx_call_fn(fn_recover_pause, trial != 0u, 2000u) == 0, "S5: recovery pause %u", trial);
        if (!trial) {
            SCHECK(WAIT(UI().link == BT_HP_LINK_OPEN, 3000), "S5: player pause did not suspend");
            (void)WAIT(0, 100);
            uint32_t quiet = H.pkts;
            (void)WAIT(0, 180);
            SCHECK(H.pkts == quiet && !H.streaming, "S5: sent media while paused");
            SCHECK(bthx_call_fn(fn_recover_pause, 2u, 2000u) == 0, "S5: player resume");
        }
        bool back = WAIT((bt_hp_get_debug(&b), b.suspends == a.suspends + 1u && b.starts == a.starts + 1u) &&
                         UI().link == BT_HP_LINK_STARTED, 4000);
        hp_sink_t *sk = (hp_sink_t *)s_att_sink;
        SCHECK(back && sk && !HP_LD(&sk->pause_pending) && !H.already_suspended,
               "S5: player pause %u stuck, link %u", trial, UI().link);
        uint32_t resumed = H.pkts;
        SCHECK(WAIT(H.pkts > resumed + 15u, 2000), "S5: silence on resume %u", trial);
        bt_hp_get_debug(&b);
        SCHECK(b.disconnects == a.disconnects && b.remote_suspends == a.remote_suspends &&
               b.starts == a.starts + 1u && b.suspends == a.suspends + 1u && !s_pev,
               "S5: recovery pause %u disrupted link (events 0x%x)", trial, s_pev);
    }
    /* S5b: our own SUSPEND (REC switch; the idle suspend takes the same path) */
    {
        bt_hp_debug_t a, b;
        s_feed = 0;
        (void)WAIT(0, 100);
        s_pev = 0u;
        bt_hp_get_debug(&a);
        SCHECK(bthx_call_fn(fn_suspend, 0u, 2000u) == 0, "bt_hp_suspend");
        SCHECK(WAIT(UI().link == BT_HP_LINK_OPEN, 3000), "local suspend not done (link %u)", UI().link);
        (void)WAIT(0, 300);
        bt_hp_get_debug(&b);
        SCHECK(b.suspends == a.suspends + 1u && b.remote_suspends == a.remote_suspends,
               "S5b: suspends %u -> %u, remote suspends %u -> %u (a local suspend counted as remote)", a.suspends,
               b.suspends, a.remote_suspends, b.remote_suspends);
        SCHECK((s_pev & BT_HP_PEV_REMOTE_SUSPEND) == 0u, "S5b: local suspend raised REMOTE_SUSPEND (0x%x)", s_pev);
    }
    /* S5c: the headset refuses START twice (busy with another source), later accepts */
    {
        s_pev = 0u;
        H.n_start = 0u;
        H.reject_start = 2u;
        s_feed = 1;
        SCHECK(WAIT(s_pev & BT_HP_PEV_START_FAILED, 4000), "S5c: no START_FAILED (0x%x, STARTs %u)", s_pev, H.n_start);
        s_feed = 0;                                          /* the player pauses */
        SCHECK(H.n_start == 2u && H.start_ms[1] - H.start_ms[0] >= BT_HP_START_RETRY_MS - 50u,
               "S5c: %u STARTs, retry after %u ms (want 2, >= %u)", H.n_start, H.start_ms[1] - H.start_ms[0],
               BT_HP_START_RETRY_MS);
        H.reject_start = 0u;
        (void)WAIT(0, 300);
        s_feed = 1;                                          /* play pressed again */
        SCHECK(wait_link(BT_HP_LINK_STARTED, 8000), "S5c: no START after START_FAILED (link %u)", UI().link);
        bt_hp_debug_t d;
        bt_hp_get_debug(&d);
        SCHECK(d.start_fail == 2u, "S5c: start_fail %u", d.start_fail);
    }

    /* S5d: START fails across two consecutive cycles -> resets wedged A2DP link and recovers on reconnect */
    {
        s_feed = 0;
        SCHECK(bthx_call_fn(fn_suspend, 0u, 2000u) == 0, "S5d: bt_hp_suspend");
        SCHECK(WAIT(UI().link == BT_HP_LINK_OPEN, 3000), "S5d: suspend not done (link %u)", UI().link);
        bt_hp_debug_t d0, d1;
        bt_hp_get_debug(&d0);
        uint32_t pk0 = H.pkts;
        H.n_start = 0u;
        H.reject_start = 4u;                                 /* cycle 1 (2 rejects) + cycle 2 (2 rejects) */
        s_pev = 0u;
        s_feed = 1;
        SCHECK(WAIT(s_pev & BT_HP_PEV_START_FAILED, 4000), "S5d: cycle 1 no START_FAILED");
        /* cycle 2 starts by itself at the cooldown when the ring still holds unmuted audio and demand came while
         * cycle 1 failed ("the player still waits"), and ends BT_HP_START_RETRY_MS later. Its event is taken from
         * here on: cleared only after a WAIT(0, cooldown + 300), which lasts longer than its count says, the event
         * was already gone (ec01eb3: 3 of 3 runs failed here) */
        s_pev = 0u;
        s_feed = 0;
        (void)WAIT_CLOCK(s_pev & BT_HP_PEV_START_FAILED, BT_HP_START_COOLDOWN_MS + 300u);   /* past the cooldown */
        s_feed = 1;                                          /* play pressed again (if cycle 2 has not started) */
        SCHECK(WAIT(s_pev & BT_HP_PEV_START_FAILED, 4000), "S5d: cycle 2 no START_FAILED");
        SCHECK(WAIT((bt_hp_get_debug(&d1), d1.disconnects == d0.disconnects + 1u && d1.connects == d0.connects + 1u),
                    20000),
               "S5d: wedged link did not reset+reconnect (disc %u->%u conn %u->%u link %u)",
               d0.disconnects, d1.disconnects, d0.connects, d1.connects, UI().link);
        H.reject_start = 0u;
        SCHECK(wait_link(BT_HP_LINK_STARTED, 8000) && WAIT(H.pkts > pk0 + 20u, 3000),
               "S5d: streaming did not recover (link %u pkts %u)", UI().link, H.pkts);
        bt_hp_get_debug(&d1);
        SCHECK(d1.start_fail == d0.start_fail + 4u, "S5d: start_fail %u -> %u", d0.start_fail, d1.start_fail);
        s_feed = 0;
        (void)WAIT(0, 100);
    }

    /* S5e: the player wants audio while our own SUSPEND is in flight (play pressed as the idle suspend goes out, a
     * new file, the speed dial turning audible). The stream is still STARTED then, so the demand could not START it,
     * and once it is suspended the ring is full: aout_write() takes no frames and demands nothing more. Before the
     * fix the stream stayed suspended with the player "playing": frozen position, silence, until pause + play. */
    {
        bt_hp_debug_t a, b;
        s_feed = 2;                                          /* demand only with frames written, as aout_write() */
        SCHECK(wait_link(BT_HP_LINK_STARTED, 5000), "S5e: not STARTED (link %u)", UI().link);
        (void)WAIT(0, 300);                                  /* the ring is kept full */
        bt_hp_get_debug(&a);
        SCHECK(bthx_call_fn(fn_suspend_then_demand, 0u, 2000u) == 0, "S5e: SUSPEND, then demand in the same pass");
        bool back = WAIT((bt_hp_get_debug(&b), b.suspends == a.suspends + 1u && b.starts == a.starts + 1u) &&
                         UI().link == BT_HP_LINK_STARTED, 4000);
        bt_hp_get_debug(&b);
        SCHECK(back, "S5e: demand during our SUSPEND lost: suspends %u -> %u, STARTs %u -> %u, link %u (want STARTED)",
               a.suspends, b.suspends, a.starts, b.starts, UI().link);
        uint32_t pk1 = H.pkts;
        SCHECK(WAIT(H.pkts > pk1 + 20u, 3000), "S5e: no media after the SUSPEND (%u packets)", H.pkts - pk1);
        SCHECK(b.remote_suspends == a.remote_suspends, "S5e: remote suspends %u -> %u", a.remote_suspends,
               b.remote_suspends);
        s_feed = 0;
        if (!back) {                                         /* leave the scenario as S5d did: STARTED */
            s_feed = 1;
            (void)wait_link(BT_HP_LINK_STARTED, 5000);
            s_feed = 0;
        }
        (void)WAIT(0, 100);
    }

    /* S5f: as S5e, but the SUSPEND's acknowledgement is lost and its SUSPENDED state comes after the session's 5 s
     * wait for it. The player still waits: that state is our SUSPEND, not the headset's (no REMOTE_SUSPEND, which
     * pauses the player), and the demand STARTs the stream once. Before the fix the late state was taken as the
     * headset's own SUSPEND: the player paused, no START. Repeat for a
     * recovery pause where the ack arrives but SUSPENDED is late. */
    for (unsigned recovery = 0u; recovery <= 1u; recovery++) {
        bt_hp_debug_t a, b;
        s_feed = 2;
        SCHECK(wait_link(BT_HP_LINK_STARTED, 5000), "S5f: not STARTED (link %u)", UI().link);
        (void)WAIT(0, 300);
        s_flt_app = (esp_a2d_cb_t)bth_a2dp_app_cb();
        s_flt_ack_seen = s_flt_held = 0;
        s_flt_armed = recovery ? 2 : 1;
        (void)bth_a2dp_app_cb_swap((void *)flt_cb);
        bt_hp_get_debug(&a);
        s_pev = 0u;
        uint32_t ns0 = H.n_start;
        SCHECK(bthx_call_fn(recovery ? fn_recover_pause : fn_suspend_then_demand, recovery, 2000u) == 0,
               "S5f: SUSPEND, then demand in the same pass");
        SCHECK(WAIT(s_flt_ack_seen && s_flt_held, 3000), "S5f: SUSPEND ack / state not seen (ack %d state %d)",
               s_flt_ack_seen, s_flt_held);
        s_flt_armed = 0;
        (void)bth_a2dp_app_cb_swap((void *)s_flt_app);
        (void)WAIT_CLOCK(0, 5600u);                          /* past the session's 5 s wait for the ack */
        SCHECK(UI().link == BT_HP_LINK_STARTED, "S5f: link %u after the ack timeout (want STARTED)", UI().link);
        hp_sink_t *sk = (hp_sink_t *)s_att_sink;
        SCHECK(sk && !HP_LD(&sk->pause_pending), "S5f: timed-out SUSPEND still holds new audio");
        SCHECK(s_flt_held && late_a2d(ESP_A2D_AUDIO_STATE_EVT, &s_flt_state), "S5f: late SUSPENDED not delivered");
        bool back = WAIT(UI().link == BT_HP_LINK_STARTED && H.n_start == ns0 + 1u, 4000);
        (void)WAIT(0, 500);
        bt_hp_get_debug(&b);
        SCHECK(back && H.n_start == ns0 + 1u && b.starts == a.starts + 1u,
               "S5f: the waiting player's demand did not START once after the late SUSPEND state (STARTs at the "
               "headset %u -> %u, sent %u -> %u, link %u)", ns0, H.n_start, a.starts, b.starts, UI().link);
        SCHECK(b.remote_suspends == a.remote_suspends && (s_pev & BT_HP_PEV_REMOTE_SUSPEND) == 0u,
               "S5f: the late state of our SUSPEND was taken as the headset's (remote suspends %u -> %u, events 0x%x)",
               a.remote_suspends, b.remote_suspends, s_pev);
        uint32_t pk1 = H.pkts;
        SCHECK(WAIT(H.pkts > pk1 + 20u, 3000), "S5f: no media after the late SUSPEND (%u packets)", H.pkts - pk1);
        s_feed = 0;
        if (UI().link != BT_HP_LINK_STARTED) {
            s_feed = 1;
            (void)wait_link(BT_HP_LINK_STARTED, 5000);
            s_feed = 0;
        }
        (void)WAIT(0, 100);
    }

    /* ---- S6 ---- */
    bth_log("[S6] AVRCP keys and absolute volume (heap seq %u)\n", (unsigned)bth_heap_seq());
    if (!H.avct.open) {
        l2_connect(&H.avct, 0x0017u, CID_AVCT);
    }
    SCHECK(WAIT(H.avct.open && H.avct.cfg_in && H.avct.cfg_out, 3000), "AVCTP not open");
    (void)WAIT(0, 300);
    memset((void *)s_keys, 0, sizeof(s_keys));
    avrc_key(0x44u);                                         /* PLAY */
    avrc_key(0x46u);                                         /* PAUSE */
    avrc_key(0x45u);                                         /* STOP */
    avrc_key(0x4Bu);                                         /* FORWARD */
    SCHECK(WAIT(s_keys[BT_HP_KEY_PLAY] == 1u && s_keys[BT_HP_KEY_PAUSE] == 2u && s_keys[BT_HP_KEY_NEXT] == 1u, 2000),
           "keys PLAY %u PAUSE %u (PAUSE + STOP presses: never a toggle) NEXT %u", s_keys[BT_HP_KEY_PLAY],
           s_keys[BT_HP_KEY_PAUSE], s_keys[BT_HP_KEY_NEXT]);
    SCHECK(WAIT(H.psth_acks >= 8u, 1000) && H.psth_acks == 8u, "passthrough acks %u (want 8)", H.psth_acks);
    SCHECK(WAIT(H.getcaps >= 1u && H.regs >= 1u, 3000), "absolute volume: GetCapabilities %u, registrations %u",
           H.getcaps, H.regs);
    SCHECK(WAIT(UI().abs_vol, 1000), "session did not see absolute volume");
    avrc_vol_changed(90u);
    SCHECK(WAIT(UI().bt_vol == 90u && H.regs >= 2u, 2000), "CHANGED: bt_vol %u, registrations %u", UI().bt_vol,
           H.regs);
    uint32_t sv = H.setvol;
    uint32_t cfg_saves0 = s_cfg_saves;
    s_cfg_fail_once = 1;    /* transient SD failure during the volume save */
    s_vol31_req = 10u;
    SCHECK(WAIT(H.setvol > sv && H.setvol_last == (10u * 127u + 15u) / 31u, 2000), "SetAbsoluteVolume %u (last %u)",
           H.setvol, H.setvol_last);
    SCHECK(WAIT(s_cfg_saves > cfg_saves0 && s_cfg_len >= 7u && s_cfg_blob[6] == (10u * 127u + 15u) / 31u, 5500),
           "bt_vol not saved after vol31 change (saves %u -> %u, byte %u)", cfg_saves0, s_cfg_saves,
           s_cfg_len >= 7u ? s_cfg_blob[6] : 0u);
    {
        /* VOL+ passthrough: one player key; bt_vol moves only through the player's bt_hp_set_vol31 */
        (void)WAIT(0, 100);
        uint8_t v0 = UI().bt_vol;
        avrc_key(0x41u);                                     /* VOLUME UP */
        SCHECK(WAIT(s_keys[BT_HP_KEY_VOL_UP] == 1u, 2000), "VOL_UP key %u", s_keys[BT_HP_KEY_VOL_UP]);
        SCHECK(UI().bt_vol == v0, "VOL_UP passthrough changed bt_vol %u -> %u besides the player key", v0,
               UI().bt_vol);
    }
    /* S6b: keys and events queued while no file plays are dropped when the next file starts */
    {
        s_hold = 1;
        memset((void *)s_keys, 0, sizeof(s_keys));
        s_pev = 0u;
        avrc_key(0x4Bu);                                     /* FORWARD on the menu */
        s_feed = 0;                                          /* no file plays: no demand START after the suspend */
        avdt_cmd(0x09u);                                     /* the headset suspends (taken off) */
        SCHECK(WAIT(UI().link == BT_HP_LINK_OPEN, 3000), "S6b: remote suspend not seen (link %u)", UI().link);
        (void)WAIT(0, 200);
        SCHECK(bthx_call_fn(fn_player_begin, 0u, 2000u) == 0, "bt_hp_player_begin");
        s_hold = 0;
        (void)WAIT(0, 300);
        SCHECK(s_keys[BT_HP_KEY_NEXT] == 0u && (s_pev & BT_HP_PEV_REMOTE_SUSPEND) == 0u,
               "S6b: stale NEXT %u / player events 0x%x reached the new file", s_keys[BT_HP_KEY_NEXT], s_pev);
    }

    /* S6c: our TG's playback status (design §6.6, patch 0052) */
    {
        static const uint8_t caps_ev[1] = { 0x03u };         /* EVENTS_SUPPORTED */
        static const uint8_t reg_ps[5] = { 0x01u, 0u, 0u, 0u, 0u };   /* PLAY_STATUS_CHANGED, interval 0 */
        SCHECK(bthx_call_fn(fn_play_state, BT_HP_PLAY_PAUSED, 1000u) == 0, "S6c: set paused");
        uint32_t n = H.tg_rsp;
        avrc_tg_cmd(0x01u, 0x10u, caps_ev, 1u);              /* GetCapabilities */
        SCHECK(WAIT(H.tg_rsp > n, 2000), "S6c: no GetCapabilities response");
        SCHECK(H.tg_pdu == 0x10u && H.tg_ctype == 0x0Cu && H.tg_prm[0] == 0x03u && H.tg_prm[1] == 1u &&
               H.tg_prm[2] == 0x01u, "S6c: events supported: ctype 0x%02x pdu 0x%02x count %u first 0x%02x (want "
               "STABLE, PLAY_STATUS_CHANGED only)", H.tg_ctype, H.tg_pdu, H.tg_prm[1], H.tg_prm[2]);
        n = H.tg_rsp;
        avrc_tg_cmd(0x03u, 0x31u, reg_ps, 5u);               /* RegisterNotification */
        SCHECK(WAIT(H.tg_rsp > n, 2000), "S6c: no INTERIM to RegisterNotification");
        SCHECK(H.tg_pdu == 0x31u && H.tg_ctype == 0x0Fu && H.tg_prm[0] == 0x01u && H.tg_prm[1] == BT_HP_PLAY_PAUSED,
               "S6c: INTERIM ctype 0x%02x pdu 0x%02x event 0x%02x status %u (want INTERIM, paused)", H.tg_ctype,
               H.tg_pdu, H.tg_prm[0], H.tg_prm[1]);
        n = H.tg_rsp;
        SCHECK(bthx_call_fn(fn_play_state, BT_HP_PLAY_PLAYING, 1000u) == 0, "S6c: set playing");
        SCHECK(WAIT(H.tg_rsp > n, 2000), "S6c: no CHANGED after the player resumed");
        SCHECK(H.tg_pdu == 0x31u && H.tg_ctype == 0x0Du && H.tg_prm[0] == 0x01u && H.tg_prm[1] == BT_HP_PLAY_PLAYING,
               "S6c: CHANGED ctype 0x%02x event 0x%02x status %u (want CHANGED, playing)", H.tg_ctype, H.tg_prm[0],
               H.tg_prm[1]);
        n = H.tg_rsp;
        SCHECK(bthx_call_fn(fn_play_state, BT_HP_PLAY_PAUSED, 1000u) == 0, "S6c: set paused again");
        (void)WAIT(0, 300);
        SCHECK(H.tg_rsp == n, "S6c: a second CHANGED without a registration (%u responses)", H.tg_rsp - n);
        avrc_tg_cmd(0x01u, 0x30u, caps_ev, 0u);              /* GetPlayStatus (no parameters) */
        SCHECK(WAIT(H.tg_rsp > n, 2000), "S6c: no GetPlayStatus response");
        SCHECK(H.tg_pdu == 0x30u && H.tg_ctype == 0x0Cu && H.tg_plen == 9u && H.tg_prm[0] == 0xFFu &&
               H.tg_prm[4] == 0xFFu && H.tg_prm[8] == BT_HP_PLAY_PAUSED,
               "S6c: GetPlayStatus ctype 0x%02x pdu 0x%02x len %u status %u (want STABLE, 9, length/position unknown, "
               "paused)", H.tg_ctype, H.tg_pdu, H.tg_plen, H.tg_prm[8]);
        n = H.tg_rsp;
        avrc_tg_cmd(0x03u, 0x31u, reg_ps, 5u);               /* registers again: INTERIM with the state now */
        SCHECK(WAIT(H.tg_rsp > n, 2000) && H.tg_ctype == 0x0Fu && H.tg_prm[1] == BT_HP_PLAY_PAUSED,
               "S6c: second INTERIM ctype 0x%02x status %u (want paused)", H.tg_ctype, H.tg_prm[1]);
        n = H.tg_rsp;
        SCHECK(bthx_call_fn(fn_play_state, BT_HP_PLAY_STOPPED, 1000u) == 0, "S6c: set stopped");
        SCHECK(WAIT(H.tg_rsp > n, 2000) && H.tg_ctype == 0x0Du && H.tg_prm[1] == BT_HP_PLAY_STOPPED,
               "S6c: CHANGED to stopped ctype 0x%02x status %u", H.tg_ctype, H.tg_prm[1]);
        /* the re-registration after a CHANGED repeats its state: INTERIM sent, no log line (the 4 KiB ring) */
        (void)WAIT(0, 100);
        uint32_t lines = bthx_ps_lines_logged();
        n = H.tg_rsp;
        avrc_tg_cmd(0x03u, 0x31u, reg_ps, 5u);
        SCHECK(WAIT(H.tg_rsp > n, 2000) && H.tg_ctype == 0x0Fu && H.tg_prm[1] == BT_HP_PLAY_STOPPED,
               "S6c: third INTERIM ctype 0x%02x status %u (want stopped)", H.tg_ctype, H.tg_prm[1]);
        (void)WAIT(0, 100);
        SCHECK(bthx_ps_lines_logged() == lines, "S6c: the re-registration with the state just sent logged %u lines",
               bthx_ps_lines_logged() - lines);
    }
    /* S6d: the headset registered our playback status, so its PLAY is RESUME (playing it does not pause: a wear
     * sensor's put-on PLAY after a resume on the device) */
    {
        memset((void *)s_keys, 0, sizeof(s_keys));
        avrc_key(0x44u);                                     /* PLAY */
        SCHECK(WAIT(s_keys[BT_HP_KEY_RESUME] == 1u, 2000) && s_keys[BT_HP_KEY_PLAY] == 0u,
               "S6d: PLAY after a registration: RESUME %u PLAY %u (want RESUME)", s_keys[BT_HP_KEY_RESUME],
               s_keys[BT_HP_KEY_PLAY]);
    }

    /* ---- S7 ---- */
    bth_log("[S7] headset drops the link, reconnect with the stored key (heap seq %u)\n", (unsigned)bth_heap_seq());
    s_pev = 0u;
    s_feed = 0;
    uint32_t pairings = fake_peer.pairings;
    /* a headset key queued just before the link drops (the player had not taken it yet) is dropped with the link: a
     * PLAY taken after the loss must not reach the player as a key press (privacy rule: the player's speaker fallback
     * needs a key on the device) */
    bt_hp_debug_t k0, k1;
    bt_hp_get_debug(&k0);
    s_hold = 1;
    memset((void *)s_keys, 0, sizeof(s_keys));
    avrc_key(0x44u);                                         /* PLAY */
    SCHECK(WAIT((bt_hp_get_debug(&k1), k1.avrc_keys > k0.avrc_keys), 2000), "S7: queued PLAY not seen");
    media_mtu = 690u;   /* eight SBC frames per packet for the high-rate format change below */
    peer_link_reset();                                       /* the reconnect starts at once (backoff step 0) */
    bth_rom_lock();
    fake_peer_disconnect(0x13u);
    bth_rom_unlock();
    bth_ctrl_kick();
    SCHECK(WAIT((bt_hp_get_debug(&k1), k1.disconnects > k0.disconnects), 3000), "S7: link drop not seen");
    s_hold = 0;
    SCHECK(WAIT(s_pev & BT_HP_PEV_LINK_LOST, 3000), "no LINK_LOST (0x%x)", s_pev);
    SCHECK(s_keys[BT_HP_KEY_PLAY] == 0u && s_keys[BT_HP_KEY_RESUME] == 0u && s_keys[BT_HP_KEY_PAUSE] == 0u,
           "S7: a key queued before the link loss reached the player after it (PLAY %u RESUME %u PAUSE %u)",
           s_keys[BT_HP_KEY_PLAY], s_keys[BT_HP_KEY_RESUME], s_keys[BT_HP_KEY_PAUSE]);
    bth_step("S7 reconnect", 30000u);
    SCHECK(wait_link(BT_HP_LINK_OPEN, 20000), "no reconnect (link %u)", UI().link);
    bth_step_done();
    SCHECK(fake_peer.pairings == pairings, "reconnect paired again (%u)", fake_peer.pairings);
    SCHECK(bt_hp_out_mode() == BT_HP_OUT_SPEAKER && s_cfg_blob[5] == BT_HP_OUT_SPEAKER,
           "S7: a reconnect changed the output mode set by hand (mode %u)", bt_hp_out_mode());
    SCHECK(bthx_call_fn(fn_set_out, BT_HP_OUT_HEADPHONES, 1000u) == (int)BT_HP_OUT_HEADPHONES,
           "S7: back to Headphones by hand");

    /* S7b. The media channel stays open across files. At 192 kHz mono
     * two 8-frame packets plus FIR lookahead exceed the 8,192-frame ring.
     * Re-arm the tick once across SUSPEND/START, preserving the link. */
    bth_log("[S7b] high-rate track change on a streaming headset\n");
    {
        bt_hp_debug_t before, after;
        s_feed = 1;
        SCHECK(wait_link(BT_HP_LINK_STARTED, 5000) && WAIT(H.pkts > 10u, 3000), "S7b: start");
        hp_tx_t *t = hp_tx_bd();
        SCHECK(t->fpp == 8u && t->tick_ms_eff == 20u, "S7b: initial packet geometry %u/%u", t->fpp, t->tick_ms_eff);
        bt_hp_get_debug(&before);
        s_pev = 0u;
        SCHECK(bthx_call_fn(fn_fmt, 192000u, 2000u) == 0, "S7b: new format");
        SCHECK(WAIT((bt_hp_get_debug(&after), after.starts == before.starts + 1u) &&
                    UI().link == BT_HP_LINK_STARTED, 4000), "S7b: no restart");
        SCHECK(t->fpp == 8u && t->tick_ms_eff == 17u, "S7b: new packet geometry %u/%u", t->fpp, t->tick_ms_eff);
        uint32_t first = H.pkts;
        SCHECK(WAIT(H.pkts > first + 12u, 2000), "S7b: no packets after rate change");
        SCHECK(bthx_call_fn(fn_fmt, 16000u, 2000u) == 0, "S7b: back to speech");
        SCHECK(WAIT(H.pkts > first + 24u, 2000), "S7b: speech did not resume");
        bt_hp_get_debug(&after);
        SCHECK(after.starts == before.starts + 1u && after.suspends == before.suspends + 1u &&
               after.disconnects == before.disconnects && !s_pev, "S7b: repeated restart or link event");
        media_mtu = PEER_MTU;
    }

    /* ---- S8 ---- */
    bth_log("[S8] credit stall while streaming (heap seq %u)\n", (unsigned)bth_heap_seq());
    s_feed = 1;
    SCHECK(wait_link(BT_HP_LINK_STARTED, 5000) && WAIT(H.pkts > 20u, 3000), "not streaming before the stall");
    s_pev = 0u;
    bth_rom_lock();
    fake_rom.auto_ack_acl = false;                           /* the baseband stops acknowledging: NOCP stops */
    bth_rom_unlock();
    bth_step("S8 stall", 30000u);
    SCHECK(WAIT(s_pev & BT_HP_PEV_STALLED, 4000), "no STALLED event (0x%x)", s_pev);
    s_feed = 0;
    peer_link_reset();                                       /* the stalled link's channels are gone */
    bth_rom_lock();
    fake_rom.auto_ack_acl = true;
    (void)fake_rom_ack_acl(64u);
    bth_rom_unlock();
    bth_ctrl_kick();
    SCHECK(WAIT(UI().link == BT_HP_LINK_NONE, 10000), "stalled link not closed (link %u)", UI().link);
    SCHECK(WAIT(UI().link == BT_HP_LINK_OPEN, 20000), "no reconnect after the stall (link %u)", UI().link);
    {
        bt_hp_debug_t d;
        bt_hp_get_debug(&d);
        SCHECK(d.stalls == 1u, "stalls %u", d.stalls);
        SCHECK(rom_count(0xE400u) >= 1u, "no 0406 reached the controller");
    }
    bth_step_done();

    /* ---- S8b ---- */
    bth_log("[S8b] credit stall, no Disconnection Complete: escalation restarts headphones mode (heap seq %u)\n",
            (unsigned)bth_heap_seq());
    {
        s_feed = 1;
        SCHECK(wait_link(BT_HP_LINK_STARTED, 5000) && WAIT(H.pkts > 20u, 3000), "S8b: not streaming before the stall");
        s_pev = 0u;
        bth_rom_lock();
        uint32_t stops = fake_rom.stops;
        fake_rom.auto_ack_acl = false;                       /* NOCP stops ... */
        fake_peer.defer_detach = true;                       /* ... and the 0406 never completes (ghost link) */
        bth_rom_unlock();
        bth_step("S8b stall", 40000u);
        SCHECK(WAIT(s_pev & BT_HP_PEV_STALLED, 4000), "S8b: no STALLED event (0x%x)", s_pev);
        s_feed = 0;
        bool esc = WAIT(rom_stops() != stops, BT_HP_STALL_DISC_MS + 6000u);
        SCHECK(esc, "S8b: no escalation (controller not stopped)");
        peer_link_reset();
        bth_rom_lock();
        fake_peer.defer_detach = false;
        fake_rom.auto_ack_acl = true;
        bth_rom_unlock();
        SCHECK(WAIT(UI().state == BT_HP_ST_READY && UI().link == BT_HP_LINK_OPEN, 30000),
               "S8b: headphones mode not back and reconnected (state %u link %u)", UI().state, UI().link);
        bth_step_done();
        controller_clean("S8b");
    }

    /* ---- S8c ---- */
    bth_log("[S8c] a second dead link inside the restart interval: wait for the supervision timeout, reconnect "
            "(heap seq %u)\n", (unsigned)bth_heap_seq());
    {
        /* the headset goes out of range again within BT_HP_AUTO_RESTART_MIN_MS of S8b's restart. No second restart is
         * allowed; before the fix the session then ended FAULTED at BT_HP_STALL_DISC_MS (headphones mode off: no
         * reconnect when the headset came back, the player's play press said "not connected" until the file was
         * opened again). The ROM reports a dead link at its supervision timeout (20 s fixed, 20-40 s seen on
         * silicon): the session waits for that and reconnects by itself. */
        s_feed = 1;
        SCHECK(wait_link(BT_HP_LINK_STARTED, 5000) && WAIT(H.pkts > 20u, 3000), "S8c: not streaming before the stall");
        s_pev = 0u;
        bth_rom_lock();
        uint32_t stops = fake_rom.stops;
        fake_rom.auto_ack_acl = false;
        fake_peer.defer_detach = true;
        bth_rom_unlock();
        bth_step("S8c stall", 90000u);
        SCHECK(WAIT(s_pev & BT_HP_PEV_STALLED, 4000), "S8c: no STALLED event (0x%x)", s_pev);
        s_feed = 0;
        (void)WAIT_CLOCK(UI().state != BT_HP_ST_READY, BT_HP_STALL_DISC_MS + 3000u);
        SCHECK(UI().state == BT_HP_ST_READY && UI().link == BT_HP_LINK_STALLED && rom_stops() == stops,
               "S8c: a second stall inside the restart interval ended headphones mode (state %u link %u, controller "
               "stops %u -> %u)", UI().state, UI().link, stops, rom_stops());
        peer_link_reset();
        bth_rom_lock();
        fake_peer.defer_detach = false;
        fake_rom.auto_ack_acl = true;
        (void)fake_rom_ack_acl(64u);
        fake_peer_disconnect(0x08u);                         /* Disconnection Complete: connection timeout */
        bth_rom_unlock();
        bth_ctrl_kick();
        SCHECK(WAIT(UI().state == BT_HP_ST_READY && UI().link == BT_HP_LINK_OPEN, 30000),
               "S8c: no reconnect after the dead link was reported (state %u link %u)", UI().state, UI().link);
        bth_step_done();
        if (UI().state != BT_HP_ST_READY) {                  /* unfixed: bring the session back for the next steps */
            bth_rom_lock();
            fake_peer.defer_detach = false;
            fake_rom.auto_ack_acl = true;
            bth_rom_unlock();
            peer_link_reset();
            if (start_ready("S8c recover")) {
                (void)wait_link(BT_HP_LINK_OPEN, 20000);
            }
        }
    }

    /* ---- S9 ---- */
    bth_log("[S9] headset lost its key, window closed: Just Works refused (heap seq %u)\n", (unsigned)bth_heap_seq());
    {
        bt_hp_debug_t d1;
        bt_hp_get_debug(&d1);
        peer_link_reset();
        bth_rom_lock();
        fake_peer.has_key = false;
        fake_peer_disconnect(0x13u);
        bth_rom_unlock();
        bth_ctrl_kick();
        SCHECK(WAIT(UI().link == BT_HP_LINK_NONE, 3000), "link not down");
        bth_step("S9 refused", 30000u);
        bt_hp_debug_t d2;
        SCHECK(WAIT((bt_hp_get_debug(&d2), d2.jw_refused > d1.jw_refused), 15000), "Just Works not refused");
        SCHECK(fake_peer.host_rejects >= 1u || d2.jw_refused >= 1u, "host did not reject the confirmation");
        SCHECK(!wait_link(BT_HP_LINK_OPEN, 2000), "opened without pairing");
        /* what the user is told: "Pair headset again" (the failed pairing removed our key too: no reconnect can
         * work), not the "Connection failed" of the A2DP close that follows it (before the fix that one was the last
         * message: neither the headphones screen nor the play toast said that pairing is needed) */
        SCHECK(WAIT(UI().link == BT_HP_LINK_NONE, 3000) && UI().msg == BT_HP_MSG_PAIR_AGAIN && !UI().reconnecting,
               "S9: last message %u (want %u PAIR_AGAIN), link %u, reconnecting %u", UI().msg, BT_HP_MSG_PAIR_AGAIN,
               UI().link, UI().reconnecting);
        bth_step_done();
        bth_rom_lock();
        fake_peer_set_key(fake_peer.key);                    /* the headset finds its key again */
        bth_rom_unlock();
    }

    /* ---- S9b ---- (review: a headset that holds another key for us, e.g. after the bond file's SD card was swapped)
     * Our stored key is tried and the headset answers Authentication Failure (0x05). Bluedroid reported no
     * authentication result outside a pairing, so the "refused twice" rule never counted it: every reconnect and every
     * play press ended as "Connection failed", for ever (patch 0051). */
    bth_log("[S9b] headset holds another key: Authentication Failure on two reconnects -> PAIR_AGAIN (heap seq %u)\n",
            (unsigned)bth_heap_seq());
    {
        peer_link_reset();
        SCHECK(bthx_call_fn(fn_pair_hp, 1u, 2000u) == 0, "S9b: pick the headset again after S9");
        bth_step("S9b connect", 30000u);
        SCHECK(wait_link(BT_HP_LINK_OPEN, 20000), "S9b: not OPEN (link %u)", UI().link);
        bth_step_done();
        uint8_t k_ok[16], k_other[16];
        peer_link_reset();
        bth_rom_lock();
        memcpy(k_ok, fake_peer.key, 16u);
        for (uint32_t i = 0u; i < 16u; i++) {
            k_other[i] = (uint8_t)(k_ok[i] ^ 0xA5u);
        }
        fake_peer_set_key(k_other);
        fake_peer.mismatch_status = 0x05u;
        uint32_t kr0 = fake_peer.host_key_replies, af0 = fake_peer.auth_fail, pr0 = fake_peer.pairings;
        fake_peer_disconnect(0x13u);
        bth_rom_unlock();
        bth_ctrl_kick();
        SCHECK(WAIT(UI().link == BT_HP_LINK_NONE, 3000), "S9b: link not down");
        bth_step("S9b refused key", 60000u);
        bool again = WAIT(UI().msg == BT_HP_MSG_PAIR_AGAIN, 30000);
        SCHECK(again && !UI().reconnecting && UI().link == BT_HP_LINK_NONE,
               "S9b: no PAIR_AGAIN after the headset refused the stored key (msg %u reconnecting %u link %u, key "
               "replies %u -> %u, auth failures %u -> %u)", UI().msg, UI().reconnecting, UI().link, kr0,
               fake_peer.host_key_replies, af0, fake_peer.auth_fail);
        SCHECK(fake_peer.host_key_replies >= kr0 + 2u && fake_peer.auth_fail >= af0 + 2u && fake_peer.pairings == pr0,
               "S9b: want the stored key tried and refused twice, no pairing (key replies %u -> %u, failures %u -> "
               "%u, pairings %u -> %u)", kr0, fake_peer.host_key_replies, af0, fake_peer.auth_fail, pr0,
               fake_peer.pairings);
        uint32_t cr0 = fake_peer.host_creates;
        (void)WAIT(0, 12000);                                /* past the next back-off steps (10 s) */
        SCHECK(fake_peer.host_creates == cr0 && !UI().reconnecting && UI().msg == BT_HP_MSG_PAIR_AGAIN,
               "S9b: paged again after PAIR_AGAIN (creates %u -> %u, reconnecting %u, msg %u)", cr0,
               fake_peer.host_creates, UI().reconnecting, UI().msg);
        /* the key stays after PAIR_AGAIN: each play press (connect without pairing) tries it once more and must say
         * "Pair headset again" again. The refusal count saturates: before, the 254th press after PAIR_AGAIN wrapped the
         * uint8_t to 0 and that press ended as "Connection failed" with the reconnects running again. */
        bth_step_done();
        bth_step("S9b play presses", 300000u);
        uint32_t presses = 0u;
        bool still = true;
        for (; presses < 260u && still; presses++) {
            uint32_t af = fake_peer.auth_fail;
            still = bthx_call_fn(fn_connect_last_nopair, 0u, 2000u) == 0 && WAIT(fake_peer.auth_fail > af, 5000) &&
                    WAIT(UI().link == BT_HP_LINK_NONE && !fake_peer.connected, 5000) &&
                    UI().msg == BT_HP_MSG_PAIR_AGAIN && !UI().reconnecting;
        }
        SCHECK(still, "S9b: play press %u after PAIR_AGAIN: msg %u (want %u PAIR_AGAIN), reconnecting %u", presses,
               UI().msg, BT_HP_MSG_PAIR_AGAIN, UI().reconnecting);
        bth_step_done();
        bth_rom_lock();
        fake_peer.mismatch_status = 0u;
        fake_peer_set_key(k_ok);                             /* the matching card again */
        bth_rom_unlock();
    }

    /* ---- S10 ---- */
    bth_log("[S10] teardown with a frozen headset while streaming, then a second cycle (heap seq %u)\n", (unsigned)bth_heap_seq());
    peer_link_reset();
    SCHECK(bthx_call_fn(fn_pair_hp, 1u, 2000u) == 0, "connect for S10 (picked again after S9's PAIR_AGAIN)");
    bth_step("S10 connect", 30000u);
    SCHECK(wait_link(BT_HP_LINK_OPEN, 20000), "S10 not OPEN (link %u)", UI().link);
    s_feed = 1;
    SCHECK(wait_link(BT_HP_LINK_STARTED, 5000), "S10 not STARTED");
    if (!H.avct.open) {
        l2_connect(&H.avct, 0x0017u, CID_AVCT);              /* AVCTP up too: its link block must not leak (A6) */
    }
    SCHECK(WAIT(H.avct.open && H.avct.cfg_in && H.avct.cfg_out, 3000), "S10: AVCTP not open");
    bth_step_done();
    (void)WAIT(0, 300);
    /* ---- S10a ---- (review STEP10 C13) late A2DP events of another device while streaming: the session ignores or
     * closes them, and the BTC callback must leave the stream's transmitter alone (before: a DISCONNECTED stopped the
     * tick, a CONNECTED replaced the connection handle, an AUDIO_CFG the encoder configuration) */
    bth_log("[S10a] late A2DP events of another device while streaming (heap seq %u)\n", (unsigned)bth_heap_seq());
    {
        static const uint8_t other[6] = { 0x00u, 0x1Bu, 0xDCu, 0x5Au, 0x5Au, 0x01u };
        bth_step("S10a late events", 20000u);
        uint32_t rate0 = UI().rate;
        esp_a2d_cb_param_t p;
        memset(&p, 0, sizeof(p));
        p.audio_cfg.mcc.type = ESP_A2D_MCT_SBC;
        memcpy(&p.audio_cfg.mcc.cie, H.cfg_cie, 4u);
        ((uint8_t *)&p.audio_cfg.mcc.cie)[0] = (uint8_t)((H.cfg_cie[0] & 0x0Fu) | 0x20u);   /* 44.1 kHz, not 48 */
        memcpy(p.audio_cfg.remote_bda, other, 6u);
        SCHECK(late_a2d(ESP_A2D_AUDIO_CFG_EVT, &p), "S10a: AUDIO_CFG not delivered");
        memset(&p, 0, sizeof(p));
        p.conn_stat.state = ESP_A2D_CONNECTION_STATE_CONNECTED;
        memcpy(p.conn_stat.remote_bda, other, 6u);
        p.conn_stat.conn_hdl = ESP_A2D_INVALID_CONN_HDL;  /* the session's close of it is refused: B is not touched */
        p.conn_stat.audio_mtu = 300u;
        SCHECK(late_a2d(ESP_A2D_CONNECTION_STATE_EVT, &p), "S10a: CONNECTED not delivered");
        uint32_t p0 = H.pkts;
        SCHECK(WAIT(H.pkts > p0 + 20u, 2000), "S10a: the stream stopped after another device's CONNECTED (%u pkts)",
               H.pkts - p0);
        p.conn_stat.state = ESP_A2D_CONNECTION_STATE_DISCONNECTED;
        p.conn_stat.disc_rsn = ESP_A2D_DISC_RSN_ABNORMAL;
        SCHECK(late_a2d(ESP_A2D_CONNECTION_STATE_EVT, &p), "S10a: DISCONNECTED not delivered");
        p0 = H.pkts;
        SCHECK(WAIT(H.pkts > p0 + 20u, 2000), "S10a: the stream stopped after another device's DISCONNECTED (%u pkts)",
               H.pkts - p0);
        SCHECK(UI().link == BT_HP_LINK_STARTED, "S10a: link %u after the late events", UI().link);
        SCHECK(UI().rate == rate0, "S10a: another device's AUDIO_CFG applied (rate %u, was %u)", UI().rate, rate0);
        SCHECK(H.hdr_err == 0u && H.dec_err == 0u && H.len_err == 0u, "S10a: media errors hdr %u dec %u len %u",
               H.hdr_err, H.dec_err, H.len_err);
        bth_step_done();
    }
    H.frozen = 1u;                                           /* nothing answers any more (L2CAP, AVDTP, AVCTP) */
    bth_rom_lock();
    fake_rom.auto_ack_acl = false;
    fake_peer.defer_detach = true;
    bth_rom_unlock();
    s_feed = 0;
    /* STEP10 A6: patch 0039's local close must not depend on an allocation (before 0043 it posted a BT_HDR from
     * BTU_TASK; without it the stream waited for the frozen peer: A2DP deinit timeout, job rc 5) */
    bth_heap_fail_task_size("BTU_TASK", 8u);                 /* sizeof(BT_HDR): 4 x UINT16, no payload */
    stop_session("S10 frozen stop");
    bth_heap_fail_task_size(NULL, 0u);
    bth_log("    S10: %llu BT_HDR-sized BTU allocations failed during the frozen stop\n",
            (unsigned long long)bth_heap_task_size_injected());
    SCHECK(bthx_profile_down_rc() == 0u, "S10: profile teardown rc %u (A2DP deinit not confirmed)",
           bthx_profile_down_rc());
    bth_rom_lock();
    fake_peer.defer_detach = false;
    fake_rom.auto_ack_acl = true;
    bth_rom_unlock();
    H.frozen = 0u;
    controller_clean("S10");
    bth_log("[S10b] second cycle (heap seq %u)\n", (unsigned)bth_heap_seq());
    {
        /* A frozen-peer teardown left AVDTP's stream and signalling blocks (and AVCTP's link block) of that link
         * behind until patch 0043; a clean cycle after it adds nothing either way. */
        free(H.pcm);                                         /* the receiver's buffer, not the session's */
        H.pcm = NULL;
        H.pcm_cap = H.pcm_n = 0u;
        sbase_t after_frozen = ssnap(), now2;
        if (start_ready("S10b start")) {
            stop_session("S10b stop");
        }
        int clean = ssettle(&after_frozen, &now2);
        SCHECK(clean, "S10b: a clean cycle after the frozen teardown changed the heap: %zu B / %zu blocks (was %zu / %zu)",
               now2.bytes, now2.blocks, after_frozen.bytes, after_frozen.blocks);
        known_leak_blocks = after_frozen.blocks > base.blocks ? after_frozen.blocks - base.blocks : 0u;
        known_leak_bytes = after_frozen.bytes > base.bytes ? after_frozen.bytes - base.bytes : 0u;
        bth_log("    S10: frozen teardowns left %zu blocks / %zu B (btc's resident connect queue)\n", known_leak_blocks,
                known_leak_bytes);
        /* two frozen-peer teardowns in this run (S8b's stall escalation, S10 with AVCTP up): AVDT_Deregister /
         * AVCT_Deregister free the dead link's AVDTP stream/channel blocks and AVCTP link block (patch 0043, STEP10
         * A6; before: 31+ blocks / 3.4+ KB). What stays is btc's profile connect queue, allocated once (1 block). */
        SCHECK(known_leak_blocks <= 1u && known_leak_bytes <= 64u, "frozen teardowns left %zu blocks / %zu B",
               known_leak_blocks, known_leak_bytes);
    }

    /* ---- S10c ---- (review STEP10) */
    bth_log("[S10c] headphones mode off: Forget refused (bond kept), Just Works refused (heap seq %u)\n",
            (unsigned)bth_heap_seq());
    {
        SCHECK(UI().state == BT_HP_ST_OFF && UI().has_last, "S10c: want OFF with a remembered headset (state %u last %u)",
               UI().state, UI().has_last);
        /* C8: with BT off the link key cannot be removed, so the headset must stay listed (Forget again later) */
        SCHECK(bthx_call_fn(fn_forget, 0u, 2000u) != 0 && UI().has_last, "S10c: Forget with BT off accepted (last %u)",
               UI().has_last);
        /* C4 / A3: no headphones session -> the patch 0036 hook refuses Just Works (phone mode never keeps it) */
        SCHECK(openfw_just_works_allowed(s_hp_bda) == 0, "S10c: Just Works allowed with no headphones session");
    }
    if (s_fail) {
        goto out;
    }

    int s12_bonds = -1;
    /* ---- S11 ---- (review STEP10 C3, A3) */
    bth_log("[S11] C3: RNG latch read by the Just Works hook between polls; A3: a MITM bond survives a Just Works "
            "re-pair and its failure (patch 0042) (heap seq %u)\n", (unsigned)bth_heap_seq());
    {
        fake_peer_cfg_t c2;
        hp_peer_cfg(&c2, k_hp2_wire);
        memcpy(c2.name, "HP-Disp", 7);
        c2.ignores_pages = true;                             /* C3: the window stays open, nothing pairs */
        bth_rom_lock();
        fake_peer_init(&c2);
        bth_rom_unlock();
        bt_hp_debug_t d0, d1;
        if (!start_ready("S11 start")) {
            goto out;
        }
        /* the start reconnects to S3's headset, which is not the scripted peer now: that page times out */
        SCHECK(WAIT((bt_hp_get_debug(&d0), d0.connect_fail >= 1u && UI().link == BT_HP_LINK_NONE), 15000),
               "S11: reconnect to the old headset did not fail (link %u)", UI().link);
        bt_hp_get_debug(&d0);
        SCHECK(bthx_call_fn(fn_pair_hp2, 1u, 2000u) == 0, "S11: pick HP-Disp (pair)");
        SCHECK(WAIT((bt_hp_get_debug(&d1), d1.connect_fail > d0.connect_fail && UI().link == BT_HP_LINK_NONE), 15000),
               "S11: page to HP-Disp did not time out (link %u)", UI().link);
        /* the window is open for HP-Disp and the last poll found the gate holding; the pool runs dry now */
        SCHECK(bthx_call_fn(fn_jw_after_starve, 0u, 2000u) == 0,
               "S11 C3: Just Works allowed after the ROM RNG pool ran dry since the last poll");
        stop_session("S11 stop (C3)");

        /* A3: HP-Disp pairs with numeric comparison: an authenticated (MITM) key, bonded */
        c2.ignores_pages = false;
        c2.io_cap = 0x01;                                    /* DisplayYesNo */
        c2.auth_req = 0x05;                                  /* general bonding, MITM */
        c2.key_type = 0x05;                                  /* authenticated combination P-192 */
        c2.numeric = 314159u;
        bth_rom_lock();
        fake_peer_init(&c2);
        bth_rom_unlock();
        if (!start_ready("S11 start (A3)")) {
            goto out;
        }
        SCHECK(WAIT((bt_hp_get_debug(&d0), d0.connect_fail >= 1u && UI().link == BT_HP_LINK_NONE), 15000),
               "S11: reconnect to the old headset did not fail (link %u)", UI().link);
        peer_link_reset();
        SCHECK(bthx_call_fn(fn_pair_hp2, 1u, 2000u) == 0, "S11: pick HP-Disp (pair, numeric comparison)");
        bth_step("S11 MITM pairing", 30000u);
        bool open = wait_link(BT_HP_LINK_OPEN, 20000);
        bth_step_done();
        SCHECK(open && fake_peer.pairings == 1u && fake_peer.host_confirms == 1u,
               "S11: numeric comparison pairing (open %d pairings %u confirms %u)", open, fake_peer.pairings,
               fake_peer.host_confirms);
        /* picked by address, no search: the name is asked over the link and remembered (user report 2026-11-25:
         * the Forget row showed the MAC) */
        SCHECK(WAIT(strcmp(UI().last_name, "HP-Disp") == 0 && strcmp(UI().target_name, "HP-Disp") == 0, 5000),
               "S11: remembered name '%s' target '%s' (want HP-Disp)", UI().last_name, UI().target_name);
        uint8_t k2[16];
        memcpy(k2, fake_peer.key, 16u);
        SCHECK(bthx_call_fn(fn_disconnect, 0u, 2000u) == 0, "S11: disconnect HP-Disp");
        SCHECK(WAIT(UI().link == BT_HP_LINK_NONE && !fake_peer.connected, 10000), "S11: HP-Disp link not down");
        if (s_fail) {
            goto out;
        }
        /* the same address now pairs as NoInputNoOutput without the key (a spoofer, or the headset reset): our
         * authentication gets Key Missing, BTM retries with SSP, Just Works comes inside the picked device's open
         * window. 0042 refuses it before a key exists; the failed pairing (0x05) leaves the stored bond alone. */
        fake_peer_cfg_t cj = c2;
        cj.io_cap = 0x03;
        cj.auth_req = 0x04;
        cj.key_type = 0x04;
        cj.numeric = 271828u;                                /* the fake LM derives the key from it: a different key */
        /* the reconnect does not read page 1 again, so the modelled ROM slot would pick legacy PIN (rejected anyway);
         * the case here is the SSP Just Works one */
        cj.rom_auth_decision = false;
        bth_rom_lock();
        fake_peer_init(&cj);
        bth_rom_unlock();
        peer_link_reset();
        bt_hp_get_debug(&d0);
        SCHECK(bthx_call_fn(fn_pair_hp2, 1u, 2000u) == 0, "S11: pick HP-Disp again (pair)");
        bth_step("S11 Just Works over a MITM bond", 30000u);
        SCHECK(WAIT(fake_peer.host_rejects >= 1u || fake_peer.pairings > 0u, 15000),
               "S11 A3: no confirmation reply (rejects %u pairings %u)", fake_peer.host_rejects, fake_peer.pairings);
        SCHECK(fake_peer.host_key_replies >= 1u && fake_peer.io_cap_requests >= 1u && fake_peer.pin_requests == 0u,
               "S11 A3: want stored key tried, then SSP (key replies %u io cap %u pin %u)", fake_peer.host_key_replies,
               fake_peer.io_cap_requests, fake_peer.pin_requests);
        SCHECK(fake_peer.pairings == 0u && fake_peer.host_confirms == 0u,
               "S11 A3: Just Works key made over the stored MITM key (pairings %u confirms %u)", fake_peer.pairings,
               fake_peer.host_confirms);
        SCHECK(!wait_link(BT_HP_LINK_OPEN, 2000), "S11 A3: opened after a refused Just Works");
        bth_step_done();
        SCHECK(bthx_call_fn(fn_disconnect, 0u, 2000u) == 0, "S11: disconnect after the refusal");
        SCHECK(WAIT(UI().link == BT_HP_LINK_NONE && !fake_peer.connected, 10000), "S11: link not down after refusal");
        stop_session("S11 stop (A3)");

        /* the real headset (its MITM key) comes back after a restart: the stored bond reconnects it, no pairing */
        bth_rom_lock();
        fake_peer_init(&c2);
        fake_peer_set_key(k2);
        bth_rom_unlock();
        peer_link_reset();
        if (!start_ready("S11 restart (A3)")) {
            goto out;
        }
        bth_step("S11 reconnect with the MITM key", 30000u);
        open = wait_link(BT_HP_LINK_OPEN, 20000);
        bth_step_done();
        SCHECK(open && fake_peer.pairings == 0u && memcmp(fake_peer.host_key, k2, 16u) == 0,
               "S11 A3: stored MITM bond lost or replaced (open %d pairings %u key %s)", open, fake_peer.pairings,
               memcmp(fake_peer.host_key, k2, 16u) == 0 ? "same" : "different");
        s12_bonds = bthx_call_fn(fn_bond_num, 0u, 2000u);   /* S12c expects these back (S3's headset, HP-Disp) */
        SCHECK(bthx_call_fn(fn_check_picker, 0, 2000u) == 3 && UI().link == BT_HP_LINK_OPEN,
               "S11: saved picker lost a headset or disturbed the active connection");
        /* Only the second peer is in range. The first must be paged after
         * disconnect, without opening pairing or changing the saved default. */
        bt_hp_get_debug(&d0);
        SCHECK(bthx_call_fn(fn_pick_first_saved, 0, 2000u) == 0, "S11: switch rejected");
        SCHECK(WAIT((bt_hp_get_debug(&d1), d1.connect_fail > d0.connect_fail), 15000),
               "S11: switch never paged the absent headset");
        bt_hp_ui_t switched = UI();
        SCHECK(!switched.pairing && !memcmp(switched.last, s_hp2_bda, 6u) &&
               d1.disconnects > d0.disconnects, "S11: failed switch changed the default or opened pairing");
        stop_session("S11 stop (A3 reconnect)");
    }
    if (s_fail) {
        goto out;
    }

    /* ---- S12 ---- silicon 2026-11-25: bt_hp_bonds.bin 152 -> 43 B on the first headphones start of a boot */
    bth_log("[S12] a bond file this session cannot take over is never replaced (heap seq %u)\n", (unsigned)bth_heap_seq());
    {
        static uint8_t good[BT_STORE_IMAGE_MAX], bad[BT_STORE_IMAGE_MAX], now_img[BT_STORE_IMAGE_MAX];
        int gn = bthx_read_root_file("bt_hp_bonds.bin", good, sizeof(good));
        uint8_t k_good[16];                                  /* HP-Disp's key in `good` (S11) */
        bth_rom_lock();
        memcpy(k_good, fake_peer.key, 16u);
        bth_rom_unlock();
        uint32_t cfg_len = gn > 0 ? bts1_value_len(good, (uint32_t)gn, "bt_cfg_key0") : 0u;
        SCHECK(gn > 0 && cfg_len > 0u && UI().state == BT_HP_ST_OFF, "S12: no bond file with a config (%d B, cfg %u)",
               gn, cfg_len);
        if (gn > 0 && cfg_len > 0u) {
            /* S12a: torn / corrupted image (digest), as a different store version would be: bt_store_load rejects it,
             * the store starts empty and btc_config_init() saves that empty config at once */
            memcpy(bad, good, (size_t)gn);
            bad[gn - 1] ^= 0x5Au;
            SCHECK(put_bond_file(bad, (uint32_t)gn), "S12a: could not plant the corrupted image");
            uint32_t w0 = bthx_bond_writes();
            if (start_ready("S12a start")) {
                (void)WAIT(0, 500);                          /* flush requests of the start's config save */
                stop_session("S12a stop");
            }
            int nn = bthx_read_root_file("bt_hp_bonds.bin", now_img, sizeof(now_img));
            SCHECK(nn == gn && memcmp(now_img, bad, (size_t)gn) == 0,
                   "S12a: rejected bond file replaced (%d B -> %d B, writes %u -> %u)", gn, nn, w0, bthx_bond_writes());
            /* S12b: a valid image whose config Bluedroid cannot parse (config_parse's buffer allocation fails):
             * btc_config_init() started unconfigured and saved the empty config over the bonds */
            SCHECK(put_bond_file(good, (uint32_t)gn), "S12b: could not restore the image");
            bth_heap_fail_size((size_t)cfg_len + 1u);       /* config_parse: osi_calloc(buf_size + 1) (patch 0032; 0045 then skips the save) */
            w0 = bthx_bond_writes();
            if (start_ready("S12b start")) {
                SCHECK(bth_heap_fail_size_pending() == 0u, "S12b: the config buffer allocation was not reached");
                SCHECK(bthx_call_fn(fn_bond_num, 0u, 2000u) == 0, "S12b: bonds loaded although the parse failed");
                (void)WAIT(0, 500);
                stop_session("S12b stop");
            }
            bth_heap_fail_size(0u);
            nn = bthx_read_root_file("bt_hp_bonds.bin", now_img, sizeof(now_img));
            SCHECK(nn == gn && memcmp(now_img, good, (size_t)gn) == 0,
                   "S12b: bond file replaced after a config parse failure (%d B -> %d B, writes %u -> %u)", gn, nn, w0,
                   bthx_bond_writes());
            /* S12c: the next start takes the file over again: the headset's bond is back */
            if (start_ready("S12c start")) {
                int nb = bthx_call_fn(fn_bond_num, 0u, 2000u);
                SCHECK(nb == s12_bonds, "S12c: the stored bonds were not loaded (%d of %d)", nb, s12_bonds);
                stop_session("S12c stop");
            }
            nn = bthx_read_root_file("bt_hp_bonds.bin", now_img, sizeof(now_img));
            SCHECK(nn > 0 && bts1_value_len(now_img, (uint32_t)nn, "bt_cfg_key0") == cfg_len,
                   "S12c: bond file changed by a clean session (%d B)", nn);
            /* S12d: a bond file that every start rejects (bit rot on the card, a foreign file) is never loaded and,
             * since S12a's hold, never written: before the fix a new pairing lived in RAM until the session stopped,
             * and the next start asked for pairing again, for ever, with no way out on the device. A pairing the user
             * makes on purpose (picked headset, open window) replaces the unusable file. */
            SCHECK(put_bond_file(bad, (uint32_t)gn), "S12d: could not plant the corrupted image");
            peer_link_reset();
            if (start_ready("S12d start")) {
                SCHECK(WAIT(UI().msg == BT_HP_MSG_PAIR_AGAIN, 5000) && UI().link == BT_HP_LINK_NONE,
                       "S12d: no PAIR_AGAIN with the remembered headset's key not loaded (msg %u link %u)", UI().msg,
                       UI().link);
                uint32_t pr0 = fake_peer.pairings;
                SCHECK(bthx_call_fn(fn_pair_hp2, 1u, 2000u) == 0, "S12d: pick the headset (pair)");
                bth_step("S12d pairing", 90000u);
                bool open = wait_link(BT_HP_LINK_OPEN, 20000);
                bth_step_done();
                SCHECK(open && fake_peer.pairings == pr0 + 1u, "S12d: pairing (open %d pairings %u -> %u)", open, pr0,
                       fake_peer.pairings);
                stop_session("S12d stop");
            }
            nn = bthx_read_root_file("bt_hp_bonds.bin", now_img, sizeof(now_img));
            SCHECK(nn > 0 && !(nn == gn && memcmp(now_img, bad, (size_t)gn) == 0),
                   "S12d: the new pairing was not saved (the rejected bond file is still on the card, %d B)", nn);
            peer_link_reset();
            if (start_ready("S12d restart")) {
                uint32_t pr1 = fake_peer.pairings;
                bth_step("S12d reconnect", 90000u);
                bool open = wait_link(BT_HP_LINK_OPEN, 20000);
                bth_step_done();
                SCHECK(open && fake_peer.pairings == pr1,
                       "S12d: no reconnect with the saved bond after a restart (open %d msg %u pairings %u -> %u)", open,
                       UI().msg, pr1, fake_peer.pairings);
                stop_session("S12d restart stop");
            }
            /* S12e / S12f (review): a GOOD file with two bonds that this start could not read (SD read error) or use
             * (patch 0045: Bluedroid's config parse out of memory). The user pairs on purpose, as PAIR_AGAIN asks: that
             * pairing lasts the session, the file is not replaced, and the next clean start has both bonds again
             * (before, the pairing lifted the hold and the file became the one new bond: S3's headset lost). */
            for (int v = 0; v < 2; v++) {
                const char *tag = v == 0 ? "S12e" : "S12f";
                SCHECK(put_bond_file(good, (uint32_t)gn), "%s: could not plant the two-bond image", tag);
                peer_link_reset();
                if (v == 0) {
                    bthx_store_as_after_boot();              /* the first start of a boot: the store is empty */
                    bthx_fail_bond_reads(1);
                } else {
                    bth_heap_fail_size((size_t)cfg_len + 1u);
                }
                bool up = start_ready(v == 0 ? "S12e start (read error)" : "S12f start (config parse failure)");
                bthx_fail_bond_reads(0);
                bth_heap_fail_size(0u);
                if (up) {
                    SCHECK(bthx_call_fn(fn_bond_num, 0u, 2000u) == 0, "%s: bonds loaded although the start failed",
                           tag);
                    (void)WAIT(UI().msg == BT_HP_MSG_PAIR_AGAIN, 5000);
                    uint32_t pr0 = fake_peer.pairings;
                    SCHECK(bthx_call_fn(fn_pair_hp2, 1u, 2000u) == 0, "%s: pick the headset (pair)", tag);
                    bth_step(v == 0 ? "S12e pairing" : "S12f pairing", 90000u);
                    bool open = wait_link(BT_HP_LINK_OPEN, 20000);
                    bth_step_done();
                    SCHECK(open && fake_peer.pairings == pr0 + 1u, "%s: pairing (open %d pairings %u -> %u)", tag, open,
                           pr0, fake_peer.pairings);
                    (void)WAIT(0, 500);                      /* flush requests */
                    stop_session(v == 0 ? "S12e stop" : "S12f stop");
                }
                int nn = bthx_read_root_file("bt_hp_bonds.bin", now_img, sizeof(now_img));
                SCHECK(nn == gn && memcmp(now_img, good, (size_t)gn) == 0,
                       "%s: the two-bond file was replaced by a pairing after a transient load failure (%d B -> %d B)",
                       tag, gn, nn);
                bth_rom_lock();
                fake_peer_set_key(k_good);                   /* the headset as it was paired in the file */
                bth_rom_unlock();
                peer_link_reset();
                if (start_ready(v == 0 ? "S12e restart" : "S12f restart")) {
                    int nb = bthx_call_fn(fn_bond_num, 0u, 2000u);
                    SCHECK(nb == s12_bonds, "%s: the file's bonds not loaded at the next start (%d of %d)", tag, nb,
                           s12_bonds);
                    bth_step(v == 0 ? "S12e reconnect" : "S12f reconnect", 90000u);
                    bool open = wait_link(BT_HP_LINK_OPEN, 20000);
                    bth_step_done();
                    SCHECK(open, "%s: no reconnect with the file's key after a clean start (msg %u)", tag, UI().msg);
                    stop_session(v == 0 ? "S12e restart stop" : "S12f restart stop");
                }
            }
        }
    }

    /* ---- S13 ---- (user report 2026-11-25) Forget: the bond, the remembered headset (also on the card) and the
     * reconnects go; no page to it afterwards */
    bth_log("[S13] no key for the remembered headset: no reconnect, PAIR_AGAIN; Forget clears it (heap seq %u)\n",
            (unsigned)bth_heap_seq());
    if (start_ready("S13a start")) {
        /* S13a: bt_hp_cfg.bin names a headset whose key is gone (user report: Forget had removed the bond and left
         * the name; every reconnect paged it, SSP refused without a window, auth st=9, again and again). The key is
         * removed behind the session's back here: the link drops and the session wants to reconnect. */
        SCHECK(UI().has_last, "S13a: no remembered headset");
        SCHECK(wait_link(BT_HP_LINK_OPEN, 20000), "S13a: the remembered headset did not reconnect (link %u)", UI().link);
        int nb0 = bthx_call_fn(fn_bond_num, 0u, 2000u);
        SCHECK(bthx_call_fn(fn_remove_last_bond, 0u, 2000u) == 0, "S13a: bond removal not posted");
        SCHECK(WAIT(UI().link == BT_HP_LINK_NONE && bthx_call_fn(fn_bond_num, 0u, 2000u) == nb0 - 1, 5000),
               "S13a: link %u bonds %d (was %d)", UI().link, bthx_call_fn(fn_bond_num, 0u, 2000u), nb0);
        SCHECK(WAIT(UI().msg == BT_HP_MSG_PAIR_AGAIN, 5000), "S13a: no PAIR_AGAIN (msg %u)", UI().msg);
        bt_hp_debug_t a0, a1;
        bt_hp_get_debug(&a0);
        uint32_t pages0 = fake_peer.conn_count;
        /* auto-connect on play calls bt_hp_connect_addr(last, 0) without a pairing window: must refuse at once, keep
         * PAIR_AGAIN, and never clear pair_again or page the keyless headset */
        uint32_t seq0 = UI().msg_seq;
        SCHECK(bthx_call_fn(fn_connect_last_nopair, 0u, 2000u) != 0,
               "S13a: bt_hp_connect_addr(last, 0) accepted without a stored key");
        SCHECK(UI().msg == BT_HP_MSG_PAIR_AGAIN && UI().msg_seq != seq0 && UI().link == BT_HP_LINK_NONE,
               "S13a: connect(last, 0) msg %u link %u", UI().msg, UI().link);
        (void)WAIT(0, 12000);                            /* past the 3 s and 10 s backoff steps */
        bt_hp_get_debug(&a1);
        SCHECK(a1.reconnect_tries == a0.reconnect_tries && fake_peer.conn_count == pages0 && UI().has_last,
               "S13a: the keyless headset was paged again (%u -> %u tries, %u pages)", a0.reconnect_tries,
               a1.reconnect_tries, fake_peer.conn_count - pages0);
        stop_session("S13a stop");
    }
    /* S13b: a fresh pairing with the headset, then Forget */
    peer_link_reset();
    if (start_ready("S13 start")) {
        /* output Both already plays to the headset: a new pairing keeps it */
        SCHECK(bthx_call_fn(fn_set_out, BT_HP_OUT_BOTH, 1000u) == (int)BT_HP_OUT_BOTH, "S13: Both by hand");
        SCHECK(bthx_call_fn(fn_pair_hp2, 1u, 2000u) == 0, "S13: pick the headset again (pair)");
        SCHECK(wait_link(BT_HP_LINK_OPEN, 20000), "S13: re-pairing did not open (link %u)", UI().link);
        SCHECK(UI().has_last, "S13: no remembered headset to forget");
        SCHECK(bt_hp_out_mode() == BT_HP_OUT_BOTH, "S13: pairing replaced Both (mode %u)", bt_hp_out_mode());
        int nb0 = bthx_call_fn(fn_bond_num, 0u, 2000u);
        SCHECK(bthx_call_fn(fn_forget, 0u, 2000u) == 0, "S13: Forget refused in READY");
        SCHECK(!UI().has_last && UI().last_name[0] == '\0', "S13: still remembered (last %u '%s')", UI().has_last,
               UI().last_name);
        SCHECK(WAIT(bthx_call_fn(fn_bond_num, 0u, 2000u) == nb0 - 1, 3000), "S13: bond not removed (%d -> %d)", nb0,
               bthx_call_fn(fn_bond_num, 0u, 2000u));
        SCHECK(s_cfg_len >= 8u && s_cfg_blob[7] == 0u, "S13: the saved settings still name a headset (last_valid %u)",
               s_cfg_len >= 8u ? s_cfg_blob[7] : 0xFFu);
        /* Forget: no headset left, the output goes back to the speaker (saved) */
        SCHECK(bt_hp_out_mode() == BT_HP_OUT_SPEAKER && s_cfg_blob[5] == BT_HP_OUT_SPEAKER,
               "S13: Forget left output mode %u (saved %u)", bt_hp_out_mode(), s_cfg_blob[5]);
        bt_hp_debug_t f0, f1;
        bt_hp_get_debug(&f0);
        uint32_t pages0 = fake_peer.conn_count;
        (void)WAIT(0, 5000);
        bt_hp_get_debug(&f1);
        SCHECK(f1.reconnect_tries == f0.reconnect_tries && fake_peer.conn_count == pages0,
               "S13: reconnect after Forget (%u -> %u tries)", f0.reconnect_tries, f1.reconnect_tries);
        /* S13c: output Speaker, no headset remembered. The user pairs the headset (Just Works accepted, auth OK) but
         * its A2DP connect fails (the headset refuses AVDTP: busy with another source). Nothing usable was paired:
         * the mode stays Speaker and nothing is remembered (before: Headphones was saved at the authentication, with
         * no headset behind it and no Forget row to undo it). */
        bt_hp_debug_t c0, c1;
        bt_hp_get_debug(&c0);
        H.refuse_avdtp = 1u;
        SCHECK(bthx_call_fn(fn_pair_hp2, 1u, 2000u) == 0, "S13c: pick the headset (pair)");
        SCHECK(WAIT((bt_hp_get_debug(&c1), c1.auth_ok > c0.auth_ok && c1.connect_fail > c0.connect_fail), 20000),
               "S13c: no auth OK + connect fail (auth_ok %u -> %u, connect_fail %u -> %u, link %u)", c0.auth_ok,
               c1.auth_ok, c0.connect_fail, c1.connect_fail, UI().link);
        SCHECK(UI().link != BT_HP_LINK_OPEN && !UI().has_last, "S13c: link %u has_last %u", UI().link,
               UI().has_last);
        SCHECK(bt_hp_out_mode() == BT_HP_OUT_SPEAKER && s_cfg_blob[5] == BT_HP_OUT_SPEAKER,
               "S13c: a pairing whose connect failed changed the output mode (mode %u, saved %u)", bt_hp_out_mode(),
               s_cfg_blob[5]);
        H.refuse_avdtp = 0u;
        stop_session("S13 stop");
    }

    /* ---- S10d ---- (review STEP10 A6) last: it leaves headphones mode refused for the rest of the run */
    bth_log("[S10d] profile teardown failure (job rc 5) is a fault the screen shows, start refused (heap seq %u)\n",
            (unsigned)bth_heap_seq());
    if (start_ready("S10d start")) {
        bthx_force_profile_down_fail();
        bth_step("S10d stop", 10000u);
        uint32_t seq = bthx_post_fn(fn_stop, 0u);
        int r = -1000;
        SCHECK(WAIT(bthx_done(seq, &r), 8000) && r == 0, "S10d: bt_hp_stop result %d (want 0: no hard path)", r);
        bth_step_done();
        SCHECK(bthx_profile_down_rc() == 2u, "S10d: profile rc %u (knob not applied)", bthx_profile_down_rc());
        SCHECK(UI().state == BT_HP_ST_FAULTED, "S10d: state %u after a failed A2DP teardown (want FAULTED)",
               UI().state);
        SCHECK(bthx_hard_path_reason() == 0u, "S10d: hard path %u", bthx_hard_path_reason());
        SCHECK(bthx_call_fn(fn_start, 0u, 3000u) != 0, "S10d: bt_hp_start accepted after a failed A2DP teardown");
        SCHECK(UI().state == BT_HP_ST_FAULTED, "S10d: state %u after the refused start", UI().state);
    }

out:
    s_feed = 0;
    if (UI().state != BT_HP_ST_OFF && UI().state != BT_HP_ST_FAULTED) {
        stop_session("final stop");
    }
    bthx_set_app_hook(NULL);
    free(H.pcm);                                             /* the receiver's decode buffer is not the session's */
    H.pcm = NULL;
    H.pcm_cap = H.pcm_n = 0u;
    sbase_t now;
    base.blocks += known_leak_blocks;
    base.bytes += known_leak_bytes;
    int settled = ssettle(&base, &now);
    SCHECK(settled, "heap %zu B / %zu blocks (base %zu / %zu), tasks %lu (base %lu), timers %u (base %u)", now.bytes,
           now.blocks, base.bytes, base.blocks, (unsigned long)now.tasks, (unsigned long)base.tasks, now.timers,
           base.timers);
    if (!settled) {
        bth_heap_dump_since(base.seq);
    }
    bth_log("test_bt_host headphones: %d checks, %d failures\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}

/* G (test_bt_host: bt_ctrl refuses 0401/0402/0405/0408: the rows-refused (pre-Exp-4 / gate-off) configuration;
 * every shipped BT=1 image forwards them since Exp 4): headphones mode starts, but
 * search and connect fail at once with BT_HP_MSG_UNSUPPORTED instead of a 0-device search / endless CONNECT_FAIL. */
static int fn_pair_hp_nopair(uint32_t a) { (void)a; return bt_hp_connect_addr(s_hp_bda, 0); }

int bth_headphones_gated(const char *img_path)
{
    bth_log("[G] headphones mode with the initiator rows refused (pre-Exp-4 / gate-off configuration) (heap seq %u)\n",
            (unsigned)bth_heap_seq());
    FILE *fimg = fopen(img_path, "rb");
    if (fimg == NULL || fread(s_disk, 1u, sizeof(s_disk), fimg) != sizeof(s_disk) || exfat_mount(&s_card, &s_dev) != 0) {
        bth_log("G: %s is not a %u-sector exFAT image\n", img_path, CARD_SECTORS);
        if (fimg) fclose(fimg);
        return 1;
    }
    fclose(fimg);
    peer_link_reset();
    world();
    SCHECK(bthx_init(&s_card) == 0, "bthx_init");
    bthx_set_app_hook(app_hook);
    vTaskDelay(pdMS_TO_TICKS(20));
    if (start_ready("G start")) {
        rom_log_clear();
        uint32_t seq = UI().msg_seq;
        SCHECK(bthx_call_fn(fn_scan, 4u, 2000u) != 0, "G: bt_hp_scan accepted with 0401 refused");
        SCHECK(UI().msg == BT_HP_MSG_UNSUPPORTED && UI().msg_seq != seq, "G: scan msg %u (want UNSUPPORTED)", UI().msg);
        SCHECK(UI().scanning == 0u, "G: scanning");
        seq = UI().msg_seq;
        SCHECK(bthx_call_fn(fn_pair_hp, 1u, 2000u) != 0 && bthx_call_fn(fn_pair_hp_nopair, 0u, 2000u) != 0,
               "G: bt_hp_connect_addr accepted with 0405 refused");
        SCHECK(UI().msg == BT_HP_MSG_UNSUPPORTED && UI().msg_seq != seq, "G: connect msg %u (want UNSUPPORTED)",
               UI().msg);
        (void)WAIT(0, 1500);
        SCHECK(UI().link == BT_HP_LINK_NONE && !UI().reconnecting, "G: link %u reconnecting %u", UI().link,
               UI().reconnecting);
        SCHECK(rom_count(0xE000u) == 0u && rom_count(0xE004u) == 0u, "G: inquiry / page reached the ROM");
        stop_session("G stop");
    }
    controller_clean("G");
    bthx_set_app_hook(NULL);
    bth_log("test_bt_host headphones (gated): %d checks, %d failures\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
