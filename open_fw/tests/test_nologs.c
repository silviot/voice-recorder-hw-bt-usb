/*
 * Host unit test for zero-logging production builds (-DOPENFW_LOGS=0).
 *
 * Verifies:
 *   1. OPENFW_LOGS == 0 compile-time guards and UI_SET_COUNT (no UI_SET_HSPROBE / UI_SCR_HSPROBE).
 *   2. bt_xrec_plat_log / bt_xrec_plat_log_u32 compile to static inline no-ops without link dependencies.
 *   3. Authenticated +XREC v5 sessions configured without .read_log / .reset_log (bt_xrec_fw.c under !OPENFW_LOGS)
 *      refuse +XREC:LOG and +XREC:LOG,CLEAR with +XREC:ERR,UNSUP while normal commands (+XREC:STAT) continue working.
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "openfw.h"
#include "openfw_crypto.h"
#include "openfw_ui.h"
#include "openfw_xrec.h"
#include "../bt_port/bt_xrec_bluedroid.h"

#if OPENFW_LOGS != 0
#error "test_nologs.c must be compiled with -DOPENFW_LOGS=0"
#endif

#if !defined(OPENFW_BT_BLUEDROID) || !OPENFW_BT_BLUEDROID
#error "test_nologs.c expects -DOPENFW_BT_BLUEDROID=1"
#endif

volatile uint32_t g_systick_ms = 0u;

static char     g_out[4096];
static uint32_t g_out_len;

static int cap_send(void *user, const uint8_t *data, uint16_t len)
{
    (void)user;
    assert(g_out_len + len < sizeof(g_out));
    memcpy(&g_out[g_out_len], data, len);
    g_out_len += len;
    g_out[g_out_len] = '\0';
    return 0;
}

static void fake_entropy(void *user, uint8_t out[16])
{
    (void)user;
    for (int i = 0; i < 16; i++) {
        out[i] = (uint8_t)(0x5Au ^ (i * 17));
    }
}

static void fake_stat(void *user, xrec_stat_t *st)
{
    (void)user;
    memset(st, 0, sizeof(*st));
    st->voltage_mv   = 3980u;
    st->bat_pct      = 82u;
    st->media_status = 1u;
    st->free_mb      = 12345u;
    st->total_mb     = 30000u;
}

static const char *send_cmd(xrec_ctx_t *ctx, const char *line)
{
    g_out_len = 0u;
    g_out[0]  = '\0';
    size_t n  = strlen(line);
    assert(xrec_on_rx(ctx, (const uint8_t *)line, (uint16_t)n) == (uint16_t)n);
    assert(xrec_on_rx(ctx, (const uint8_t *)"\r", 1u) == 1u);
    xrec_poll(ctx);
    return g_out;
}

int main(void)
{
    /* 1. UI Settings row count drops diagnostic Headset test (14 -> 13 on BT=1). */
    assert(UI_SET_COUNT == 13);

    /* 2. BT XREC platform log functions are static inline no-ops (no external symbol required). */
    bt_xrec_plat_log("BT XREC secret\n");
    bt_xrec_plat_log_u32("BT XREC val=", 42u);

    /* 3. XREC session with .read_log = NULL, .reset_log = NULL (matching bt_xrec_fw.c when !OPENFW_LOGS). */
    static const uint8_t k_key[32] = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
        0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
    };
    xrec_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.send        = cap_send;
    ops.get_entropy = fake_entropy;
    ops.get_stat    = fake_stat;
    /* ops.read_log and ops.reset_log intentionally NULL as in LOGS=0 firmware */

    xrec_ctx_t ctx;
    xrec_init(&ctx, NULL, &ops, NULL);
    xrec_set_bound_key(&ctx, k_key);

    /* Unauthenticated LOG must still be rejected by LOCKED gate first. */
    assert(strcmp(send_cmd(&ctx, "+XREC:LOG"), "+XREC:ERR,LOCKED\r\n") == 0);
    assert(strcmp(send_cmd(&ctx, "+XREC:LOG,CLEAR"), "+XREC:ERR,LOCKED\r\n") == 0);

    /* Authenticate session via HMAC-SHA256 challenge-response. */
    const char *chal = send_cmd(&ctx, "+XREC:CHAL");
    assert(strncmp(chal, "+XREC:CHAL,", 11) == 0);
    uint8_t nonce[16];
    for (int i = 0; i < 16; i++) {
        unsigned v = 0u;
        assert(sscanf(&chal[11 + 2 * i], "%2x", &v) == 1);
        nonce[i] = (uint8_t)v;
    }
    uint8_t mac[32];
    openfw_hmac_sha256(k_key, 32u, nonce, 16u, mac);
    char auth_line[128];
    int pos = snprintf(auth_line, sizeof(auth_line), "+XREC:AUTH,");
    for (int i = 0; i < 32; i++) {
        pos += snprintf(&auth_line[pos], sizeof(auth_line) - (size_t)pos, "%02x", mac[i]);
    }
    assert(strcmp(send_cmd(&ctx, auth_line), "+XREC:OK,AUTH\r\n") == 0);

    /* Authenticated LOG / LOG,off,len / LOG,CLEAR must all return ERR,UNSUP. */
    assert(strcmp(send_cmd(&ctx, "+XREC:LOG"), "+XREC:ERR,UNSUP\r\n") == 0);
    assert(strcmp(send_cmd(&ctx, "+XREC:LOG,0,64"), "+XREC:ERR,UNSUP\r\n") == 0);
    assert(strcmp(send_cmd(&ctx, "+XREC:LOG,CLEAR"), "+XREC:ERR,UNSUP\r\n") == 0);

    /* Normal authenticated status query remains operational. */
    const char *stat_reply = send_cmd(&ctx, "+XREC:STAT");
    assert(strncmp(stat_reply, "+XREC:STAT,82,3980,", 19) == 0);

    printf("[PASS] test_nologs (OPENFW_LOGS=0 UI_SET_COUNT=13 + XREC LOG ERR,UNSUP)\n");
    return 0;
}
