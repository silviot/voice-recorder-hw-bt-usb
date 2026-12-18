/*
 * Virtual SL6801 SoC & MMIO Stubs for E2E Black-Box Firmware Simulation
 *
 * Allows compiling and running real open_fw/src/main.c (openfw_main()) on the
 * host with a file-backed microSD image, scripted key/HP/VBUS/REC/SD/MSC/BT
 * timelines, LBA-classified SD sector read telemetry, MUSB EP0/EP2 MSC
 * emulation, wrap-safe clock rollover, and deterministic exit via setjmp/longjmp.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sl6801_regs.h"
#include "sl6801_rom.h"
#include "openfw.h"
#include "openfw_fs.h"
#include "openfw_ui.h"
#include "ui_port.h"
#include "eez/screens.h"
#include "probes/e2e_fw_sim_state.h"

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
#include "../bt_port/bt_ctrl.h"
#include "../bt_port/bt_xrec_bluedroid.h"
#include "../bt_port/bt_hp.h"
#include "../bt_port/hp_tx_bd.h"
#include "audio_out.h"
#endif

extern void DMAC_CH0_IRQHandler(void);
extern void DMAC_CH1_IRQHandler(void);
extern void keys_scan_tick(uint32_t now_ms);
extern void lcd_backlight_fade_tick(void);
extern const lv_font_t ui_font_sm;
extern const lv_font_t ui_font_md;

static exfat_vol_t *s_bt_sim_vol = NULL;
static int sim_hp_connected;
static uint8_t sim_hp_out;            /* bt:hp_out: the output setting (BT_HP_OUT_*); not speaker = a known headset */
static int sim_hp_active;
static int sim_hp_parked;             /* bt:hp_park: the headset session parked (state DEAD), the phone session not */
static int sim_auto_off_preset = -1;   /* bt:auto_off: the auto power-off choice of SD:/bt_phone_cfg.bin (-1: none) */
static int sim_auto_sync_preset = -1;  /* bt:auto_sync: choose the recorder's Auto sync setting before boot */

static uint16_t sim_col565(lv_color_t c)
{
    return (uint16_t)(((c.red >> 3) << 11) | ((c.green >> 2) << 5) | (c.blue >> 3));
}

/* Globals normally defined in ARM startup.c */
volatile uint32_t g_systick_ms                 = 0u;
volatile uint8_t  g_openfw_boot_strike_counted = 0u;
volatile uint8_t  g_openfw_xip_mode            = OPENFW_XIP_MODE_QUAD_48M;

fw_sim_t g_fw_sim;

static struct {
    uint64_t us_time;
    uint32_t last_tick_ms;
    uint32_t elapsed_ms;
    uint32_t rtc_last_sec_ms;
    uint32_t systick_csr, systick_rvr, systick_cvr;
    uint32_t wdt_en, wdt_mode, wdt_cfg, wdt_ctrl1, aon_wdt_pmu_rst_cmd;
    uint32_t aon_clk_cfg, aon_clk_en, aon_pwr_ctl0, aon_rtc_ctrl;
    uint32_t aon_backup[16];
    uint32_t rtc_date, rtc_time;
    uint32_t rtwi_cmd, rtwi_wdata, rtwi_rdata;
    uint8_t  pmu_regs[256];
    uint8_t  vbus_present;
    uint8_t  usb_host;     /* a USB host answers on the cable (vbus:1); a charger does not (vbus:2) */
    uint16_t vbat_mv;
    uint32_t gpio_mux[4][4], gpio_out[4], gpio_in[4], gpio_pad_dir[4];
    uint32_t cru_saradc_clk, cru_saradc_rst, saradc_ch1_data, rom_rst_mask;
    uint32_t cru_apll_ctrl, cru_apll_frac;
    uint32_t codec_regs[256];
    uint32_t dmac_regs[8][16];
    void    *dmac_buf[8];
    uint32_t dmac_len[8];
    uint8_t  dmac_ch0_active;
    uint64_t dmac_ch0_done_us;
    uint8_t  dmac_ch1_active;
    uint64_t dmac_ch1_done_us;
    uint8_t  nvic_ipr[96];
    uint32_t pwm3_ctrl, pwm3_period_duty;
    uint32_t lcdc_if_ctrl, lcdc_xfer_ctrl, lcdc_cmd_reg, lcdc_data_len, lcdc_tx_data;
    uint8_t  st_cur_cmd, st_param_idx, st_madctl, st_ram_half, st_hi_byte, st_ssa_hi;
    uint16_t st_x0, st_x1, st_y0, st_y1, st_cx, st_cy, st_ssa;
    uint16_t fb[80][160];
    uint16_t gram[80][162];
    uint32_t sdio_ctrl, sdio_cmd, sdio_arg, sdio_blksiz, sdio_bytcnt, sdio_rintsts, sdio_resp[4], sdio_bmod;
    uint32_t sdio_fifo[128], sdio_fifo_pos, sdio_fifo_len, sdio_active_lba, sdio_blocks_rem;
    int      sdio_acmd41_polls, sdio_selected;
    uint32_t sysctl_usb_ctrl, usb_phy_ctrl, usb_phy_inte;
    uint32_t musb_ep0_stalls;
    uint8_t  musb_faddr, musb_power, musb_intrusb, musb_intrusbe, musb_index, musb_testmode;
    uint16_t musb_intrtx, musb_intrrx, musb_intrtxe, musb_intrrxe, musb_frame;
    uint16_t musb_txmaxp[4], musb_rxmaxp[4], musb_txcsr[4], musb_rxcsr[4], musb_rxcount[4];
    uint8_t  musb_rx_fifo[4][512], musb_tx_fifo[4][512];
    uint16_t musb_rx_pos[4], musb_rx_len[4], musb_tx_len[4];
    uint8_t  musb_configured;
    uint8_t  powered_off;
    uint8_t *lba_cls_map;
    uint32_t lba_cls_cap;
    uint32_t lba_map_writes_gen;
    int      lba_map_valid;
} g_soc;

static void sim_fatal(const char *fmt, ...)
{
    va_list ap;
    g_fw_sim.fatal_err = 1;
    va_start(ap, fmt);
    vsnprintf(g_fw_sim.fatal_msg, sizeof(g_fw_sim.fatal_msg), fmt, ap);
    va_end(ap);
    longjmp(g_fw_sim.exit_jmp, 2);
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t sim_rect_crc32(int left, int top, int width, int height)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (int y = top; y < top + height; y++) {
        for (int x = left; x < left + width; x++) {
            uint16_t px = g_soc.fb[y][x];
            uint8_t bytes[2] = { (uint8_t)(px & 0xFFu), (uint8_t)(px >> 8) };
            for (int k = 0; k < 2; k++) {
                crc ^= bytes[k];
                for (int b = 0; b < 8; b++) {
                    crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
                }
            }
        }
    }
    return ~crc;
}

uint32_t fw_sim_fb_crc32(void)
{
    return sim_rect_crc32(0, 0, 160, 80);
}

/* =========================================================================
 * Raw-Memory exFAT LBA Read Classifier (E2E-5)
 * ========================================================================= */
static int sim_ascii_icmp(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return (int)ca - (int)cb;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int sim_ends_with_ci(const char *name, const char *suf)
{
    size_t nl = strlen(name), sl = strlen(suf);
    if (nl < sl) return 0;
    return sim_ascii_icmp(name + nl - sl, suf) == 0;
}

static void sim_rebuild_lba_map(void)
{
    if (!g_fw_sim.sd_img || g_fw_sim.sd_sectors == 0u) return;
    if (g_soc.lba_cls_cap < g_fw_sim.sd_sectors) {
        free(g_soc.lba_cls_map);
        g_soc.lba_cls_map = (uint8_t *)malloc(g_fw_sim.sd_sectors);
        g_soc.lba_cls_cap = g_soc.lba_cls_map ? g_fw_sim.sd_sectors : 0u;
    }
    if (!g_soc.lba_cls_map) return;

    memset(g_soc.lba_cls_map, SIM_RCLS_OTHER, g_fw_sim.sd_sectors);
    g_soc.lba_map_writes_gen = g_fw_sim.sd_sector_writes;
    g_soc.lba_map_valid = 1;

    const uint8_t *img = g_fw_sim.sd_img;
    uint32_t total_sec = g_fw_sim.sd_sectors;
    uint32_t vbr_lba = 0u;
    if (memcmp(&img[3], "EXFAT   ", 8) != 0) {
        uint32_t part_lba = get_le32(&img[446 + 8]);
        if (part_lba == 0u || part_lba >= total_sec) return;
        if (memcmp(&img[(size_t)part_lba * 512u + 3u], "EXFAT   ", 8) != 0) return;
        vbr_lba = part_lba;
    }

    const uint8_t *vbr = &img[(size_t)vbr_lba * 512u];
    uint32_t fat_off  = get_le32(&vbr[80]);
    uint32_t heap_off = get_le32(&vbr[88]);
    uint32_t clus_cnt = get_le32(&vbr[92]);
    uint32_t root_cls = get_le32(&vbr[96]);
    uint8_t  sec_sh   = vbr[108];
    uint8_t  spc_sh   = vbr[109];
    if (sec_sh != 9u || spc_sh > 12u || clus_cnt == 0u) return;

    uint32_t spc = 1u << spc_sh;
    uint32_t fat_lba  = vbr_lba + fat_off;
    uint32_t heap_lba = vbr_lba + heap_off;
    if (heap_lba > total_sec) heap_lba = total_sec;
    for (uint32_t s = 0u; s < heap_lba; s++) {
        g_soc.lba_cls_map[s] = SIM_RCLS_FAT;
    }

    typedef struct { uint32_t cls; uint8_t nfc; uint64_t size; } dir_q_t;
    dir_q_t queue[512];
    int qh = 0, qt = 0;
    queue[qt++] = (dir_q_t){ root_cls, 0u, 0u };

    while (qh < qt) {
        dir_q_t d = queue[qh++];
        uint32_t c = d.cls;
        uint32_t steps = 0u;
        uint8_t prev_85[32] = {0}, prev_c0[32] = {0};
        int have_85 = 0, have_c0 = 0, fn_pos = 0, expect_c1 = 0;
        char fname[128];
        memset(fname, 0, sizeof(fname));

        while (c >= 2u && c < clus_cnt + 2u && steps < clus_cnt && steps < 1024u) {
            uint32_t clba = heap_lba + (c - 2u) * spc;
            if (clba >= total_sec) break;
            for (uint32_t s = 0u; s < spc && (clba + s) < total_sec; s++) {
                g_soc.lba_cls_map[clba + s] = SIM_RCLS_DIR;
            }

            uint32_t n_ents = (spc * 512u) / 32u;
            int done_dir = 0;
            for (uint32_t ei = 0u; ei < n_ents; ei++) {
                const uint8_t *ent = &img[(size_t)(clba * 512u) + ei * 32u];
                uint8_t et = ent[0];
                if (et == 0x00u) { done_dir = 1; break; }
                if (et == 0x81u || et == 0x82u) {
                    /* Allocation Bitmap or Up-case Table: mark sectors as FAT metadata */
                    uint32_t m_fc = get_le32(&ent[20]);
                    uint8_t m_nfc = (ent[1] & 0x02u) ? 1u : 0u;
                    uint64_t m_sz = (uint64_t)get_le32(&ent[24]) | ((uint64_t)get_le32(&ent[28]) << 32);
                    uint32_t m_secs = (uint32_t)((m_sz + 511ull) / 512ull);
                    uint32_t mc = m_fc, ms = 0u, msteps = 0u;
                    while (mc >= 2u && mc < clus_cnt + 2u && ms < m_secs && msteps < clus_cnt) {
                        uint32_t mlba = heap_lba + (mc - 2u) * spc;
                        for (uint32_t ss = 0u; ss < spc && ms < m_secs && (mlba + ss) < total_sec; ss++, ms++) {
                            g_soc.lba_cls_map[mlba + ss] = SIM_RCLS_FAT;
                        }
                        if (m_nfc) mc++;
                        else if ((uint64_t)(fat_lba * 512u) + (uint64_t)mc * 4u + 4u <= (uint64_t)total_sec * 512u)
                            mc = get_le32(&img[(size_t)(fat_lba * 512u) + mc * 4u]);
                        else break;
                        msteps++;
                    }
                    have_85 = have_c0 = 0;
                    continue;
                }
                if (et == 0x85u) {
                    memcpy(prev_85, ent, 32);
                    have_85 = 1; have_c0 = 0; fn_pos = 0; expect_c1 = 0;
                    memset(fname, 0, sizeof(fname));
                    continue;
                }
                if (et == 0xC0u && have_85) {
                    memcpy(prev_c0, ent, 32);
                    have_c0 = 1; fn_pos = 0;
                    expect_c1 = (int)prev_85[1] - 1;
                    continue;
                }
                if (et == 0xC1u && have_85 && have_c0 && expect_c1 > 0) {
                    uint8_t nlen = prev_c0[3];
                    for (int k = 0; k < 15 && fn_pos < (int)nlen && fn_pos < (int)sizeof(fname) - 1; k++) {
                        uint16_t u = get_le16(&ent[2 + k * 2]);
                        if (u == 0u) break;
                        fname[fn_pos++] = (u < 0x80u) ? (char)u : '_';
                    }
                    fname[fn_pos] = '\0';
                    expect_c1--;
                    if (expect_c1 == 0) {
                        uint16_t attr = get_le16(&prev_85[4]);
                        uint8_t fc_nfc = (prev_c0[1] & 0x02u) ? 1u : 0u;
                        uint32_t fc = get_le32(&prev_c0[20]);
                        uint64_t fsz = (uint64_t)get_le32(&prev_c0[24]) | ((uint64_t)get_le32(&prev_c0[28]) << 32);
                        if (attr & 0x10u) {
                            if (fc >= 2u && qt < 512) queue[qt++] = (dir_q_t){ fc, fc_nfc, fsz };
                        } else if (fc >= 2u) {
                            int is_apmem = (sim_ascii_icmp(fname, ".autoplay.state") == 0);
                            int is_wav = sim_ends_with_ci(fname, ".wav");
                            uint32_t fsecs = (uint32_t)((fsz + 511ull) / 512ull);
                            if (fsecs == 0u) fsecs = 1u;
                            uint32_t rc = fc, rs = 0u, rsteps = 0u;
                            while (rc >= 2u && rc < clus_cnt + 2u && rs < fsecs && rsteps < clus_cnt) {
                                uint32_t rlba = heap_lba + (rc - 2u) * spc;
                                for (uint32_t ss = 0u; ss < spc && rs < fsecs && (rlba + ss) < total_sec; ss++, rs++) {
                                    uint8_t cls_val = SIM_RCLS_OTHER;
                                    if (is_apmem) cls_val = (rs <= 1u) ? SIM_RCLS_APMEM0 : SIM_RCLS_APMEM_TAIL;
                                    else if (is_wav) cls_val = (rs == 0u) ? SIM_RCLS_WAV_HDR : SIM_RCLS_WAV_DATA;
                                    g_soc.lba_cls_map[rlba + ss] = cls_val;
                                }
                                if (fc_nfc) rc++;
                                else if ((uint64_t)(fat_lba * 512u) + (uint64_t)rc * 4u + 4u <= (uint64_t)total_sec * 512u)
                                    rc = get_le32(&img[(size_t)(fat_lba * 512u) + rc * 4u]);
                                else break;
                                rsteps++;
                            }
                        }
                        have_85 = have_c0 = 0;
                    }
                    continue;
                }
                have_85 = have_c0 = 0;
            }
            if (done_dir) break;
            if (d.nfc) c++;
            else if ((uint64_t)(fat_lba * 512u) + (uint64_t)c * 4u + 4u <= (uint64_t)total_sec * 512u)
                c = get_le32(&img[(size_t)(fat_lba * 512u) + c * 4u]);
            else break;
            steps++;
        }
    }
}

static sim_rcls_t sim_classify_lba(uint32_t lba)
{
    if (!g_soc.lba_map_valid || g_soc.lba_map_writes_gen != g_fw_sim.sd_sector_writes) {
        sim_rebuild_lba_map();
    }
    if (g_soc.lba_cls_map && lba < g_soc.lba_cls_cap) {
        return (sim_rcls_t)g_soc.lba_cls_map[lba];
    }
    return SIM_RCLS_OTHER;
}

/* =========================================================================
 * MUSB EP0/EP2 MSC Host Driver Emulation (E2E-1)
 * ========================================================================= */
static void sim_host_feed_ep0_setup(const uint8_t setup[8])
{
    memcpy(g_soc.musb_rx_fifo[0], setup, 8u);
    g_soc.musb_rx_pos[0]   = 0u;
    g_soc.musb_rx_len[0]   = 8u;
    g_soc.musb_rxcount[0]  = 8u;
    g_soc.musb_txcsr[0]   |= 0x0001u;
    g_soc.musb_intrtx     |= 0x0001u;
    g_soc.musb_tx_len[0]   = 0u;
    usb_msc_poll();
}

static void sim_host_feed_ep2_out(const uint8_t *data, uint16_t len)
{
    if (len > sizeof(g_soc.musb_rx_fifo[2])) sim_fatal("EP2 OUT overflow len=%u", (unsigned)len);
    memcpy(g_soc.musb_rx_fifo[2], data, len);
    g_soc.musb_rx_pos[2]  = 0u;
    g_soc.musb_rx_len[2]  = len;
    g_soc.musb_rxcount[2] = len;
    g_soc.musb_rxcsr[2]  |= 0x0001u;
    g_soc.musb_intrrx    |= (1u << 2);
    usb_msc_poll();
}

static uint32_t sim_host_drain_ep2_in(uint8_t *out, uint32_t max_len, uint32_t want_len)
{
    uint32_t total = 0u;
    for (int iter = 0; iter < 4096; iter++) {
        if (g_soc.musb_tx_len[2] > 0u) {
            if (total + g_soc.musb_tx_len[2] > max_len) {
                sim_fatal("EP2 IN drain overflow (%u + %u > %u)", total, (unsigned)g_soc.musb_tx_len[2], max_len);
            }
            memcpy(out + total, g_soc.musb_tx_fifo[2], g_soc.musb_tx_len[2]);
            total += g_soc.musb_tx_len[2];
            g_soc.musb_tx_len[2] = 0u;
            g_soc.musb_txcsr[2] &= ~0x0001u;
        }
        usb_msc_poll();
        if (total >= want_len && g_soc.musb_tx_len[2] == 0u) break;
        if (g_soc.musb_tx_len[2] == 0u && !(g_soc.musb_txcsr[2] & 0x0001u) && total > 0u) {
            /* Give usb_msc_poll one extra chance if CSW hasn't been pushed yet */
            usb_msc_poll();
            if (g_soc.musb_tx_len[2] == 0u) break;
        }
    }
    return total;
}

static void sim_msc_ensure_enumerated(void)
{
    if (!usb_msc_is_active()) {
        sim_fatal("MSC host op attempted when usb_msc_is_active() == 0");
    }
    if (!g_soc.musb_configured) {
        g_soc.musb_power   |= 0x10u; /* HS_Mode */
        g_soc.musb_intrusb |= 0x04u; /* Bus Reset */
        usb_msc_poll();
        static const uint8_t set_cfg[8] = { 0x00u, 0x09u, 1u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
        sim_host_feed_ep0_setup(set_cfg);
        g_soc.musb_configured = 1u;
    }
}

static uint32_t g_sim_cbw_tag = 0x4D530001u;

static int sim_msc_scsi_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    (void)ctx;
    sim_msc_ensure_enumerated();
    uint8_t *dst = (uint8_t *)buf;
    uint32_t rem = count;
    uint32_t cur = lba;
    static uint8_t rx_buf[16 * 512 + 64];
    while (rem > 0u) {
        uint32_t chunk = (rem > 16u) ? 16u : rem;
        uint32_t xfer_bytes = chunk * 512u;
        uint8_t cbw[31];
        memset(cbw, 0, sizeof(cbw));
        memcpy(cbw, "USBC", 4u);
        put_le32(&cbw[4], g_sim_cbw_tag++);
        put_le32(&cbw[8], xfer_bytes);
        cbw[12] = 0x80u; /* IN */
        cbw[14] = 10u;
        cbw[15] = 0x28u; /* READ(10) */
        cbw[17] = (uint8_t)(cur >> 24);
        cbw[18] = (uint8_t)(cur >> 16);
        cbw[19] = (uint8_t)(cur >> 8);
        cbw[20] = (uint8_t)(cur);
        cbw[22] = (uint8_t)(chunk >> 8);
        cbw[23] = (uint8_t)(chunk);
        sim_host_feed_ep2_out(cbw, 31u);
        uint32_t got = sim_host_drain_ep2_in(rx_buf, sizeof(rx_buf), xfer_bytes + 13u);
        if (got != xfer_bytes + 13u) return -1;
        if (memcmp(&rx_buf[xfer_bytes], "USBS", 4u) != 0) return -1;
        if (get_le32(&rx_buf[xfer_bytes + 8u]) != 0u) return -1;
        if (rx_buf[xfer_bytes + 12u] != 0u) return -1;
        memcpy(dst, rx_buf, xfer_bytes);
        dst += xfer_bytes;
        cur += chunk;
        rem -= chunk;
    }
    return 0;
}

static int sim_msc_scsi_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    (void)ctx;
    sim_msc_ensure_enumerated();
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t rem = count;
    uint32_t cur = lba;
    uint8_t csw[64];
    while (rem > 0u) {
        uint32_t chunk = (rem > 16u) ? 16u : rem;
        uint32_t xfer_bytes = chunk * 512u;
        uint8_t cbw[31];
        memset(cbw, 0, sizeof(cbw));
        memcpy(cbw, "USBC", 4u);
        put_le32(&cbw[4], g_sim_cbw_tag++);
        put_le32(&cbw[8], xfer_bytes);
        cbw[12] = 0x00u; /* OUT */
        cbw[14] = 10u;
        cbw[15] = 0x2Au; /* WRITE(10) */
        cbw[17] = (uint8_t)(cur >> 24);
        cbw[18] = (uint8_t)(cur >> 16);
        cbw[19] = (uint8_t)(cur >> 8);
        cbw[20] = (uint8_t)(cur);
        cbw[22] = (uint8_t)(chunk >> 8);
        cbw[23] = (uint8_t)(chunk);
        sim_host_feed_ep2_out(cbw, 31u);
        for (uint32_t s = 0u; s < chunk; s++) {
            sim_host_feed_ep2_out(src + s * 512u, 512u);
        }
        uint32_t got = sim_host_drain_ep2_in(csw, sizeof(csw), 13u);
        if (got != 13u || memcmp(csw, "USBS", 4u) != 0) return -1;
        if (get_le32(&csw[8]) != 0u || csw[12] != 0u) return -1;
        src += xfer_bytes;
        cur += chunk;
        rem -= chunk;
    }
    return 0;
}

static void sim_msc_mkdir_recursive(exfat_vol_t *vol, const char *dir_path)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", dir_path);
    size_t n = strlen(tmp);
    for (size_t i = 1; i <= n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char saved = tmp[i];
            tmp[i] = '\0';
            if (tmp[0] == '/' && tmp[1] != '\0') {
                exfat_entry_t chk;
                if (exfat_find_path(vol, tmp, &chk) != 0) {
                    if (exfat_mkdir(vol, tmp) != 0) {
                        sim_fatal("MSC WRITE exfat_mkdir('%s') failed", tmp);
                    }
                }
            }
            tmp[i] = saved;
        }
    }
}

static void sim_set_key(uint32_t key_id)
{
    switch (key_id) {
    case KEY_LEFT:     g_soc.saradc_ch1_data = 150u;  break;
    case KEY_RIGHT:    g_soc.saradc_ch1_data = 590u;  break;
    case KEY_VOL_UP:   g_soc.saradc_ch1_data = 1135u; break;
    case KEY_VOL_DOWN: g_soc.saradc_ch1_data = 2000u; break;
    case KEY_BACK:     g_soc.saradc_ch1_data = 2368u; break;
    case KEY_ENTER:    g_soc.saradc_ch1_data = 2760u; break;
    default:           g_soc.saradc_ch1_data = 4095u; break;
    }
}

void fw_sim_set_vbat_mv(uint32_t mv)
{
    if (mv < 3000u) mv = 3000u;
    if (mv > 4250u) mv = 4250u;
    g_soc.vbat_mv = (uint16_t)mv;
    uint32_t raw = (mv * 1000u - 2800000u) / 14173u;
    if (raw > 127u) raw = 127u;
    g_soc.pmu_regs[0x2Eu] = (uint8_t)raw;
}

/* 0 = unplugged, 1 = USB host (the firmware enters USB disk mode), 2 = charger (power only, no host). */
void fw_sim_set_vbus(uint32_t present)
{
    g_soc.vbus_present = present ? 1u : 0u;
    g_soc.usb_host     = (present == 1u) ? 1u : 0u;
    g_soc.pmu_regs[0x2Au] = !present ? 0x00u : (g_soc.vbat_mv >= 4150u ? 0x40u : 0x04u);
}

void fw_sim_set_hp(uint32_t plugged)
{
    if (plugged) g_soc.gpio_in[1] &= ~(1u << 11);
    else         g_soc.gpio_in[1] |= (1u << 11);
}

void fw_sim_set_rec(uint32_t on)
{
    if (on) g_soc.gpio_in[1] &= ~(1u << 6);
    else    g_soc.gpio_in[1] |= (1u << 6);
}

static int sim_count_fb_rect(int x0, int y0, int x1, int y1, uint16_t col)
{
    int cnt = 0;
    for (int y = y0; y <= y1; y++) {
        if (y < 0 || y >= 80) continue;
        for (int x = x0; x <= x1; x++) {
            if (x < 0 || x >= 160) continue;
            if (g_soc.fb[y][x] == col) cnt++;
        }
    }
    return cnt;
}

static void capture_snap(const char *tag, uint32_t now_ms)
{
    if (g_fw_sim.num_snaps >= SIM_MAX_SNAPS) {
        sim_fatal("snapshot buffer overflow (> %d) at tag='%s'", SIM_MAX_SNAPS, tag);
    }
    sim_snap_t *s = &g_fw_sim.snaps[g_fw_sim.num_snaps++];
    memset(s, 0, sizeof(*s));
    snprintf(s->tag, sizeof(s->tag), "%s", tag);
    s->t_ms = now_ms;
    s->sd_reads = g_fw_sim.sd_sector_reads;
    s->scr = (uint32_t)g_fw_sim.last_scr;
    if (g_fw_sim.have_render) {
        const ui_model_t *m = &g_fw_sim.last_model;
        s->sd_ok           = m->sd_ok;
        s->rec_count       = m->rec_count;
        s->books_count     = m->books_count;
        s->music_count     = m->music_count;
        s->home_focus      = m->home_focus;
        s->has_last        = m->has_last;
        snprintf(s->last_fn, sizeof(s->last_fn), "%s", m->last_file.filename);
        s->last_res        = m->last_file.resume_sec;
        s->file_count      = m->file_count;
        s->file_sel        = m->file_sel;
        s->file_scroll     = m->file_scroll;
        snprintf(s->files_title, sizeof(s->files_title), "%s", m->files_title);
#if OPENFW_LOGS
        if (s->scr == UI_SCR_DEBUG) s->debug_adc = m->debug_adc;
#endif
        s->play_pos_sec     = m->play_pos_sec;
        s->play_state       = m->play_state;
        s->play_scrub_speed = m->play_scrub_speed;
        s->play_has_tr      = m->play_has_transcript;
        s->play_vol_hi      = m->play_vol_hi;
        s->player_hide_cwx  = m->player_hide_cwx;
        s->play_is_shuffle  = m->play_is_shuffle;
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
        s->hp_on = bt_hp_active();
        s->hp_link = bt_hp_stream_ready();
        s->phone_on = g_fw_sim.bt_sim_active;
        s->bt_bg_state       = m->bt_bg_state;
        s->bt_xfer_up        = m->bt_xfer_up;
        s->bt_pct            = m->bt_pct;
        s->bt_sync_pending   = m->bt_sync_pending;
        s->bt_unsynced_count = m->bt_unsynced_count;
#endif
    }
    if (lv_screen_active()) {
        lv_obj_update_layout(lv_screen_active());
        ui_port_render_now();
    }
    s->is_tr_screen = (objects.player_tr && lv_screen_active() == objects.player_tr) ? 1u : 0u;
    if (objects.home_tile_0) {
        lv_obj_t *tiles[6] = { objects.home_tile_0, objects.home_tile_1, objects.home_tile_2,
                               objects.home_tile_3, objects.home_tile_4, objects.home_tile_5 };
        lv_obj_t *d0[6]    = { objects.home_detail_0_0, objects.home_detail_1_0, objects.home_detail_2_0,
                               objects.home_detail_3_0, objects.home_detail_4_0, objects.home_detail_5_0 };
        lv_obj_t *d1[6]    = { objects.home_detail_0_1, objects.home_detail_1_1, objects.home_detail_2_1,
                               objects.home_detail_3_1, objects.home_detail_4_1, objects.home_detail_5_1 };
        int last_vis_idx = -1;
        for (int i = 0; i < 6; i++) {
            if (!lv_obj_has_flag(tiles[i], LV_OBJ_FLAG_HIDDEN)) {
                s->home_vis_n++;
                last_vis_idx = i;
            }
            if (d0[i]) {
                snprintf(s->home_d0[i], sizeof(s->home_d0[i]), "%s", lv_label_get_text(d0[i]));
                s->home_d0_col[i] = sim_col565(lv_obj_get_style_text_color(d0[i], LV_PART_MAIN));
            }
            if (d1[i]) {
                const char *txt = lv_label_get_text(d1[i]);
                snprintf(s->home_d1[i], sizeof(s->home_d1[i]), "%s", txt ? txt : "");
                s->home_d1_col[i] = sim_col565(lv_obj_get_style_text_color(d1[i], LV_PART_MAIN));
                s->home_d1_w[i]   = (int)lv_obj_get_width(d1[i]);
                s->home_d1_h[i]   = (int)lv_obj_get_height(d1[i]);
                s->home_d1_tw[i]  = txt ? (int)lv_text_get_width(txt, (uint32_t)strlen(txt), &ui_font_sm, 0) : 0;
                s->home_d1_dot[i] = (lv_label_get_long_mode(d1[i]) == LV_LABEL_LONG_DOT) ? 1u : 0u;
            }
        }
        if (last_vis_idx >= 0 && tiles[last_vis_idx]) {
            lv_area_t ta;
            lv_obj_get_coords(tiles[last_vis_idx], &ta);
            s->sync_tile_x = (int)ta.x1;
            s->sync_tile_y = (int)ta.y1;
            s->sync_tile_w = (int)(ta.x2 - ta.x1 + 1);
            s->sync_tile_h = (int)(ta.y2 - ta.y1 + 1);
        }
    }
    if (objects.home_sync_bar) {
        s->sync_bar_vis = lv_obj_has_flag(objects.home_sync_bar, LV_OBJ_FLAG_HIDDEN) ? 0u : 1u;
        lv_area_t ba;
        lv_obj_get_coords(objects.home_sync_bar, &ba);
        s->sync_bar_x = (int)ba.x1;
        s->sync_bar_y = (int)ba.y1;
        s->sync_bar_w = (int)(ba.x2 - ba.x1 + 1);
        s->sync_bar_h = (int)(ba.y2 - ba.y1 + 1);
        s->sync_bar_ind_col = sim_col565(lv_obj_get_style_bg_color(objects.home_sync_bar, LV_PART_INDICATOR));
        s->sync_bar_val     = (int)lv_bar_get_value(objects.home_sync_bar);
        if (s->sync_bar_vis) {
            s->sync_bar_fb_px = sim_count_fb_rect(s->sync_bar_x, s->sync_bar_y,
                                                  (int)ba.x2, (int)ba.y2, s->sync_bar_ind_col);
        }
    }
    if (objects.home_sync_pip) {
        s->sync_pip_vis = lv_obj_has_flag(objects.home_sync_pip, LV_OBJ_FLAG_HIDDEN) ? 0u : 1u;
        lv_area_t pa;
        lv_obj_get_coords(objects.home_sync_pip, &pa);
        s->sync_pip_x = (int)pa.x1;
        s->sync_pip_y = (int)pa.y1;
        s->sync_pip_w = (int)(pa.x2 - pa.x1 + 1);
        s->sync_pip_h = (int)(pa.y2 - pa.y1 + 1);
        s->sync_pip_col = sim_col565(lv_obj_get_style_bg_color(objects.home_sync_pip, LV_PART_MAIN));
        if (s->sync_pip_vis) {
            s->sync_pip_fb_px = sim_count_fb_rect(s->sync_pip_x, s->sync_pip_y,
                                                  (int)pa.x2, (int)pa.y2, s->sync_pip_col);
        }
    }
    if (objects.files_bar_l) {
        const char *bl = lv_label_get_text(objects.files_bar_l);
        snprintf(s->bar_l, sizeof(s->bar_l), "%s", bl ? bl : "");
        lv_area_t al;
        lv_obj_get_coords(objects.files_bar_l, &al);
        s->bar_l_x     = (int)al.x1;
        s->bar_l_obj_w = (int)(al.x2 - al.x1 + 1);
        s->bar_l_w     = bl ? (int)lv_text_get_width(bl, (uint32_t)strlen(bl), &ui_font_sm, 0) : 0;
    }
    if (objects.files_bar_sub) {
        const char *bs = lv_label_get_text(objects.files_bar_sub);
        snprintf(s->bar_sub, sizeof(s->bar_sub), "%s", bs ? bs : "");
        lv_area_t as;
        lv_obj_get_coords(objects.files_bar_sub, &as);
        s->sub_x = (int)as.x1;
        s->sub_w = bs ? (int)lv_text_get_width(bs, (uint32_t)strlen(bs), &ui_font_sm, 0) : 0;
    }
    if (objects.files_bar_hp) {
        if (lv_obj_has_flag(objects.files_bar_hp, LV_OBJ_FLAG_HIDDEN)) {
            s->hp_x = 0; s->hp_w = 0;
        } else {
            lv_area_t ah;
            lv_obj_get_coords(objects.files_bar_hp, &ah);
            s->hp_x = (int)ah.x1;
            s->hp_w = (int)(ah.x2 - ah.x1 + 1);
        }
    }
    if (objects.files_bar_r) {
        const char *ct = lv_label_get_text(objects.files_bar_r);
        lv_area_t ac;
        lv_obj_get_coords(objects.files_bar_r, &ac);
        s->clk_tw = ct ? (int)lv_text_get_width(ct, (uint32_t)strlen(ct), &ui_font_sm, 0) : 0;
        s->clk_x  = (int)ac.x2 + 1 - s->clk_tw;
    }
    if (objects.files_footer) {
        const char *ft = lv_label_get_text(objects.files_footer);
        snprintf(s->footer, sizeof(s->footer), "%s", ft ? ft : "");
        s->foot_w = ft ? (int)lv_text_get_width(ft, (uint32_t)strlen(ft), &ui_font_sm, 0) : 0;
    }
    if (objects.album) {
        snprintf(s->bar_l, sizeof(s->bar_l), "%s", lv_label_get_text(objects.album_bar_l));
        snprintf(s->bar_sub, sizeof(s->bar_sub), "%s", lv_label_get_text(objects.album_bar_sub));
        snprintf(s->footer, sizeof(s->footer), "%s", lv_label_get_text(objects.album_footer));
        lv_obj_t *lines[] = { objects.album_line_0, objects.album_line_1, objects.album_line_2 };
        for (int i = 0; i < 3; i++)
            if (!lv_obj_has_flag(lines[i], LV_OBJ_FLAG_HIDDEN))
                snprintf(s->row_names[i], sizeof(s->row_names[i]), "%s", lv_label_get_text(lines[i]));
        if (!lv_obj_has_flag(objects.album_cover, LV_OBJ_FLAG_HIDDEN))
            s->cover_crc32 = sim_rect_crc32(2, 20, 40, 40);
    }
    if (objects.play_bar_l)    snprintf(s->play_bar_l, sizeof(s->play_bar_l), "%s", lv_label_get_text(objects.play_bar_l));
    if (objects.player_date)   snprintf(s->player_date, sizeof(s->player_date), "%s", lv_label_get_text(objects.player_date));
    if (objects.player_footer) snprintf(s->player_footer, sizeof(s->player_footer), "%s", lv_label_get_text(objects.player_footer));
    if (objects.ptr_bar_l)     snprintf(s->ptr_bar_l, sizeof(s->ptr_bar_l), "%s", lv_label_get_text(objects.ptr_bar_l));
    if (objects.ptr_bar_sub)   snprintf(s->ptr_bar_sub, sizeof(s->ptr_bar_sub), "%s", lv_label_get_text(objects.ptr_bar_sub));
    if (objects.ptr_line_2)    snprintf(s->ptr_msg, sizeof(s->ptr_msg), "%s", lv_label_get_text(objects.ptr_line_2));
    if (objects.player_vol_lbl) {
        const char *vl = lv_label_get_text(objects.player_vol_lbl);
        snprintf(s->vol_lbl, sizeof(s->vol_lbl), "%s", vl ? vl : "");
        s->vol_pill_fg = sim_col565(lv_obj_get_style_text_color(objects.player_vol_lbl, LV_PART_MAIN));
    }
    if (objects.player_vol_pill) {
        s->vol_pill_bg = sim_col565(lv_obj_get_style_bg_color(objects.player_vol_pill, LV_PART_MAIN));
    }
    if (objects.files_scroll_thumb) {
        s->scroll_y = (int)lv_obj_get_y(objects.files_scroll_thumb);
        s->scroll_h = (int)lv_obj_get_height(objects.files_scroll_thumb);
    }
    if (objects.files_scroll_track) {
        s->track_y = (int)lv_obj_get_y(objects.files_scroll_track);
        s->track_h = (int)lv_obj_get_height(objects.files_scroll_track);
    }
    if (objects.files_name_0) {
        const char *r0t = lv_label_get_text(objects.files_name_0);
        const lv_font_t *r0f = lv_obj_get_style_text_font(objects.files_name_0, LV_PART_MAIN);
        if (!r0f) r0f = &ui_font_md;
        s->row0_tw = r0t ? (int)lv_text_get_width(r0t, (uint32_t)strlen(r0t), r0f, 0) : 0;
    }

    lv_obj_t *rnames[3]  = { objects.files_name_0, objects.files_name_1, objects.files_name_2 };
    lv_obj_t *rdurs[3]   = { objects.files_dur_0, objects.files_dur_1, objects.files_dur_2 };
    lv_obj_t *rbadges[3] = { objects.files_badge_0, objects.files_badge_1, objects.files_badge_2 };
    for (int r = 0; r < 3; r++) {
        if (rnames[r]) snprintf(s->row_names[r], sizeof(s->row_names[r]), "%s", lv_label_get_text(rnames[r]));
        if (rdurs[r])  snprintf(s->row_durs[r], sizeof(s->row_durs[r]), "%s", lv_label_get_text(rdurs[r]));
        if (rbadges[r] && !lv_obj_has_flag(rbadges[r], LV_OBJ_FLAG_HIDDEN)) {
            snprintf(s->row_badges[r], sizeof(s->row_badges[r]), "%s", lv_label_get_text(rbadges[r]));
        }
        int idx = g_fw_sim.last_model.file_scroll + r;
        if (idx >= 0 && idx < g_fw_sim.last_files_n) {
            s->row_is_dir[r]   = g_fw_sim.last_files[idx].is_dir;
            s->row_unplayed[r] = g_fw_sim.last_files[idx].unplayed;
        }
    }
}

/* Linker wrap around ui_render_screen_sync (captures both ui_render_screen & ui_rec_push_live) */
void __real_ui_render_screen_sync(ui_screen_id_t scr, const ui_model_t *m);
void __wrap_ui_render_screen_sync(ui_screen_id_t scr, const ui_model_t *m)
{
    g_fw_sim.last_scr = scr;
    if (m) {
        g_fw_sim.last_model = *m;
        int n = m->file_count;
        if (n > SIM_MAX_FILES) n = SIM_MAX_FILES;
        if (m->files && n > 0) {
            int copy_n = (m->files_cap > 0 && m->files_cap < n) ? m->files_cap : n;
            memcpy(g_fw_sim.last_files, m->files, (size_t)copy_n * sizeof(ui_file_entry_t));
            g_fw_sim.last_files_n = copy_n;
        } else {
            g_fw_sim.last_files_n = 0;
        }
        g_fw_sim.have_render = 1;
    }
    __real_ui_render_screen_sync(scr, m);
}

static void dispatch_events_at(uint32_t elapsed_ms)
{
    for (int i = 0; i < g_fw_sim.num_events; i++) {
        sim_ev_t *ev = &g_fw_sim.events[i];
        if (ev->fired || ev->at_ms > elapsed_ms) continue;
        switch (ev->type) {
        case SIM_EV_KEY: sim_set_key(ev->arg); break;
        case SIM_EV_HP:  fw_sim_set_hp(ev->arg); break;
        case SIM_EV_VBUS: fw_sim_set_vbus(ev->arg); break;
        case SIM_EV_REC: fw_sim_set_rec(ev->arg); break;
        case SIM_EV_PWR_LONG: g_soc.pmu_regs[0x31u] |= 0x60u; break;   /* PMU on/off key: press + long press */
        case SIM_EV_VBAT: fw_sim_set_vbat_mv(ev->arg); break;
        case SIM_EV_SD_PRESENT: g_fw_sim.sd_present = (int)ev->arg; break;
        case SIM_EV_SWAP_IMG: {
            FILE *fp = fopen(ev->str, "rb");
            if (!fp) sim_fatal("swap_img fopen('%s') failed: %s", ev->str, strerror(errno));
            if (fseeko(fp, 0, SEEK_END) != 0) {
                int e = errno; fclose(fp);
                sim_fatal("swap_img fseeko(END, '%s') failed: %s", ev->str, strerror(e));
            }
            off_t sz = ftello(fp);
            if (sz < 512 || (sz % 512) != 0 || (uint64_t)(sz / 512) > (uint64_t)g_fw_sim.sd_sectors) {
                fclose(fp);
                sim_fatal("swap_img invalid size %lld for '%s' (max %u sectors)",
                          (long long)sz, ev->str, (unsigned)g_fw_sim.sd_sectors);
            }
            if (fseeko(fp, 0, SEEK_SET) != 0) {
                int e = errno; fclose(fp);
                sim_fatal("swap_img fseeko(SET, '%s') failed: %s", ev->str, strerror(e));
            }
            size_t got = fread(g_fw_sim.sd_img, 1u, (size_t)sz, fp);
            if (got != (size_t)sz) {
                int e = errno; fclose(fp);
                sim_fatal("swap_img short fread('%s'): got %zu of %lld (%s)",
                          ev->str, got, (long long)sz, strerror(e));
            }
            if (fclose(fp) != 0) {
                sim_fatal("swap_img fclose('%s') failed: %s", ev->str, strerror(errno));
            }
            g_soc.lba_map_valid = 0;
            break;
        }
        case SIM_EV_MARK_READS:
            if (g_fw_sim.num_read_marks >= SIM_MAX_READ_MARKS) {
                sim_fatal("mark_reads overflow (> %d) at '%s'", SIM_MAX_READ_MARKS, ev->str);
            } else {
                int k = g_fw_sim.num_read_marks++;
                snprintf(g_fw_sim.read_marks_names[k], 32, "%s", ev->str);
                g_fw_sim.read_marks_vals[k] = g_fw_sim.sd_sector_reads;
                g_fw_sim.read_marks_ms[k]   = elapsed_ms;
                for (int c = 0; c < SIM_RCLS_COUNT; c++) {
                    g_fw_sim.read_marks_cls[k][c] = g_fw_sim.sd_reads_cls[c];
                }
            }
            break;
        case SIM_EV_SNAP:
            capture_snap(ev->str, elapsed_ms);
            break;
        case SIM_EV_MSC_READ_WAV: {
            blkdev_t msc_bd = { sim_msc_scsi_read_sectors, sim_msc_scsi_write_sectors, g_fw_sim.sd_sectors, NULL };
            exfat_vol_t hvol;
            if (exfat_mount(&hvol, &msc_bd) != 0) {
                sim_fatal("msc_read exfat_mount failed for '%s'", ev->str);
            }
            exfat_entry_t ent;
            if (exfat_find_path(&hvol, ev->str, &ent) != 0 || ent.is_dir) {
                sim_fatal("msc_read exfat_find_path('%s') failed", ev->str);
            }
            FILE *fp = fopen(ev->str2, "wb");
            if (!fp) sim_fatal("msc_read fopen('%s') failed: %s", ev->str2, strerror(errno));
            uint8_t buf[4096];
            uint64_t off = 0ull;
            while (off < ent.size) {
                uint32_t want = (uint32_t)((ent.size - off > sizeof(buf)) ? sizeof(buf) : (ent.size - off));
                uint32_t got = 0u;
                if (exfat_read_file(&hvol, &ent, off, buf, want, &got) != 0 || got == 0u) {
                    fclose(fp);
                    sim_fatal("msc_read exfat_read_file('%s') failed at %llu", ev->str, (unsigned long long)off);
                }
                if (fwrite(buf, 1u, got, fp) != got) {
                    int e = errno; fclose(fp);
                    sim_fatal("msc_read fwrite('%s') failed: %s", ev->str2, strerror(e));
                }
                off += got;
            }
            if (fclose(fp) != 0) sim_fatal("msc_read fclose('%s') failed: %s", ev->str2, strerror(errno));
            break;
        }
        case SIM_EV_MSC_WRITE_WAV: {
            FILE *fp = fopen(ev->str3, "rb");
            if (!fp) sim_fatal("msc_write fopen('%s') failed: %s", ev->str3, strerror(errno));
            if (fseeko(fp, 0, SEEK_END) != 0) {
                int e = errno; fclose(fp);
                sim_fatal("msc_write fseeko(END, '%s') failed: %s", ev->str3, strerror(e));
            }
            off_t sz = ftello(fp);
            if (sz <= 0 || fseeko(fp, 0, SEEK_SET) != 0) {
                int e = errno; fclose(fp);
                sim_fatal("msc_write size/seek('%s') failed: %s", ev->str3, strerror(e));
            }
            uint8_t *wbuf = (uint8_t *)malloc((size_t)sz);
            if (!wbuf || fread(wbuf, 1u, (size_t)sz, fp) != (size_t)sz) {
                int e = errno; free(wbuf); fclose(fp);
                sim_fatal("msc_write fread('%s') failed: %s", ev->str3, strerror(e));
            }
            fclose(fp);

            blkdev_t msc_bd = { sim_msc_scsi_read_sectors, sim_msc_scsi_write_sectors, g_fw_sim.sd_sectors, NULL };
            exfat_vol_t hvol;
            if (exfat_mount(&hvol, &msc_bd) != 0) {
                free(wbuf);
                sim_fatal("msc_write exfat_mount failed");
            }
            sim_msc_mkdir_recursive(&hvol, ev->str);
            exfat_writer_t wf;
            if (exfat_create_file(&hvol, ev->str, ev->str2, &wf) != 0) {
                free(wbuf);
                sim_fatal("msc_write exfat_create_file('%s', '%s') failed", ev->str, ev->str2);
            }
            if (exfat_write(&wf, wbuf, (uint32_t)sz) != 0) {
                free(wbuf);
                sim_fatal("msc_write exfat_write('%s/%s') failed", ev->str, ev->str2);
            }
            if (exfat_close_file(&wf) != 0) {
                free(wbuf);
                sim_fatal("msc_write exfat_close_file('%s/%s') failed", ev->str, ev->str2);
            }
            free(wbuf);
            g_soc.lba_map_valid = 0;
            break;
        }
        case SIM_EV_BT_STATE: {
            if (strcmp(ev->str, "hp_link") == 0) {
                sim_hp_connected = ev->arg != 0;
            } else if (strcmp(ev->str, "hp_out") == 0) {
                /* the output setting with a remembered headset: PLAY auto-connects it (main.c hp_auto_connect_for_play;
                 * the headset answers with bt:hp_link:1) */
                sim_hp_out = (uint8_t)(ev->arg <= 2u ? ev->arg : 0u);
            } else if (strcmp(ev->str, "auto_off") == 0) {
                /* SD:/bt_phone_cfg.bin as the firmware will load it (fire before boot loads it, e.g. @1) */
                sim_auto_off_preset = (int)(ev->arg <= 3u ? ev->arg : 2u);
            } else if (strcmp(ev->str, "auto_sync") == 0) {
                sim_auto_sync_preset = ev->arg != 0u;
            } else if (strcmp(ev->str, "park") == 0) {
                /* a BT fault while a recording runs: the session is silenced and parked (state DEAD) */
                openfw_log_puts("BT parked (fault while recording), reason 9 (sim)\n");
                g_fw_sim.bt_sim_parked = 1u;
                g_fw_sim.bt_sim_active = 0u;
                g_fw_sim.bt_sim_stop_countdown = 0u;
                g_fw_sim.bt_sim_spp_open = 0u;
                g_fw_sim.bt_sim_xfer_active = 0u;
            } else if (strcmp(ev->str, "hp_park") == 0) {
                /* a BT fault while a recording runs in headphones mode: the headset session parks (bt_hp_bluedroid.c
                 * park()); the platform park is shared (bt_xrec_plat_parked), the phone session's own is not set */
                openfw_log_puts("BT parked (fault while recording), reason 9 (sim headset)\n");
                sim_hp_parked = 1;
                sim_hp_active = 0;
                sim_hp_connected = 0;
            } else if (strcmp(ev->str, "off") == 0) {
                g_fw_sim.bt_sim_active = 0u;
                g_fw_sim.bt_sim_stop_countdown = 0u;
                g_fw_sim.bt_sim_xfer_active = 0u;
                g_fw_sim.bt_sim_sync_seen = 0u;
                g_fw_sim.bt_sim_sync_pending = 0u;
            } else if (strcmp(ev->str, "conn") == 0) {
                g_fw_sim.bt_sim_active = 1u;
                g_fw_sim.bt_sim_stop_countdown = 0u;
                g_fw_sim.bt_sim_spp_open = 1u;
                g_fw_sim.bt_sim_xrec_auth = 0u;
                g_fw_sim.bt_sim_xfer_active = 0u;
                g_fw_sim.bt_sim_sync_seen = 0u;
                g_fw_sim.bt_sim_sync_pending = 0u;
            } else if (strcmp(ev->str, "auth") == 0) {
                /* The app connected and authenticated, but has not reported its queue yet. */
                g_fw_sim.bt_sim_active = 1u;
                g_fw_sim.bt_sim_stop_countdown = 0u;
                g_fw_sim.bt_sim_spp_open = 1u;
                g_fw_sim.bt_sim_xrec_auth = 1u;
                g_fw_sim.bt_sim_xfer_active = 0u;
                g_fw_sim.bt_sim_sync_seen = 0u;
                g_fw_sim.bt_sim_sync_pending = 0u;
            } else if (strcmp(ev->str, "drop") == 0) {
                /* the link is lost (range edge, the phone killed the app): the session itself keeps running */
                g_fw_sim.bt_sim_spp_open = 0u;
                g_fw_sim.bt_sim_xrec_auth = 0u;
                g_fw_sim.bt_sim_xfer_active = 0u;
                g_fw_sim.bt_sim_xfer_total = 0u;
            } else if (strcmp(ev->str, "queue") == 0) {
                g_fw_sim.bt_sim_active = 1u;
                g_fw_sim.bt_sim_stop_countdown = 0u;
                g_fw_sim.bt_sim_spp_open = 1u;
                g_fw_sim.bt_sim_xrec_auth = 1u;
                g_fw_sim.bt_sim_xfer_active = 0u;
                g_fw_sim.bt_sim_sync_seen = 1u;
                g_fw_sim.bt_sim_sync_pending = (uint16_t)ev->arg;
                g_fw_sim.bt_sim_sync_seq++;
            } else if (strcmp(ev->str, "xfer_dn") == 0 || strcmp(ev->str, "xfer_up") == 0) {
                uint8_t is_up = (strcmp(ev->str, "xfer_up") == 0) ? 1u : 0u;
                uint32_t tot = is_up ? 18000u : 2800000u;
                g_fw_sim.bt_sim_active = 1u;
                g_fw_sim.bt_sim_stop_countdown = 0u;
                g_fw_sim.bt_sim_spp_open = 1u;
                g_fw_sim.bt_sim_xrec_auth = 1u;
                g_fw_sim.bt_sim_xfer_active = 1u;
                g_fw_sim.bt_sim_xfer_up = is_up;
                g_fw_sim.bt_sim_xfer_total = tot;
                g_fw_sim.bt_sim_xfer_done = (tot * (ev->arg > 100u ? 100u : ev->arg)) / 100u;
                snprintf(g_fw_sim.bt_sim_xfer_name, sizeof(g_fw_sim.bt_sim_xfer_name), "REC_0042.wav");
            } else if (strcmp(ev->str, "xfer_stale") == 0) {
                /* The two-second transfer display expired before the controller declared a link timeout. */
                g_fw_sim.bt_sim_xfer_active = 0u;
            } else if (strcmp(ev->str, "idle") == 0) {
                g_fw_sim.bt_sim_xfer_active = 0u;
                g_fw_sim.bt_sim_xfer_total = 0u;
                g_fw_sim.bt_sim_sync_seen = 0u;
                g_fw_sim.bt_sim_sync_pending = 0u;
                g_fw_sim.bt_sim_cwx_seq++;
                g_fw_sim.bt_sim_fs_seq++;
                g_fw_sim.bt_sim_last_cwx_state = 1u;
                snprintf(g_fw_sim.bt_sim_last_cwx_name, sizeof(g_fw_sim.bt_sim_last_cwx_name), "REC_0042.cwx");
                if (s_bt_sim_vol && g_fw_sim.sd_present) {
                    exfat_entry_t existing;
                    if (exfat_find_path(s_bt_sim_vol, "/record/REC_0042.cwx", &existing) != 0) {
                        exfat_writer_t cw;
                        if (exfat_create_file(s_bt_sim_vol, "/record", "REC_0042.cwx", &cw) == 0) {
                            uint8_t cwx_hdr[64];
                            memset(cwx_hdr, 0, sizeof(cwx_hdr));
                            memcpy(cwx_hdr, "CWX1", 4u);
                            cwx_hdr[4] = 1u; /* version 1 */
                            if (exfat_write(&cw, cwx_hdr, (uint32_t)sizeof(cwx_hdr)) != 0) {
                                (void)exfat_abort_writer(&cw);
                                (void)exfat_delete_file(s_bt_sim_vol, "/record", "REC_0042.cwx");
                            } else if (exfat_close_file(&cw) != 0) {
                                (void)exfat_abort_writer(&cw);
                                (void)exfat_delete_file(s_bt_sim_vol, "/record", "REC_0042.cwx");
                            }
                        }
                    }
                }
                g_fw_sim.bt_sim_stop_countdown = 2u;
            } else {
                sim_fatal("unknown bt state '%s'", ev->str);
            }
            break;
        }
        }
        ev->fired = 1u;
        g_fw_sim.events_executed++;
    }
}

static void pump_audio_dmac(void)
{
    uint64_t wall_us = (uint64_t)g_soc.elapsed_ms * 1000ULL;
    if (g_soc.dmac_ch0_active && wall_us >= g_soc.dmac_ch0_done_us) {
        g_soc.dmac_ch0_active = 0u;
        g_soc.dmac_regs[0][0x24u >> 2] |= DMAC_IRQ_TC;
        DMAC_CH0_IRQHandler();
    }
    if (g_soc.dmac_ch1_active && wall_us >= g_soc.dmac_ch1_done_us) {
        g_soc.dmac_ch1_active = 0u;
        int16_t *dst = (int16_t *)g_soc.dmac_buf[1];
        uint32_t len_b = g_soc.dmac_len[1];
        if (dst && len_b >= 4096u) {
            memset(dst, 0, len_b);
        }
        g_soc.dmac_regs[1][0x24u >> 2] |= DMAC_IRQ_TC;
        DMAC_CH1_IRQHandler();
    }
}

static void sync_time_ms(uint32_t target_ms)
{
    int32_t diff = (int32_t)(target_ms - g_soc.last_tick_ms);
    if (diff < 0) diff = 0;
    uint32_t delta = (uint32_t)diff;
    if (delta > 250u) delta = 250u;
    for (uint32_t i = 1u; i <= delta; i++) {
        g_soc.elapsed_ms++;
        g_fw_sim.elapsed_ms = g_soc.elapsed_ms;
        g_systick_ms = g_fw_sim.start_ms + g_soc.elapsed_ms;
        uint64_t step_us = (uint64_t)g_soc.elapsed_ms * 1000ULL;
        if (step_us > g_soc.us_time) g_soc.us_time = step_us;
        dispatch_events_at(g_soc.elapsed_ms);
        keys_scan_tick(g_systick_ms);
        lcd_backlight_fade_tick();
        pump_audio_dmac();
        if (g_soc.elapsed_ms >= g_fw_sim.end_ms || g_soc.powered_off) {
            longjmp(g_fw_sim.exit_jmp, 1);
        }
    }
    g_soc.last_tick_ms = g_systick_ms;
    if (g_soc.vbus_present) g_soc.musb_frame++;
}

static uint32_t sim_yield(uint32_t wait_ms)
{
    if (wait_ms == 0u) wait_ms = 1u;
    uint32_t nxt = g_systick_ms + wait_ms;
    sync_time_ms(nxt);
    return g_systick_ms;
}

/* Display mock */
static uint16_t st_shown_addr(uint16_t x)
{
    int my = (g_soc.st_madctl & 0x80u) != 0u;
    int a = (int)x + 1;
    int gate = my ? 161 - a : a;
    int row = (gate + (int)g_soc.st_ssa) % 162;
    return (uint16_t)(my ? 161 - row : row);
}

static void st_refresh_fb(void)
{
    for (uint16_t x = 0u; x < 160u; x++) {
        uint16_t a = st_shown_addr(x);
        for (uint16_t y = 0u; y < 80u; y++) g_soc.fb[y][x] = g_soc.gram[y][a];
    }
}

static void st7735s_on_byte(int is_data, uint8_t b)
{
    if (!is_data) {
        g_soc.st_cur_cmd = b; g_soc.st_param_idx = 0u;
        if (b == 0x2Cu) { g_soc.st_cx = g_soc.st_x0; g_soc.st_cy = g_soc.st_y0; g_soc.st_ram_half = 0u; }
        return;
    }
    switch (g_soc.st_cur_cmd) {
    case 0x36u: g_soc.st_madctl = b; break;
    case 0x2Au: {
        uint16_t xo = (g_soc.st_madctl & 0x20u) ? 1u : 26u;
        if (g_soc.st_param_idx == 1u) g_soc.st_x0 = (uint16_t)(b - xo);
        if (g_soc.st_param_idx == 3u) g_soc.st_x1 = (uint16_t)(b - xo);
        g_soc.st_param_idx++; break;
    }
    case 0x2Bu: {
        uint16_t yo = (g_soc.st_madctl & 0x20u) ? 26u : 1u;
        if (g_soc.st_param_idx == 1u) g_soc.st_y0 = (uint16_t)(b - yo);
        if (g_soc.st_param_idx == 3u) g_soc.st_y1 = (uint16_t)(b - yo);
        g_soc.st_param_idx++; break;
    }
    case 0x2Cu:
        if (g_soc.st_ram_half == 0u) { g_soc.st_hi_byte = b; g_soc.st_ram_half = 1u; }
        else {
            uint16_t px = (uint16_t)(((uint16_t)g_soc.st_hi_byte << 8) | b);
            uint16_t addr = (uint16_t)(g_soc.st_cx + 1u);
            if ((g_soc.st_madctl & 0x20u) && addr < 162u && g_soc.st_cy < 80u) {
                g_soc.gram[g_soc.st_cy][addr] = px;
                if (g_soc.st_cx < 160u) g_soc.fb[g_soc.st_cy][g_soc.st_cx] = px;
            } else if (g_soc.st_cx < 160u && g_soc.st_cy < 80u) {
                g_soc.fb[g_soc.st_cy][g_soc.st_cx] = px;
            }
            if (g_soc.st_cx < g_soc.st_x1) g_soc.st_cx++;
            else { g_soc.st_cx = g_soc.st_x0; g_soc.st_cy = (g_soc.st_cy < g_soc.st_y1) ? (uint16_t)(g_soc.st_cy + 1u) : g_soc.st_y0; }
            g_soc.st_ram_half = 0u;
        }
        break;
    case 0x37u:
        if (g_soc.st_param_idx == 0u) g_soc.st_ssa_hi = b;
        else if (g_soc.st_param_idx == 1u) {
            g_soc.st_ssa = (uint16_t)((((uint16_t)g_soc.st_ssa_hi << 8) | b) % 162u);
            if (g_soc.st_madctl & 0x20u) st_refresh_fb();
        }
        g_soc.st_param_idx++; break;
    default: g_soc.st_param_idx++; break;
    }
}

/* SDIO mock */
static void sdio_load_sector_to_fifo(uint32_t lba)
{
    if (!g_fw_sim.sd_present || !g_fw_sim.sd_img || lba >= g_fw_sim.sd_sectors) {
        memset(g_soc.sdio_fifo, 0, sizeof(g_soc.sdio_fifo));
        return;
    }
    g_fw_sim.sd_sector_reads++;
    g_fw_sim.sd_reads_cls[sim_classify_lba(lba)]++;
    const uint8_t *src = &g_fw_sim.sd_img[(size_t)lba * 512u];
    for (uint32_t w = 0u; w < 128u; w++) {
        g_soc.sdio_fifo[w] = (uint32_t)src[w * 4u]
                           | ((uint32_t)src[w * 4u + 1u] << 8)
                           | ((uint32_t)src[w * 4u + 2u] << 16)
                           | ((uint32_t)src[w * 4u + 3u] << 24);
    }
}

static void sdio_exec_cmd(uint32_t val)
{
    uint32_t cmd = val & 0x3Fu;
    g_soc.sdio_cmd = val & ~0x80000000u;
    if (val & 0x00200000u) return;
    if (!g_fw_sim.sd_present) {
        g_soc.sdio_rintsts |= SDIO_INT_CMD_DONE | SDIO_INT_RTO;
        return;
    }
    g_soc.sdio_rintsts |= SDIO_INT_CMD_DONE;
    switch (cmd) {
    case 0u: g_soc.sdio_selected = 0; g_soc.sdio_acmd41_polls = 0; break;
    case 8u: g_soc.sdio_resp[0] = g_soc.sdio_arg; break;
    case 55u: g_soc.sdio_resp[0] = 0x00000120u; break;
    case 41u: g_soc.sdio_acmd41_polls++; g_soc.sdio_resp[0] = (g_soc.sdio_acmd41_polls >= 2) ? 0xC0FF8000u : 0x00FF8000u; break;
    case 2u: g_soc.sdio_resp[0] = 0x11223344u; g_soc.sdio_resp[1] = 0x55667788u; g_soc.sdio_resp[2] = 0x99AABBCBu; g_soc.sdio_resp[3] = 0x00534400u; break;
    case 3u: g_soc.sdio_resp[0] = 0x12340000u; break;
    case 9u: {
        uint32_t cs = (g_fw_sim.sd_sectors >= 1024u) ? ((g_fw_sim.sd_sectors / 1024u) - 1u) : 1u;
        g_soc.sdio_resp[3] = (1u << 30);
        g_soc.sdio_resp[2] = (cs >> 16) & 0x3Fu;
        g_soc.sdio_resp[1] = (cs & 0xFFFFu) << 16;
        g_soc.sdio_resp[0] = 0u;
        break;
    }
    case 7u: g_soc.sdio_selected = 1; g_soc.sdio_resp[0] = 0x00000700u; break;
    case 12u: g_soc.sdio_blocks_rem = 0u; g_soc.sdio_resp[0] = 0x00000900u; break;
    case 13u: g_soc.sdio_resp[0] = 0x00000900u; break;
    case 17u:
    case 18u: {
        uint32_t lba = g_soc.sdio_arg;
        uint32_t blks = (cmd == 18u) ? ((g_soc.sdio_bytcnt == 0u) ? 0xFFFFFFFFu : (g_soc.sdio_bytcnt / 512u)) : 1u;
        sdio_load_sector_to_fifo(lba);
        g_soc.sdio_active_lba = lba;
        g_soc.sdio_blocks_rem = (blks == 0xFFFFFFFFu) ? 0xFFFFFFFFu : (blks - 1u);
        g_soc.sdio_fifo_pos = 0u; g_soc.sdio_fifo_len = 128u;
        if (g_soc.sdio_blocks_rem == 0u) g_soc.sdio_rintsts |= SDIO_INT_DTO;
        break;
    }
    case 24u:
    case 25u: {
        uint32_t blks = (cmd == 25u) ? (g_soc.sdio_bytcnt / 512u) : 1u;
        g_soc.sdio_active_lba = g_soc.sdio_arg;
        g_soc.sdio_blocks_rem = blks;
        g_soc.sdio_fifo_pos = 0u; g_soc.sdio_fifo_len = 128u;
        break;
    }
    default: break;
    }
}

void openfw_host_dmac_register_ptr(uint32_t ch, void *buf, uint32_t len)
{
    if (ch < 8u) { g_soc.dmac_buf[ch] = buf; g_soc.dmac_len[ch] = len; }
}

static uint32_t current_dac_rate(void)
{
    static const uint32_t k_rates[13] = { 8000u, 12000u, 11025u, 16000u, 24000u, 22050u, 32000u, 48000u, 44100u, 96000u, 88200u, 192000u, 176400u };
    uint32_t sel = (g_soc.codec_regs[(CODEC_GLB_ADDR - AUDIO_CODEC_BASE) >> 2] >> 8) & 0xFu;
    return (sel < 13u) ? k_rates[sel] : 16000u;
}

uint32_t openfw_mmio_rd32(uint32_t addr)
{
    if (addr == SYSCTL_CPU_ID_ADDR) return 0u;
    if (addr == SYSTICK_CSR_ADDR) return g_soc.systick_csr;
    if (addr == SYSTICK_RVR_ADDR) return g_soc.systick_rvr;
    if (addr == SYSTICK_CVR_ADDR) return g_soc.systick_cvr;
    if (addr == US_TIMER_HI_ADDR) return (uint32_t)(g_soc.us_time >> 32);
    if (addr == US_TIMER_LO_ADDR) { g_soc.us_time += 1ULL; return (uint32_t)(g_soc.us_time & 0xFFFFFFFFu); }
    if (addr == UART0_STAT_ADDR)  return 16u;
    if (addr == WDT_EN_ADDR) return g_soc.wdt_en;
    if (addr == WDT_MODE_ADDR) return g_soc.wdt_mode;
    if (addr == WDT_CFG_ADDR) return g_soc.wdt_cfg;
    if (addr == WDT_CTRL1_ADDR) return g_soc.wdt_ctrl1;
    if (addr == AON_WDT_PMU_RST_CMD_ADDR) return g_soc.aon_wdt_pmu_rst_cmd;
    if (addr == AON_CLK_CFG_ADDR) return g_soc.aon_clk_cfg;
    if (addr == AON_CLK_STAT_ADDR) return 0u;
    if (addr == AON_CLK_EN_ADDR) return g_soc.aon_clk_en;
    if (addr == AON_PWR_CTL0_ADDR) return g_soc.aon_pwr_ctl0;
    if (addr == AON_RTC_CTRL_ADDR) return g_soc.aon_rtc_ctrl;
    if (addr >= AON_BACKUP_ADDR(0u) && addr <= AON_BACKUP_ADDR(15u)) return g_soc.aon_backup[(addr - AON_BACKUP_ADDR(0u)) >> 2];
    if (addr == RTC_DATE_ADDR) return g_soc.rtc_date;
    if (addr == RTC_TIME_ADDR) return g_soc.rtc_time;
    if (addr == RTWI_CMD_ADDR) return g_soc.rtwi_cmd;
    if (addr == RTWI_RDATA_ADDR) return g_soc.rtwi_rdata;
    if (addr == RTWI_STATUS_ADDR) return 0u;
    if (addr >= GPIO_BASE && addr < GPIO_BASE + 0x100u) {
        uint32_t port = (addr - GPIO_BASE) >> 6, off = (addr - GPIO_BASE) & 0x3Fu;
        if (off < 0x10u) return g_soc.gpio_mux[port][off >> 2];
        if (off == 0x10u) return g_soc.gpio_in[port];
        if (off == 0x14u) return g_soc.gpio_out[port];
        if (off == 0x24u) return g_soc.gpio_pad_dir[port];
    }
    if (addr == CRU_SARADC_CLK_ADDR) return g_soc.cru_saradc_clk;
    if (addr == CRU_SARADC_RST_ADDR) return g_soc.cru_saradc_rst;
    if (addr == SARADC_CH1_DATA_ADDR) return g_soc.saradc_ch1_data;
    if (addr == CRU_APLL_CTRL_ADDR) return g_soc.cru_apll_ctrl | (1u << 28);
    if (addr == CRU_APLL_FRAC_ADDR) return g_soc.cru_apll_frac;
    if (addr == PWM3_CTRL_ADDR) return g_soc.pwm3_ctrl;
    if (addr == PWM3_PERIOD_DUTY_ADDR) return g_soc.pwm3_period_duty;
    if (addr == LCDC_STATUS_ADDR) return 0x80000000u;
    if (addr == LCDC_XFER_CTRL_ADDR) return g_soc.lcdc_xfer_ctrl;
    if (addr == LCDC_IF_CTRL_ADDR) return g_soc.lcdc_if_ctrl;
    if (addr >= AUDIO_CODEC_BASE && addr < AUDIO_CODEC_BASE + 0x400u) return g_soc.codec_regs[(addr - AUDIO_CODEC_BASE) >> 2];
    if (addr >= DMAC_BASE && addr < DMAC_BASE + 8u * 0x40u) {
        uint32_t ch = (addr - DMAC_BASE) >> 6, off = (addr - DMAC_BASE) & 0x3Fu;
        return g_soc.dmac_regs[ch][off >> 2];
    }
    if (addr == SDIO_CTRL_ADDR) return g_soc.sdio_ctrl;
    if (addr == SDIO_CMD_ADDR) return g_soc.sdio_cmd;
    if (addr == SDIO_RINTSTS_ADDR) return g_soc.sdio_rintsts;
    if (addr == SDIO_RESP0_ADDR) return g_soc.sdio_resp[0];
    if (addr == SDIO_RESP1_ADDR) return g_soc.sdio_resp[1];
    if (addr == SDIO_RESP2_ADDR) return g_soc.sdio_resp[2];
    if (addr == SDIO_RESP3_ADDR) return g_soc.sdio_resp[3];
    if (addr == SDIO_BMOD_ADDR) return g_soc.sdio_bmod;
    if (addr == SDIO_STATUS_ADDR) return (g_soc.sdio_fifo_pos >= g_soc.sdio_fifo_len) ? SDIO_STAT_FIFO_EMP : 0u;
    if (addr == SDIO_FIFO_ADDR) {
        uint32_t w = (g_soc.sdio_fifo_pos < g_soc.sdio_fifo_len) ? g_soc.sdio_fifo[g_soc.sdio_fifo_pos++] : 0u;
        if (g_soc.sdio_fifo_pos == g_soc.sdio_fifo_len && g_soc.sdio_blocks_rem > 0u) {
            g_soc.sdio_active_lba++;
            if (g_soc.sdio_blocks_rem != 0xFFFFFFFFu) g_soc.sdio_blocks_rem--;
            sdio_load_sector_to_fifo(g_soc.sdio_active_lba);
            g_soc.sdio_fifo_pos = 0u; g_soc.sdio_fifo_len = 128u;
            if (g_soc.sdio_blocks_rem == 0u) g_soc.sdio_rintsts |= SDIO_INT_DTO;
        }
        return w;
    }
    if (addr == SYSCTL_USB_CTRL_ADDR) return g_soc.sysctl_usb_ctrl;
    if (addr == USB_PHY_CTRL_ADDR) return g_soc.usb_phy_ctrl;
    if (addr == USB_PHY_INTE_ADDR) return g_soc.usb_phy_inte;
    if (addr == USB_PHY_INT_STATUS_ADDR) return g_soc.usb_host ? 0x1u : 0x0u;
    if (addr >= MUSB_FIFO_ADDR(0) && addr <= MUSB_FIFO_ADDR(3)) {
        uint8_t ep = (uint8_t)((addr - MUSB_FIFO_ADDR(0)) >> 2);
        uint32_t w = 0u;
        for (uint32_t i = 0u; i < 4u; i++) {
            uint8_t b = (g_soc.musb_rx_pos[ep] < g_soc.musb_rx_len[ep])
                      ? g_soc.musb_rx_fifo[ep][g_soc.musb_rx_pos[ep]++] : 0u;
            w |= ((uint32_t)b << (i * 8u));
        }
        return w;
    }
    return 0u;
}

void openfw_mmio_wr32(uint32_t addr, uint32_t val)
{
    if (addr == SYSTICK_CSR_ADDR) { g_soc.systick_csr = val; return; }
    if (addr == SYSTICK_RVR_ADDR) { g_soc.systick_rvr = val; return; }
    if (addr == SYSTICK_CVR_ADDR) { g_soc.systick_cvr = val; return; }
    if (addr == SCB_AIRCR_ADDR && (val & 0xFFFF0004u) == (SCB_AIRCR_VECTKEY | SCB_AIRCR_SYSRESET)) {
        g_soc.powered_off = 1u; longjmp(g_fw_sim.exit_jmp, 1);
    }
    if (addr == UART0_DATA_ADDR) return;
    if (addr == WDT_EN_ADDR) { g_soc.wdt_en = val; return; }
    if (addr == WDT_MODE_ADDR) { g_soc.wdt_mode = val; return; }
    if (addr == WDT_CFG_ADDR) { g_soc.wdt_cfg = val; return; }
    if (addr == WDT_CTRL1_ADDR) { g_soc.wdt_ctrl1 = val; return; }
    if (addr == AON_WDT_PMU_RST_CMD_ADDR) { g_soc.aon_wdt_pmu_rst_cmd = val; return; }
    if (addr == AON_CLK_CFG_ADDR) { g_soc.aon_clk_cfg = val; return; }
    if (addr == AON_CLK_EN_ADDR) { g_soc.aon_clk_en = val; return; }
    if (addr == AON_PWR_CTL0_ADDR) { g_soc.aon_pwr_ctl0 = val; return; }
    if (addr == AON_RTC_CTRL_ADDR) { g_soc.aon_rtc_ctrl = val; return; }
    if (addr == (AON_RTC_BASE + 0xD0u) && (val & 0x01u)) { g_soc.powered_off = 1u; longjmp(g_fw_sim.exit_jmp, 1); }
    if (addr >= AON_BACKUP_ADDR(0u) && addr <= AON_BACKUP_ADDR(15u)) { g_soc.aon_backup[(addr - AON_BACKUP_ADDR(0u)) >> 2] = val; return; }
    if (addr == RTC_DATE_ADDR) { g_soc.rtc_date = val; return; }
    if (addr == RTC_TIME_ADDR) { g_soc.rtc_time = val; return; }
    if (addr == RTWI_WDATA_ADDR) { g_soc.rtwi_wdata = val; return; }
    if (addr == RTWI_CMD_ADDR) {
        g_soc.rtwi_cmd = val & ~0x80000000u;
        if (val & 0x80000000u) {
            uint8_t reg = (uint8_t)((val >> 8) & 0xFFu);
            if (val & 1u) g_soc.rtwi_rdata = g_soc.pmu_regs[reg];
            else {
                uint8_t wv = (uint8_t)(g_soc.rtwi_wdata & 0xFFu);
                if (reg == 0x30u || reg == 0x31u || reg == 0x4Au) g_soc.pmu_regs[reg] &= (uint8_t)~wv;
                else g_soc.pmu_regs[reg] = wv;
            }
        }
        return;
    }
    if (addr >= GPIO_BASE && addr < GPIO_BASE + 0x100u) {
        uint32_t port = (addr - GPIO_BASE) >> 6, off = (addr - GPIO_BASE) & 0x3Fu;
        if (off < 0x10u) { g_soc.gpio_mux[port][off >> 2] = val; return; }
        if (off == 0x14u) { g_soc.gpio_out[port] = val; return; }
        if (off == 0x24u) { g_soc.gpio_pad_dir[port] = val; return; }
        if (off == 0x34u) { g_soc.gpio_out[port] |= val; return; }
        if (off == 0x38u) { g_soc.gpio_out[port] &= ~val; return; }
    }
    if (addr == CRU_SARADC_CLK_ADDR) { g_soc.cru_saradc_clk = val; return; }
    if (addr == CRU_SARADC_RST_ADDR) { g_soc.cru_saradc_rst = val; return; }
    if (addr == CRU_APLL_CTRL_ADDR) { g_soc.cru_apll_ctrl = val; return; }
    if (addr == CRU_APLL_FRAC_ADDR) { g_soc.cru_apll_frac = val; return; }
    if (addr == PWM3_CTRL_ADDR) { g_soc.pwm3_ctrl = val & ~(1u << 28); return; }
    if (addr == PWM3_PERIOD_DUTY_ADDR) { g_soc.pwm3_period_duty = val; return; }
    if (addr == LCDC_IF_CTRL_ADDR) { g_soc.lcdc_if_ctrl = val; return; }
    if (addr == LCDC_CMD_REG_ADDR) { g_soc.lcdc_cmd_reg = val; return; }
    if (addr == LCDC_DATA_LEN_ADDR) { g_soc.lcdc_data_len = val; return; }
    if (addr == LCDC_TX_DATA_ADDR) { g_soc.lcdc_tx_data = val; return; }
    if (addr == LCDC_XFER_CTRL_ADDR) {
        g_soc.lcdc_xfer_ctrl = val;
        uint32_t mode = val & 0x0Fu;
        if (mode == 0x07u) st7735s_on_byte(0, (uint8_t)(g_soc.lcdc_cmd_reg & 0xFFu));
        else if (mode == 0x0Bu) {
            uint32_t n = (g_soc.lcdc_data_len & 0x3u) + 1u, d = g_soc.lcdc_tx_data;
            for (uint32_t i = 0u; i < n; i++) st7735s_on_byte(1, (uint8_t)((d >> (i * 8u)) & 0xFFu));
        }
        return;
    }
    if (addr >= AUDIO_CODEC_BASE && addr < AUDIO_CODEC_BASE + 0x400u) { g_soc.codec_regs[(addr - AUDIO_CODEC_BASE) >> 2] = val; return; }
    if (addr >= DMAC_BASE && addr < DMAC_BASE + 8u * 0x40u) {
        uint32_t ch = (addr - DMAC_BASE) >> 6, off = (addr - DMAC_BASE) & 0x3Fu;
        if (off == 0x24u) { g_soc.dmac_regs[ch][off >> 2] &= ~val; return; }
        uint32_t prev = g_soc.dmac_regs[ch][off >> 2];
        g_soc.dmac_regs[ch][off >> 2] = val;
        if (off == 0x00u) {
            if ((val & DMAC_CTL_CH_EN) && !(prev & DMAC_CTL_CH_EN)) {
                uint64_t wall_us = (uint64_t)g_soc.elapsed_ms * 1000ULL;
                if (ch == 0u) {
                    uint32_t frames = g_soc.dmac_len[0] / 4u, rate = current_dac_rate();
                    if (frames > 0u && g_soc.dmac_buf[0]) {
                        g_soc.dmac_ch0_active = 1u;
                        g_soc.dmac_ch0_done_us = wall_us + ((uint64_t)frames * 1000000ULL) / rate;
                    }
                } else if (ch == 1u) {
                    uint32_t len_b = g_soc.dmac_len[1], chn = (len_b >= 8192u) ? 2u : 1u;
                    uint32_t frames = (len_b > 0u) ? (len_b / (chn * 2u)) : 2048u;
                    g_soc.dmac_ch1_active = 1u;
                    g_soc.dmac_ch1_done_us = wall_us + ((uint64_t)frames * 1000000ULL) / 16000ULL;
                }
            } else if (!(val & DMAC_CTL_CH_EN)) {
                if (ch == 0u) g_soc.dmac_ch0_active = 0u;
                if (ch == 1u) g_soc.dmac_ch1_active = 0u;
            }
        }
        return;
    }
    if (addr == SDIO_CTRL_ADDR) { g_soc.sdio_ctrl = val & ~0x7u; return; }
    if (addr == SDIO_ARG_ADDR)  { g_soc.sdio_arg = val; return; }
    if (addr == SDIO_BLKSIZ_ADDR) { g_soc.sdio_blksiz = val; return; }
    if (addr == SDIO_BYTCNT_ADDR) { g_soc.sdio_bytcnt = val; return; }
    if (addr == SDIO_BMOD_ADDR) { g_soc.sdio_bmod = val; return; }
    if (addr == SDIO_RINTSTS_ADDR) { g_soc.sdio_rintsts &= ~val; return; }
    if (addr == SDIO_CMD_ADDR) { if (val & 0x80000000u) sdio_exec_cmd(val); return; }
    if (addr == SDIO_FIFO_ADDR) {
        if (g_soc.sdio_fifo_pos < 128u) g_soc.sdio_fifo[g_soc.sdio_fifo_pos++] = val;
        if (g_soc.sdio_fifo_pos == 128u && g_soc.sdio_blocks_rem > 0u) {
            if (g_fw_sim.sd_present && g_fw_sim.sd_img && g_soc.sdio_active_lba < g_fw_sim.sd_sectors) {
                uint8_t *dst = &g_fw_sim.sd_img[(size_t)g_soc.sdio_active_lba * 512u];
                for (uint32_t w = 0u; w < 128u; w++) put_le32(&dst[w * 4u], g_soc.sdio_fifo[w]);
                g_fw_sim.sd_sector_writes++;
            }
            g_soc.sdio_active_lba++; g_soc.sdio_blocks_rem--; g_soc.sdio_fifo_pos = 0u;
            if (g_soc.sdio_blocks_rem == 0u) g_soc.sdio_rintsts |= SDIO_INT_DTO;
        }
        return;
    }
    if (addr == SYSCTL_USB_CTRL_ADDR) { g_soc.sysctl_usb_ctrl = val; return; }
    if (addr == USB_PHY_CTRL_ADDR) { g_soc.usb_phy_ctrl = val; return; }
    if (addr == USB_PHY_INTE_ADDR) { g_soc.usb_phy_inte = val; return; }
    if (addr >= MUSB_FIFO_ADDR(0) && addr <= MUSB_FIFO_ADDR(3)) {
        uint8_t ep = (uint8_t)((addr - MUSB_FIFO_ADDR(0)) >> 2);
        for (uint32_t i = 0u; i < 4u; i++) {
            if (g_soc.musb_tx_len[ep] < sizeof(g_soc.musb_tx_fifo[ep])) {
                g_soc.musb_tx_fifo[ep][g_soc.musb_tx_len[ep]++] = (uint8_t)(val >> (i * 8u));
            }
        }
        return;
    }
}

uint16_t openfw_mmio_rd16(uint32_t addr)
{
    uint8_t ep = g_soc.musb_index & 3u;
    if (addr == MUSB_INTRTX_ADDR)  { uint16_t v = g_soc.musb_intrtx; g_soc.musb_intrtx = 0u; return v; }
    if (addr == MUSB_INTRRX_ADDR)  { uint16_t v = g_soc.musb_intrrx; g_soc.musb_intrrx = 0u; return v; }
    if (addr == MUSB_FRAME_ADDR)   return g_soc.musb_frame;
    if (addr == MUSB_CSR0_ADDR)    return g_soc.musb_txcsr[ep];
    if (addr == MUSB_RXCSR_ADDR)   return g_soc.musb_rxcsr[ep];
    if (addr == MUSB_COUNT0_ADDR)  return g_soc.musb_rxcount[ep];
    return 0u;
}

void openfw_mmio_wr16(uint32_t addr, uint16_t val)
{
    uint8_t ep = g_soc.musb_index & 3u;
    if (addr == MUSB_INTRTXE_ADDR) { g_soc.musb_intrtxe = val; return; }
    if (addr == MUSB_INTRRXE_ADDR) { g_soc.musb_intrrxe = val; return; }
    if (addr == MUSB_TXMAXP_ADDR)  { g_soc.musb_txmaxp[ep] = val; return; }
    if (addr == MUSB_RXMAXP_ADDR)  { g_soc.musb_rxmaxp[ep] = val; return; }
    if (addr == MUSB_CSR0_ADDR) {
        if (ep == 0u) {
            if (val & 0x0020u) g_soc.musb_ep0_stalls++;
            if (val & 0x0040u) {
                g_soc.musb_txcsr[0] &= ~0x0001u;
                g_soc.musb_rx_pos[0] = 0u;
                g_soc.musb_rx_len[0] = 0u;
            }
            if (val & 0x0002u) g_soc.musb_txcsr[0] &= ~0x0002u;
            if (val & 0x0100u) {
                g_soc.musb_tx_len[0] = 0u;
                g_soc.musb_rx_len[0] = 0u;
            }
        } else {
            g_soc.musb_txcsr[ep] = (uint16_t)(val & ~0x0048u);
            if (val & 0x0008u) g_soc.musb_tx_len[ep] = 0u;
        }
        return;
    }
    if (addr == MUSB_RXCSR_ADDR) {
        g_soc.musb_rxcsr[ep] = (uint16_t)(val & ~0x0090u);
        if (val & 0x0010u) {
            g_soc.musb_rx_pos[ep] = 0u;
            g_soc.musb_rx_len[ep] = 0u;
        }
    }
}

uint8_t openfw_mmio_rd8(uint32_t addr)
{
    if (addr >= NVIC_IPR_ADDR(0u) && addr < NVIC_IPR_ADDR(96u)) {
        return g_soc.nvic_ipr[addr - NVIC_IPR_ADDR(0u)];
    }
    if (addr == MUSB_FADDR_ADDR)    return g_soc.musb_faddr;
    if (addr == MUSB_POWER_ADDR)    return g_soc.musb_power;
    if (addr == MUSB_INDEX_ADDR)    return g_soc.musb_index;
    if (addr == MUSB_TESTMODE_ADDR) return g_soc.musb_testmode;
    if (addr == MUSB_INTRUSB_ADDR)  { uint8_t v = g_soc.musb_intrusb; g_soc.musb_intrusb = 0u; return v; }
    if (addr >= MUSB_FIFO_ADDR(0) && addr <= MUSB_FIFO_ADDR(3)) {
        uint8_t ep = (uint8_t)((addr - MUSB_FIFO_ADDR(0)) >> 2);
        return (g_soc.musb_rx_pos[ep] < g_soc.musb_rx_len[ep])
             ? g_soc.musb_rx_fifo[ep][g_soc.musb_rx_pos[ep]++] : 0u;
    }
    return 0u;
}

void openfw_mmio_wr8(uint32_t addr, uint8_t val)
{
    if (addr >= NVIC_IPR_ADDR(0u) && addr < NVIC_IPR_ADDR(96u)) {
        uint32_t irq = addr - NVIC_IPR_ADDR(0u);
        g_soc.nvic_ipr[irq] = val;
        if (irq == DMAC_IRQ_BASE + 0u) g_fw_sim.nvic_dac_tx_prio = val;
        if (irq == DMAC_IRQ_BASE + 1u) g_fw_sim.nvic_adc_rx_prio = val;
        return;
    }
    if (addr == MUSB_FADDR_ADDR)    { g_soc.musb_faddr = val; return; }
    if (addr == MUSB_POWER_ADDR) {
        g_soc.musb_power = val;
        if (!(val & 0x40u)) g_soc.musb_configured = 0u;
        return;
    }
    if (addr == MUSB_INTRUSBE_ADDR) { g_soc.musb_intrusbe = val; return; }
    if (addr == MUSB_INDEX_ADDR)    { g_soc.musb_index = val & 0x0Fu; return; }
    if (addr == MUSB_TESTMODE_ADDR) { g_soc.musb_testmode = val; return; }
    if (addr >= MUSB_FIFO_ADDR(0) && addr <= MUSB_FIFO_ADDR(3)) {
        uint8_t ep = (uint8_t)((addr - MUSB_FIFO_ADDR(0)) >> 2);
        if (g_soc.musb_tx_len[ep] < sizeof(g_soc.musb_tx_fifo[ep])) {
            g_soc.musb_tx_fifo[ep][g_soc.musb_tx_len[ep]++] = val;
        }
    }
}

void openfw_mmio_nop(void) {
    g_soc.us_time += 50ULL;
    if (g_soc.us_time >= ((uint64_t)g_soc.elapsed_ms + 8u) * 1000ULL) (void)sim_yield(1u);
}
void openfw_mmio_dsb(void) { }
void openfw_mmio_wfi(void) { (void)sim_yield(4u); }

/* ROM stubs */
int rom_printf(const char *fmt, ...) { (void)fmt; return 0; }
void rom_gpio_config(uint32_t cfg) { (void)cfg; }
int rom_gpio_read(uint32_t cfg) {
    uint32_t port = (cfg >> 16) & 3u, pin = (cfg >> 11) & 31u;
    return (int)((g_soc.gpio_in[port] >> pin) & 1u);
}
void rom_gpio_write(uint32_t cfg, int val) {
    uint32_t port = (cfg >> 16) & 3u, pin = (cfg >> 11) & 31u;
    if (val) g_soc.gpio_out[port] |= (1u << pin);
    else     g_soc.gpio_out[port] &= ~(1u << pin);
}
size_t rom_strlen(const char *s) { return s ? strlen(s) : 0u; }
void *rom_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *rom_memset(void *d, int v, size_t n) { return memset(d, v, n); }
int rom_rst_is_released(uint32_t id) { return (int)((g_soc.rom_rst_mask >> (id & 31u)) & 1u); }
void rom_rst_release(uint32_t id) { g_soc.rom_rst_mask |= (1u << (id & 31u)); }
void rom_rst_hold(uint32_t id) { g_soc.rom_rst_mask &= ~(1u << (id & 31u)); }
void rom_clk_enable(uint32_t id) { (void)id; }
void rom_clk_disable(uint32_t id) { (void)id; }
void rom_clk_div(uint32_t id, uint32_t d) { (void)id; (void)d; }
void rom_clk_set_src(uint32_t id, uint32_t s) { (void)id; (void)s; }
void rom_clk_set_rate(uint32_t id, uint32_t h) { (void)id; (void)h; }
uint64_t rom_us_timer_get(void) { return g_soc.us_time; }
void rom_wdt_reset(uint32_t t) { (void)t; }
void rom_us_delay(uint32_t us) {
    if (us >= 1000u) {
        uint32_t target = g_systick_ms + (us / 1000u);
        while ((int32_t)(g_systick_ms - target) < 0) {
            uint32_t rem = target - g_systick_ms;
            if (rem > 16u) rem = 16u;
            (void)sim_yield(rem);
        }
    } else {
        g_soc.us_time += (uint64_t)us;
    }
}

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
/* =========================================================================
 * Bluedroid Phone/HP & Audio-Out Host Stubs (E2E-7)
 * ========================================================================= */
static aout_mode_t s_aout_mode = AOUT_MODE_SPEAKER;
static bt_phone_cfg_t s_phone_cfg;
static int s_phone_cfg_saved = 0;

void aout_set_mode(aout_mode_t mode) { s_aout_mode = mode; }
aout_mode_t aout_get_mode(void) { return s_aout_mode; }
aout_route_t aout_route(void) { return AOUT_ROUTE_DAC; }
void aout_set_src_channels(uint8_t ch) { (void)ch; }
static int s_aout_fallback_ok;
void aout_set_fallback_ok(int ok) { s_aout_fallback_ok = ok ? 1 : 0; }
int aout_fallback_ok(void) { return s_aout_fallback_ok; }
int aout_bt_missing(void) { return 0; }
void aout_set_jack(int plugged) { (void)plugged; }
int aout_jack_follow(uint8_t dac_vol, int force) { (void)dac_vol; (void)force; return 0; }
int aout_jack_only(void) { return 0; }
/* The simulated headset exposes connection state to the UI, but playback
 * stays on AOUT_ROUTE_DAC. There is no second cursor or stream to restart. */
int aout_wav_running(void) { return 0; }
uint32_t aout_wav_lead_ms(void) { return 0u; }
int aout_pause_needs_restart(void) { return 0; }
int aout_keep_wired(uint32_t *next_frame) { (void)next_frame; return 0; }
int aout_wav_refill(uint32_t submitted, uint32_t total, int16_t *slot_lr,
                    aout_read_lr_t read_lr, void *ctx)
{
    (void)submitted; (void)total; (void)slot_lr; (void)read_lr; (void)ctx;
    return 0;
}
int aout_spk_ok(void) { return 1; }   /* the route is always the DAC here (aout_route above) */
int aout_start(uint32_t src_rate, uint8_t vol_0_31) { return audio_dac_start(src_rate, vol_0_31); }
int aout_write(const int16_t *pcm, uint32_t n, uint8_t ch) { (void)ch; return audio_dac_write_stereo(pcm, n); }
int aout_has_read_slack(uint32_t d, uint32_t b) { (void)b; return audio_dac_queued_frames() >= d; }
int aout_is_busy(void) { return audio_dac_is_busy(); }
void aout_report_refill(uint32_t elapsed_ms) { (void)elapsed_ms; }
int aout_drain_busy(void) { return audio_dac_is_busy(); }
void aout_flush(void) { audio_dac_flush(); }
uint32_t aout_queued_frames(void) { return audio_dac_queued_frames(); }
void aout_set_mute(int muted) { audio_dac_set_mute(muted); }
void aout_set_volume(uint8_t vol_0_31, uint16_t dig_0_511) { audio_dac_set_volume(vol_0_31, dig_0_511); }
void aout_set_volume_split(uint8_t dac_vol, uint8_t bt_vol, uint16_t dig) { (void)bt_vol; audio_dac_set_volume(dac_vol, dig); }
void aout_stop(void) { audio_dac_stop(); }
void aout_next_track(void) { aout_stop(); }   /* The simulator's sole route is DAC. */
int aout_is_bt(void) { return 0; }
void aout_bt_attach(void *tx, void *sink, const aout_bt_link_t *link, int ring_is_dac_buf) {
    (void)tx; (void)sink; (void)link; (void)ring_is_dac_buf;
}
void aout_get_stats(aout_stats_t *out) { if (out) memset(out, 0, sizeof(*out)); }

void bt_phone_cfg_defaults(bt_phone_cfg_t *cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->auto_sync    = 1u;
    cfg->auto_off_idx = 2u;
}
int bt_phone_cfg_load(bt_phone_cfg_t *cfg)
{
    if (!cfg) return -1;
    if (!s_phone_cfg_saved && sim_auto_off_preset < 0 && sim_auto_sync_preset < 0) return -1;
    *cfg = s_phone_cfg;
    if (!s_phone_cfg_saved && sim_auto_off_preset >= 0) cfg->auto_off_idx = (uint8_t)sim_auto_off_preset;
    if (!s_phone_cfg_saved && sim_auto_sync_preset >= 0) {
        /* A recorder with an existing phone, as supplied by bt_xrec_has_mitm_bond below. */
        cfg->auto_sync = (uint8_t)sim_auto_sync_preset;
        cfg->phone_valid = 1u;
        memset(cfg->phone_bda, 0x11, sizeof(cfg->phone_bda));
    }
    return 0;
}
int bt_phone_cfg_save(const bt_phone_cfg_t *cfg)
{
    if (!cfg) return -1;
    s_phone_cfg = *cfg;
    s_phone_cfg_saved = 1;
    return 0;
}
int bt_phone_has_bond_files(void) { return 1; }


static void bt_sim_note(uint32_t *list, uint32_t *n)
{
    if (*n < SIM_BT_LOG_MAX) list[*n] = g_fw_sim.elapsed_ms;
    (*n)++;
}

/* bt_xrec_plat_park_poll() on target: fault record 0xB3 + system_reboot(). The boot ends here (the card image is
 * written out as it is, like a reset would leave it); the toast the user saw last is kept for the test. */
static void bt_sim_park_hard_path(void)
{
    g_fw_sim.bt_sim_parked = 0u;
    sim_hp_parked = 0;
    bt_sim_note(g_fw_sim.bt_sim_hard_path_ms, &g_fw_sim.bt_sim_hard_paths);
    g_fw_sim.rebooted = 1u;
    snprintf(g_fw_sim.reboot_toast, sizeof(g_fw_sim.reboot_toast), "%s", g_fw_sim.last_model.toast_msg);
    longjmp(g_fw_sim.exit_jmp, 1);
}
int bt_xrec_start(exfat_vol_t *vol, int sd_mounted)
{
    if (sim_hp_active || g_fw_sim.bt_sim_parked || sim_hp_parked) return -1;
    s_bt_sim_vol = sd_mounted ? vol : NULL;
    g_fw_sim.bt_sim_sync_seq = 0u;
    if (!g_fw_sim.bt_sim_active) bt_sim_note(g_fw_sim.bt_sim_start_ms, &g_fw_sim.bt_sim_starts);
    g_fw_sim.bt_sim_active = 1u;
    g_fw_sim.bt_sim_stop_countdown = 0u;
    return 0;
}
void bt_xrec_poll(void)
{
    /* Parked (a fault while recording, bt:park): the first poll after the recording ends takes the deferred hard
     * path. The firmware reboots there (bt_xrec_plat_park_poll), and so does the simulator: the run ends. */
    if (g_fw_sim.bt_sim_parked) {
        if (!recorder_is_active()) {
            bt_sim_park_hard_path();
        }
        return;
    }
    if (g_fw_sim.bt_sim_stop_countdown > 0u) {
        g_fw_sim.bt_sim_stop_countdown--;
        if (g_fw_sim.bt_sim_stop_countdown == 0u) {
            if (g_fw_sim.bt_sim_active) bt_sim_note(g_fw_sim.bt_sim_stop_ms, &g_fw_sim.bt_sim_stops);
            g_fw_sim.bt_sim_active = 0u;
        }
    }
}
void bt_xrec_stop(void)
{
    /* bt_xrec_stop() is bt_shutdown() on target: a parked session (state DEAD) runs the deferred hard path once the
     * recorder stopped (bt_xrec_bluedroid.c; a parked headset session through bt_hp_shutdown_hook -> bt_hp_stop) */
    if (g_fw_sim.bt_sim_parked || sim_hp_parked) {
        if (!recorder_is_active()) {
            bt_sim_park_hard_path();
        }
        return;
    }
    s_bt_sim_vol = NULL;
    if (g_fw_sim.bt_sim_active) bt_sim_note(g_fw_sim.bt_sim_stop_ms, &g_fw_sim.bt_sim_stops);
    g_fw_sim.bt_sim_active = 0u;
    g_fw_sim.bt_sim_stop_countdown = 0u;
    g_fw_sim.bt_sim_xfer_active = 0u;
    g_fw_sim.bt_sim_spp_open = 0u;       /* the session is gone, and its link and sync report with it */
    g_fw_sim.bt_sim_xfer_total = 0u;
    g_fw_sim.bt_sim_xrec_auth = 0u;
    g_fw_sim.bt_sim_sync_seen = 0u;
    g_fw_sim.bt_sim_sync_pending = 0u;
}
void bt_xrec_open_pairing(uint32_t duration_ms) { (void)duration_ms; }
void bt_xrec_get_status(bt_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->active        = g_fw_sim.bt_sim_active;
    out->hci_ready     = 1u;
    out->acl_connected = g_fw_sim.bt_sim_spp_open;
    out->spp_open      = g_fw_sim.bt_sim_spp_open;
    out->xrec_bound    = 1u;
    out->xrec_auth     = g_fw_sim.bt_sim_xrec_auth;
    snprintf(out->dev_name, sizeof(out->dev_name), "Zirmeto_1D");
    out->xfer_active   = g_fw_sim.bt_sim_xfer_active;
    out->xfer_upload   = g_fw_sim.bt_sim_xfer_up;
    out->xfer_done     = g_fw_sim.bt_sim_xfer_done;
    out->xfer_total    = g_fw_sim.bt_sim_xfer_total;
    snprintf(out->xfer_name, sizeof(out->xfer_name), "%s", g_fw_sim.bt_sim_xfer_name);
}
void bt_xrec_get_debug(bt_xrec_debug_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->state           = g_fw_sim.bt_sim_parked ? BT_XREC_ST_DEAD
                         : g_fw_sim.bt_sim_active ? BT_XREC_ST_READY : BT_XREC_ST_OFF;
    out->parked          = g_fw_sim.bt_sim_parked;
    out->conn_open       = g_fw_sim.bt_sim_spp_open;
    out->conn_authorized = g_fw_sim.bt_sim_xrec_auth;
}
void bt_xrec_get_sync_info(bt_xrec_sync_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->sync_seen      = g_fw_sim.bt_sim_sync_seen;
    out->sync_pending   = g_fw_sim.bt_sim_sync_pending;
    out->sync_seq       = g_fw_sim.bt_sim_sync_seq;
    out->xfer_incomplete = g_fw_sim.bt_sim_xrec_auth && g_fw_sim.bt_sim_xfer_done < g_fw_sim.bt_sim_xfer_total;
    out->cwx_seq        = g_fw_sim.bt_sim_cwx_seq;
    out->fs_seq         = g_fw_sim.bt_sim_fs_seq;
    out->last_cwx_state = g_fw_sim.bt_sim_last_cwx_state;
    snprintf(out->last_cwx_name, sizeof(out->last_cwx_name), "%s", g_fw_sim.bt_sim_last_cwx_name);
}
void bt_xrec_clear_sync_done(void) { g_fw_sim.bt_sim_sync_seen = 0u; g_fw_sim.bt_sim_sync_pending = 0u; }
int  bt_xrec_poke_bonded(const uint8_t hint_bda[6])
{
    (void)hint_bda;
    bt_sim_note(g_fw_sim.bt_sim_poke_ms, &g_fw_sim.bt_sim_pokes);   /* the recorder pages the bonded phone */
    return 0;
}
int  bt_xrec_has_mitm_bond(uint8_t out_bda[6]) { if (out_bda) memset(out_bda, 0x11, 6u); return 1; }
void bt_xrec_get_ui(bt_xrec_ui_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->connected = g_fw_sim.bt_sim_spp_open;
    out->bonded    = 1u;
}
uint32_t bt_xrec_ui_sig(void) { return g_fw_sim.bt_sim_cwx_seq + (uint32_t)g_fw_sim.bt_sim_active; }
int  bt_xrec_ssp_answer(int accept) { (void)accept; return -1; }
void bt_xrec_set_ssp_auto_accept(int on) { (void)on; }
int  bt_xrec_plat_start_allowed(void) { return (g_fw_sim.bt_sim_parked || sim_hp_parked) ? 0 : 1; }
int  bt_xrec_plat_parked(void) { return (g_fw_sim.bt_sim_parked || sim_hp_parked) ? 1 : 0; }
/* the platform's deferred hard path, for whichever session parked: 1 while the recording runs, else the reboot */
int  bt_xrec_plat_park_poll(void)
{
    if (!g_fw_sim.bt_sim_parked && !sim_hp_parked) return 0;
    if (recorder_is_active()) return 1;
    bt_sim_park_hard_path();
    return 0;
}
int  bt_xrec_plat_entropy_ready(void) { return 1; }
int  bt_shutdown(void) { bt_xrec_stop(); return bt_hp_stop(); }

int bt_hp_start(exfat_vol_t *vol, int sd_mounted)
{
    (void)vol;
    (void)sd_mounted;
    if (g_fw_sim.bt_sim_active || sim_hp_parked) return -1;   /* parked: state DEAD, start refused */
    sim_hp_active = 1;
    return 0;
}
/* parked: bt_hp_poll() leaves the deferred hard path to main.c bt_park_reboot_poll (bt_hp_bluedroid.c); an explicit
 * bt_hp_stop() takes it once the recorder stopped */
void bt_hp_poll(void) { }
int  bt_hp_stop(void)
{
    if (sim_hp_parked) {
        if (!recorder_is_active()) bt_sim_park_hard_path();
        return 9;
    }
    sim_hp_active = 0;
    sim_hp_connected = 0;
    return 0;
}
int  bt_hp_active(void) { return sim_hp_active; }
int  bt_hp_scan(uint8_t secs) { (void)secs; return -1; }
void bt_hp_scan_cancel(void) { }
int  bt_hp_pick(uint8_t idx, int pair) { (void)idx; (void)pair; return -1; }
int  bt_hp_connect_addr(const uint8_t bda[6], int pair) { (void)bda; (void)pair; return -1; }
int  bt_hp_disconnect(void) { return 0; }
int  bt_hp_forget(void) { return 0; }
unsigned bt_hp_saved_list(bt_hp_saved_t peers[BT_HP_SAVED_MAX])
{
    if (!sim_hp_active || !sim_hp_out) return 0;
    peers[0] = (bt_hp_saved_t){ .bda = {1,2,3,4,5,6}, .name = "Studio" };
    peers[1] = (bt_hp_saved_t){ .bda = {1,2,3,4,5,7}, .name = "Travel" };
    return 2;
}
int bt_hp_select_saved(const uint8_t bda[6])
{
    sim_hp_connected = bda[5] == 7;
    return sim_hp_connected ? 0 : -1;
}
void bt_hp_get_ui(bt_hp_ui_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state = sim_hp_parked ? BT_HP_ST_DEAD : sim_hp_active ? BT_HP_ST_READY : BT_HP_ST_OFF;
    out->link = bt_hp_stream_ready() ? BT_HP_LINK_OPEN : BT_HP_LINK_NONE;
    out->has_last = sim_hp_out != BT_HP_OUT_SPEAKER;
}
void bt_hp_get_debug(bt_hp_debug_t *out) { if (out) memset(out, 0, sizeof(*out)); }
int  bt_hp_stream_ready(void) { return sim_hp_active && sim_hp_connected; }
void bt_hp_suspend(void) { }
void bt_hp_pause_stream(void) { }
uint16_t bt_hp_acl_handle(void) { return 0xFFFFu; }
int  bt_hp_streaming(void) { return 0; }
/* main.c bt_hp_health (HH log line): a quiet transmit path */
static hp_tx_t s_sim_hp_tx;
hp_tx_t *hp_tx_bd(void) { return &s_sim_hp_tx; }
uint8_t hp_tx_packet_bitpool(const hp_tx_t *t) { return t->cfg.max_bp; }
uint32_t bt_ctrl_take_acl_peak_us(uint32_t *full_us)
{
    if (full_us) *full_us = 0u;
    return 0u;
}
uint32_t hp_sink_queued(const hp_sink_t *s) { (void)s; return 0u; }
uint32_t hp_tx_app_downstream_frames(const hp_tx_t *t) { (void)t; return 0u; }
uint32_t hp_tx_app_queued_frames(const hp_tx_t *t) { (void)t; return 0u; }
int  bt_hp_user_disconnected(void) { return 0; }
int  bt_hp_take_key(void) { return BT_HP_KEY_NONE; }
uint32_t bt_hp_take_player_events(void) { return 0u; }
void bt_hp_player_begin(void) { }
void bt_hp_set_play_state(uint8_t st) { (void)st; }
uint8_t bt_hp_vol31(void) { return 18u; }
void bt_hp_set_vol31(uint8_t v31) { (void)v31; }
int  bt_hp_abs_vol(void) { return 0; }
int  bt_hp_shutdown_hook(void) { return bt_hp_stop(); }
void bt_hp_set_boot_volume(exfat_vol_t *vol, const int *mounted) { (void)vol; (void)mounted; }
uint8_t bt_hp_out_mode(void) { return sim_hp_out; }
void bt_hp_set_out_mode(uint8_t mode) { (void)mode; }
#endif

void fw_sim_reset_soc(uint8_t *img, uint32_t sectors, int sd_present, uint32_t vbat_mv, uint32_t hp_plugged)
{
    free(g_soc.lba_cls_map);
    memset(&g_soc, 0, sizeof(g_soc));
    memset(g_soc.nvic_ipr, 0xFFu, sizeof(g_soc.nvic_ipr));
    g_soc.aon_pwr_ctl0    = (1u << 28);
    g_soc.aon_rtc_ctrl    = (1u << 4) | (1u << 8);
    g_soc.saradc_ch1_data = 4095u;
    g_soc.gpio_in[1]      = (1u << 6) | (1u << 11);
    g_soc.st_x1           = 159u;
    g_soc.st_y1           = 79u;
    g_soc.pmu_regs[0x00u] = 0x88u;
    g_soc.pmu_regs[0x24u] = 0x04u;
    g_soc.last_tick_ms    = g_fw_sim.start_ms;
    g_systick_ms          = g_fw_sim.start_ms;
    g_fw_sim.elapsed_ms   = 0u;
    g_fw_sim.nvic_dac_tx_prio = 0xFFu;
    g_fw_sim.nvic_adc_rx_prio = 0xFFu;

    s_bt_sim_vol = NULL;
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID
    s_aout_mode = AOUT_MODE_SPEAKER;
    s_aout_fallback_ok = 0;
    s_phone_cfg_saved = 0;
    sim_auto_off_preset = -1;
    sim_auto_sync_preset = -1;
    bt_phone_cfg_defaults(&s_phone_cfg);
#endif

    fw_sim_set_vbat_mv(vbat_mv);
    fw_sim_set_vbus(0u);
    fw_sim_set_hp(hp_plugged);

    rtc_datetime_t dt = { 2026u, 11u, 30u, 0u, 14u, 32u, 0u };
    rtc_set(&dt);

    g_fw_sim.sd_img     = img;
    g_fw_sim.sd_sectors = sectors;
    g_fw_sim.sd_present = sd_present;
}
